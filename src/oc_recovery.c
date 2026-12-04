#include "oc_recovery.h"

#include <string.h>

#define MS_NS 1000000ull

/* ---- arithmetic helpers (saturating; time never goes backwards) ---- */

static uint64_t sat_add(uint64_t a, uint64_t b)
{
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

static void sat_inc(uint64_t *c)
{
    if (*c != UINT64_MAX)
        (*c)++;
}

static uint64_t ms_ns(uint32_t ms)
{
    return (uint64_t)ms * MS_NS;
}

/* Clamp `now` to the latest time seen. */
static uint64_t clamp(struct oc_rec *r, uint64_t now)
{
    if (now < r->now_max) {
        sat_inc(&r->st_.clock_regressions);
        return r->now_max;
    }
    r->now_max = now;
    return now;
}

static struct oc_rec_result res0(const struct oc_rec *r)
{
    return (struct oc_rec_result){.act = OC_REC_ACT_NONE, .pid = -1, .from = r->st, .to = r->st,
                                  .reason = OC_REC_R_NONE};
}

static void go(struct oc_rec *r, struct oc_rec_result *x, enum oc_rec_state to, enum oc_rec_reason why)
{
    x->changed = x->changed || r->st != to;
    r->st = to;
    x->to = to;
    x->reason = why;
}

static void clear_claims(struct oc_rec *r)
{
    r->proc_ready = r->pipeline = r->sensor_valid = false;
}

static bool live(enum oc_rec_state s)
{
    return s == OC_REC_STARTING || s == OC_REC_UP || s == OC_REC_READY;
}

/* ---- the budget (sliding window over the most recent failures) ---- */

uint32_t oc_rec_fails_in_window(const struct oc_rec *r, uint64_t now_ns)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < r->fail_count; i++) {
        uint64_t t = r->fail_ns[i];
        /* a failure detected at t counts while now < t + window */
        if (now_ns < sat_add(t, ms_ns(OC_REC_WINDOW_MS)))
            n++;
    }
    return n;
}

/* Counts one failure at `now`; returns true if the budget is now exhausted. */
static bool count_failure(struct oc_rec *r, uint64_t now, enum oc_rec_reason why, struct oc_rec_result *x)
{
    r->fail_ns[r->fail_head] = now;
    r->fail_head = (r->fail_head + 1) % OC_REC_MAX_FAILS;
    if (r->fail_count < OC_REC_MAX_FAILS)
        r->fail_count++;
    sat_inc(&r->st_.failures);
    if (why <= OC_REC_R_FATAL)
        sat_inc(&r->st_.by_reason[why]);
    r->last_failure = why;
    x->counted = true;
    x->fails_in_window = oc_rec_fails_in_window(r, now);
    clear_claims(r);
    return x->fails_in_window >= OC_REC_MAX_FAILS;
}

uint64_t oc_rec_backoff_ms(const struct oc_rec_cfg *cfg, uint32_t level)
{
    uint64_t d = cfg->backoff_initial_ms;
    for (uint32_t i = 1; i < level && d < cfg->backoff_cap_ms; i++)
        d *= 2;                               /* bounded by the cap: never overflows */
    return d > cfg->backoff_cap_ms ? cfg->backoff_cap_ms : d;
}

/* The process is known to be gone at `now`: BACKOFF (or EXHAUSTED if the
 * failure that brought us here exhausted the budget). */
static void after_gone(struct oc_rec *r, uint64_t now, bool exhausted, enum oc_rec_reason why,
                       struct oc_rec_result *x)
{
    r->pid = -1;
    clear_claims(r);
    if (exhausted) {
        go(r, x, OC_REC_EXHAUSTED, why);
        return;
    }
    uint64_t d = oc_rec_backoff_ms(&r->cfg, r->level == 0 ? 1 : r->level);
    if (r->level < UINT32_MAX)
        r->level++;
    r->restart_at_ns = sat_add(now, d * MS_NS);
    x->next_delay_ms = d;
    go(r, x, OC_REC_BACKOFF, why);
}

/* A counted failure of a live child: kill it (owned pid) and wait for the reap. */
static void fail_live(struct oc_rec *r, uint64_t now, enum oc_rec_reason why, struct oc_rec_result *x)
{
    r->exhaust_after_reap = count_failure(r, now, why, x);
    r->kill_ns = now;
    x->act = OC_REC_ACT_KILL;
    x->pid = r->pid;
    go(r, x, OC_REC_KILLING, why);
}

/* Stability: process-ready for stable_ms resets the backoff level. */
static void check_stable(struct oc_rec *r, uint64_t now, struct oc_rec_result *x)
{
    if (r->st == OC_REC_READY && r->level > 1 && now >= sat_add(r->ready_ns, ms_ns(r->cfg.stable_ms))) {
        r->level = 1;
        if (x->reason == OC_REC_R_NONE)
            x->reason = OC_REC_R_STABLE;
    }
}

/* ---- public API ---- */

void oc_rec_init(struct oc_rec *r, const struct oc_rec_cfg *cfg)
{
    memset(r, 0, sizeof *r);
    if (cfg != NULL)
        r->cfg = *cfg;
    struct oc_rec_cfg *c = &r->cfg;
    if (c->heartbeat_ms == 0)
        c->heartbeat_ms = 1000;
    if (c->missed_heartbeats == 0)
        c->missed_heartbeats = 3;
    if (c->startup_grace_ms == 0)
        c->startup_grace_ms = 5000;
    if (c->ready_timeout_ms == 0)
        c->ready_timeout_ms = 10000;
    if (c->kill_wait_ms == 0)
        c->kill_wait_ms = 1000;
    if (c->backoff_initial_ms == 0)
        c->backoff_initial_ms = 1000;
    if (c->backoff_cap_ms == 0)
        c->backoff_cap_ms = 30000;
    if (c->backoff_cap_ms < c->backoff_initial_ms)
        c->backoff_cap_ms = c->backoff_initial_ms;
    if (c->stable_ms == 0)
        c->stable_ms = 60000;
    r->st = OC_REC_IDLE;
    r->pid = -1;
    r->level = 1;
}

struct oc_rec_result oc_rec_start(struct oc_rec *r, uint64_t now_ns)
{
    uint64_t now = clamp(r, now_ns);
    struct oc_rec_result x = res0(r);
    if (r->st != OC_REC_IDLE) {
        sat_inc(&r->st_.stale_inputs);
        return x;
    }
    r->restart_at_ns = now;
    go(r, &x, OC_REC_BACKOFF, OC_REC_R_STARTED);
    return x;
}

static uint64_t hang_deadline(const struct oc_rec *r)
{
    /* hung once MORE than missed x P has passed since the last heartbeat */
    return sat_add(sat_add(r->last_hb_ns, (uint64_t)r->cfg.missed_heartbeats * ms_ns(r->cfg.heartbeat_ms)), 1);
}

uint64_t oc_rec_next_deadline(const struct oc_rec *r)
{
    uint64_t d = UINT64_MAX;
    switch (r->st) {
    case OC_REC_BACKOFF:
        return r->restart_at_ns;
    case OC_REC_STARTING:
        return sat_add(sat_add(r->spawn_ns, ms_ns(r->cfg.startup_grace_ms)), 1);
    case OC_REC_UP: {
        uint64_t rt = sat_add(sat_add(r->spawn_ns, ms_ns(r->cfg.ready_timeout_ms)), 1);
        uint64_t h = hang_deadline(r);
        return rt < h ? rt : h;
    }
    case OC_REC_READY:
        d = hang_deadline(r);
        if (r->level > 1) {
            uint64_t s = sat_add(r->ready_ns, ms_ns(r->cfg.stable_ms));
            if (s < d)
                d = s;
        }
        return d;
    case OC_REC_KILLING:
        return sat_add(sat_add(r->kill_ns, ms_ns(r->cfg.kill_wait_ms)), 1);
    default:
        return UINT64_MAX;
    }
}

struct oc_rec_result oc_rec_tick(struct oc_rec *r, uint64_t now_ns)
{
    uint64_t now = clamp(r, now_ns);
    struct oc_rec_result x = res0(r);
    check_stable(r, now, &x);
    switch (r->st) {
    case OC_REC_BACKOFF:
        if (now >= r->restart_at_ns) {
            x.act = OC_REC_ACT_SPAWN;          /* stays BACKOFF until spawned/spawn_failed */
            x.reason = OC_REC_R_BACKOFF_DONE;
        }
        break;
    case OC_REC_STARTING:
        if (now >= oc_rec_next_deadline(r))
            fail_live(r, now, OC_REC_R_NO_HEARTBEAT, &x);
        break;
    case OC_REC_UP:
        if (now >= hang_deadline(r))
            fail_live(r, now, OC_REC_R_HANG, &x);
        else if (now >= sat_add(sat_add(r->spawn_ns, ms_ns(r->cfg.ready_timeout_ms)), 1))
            fail_live(r, now, OC_REC_R_NOT_READY, &x);
        break;
    case OC_REC_READY:
        if (now >= hang_deadline(r))
            fail_live(r, now, OC_REC_R_HANG, &x);
        break;
    case OC_REC_KILLING:
        if (now >= oc_rec_next_deadline(r))
            go(r, &x, OC_REC_KILL_PENDING, OC_REC_R_KILL_TIMEOUT);   /* not a new failure */
        break;
    default:
        break;
    }
    return x;
}

struct oc_rec_result oc_rec_spawned(struct oc_rec *r, uint64_t now_ns, pid_t pid, uint32_t instance)
{
    uint64_t now = clamp(r, now_ns);
    struct oc_rec_result x = res0(r);
    if (r->st != OC_REC_BACKOFF || now < r->restart_at_ns || pid <= 0) {
        sat_inc(&r->st_.stale_inputs);        /* never adopt a process we did not ask for */
        return x;
    }
    if (r->st_.spawns > 0)
        sat_inc(&r->st_.restarts);
    sat_inc(&r->st_.spawns);
    r->pid = pid;
    r->instance = instance;
    r->have_instance = true;
    r->spawn_ns = now;
    r->have_hb = false;
    clear_claims(r);
    go(r, &x, OC_REC_STARTING, OC_REC_R_STARTED);
    return x;
}

struct oc_rec_result oc_rec_spawn_failed(struct oc_rec *r, uint64_t now_ns, pid_t unconfirmed_pid)
{
    uint64_t now = clamp(r, now_ns);
    struct oc_rec_result x = res0(r);
    if (r->st != OC_REC_BACKOFF || now < r->restart_at_ns) {
        sat_inc(&r->st_.stale_inputs);
        return x;
    }
    bool exhausted = count_failure(r, now, OC_REC_R_SPAWN_FAILED, &x);
    if (unconfirmed_pid > 0) {
        /* oc_spawn_timed handed us a child it could not confirm dead: it is
         * ours until reaped; nothing replaces it before then. */
        r->pid = unconfirmed_pid;
        r->exhaust_after_reap = exhausted;
        r->kill_ns = now;
        go(r, &x, OC_REC_KILL_PENDING, OC_REC_R_SPAWN_FAILED);
        return x;
    }
    after_gone(r, now, exhausted, OC_REC_R_SPAWN_FAILED, &x);
    return x;
}

struct oc_rec_result oc_rec_exited(struct oc_rec *r, uint64_t now_ns, pid_t pid)
{
    uint64_t now = clamp(r, now_ns);
    struct oc_rec_result x = res0(r);
    if (pid <= 0 || r->pid <= 0 || pid != r->pid) {
        sat_inc(&r->st_.stale_inputs);        /* not the process we own */
        return x;
    }
    check_stable(r, now, &x);
    switch (r->st) {
    case OC_REC_STARTING:
    case OC_REC_UP:
    case OC_REC_READY: {
        bool exhausted = count_failure(r, now, OC_REC_R_CRASH, &x);
        after_gone(r, now, exhausted, OC_REC_R_CRASH, &x);
        break;
    }
    case OC_REC_KILLING:
    case OC_REC_KILL_PENDING:
        after_gone(r, now, r->exhaust_after_reap, OC_REC_R_REAPED, &x);   /* counted at detection */
        break;
    case OC_REC_STOPPING:
        r->pid = -1;
        go(r, &x, OC_REC_STOPPED, OC_REC_R_REAPED);
        break;
    default:
        sat_inc(&r->st_.stale_inputs);
        break;
    }
    return x;
}

struct oc_rec_result oc_rec_heartbeat(struct oc_rec *r, uint64_t now_ns, uint32_t instance, bool ready_state)
{
    return oc_rec_heartbeat_at(r, now_ns, UINT64_MAX, instance, ready_state);   /* liveness = receipt */
}

struct oc_rec_result oc_rec_heartbeat_at(struct oc_rec *r, uint64_t now_ns, uint64_t sent_ns, uint32_t instance,
                                         bool ready_state)
{
    uint64_t now = clamp(r, now_ns);
    struct oc_rec_result x = res0(r);
    if (!live(r->st)) {
        /* killed, stopping or no process: a late heartbeat changes nothing */
        if (r->st == OC_REC_IDLE || r->st == OC_REC_BACKOFF || r->st == OC_REC_EXHAUSTED)
            sat_inc(&r->st_.stale_inputs);
        return x;
    }
    if (!r->have_instance || instance != r->instance) {
        sat_inc(&r->st_.stale_inputs);
        return x;
    }
    /* liveness = generation time, clamped to [previous liveness | spawn, receipt] */
    uint64_t t = sent_ns > now ? now : sent_ns;
    uint64_t floor = r->have_hb ? r->last_hb_ns : r->spawn_ns;
    if (t < floor)
        t = floor;
    r->have_hb = true;
    r->last_hb_ns = t;
    if (r->st == OC_REC_STARTING)
        go(r, &x, OC_REC_UP, OC_REC_R_HEARTBEAT);
    if (ready_state && r->st == OC_REC_UP) {
        r->ready_ns = now;
        r->proc_ready = true;
        go(r, &x, OC_REC_READY, OC_REC_R_READY);
    }
    check_stable(r, now, &x);
    return x;
}

struct oc_rec_result oc_rec_control_eof(struct oc_rec *r, uint64_t now_ns)
{
    uint64_t now = clamp(r, now_ns);
    struct oc_rec_result x = res0(r);
    if (!live(r->st)) {
        sat_inc(&r->st_.stale_inputs);
        return x;
    }
    fail_live(r, now, OC_REC_R_CONTROL_EOF, &x);
    return x;
}

struct oc_rec_result oc_rec_fatal(struct oc_rec *r, uint64_t now_ns, uint32_t instance)
{
    uint64_t now = clamp(r, now_ns);
    struct oc_rec_result x = res0(r);
    if (!live(r->st) || !r->have_instance || instance != r->instance) {
        sat_inc(&r->st_.stale_inputs);
        return x;
    }
    fail_live(r, now, OC_REC_R_FATAL, &x);
    return x;
}

struct oc_rec_result oc_rec_pipeline(struct oc_rec *r, uint64_t now_ns, uint32_t instance, bool up)
{
    (void)clamp(r, now_ns);
    struct oc_rec_result x = res0(r);
    if (!r->have_instance || instance != r->instance) {
        sat_inc(&r->st_.stale_inputs);
        return x;
    }
    if (!up) {
        r->pipeline = r->sensor_valid = false;
        return x;
    }
    if (r->st == OC_REC_READY)
        r->pipeline = true;                    /* only for a process-ready child */
    return x;
}

struct oc_rec_result oc_rec_sensor(struct oc_rec *r, uint64_t now_ns, uint32_t instance, bool valid)
{
    (void)clamp(r, now_ns);
    struct oc_rec_result x = res0(r);
    if (!r->have_instance || instance != r->instance) {
        sat_inc(&r->st_.stale_inputs);
        return x;
    }
    if (!valid)
        r->sensor_valid = false;
    else if (r->st == OC_REC_READY && r->pipeline)
        r->sensor_valid = true;                /* only on top of an available pipeline */
    return x;
}

struct oc_rec_result oc_rec_stop(struct oc_rec *r, uint64_t now_ns)
{
    (void)clamp(r, now_ns);
    struct oc_rec_result x = res0(r);
    clear_claims(r);
    if (r->st == OC_REC_STOPPING || r->st == OC_REC_STOPPED)
        return x;
    if (oc_rec_owns_process(r))
        go(r, &x, OC_REC_STOPPING, OC_REC_R_STOP);
    else
        go(r, &x, OC_REC_STOPPED, OC_REC_R_STOP);
    return x;
}

bool oc_rec_owns_process(const struct oc_rec *r)
{
    return r->pid > 0;
}

const char *oc_rec_state_name(enum oc_rec_state s)
{
    switch (s) {
    case OC_REC_IDLE: return "IDLE";
    case OC_REC_BACKOFF: return "BACKOFF";
    case OC_REC_STARTING: return "STARTING";
    case OC_REC_UP: return "UP";
    case OC_REC_READY: return "READY";
    case OC_REC_KILLING: return "KILLING";
    case OC_REC_KILL_PENDING: return "KILL_PENDING";
    case OC_REC_EXHAUSTED: return "EXHAUSTED";
    case OC_REC_STOPPING: return "STOPPING";
    case OC_REC_STOPPED: return "STOPPED";
    }
    return "?";
}

const char *oc_rec_reason_name(enum oc_rec_reason r)
{
    switch (r) {
    case OC_REC_R_NONE: return "NONE";
    case OC_REC_R_CRASH: return "CRASH";
    case OC_REC_R_CONTROL_EOF: return "CONTROL_EOF";
    case OC_REC_R_HANG: return "HANG";
    case OC_REC_R_NO_HEARTBEAT: return "NO_HEARTBEAT";
    case OC_REC_R_NOT_READY: return "NOT_READY";
    case OC_REC_R_SPAWN_FAILED: return "SPAWN_FAILED";
    case OC_REC_R_FATAL: return "FATAL";
    case OC_REC_R_KILL_TIMEOUT: return "KILL_TIMEOUT";
    case OC_REC_R_STARTED: return "STARTED";
    case OC_REC_R_HEARTBEAT: return "HEARTBEAT";
    case OC_REC_R_READY: return "READY";
    case OC_REC_R_STABLE: return "STABLE";
    case OC_REC_R_REAPED: return "REAPED";
    case OC_REC_R_BACKOFF_DONE: return "BACKOFF_DONE";
    case OC_REC_R_STOP: return "STOP";
    }
    return "?";
}

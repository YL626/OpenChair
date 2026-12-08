#define _GNU_SOURCE

#include "oc_role_supervisor.h"

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/wait.h>
#include <unistd.h>

#include "oc_clock.h"
#include "oc_ctl_chan.h"
#include "oc_fallback_log.h"
#include "oc_gpio_btn.h"
#include "oc_hub.h"
#include "oc_ipc_msg.h"
#include "oc_recovery.h"
#include "oc_runlog.h"
#include "oc_sample.h"
#include "oc_spawn.h"

#define MS_NS 1000000ull
#define OC_SUP_SYSSTATE_MS 1000u  /* SYSTEM_STATE coalescing interval */
#define OC_SUP_DRAIN_ROUNDS 64u
/* S4.5D protocol-failure policy [REVIEW]: more than OC_SUP_INVALID_MAX invalid
 * datagrams (malformed, oversized, wrong type/role, identity mismatch) from one
 * child instance within OC_SUP_INVALID_WINDOW_MS is a FATAL protocol failure. */
#define OC_SUP_INVALID_MAX 20u
#define OC_SUP_INVALID_WINDOW_MS 10000u   /* x16 datagrams: more than a socket buffer of heartbeats */

/* ======================= option parsing ======================= */

static int sfail(char *err, size_t cap, const char *what, const char *detail)
{
    if (err != nullptr && cap > 0)
        snprintf(err, cap, "%s%s%s", what, detail ? ": " : "", detail ? detail : "");
    return -EINVAL;
}

static bool u64_arg(const char *s, uint64_t lo, uint64_t hi, uint64_t *out)
{
    if (s == nullptr || s[0] < '0' || s[0] > '9')
        return false;
    errno = 0;
    char *end = nullptr;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || *end != '\0' || v < lo || v > hi)
        return false;
    *out = v;
    return true;
}

enum sopt {
    S_INPUT, S_SIMULATE, S_RUNTIME, S_LOG, S_CAP_DIR, S_CAP_MS, S_CAP_ARM, S_I2C, S_EXE, S_LIFETIME,
    S_STAT, S_HB, S_STARTUP, S_ACK, S_SPAWN, S_TEARDOWN, S_HBLOG, S_RB, S_RBCAP, S_RGRACE, S_RREADY,
    S_STORE, S_UI, S_UI_IN, S_UI_OUT, S_UI_FB, S_UI_GPIO, S_CSTAT, S_COUNT
};

static const struct {
    const char *name;
    bool arg;
    enum sopt id;
    uint64_t lo, hi;
} SOPTS[] = {
    {"--input", true, S_INPUT, 0, 0},
    {"--simulate", false, S_SIMULATE, 0, 0},
    {"--runtime-dir", true, S_RUNTIME, 0, 0},
    {"--log-dir", true, S_LOG, 0, 0},
    {"--capture-dir", true, S_CAP_DIR, 0, 0},
    {"--capture-ms", true, S_CAP_MS, 1, 600000},
    {"--capture-arm-timeout-ms", true, S_CAP_ARM, 1, 600000},
    {"--i2c-dev", true, S_I2C, 0, 0},
    {"--test-child-exe", true, S_EXE, 0, 0},
    {"--lifetime-ms", true, S_LIFETIME, 0, 86400000ull},
    {"--stat-ms", true, S_STAT, 0, 60000},
    {"--heartbeat-ms", true, S_HB, 100, 60000},
    {"--startup-timeout-ms", true, S_STARTUP, 100, 600000},
    {"--ack-timeout-ms", true, S_ACK, 100, 600000},
    {"--spawn-timeout-ms", true, S_SPAWN, 100, 600000},
    {"--teardown-ms", true, S_TEARDOWN, 100, 600000},
    {"--hb-log-ms", true, S_HBLOG, 1000, 3600000},
    {"--restart-backoff-ms", true, S_RB, 10, 600000},
    {"--restart-backoff-cap-ms", true, S_RBCAP, 10, 600000},
    {"--restart-grace-ms", true, S_RGRACE, 100, 600000},
    {"--restart-ready-ms", true, S_RREADY, 100, 600000},
    {"--store-dir", true, S_STORE, 0, 0},     /* S10.1 (#42): forwarded to every hub instance */
    {"--ui", true, S_UI, 0, 0},
    {"--ui-in", true, S_UI_IN, 0, 0},
    {"--ui-out", true, S_UI_OUT, 0, 0},
    {"--ui-fb", true, S_UI_FB, 0, 0},       /* Stage 2C: physical PiTFT, forwarded to every hub */
    {"--ui-gpio", true, S_UI_GPIO, 0, 0},
    {"--child-stat-ms", true, S_CSTAT, 0, 60000},   /* S10.3 (#39): evaluation reports; 1..99 refused (C2) */
};

int oc_sup_parse(int argc, char **argv, struct oc_sup_opts *o, char *err, size_t errcap)
{
    if (err != nullptr && errcap > 0)
        err[0] = '\0';
    if (o == nullptr || argv == nullptr || argc < 3 || strcmp(argv[1], "--role") != 0 ||
        strcmp(argv[2], "supervisor") != 0)
        return sfail(err, errcap, "expected --role supervisor", nullptr);
    *o = (struct oc_sup_opts){.heartbeat_ms = 1000,
                              .startup_timeout_ms = OC_SUP_STARTUP_TIMEOUT_MS,
                              .ack_timeout_ms = OC_SUP_ACK_TIMEOUT_MS,
                              .spawn_timeout_ms = OC_SUP_SPAWN_TIMEOUT_MS,
                              .teardown_ms = OC_SUP_TEARDOWN_MS,
                              .hb_log_ms = OC_SUP_HB_LOG_MS,
                              .stat_ms = 0};
    bool seen[S_COUNT] = {false};
    for (int i = 3; i < argc; i++) {
        int k = -1;
        for (size_t j = 0; j < sizeof SOPTS / sizeof SOPTS[0]; j++)
            if (strcmp(argv[i], SOPTS[j].name) == 0)
                k = (int)j;
        if (k < 0)
            return sfail(err, errcap, "unknown option", argv[i]);
        enum sopt id = SOPTS[k].id;
        if (seen[id])
            return sfail(err, errcap, "duplicate option", argv[i]);
        seen[id] = true;
        const char *v = nullptr;
        if (SOPTS[k].arg) {
            if (i + 1 >= argc)
                return sfail(err, errcap, "missing value for", argv[i]);
            v = argv[++i];
        }
        uint64_t n = 0;
        switch (id) {
        case S_INPUT:
            if (strcmp(v, "sim") == 0)
                o->input = o->input == OC_INPUT_LIVE ? OC_INPUT_NONE : OC_INPUT_SIM;
            else if (strcmp(v, "live") == 0)
                o->input = o->input == OC_INPUT_SIM ? OC_INPUT_NONE : OC_INPUT_LIVE;
            else
                return sfail(err, errcap, "--input must be sim or live", v);
            if (o->input == OC_INPUT_NONE)
                return sfail(err, errcap, "--input conflicts with --simulate", v);
            break;
        case S_SIMULATE:
            if (o->input == OC_INPUT_LIVE)
                return sfail(err, errcap, "--simulate conflicts with --input live", nullptr);
            o->input = OC_INPUT_SIM;
            break;
        case S_UI:
            if (oc_ui_kind_parse(v, &o->ui) != 0)
                return sfail(err, errcap, "--ui must be cli, cli3, pitft or pitft3", v);
            break;
        case S_UI_GPIO: {
            struct oc_gpio_btn_cfg gc;
            const char *why = nullptr;
            if (oc_gpio_btn_parse(v, &gc, &why) != 0)
                return sfail(err, errcap, why != nullptr ? why : "bad --ui-gpio", v);
            o->ui_gpio = v;
            break;
        }
        case S_RUNTIME:
        case S_LOG:
        case S_CAP_DIR:
        case S_I2C:
        case S_EXE:
        case S_STORE:
        case S_UI_IN:
        case S_UI_OUT:
        case S_UI_FB:
            if (v[0] != '/')
                return sfail(err, errcap, "path must be absolute", argv[i - 1]);
            if (id == S_STORE)
                o->store_dir = v;
            else if (id == S_UI_IN)
                o->ui_in = v;
            else if (id == S_UI_OUT)
                o->ui_out = v;
            else if (id == S_UI_FB)
                o->ui_fb = v;
            else if (id == S_RUNTIME)
                o->runtime_dir = v;
            else if (id == S_LOG)
                o->log_dir = v;
            else if (id == S_CAP_DIR)
                o->capture_dir = v;
            else if (id == S_I2C)
                o->i2c_dev = v;
            else
                o->child_exe = v;
            break;
        default:
            if (!u64_arg(v, SOPTS[k].lo, SOPTS[k].hi, &n))
                return sfail(err, errcap, "value out of range for", argv[i - 1]);
            switch (id) {
            case S_CAP_MS: o->capture_ms = (uint32_t)n; break;
            case S_CAP_ARM: o->capture_arm_timeout_ms = (uint32_t)n; break;
            case S_LIFETIME: o->lifetime_ms = n; break;
            case S_STAT: o->stat_ms = (uint32_t)n; break;
            case S_CSTAT:
                /* C2 (review R3): 0 = no periodic reports (normal); otherwise >= 100 ms */
                if (n != 0 && n < OC_SUP_CHILD_STAT_MIN_MS)
                    return sfail(err, errcap, "--child-stat-ms must be 0 or 100..60000", v);
                o->child_stat_ms = (uint32_t)n;
                break;
            case S_HB: o->heartbeat_ms = (uint32_t)n; break;
            case S_STARTUP: o->startup_timeout_ms = (uint32_t)n; break;
            case S_ACK: o->ack_timeout_ms = (uint32_t)n; break;
            case S_SPAWN: o->spawn_timeout_ms = (uint32_t)n; break;
            case S_TEARDOWN: o->teardown_ms = (uint32_t)n; break;
            case S_HBLOG: o->hb_log_ms = (uint32_t)n; break;
            case S_RB: o->restart_backoff_ms = (uint32_t)n; break;
            case S_RBCAP: o->restart_backoff_cap_ms = (uint32_t)n; break;
            case S_RGRACE: o->restart_grace_ms = (uint32_t)n; break;
            case S_RREADY: o->restart_ready_ms = (uint32_t)n; break;
            default: break;
            }
        }
    }
    if (o->input == OC_INPUT_NONE)
        return sfail(err, errcap, "--input sim|live (or --simulate) is required", nullptr);
    if (o->runtime_dir == nullptr)
        return sfail(err, errcap, "--runtime-dir is required", nullptr);
    if (o->log_dir == nullptr)
        return sfail(err, errcap, "--log-dir is required (fallback log directory)", nullptr);
    if (o->i2c_dev != nullptr && o->input != OC_INPUT_LIVE)
        return sfail(err, errcap, "--i2c-dev requires --input live", nullptr);
    if ((seen[S_CAP_MS] || seen[S_CAP_ARM]) && o->capture_dir == nullptr)
        return sfail(err, errcap, "capture options require --capture-dir", nullptr);
    {
        uint32_t b = o->restart_backoff_ms != 0 ? o->restart_backoff_ms : 1000;
        uint32_t cap = o->restart_backoff_cap_ms != 0 ? o->restart_backoff_cap_ms : 30000;
        if (cap < b)
            return sfail(err, errcap, "--restart-backoff-cap-ms is below the initial backoff", nullptr);
    }
    if (oc_role_paths_overlap(o->log_dir, o->runtime_dir))
        return sfail(err, errcap, "--log-dir must be separate from --runtime-dir", o->log_dir);
    if (o->capture_dir != nullptr && oc_role_paths_overlap(o->capture_dir, o->runtime_dir))
        return sfail(err, errcap, "--capture-dir must be separate from --runtime-dir", o->capture_dir);
    /* S10.1 (#42): the same rules the hub applies, checked here so a bad
     * configuration fails at once instead of as a hub restart loop. */
    if (o->store_dir != nullptr) {
        if (o->capture_dir != nullptr)
            return sfail(err, errcap, "--store-dir and --capture-dir are mutually exclusive (one store per hub)",
                         nullptr);
        if (oc_role_paths_overlap(o->store_dir, o->runtime_dir) || oc_role_paths_overlap(o->store_dir, o->log_dir))
            return sfail(err, errcap, "--store-dir must be separate from --runtime-dir and --log-dir",
                         o->store_dir);
    }
    if ((o->ui_in != nullptr || o->ui_out != nullptr) && o->ui == OC_UI_OFF)
        return sfail(err, errcap, "--ui-in / --ui-out require --ui", nullptr);
    if (oc_ui_is_pitft(o->ui)) {
        if (o->ui_fb == nullptr || o->ui_gpio == nullptr)
            return sfail(err, errcap, "--ui pitft|pitft3 requires --ui-fb and --ui-gpio", nullptr);
        if (o->ui_in != nullptr || o->ui_out != nullptr)
            return sfail(err, errcap, "--ui pitft|pitft3 excludes --ui-in / --ui-out", nullptr);
        struct oc_gpio_btn_cfg gc;
        (void)oc_gpio_btn_parse(o->ui_gpio, &gc, nullptr);   /* validated at parse */
        if (((gc.present_mask & OC_BTN_BIT(OC_BTN_BACK)) != 0) != (o->ui == OC_UI_PITFT))
            return sfail(err, errcap, "--ui pitft needs BACK in --ui-gpio; pitft3 must not list BACK", o->ui_gpio);
        if (o->capture_dir != nullptr)
            return sfail(err, errcap, "--ui excludes --capture-dir (the UI owns the capture session)", nullptr);
    } else if (o->ui_fb != nullptr || o->ui_gpio != nullptr) {
        return sfail(err, errcap, "--ui-fb / --ui-gpio require --ui pitft|pitft3", nullptr);
    } else if (o->ui != OC_UI_OFF) {
        if (o->ui_in == nullptr || o->ui_out == nullptr)
            return sfail(err, errcap,
                         "--ui requires --ui-in and --ui-out (dedicated endpoints the hub opens; the "
                         "supervisor's stdio is never the UI)", nullptr);
        if (oc_role_paths_overlap(o->ui_in, o->ui_out))
            return sfail(err, errcap, "--ui-in and --ui-out must be different endpoints", o->ui_in);
        if (oc_role_paths_overlap(o->ui_in, o->runtime_dir) || oc_role_paths_overlap(o->ui_out, o->runtime_dir))
            return sfail(err, errcap, "UI endpoints must be outside --runtime-dir", nullptr);
        if (o->capture_dir != nullptr)
            return sfail(err, errcap, "--ui excludes --capture-dir (the UI owns the capture session)", nullptr);
    }
    return 0;
}

static void sup_usage(FILE *out)
{
    fputs("usage: openchair --role supervisor (--input sim|live | --simulate)\n"
          "                 --runtime-dir DIR --log-dir DIR\n"
          "                 [--capture-dir DIR [--capture-ms N] [--capture-arm-timeout-ms N]]\n"
          "                 [--i2c-dev PATH] [--lifetime-ms N] [--stat-ms N] [--heartbeat-ms N]\n"
          "                 [--startup-timeout-ms N] [--ack-timeout-ms N] [--spawn-timeout-ms N]\n"
          "                 [--teardown-ms N] [--hb-log-ms N] [--test-child-exe PATH]\n"
          "                 [--restart-backoff-ms N] [--restart-backoff-cap-ms N]\n"
          "                 [--restart-grace-ms N] [--restart-ready-ms N]\n"
          "                 [--store-dir DIR] [--ui cli|cli3 --ui-in FIFO --ui-out FIFO]\n"
          "                 [--ui pitft|pitft3 --ui-fb DEV --ui-gpio SPEC]   (Stage 2C: physical PiTFT)\n"
          "                 [--child-stat-ms N]\n"
          "Starts and supervises the hub and both readers and restarts a failed child.\n"
          "--store-dir and the UI options are passed unchanged to every hub instance (S10.1).\n"
          "--child-stat-ms N (S10.3, evaluation): every child prints its periodic STAT/SRC/SAMPLAT\n"
          "lines every N ms on the inherited stdout (default 0: none; otherwise 100..60000).\n",
          out);
}

/* ======================= supervisor state ======================= */

enum cid { C_HUB = 0, C_LIGHT, C_DIST, C_N };
/* CS_KILLED: the recovery policy sent SIGKILL to the owned pid; awaiting the reap. */
enum cstate { CS_IDLE = 0, CS_RUNNING, CS_EXITED, CS_KILL_PENDING, CS_KILLED };
/* Reader authorization steps: RS_AUTH_WAIT = a replacement waits for its ACK
 * before it is spawned (S4.5B); RS_REAUTH = a surviving reader waits for its
 * ACK from a replacement hub (S4.5C). */
enum rstep { RS_NONE = 0, RS_AUTH_WAIT, RS_REAUTH };
/* Storage availability claim (S4.5C): only a STORE_RECOVER from the CURRENT
 * hub instance makes it ok. */
enum storage { STG_NA = 0, STG_UNKNOWN, STG_OK, STG_FAILED };
enum phase { PH_HUB = 0, PH_AUTH, PH_READERS, PH_RUNNING };

struct schild {
    const char *name;
    uint8_t role;                       /* enum oc_ctl_role */
    uint8_t source;                     /* readers: enum oc_source; hub: 0 */
    enum cstate st;
    struct oc_spawn_child sp;
    struct oc_ctl_chan ch;
    uint32_t instance;
    bool spawned;
    bool ready;                         /* process readiness observed */
    bool have_hb;
    uint32_t next_hb_seq, next_ev_seq;
    bool have_ev;
    uint64_t hb_count, hb_gaps, hb_stale, ev_gaps, ev_stale, id_rejects;
    uint8_t last_state;
    struct oc_ctl_heartbeat hb;
    uint64_t last_hb_ns;
    int wstatus;
    bool reaped;
    uint64_t eof_ns;                    /* control EOF seen while alive (grace for its exit status) */
    /* S4.5B/5C recovery (every child; rec_on once its first instance is spawned) */
    struct oc_rec rec;                  /* the policy: the source of truth for restart decisions */
    bool rec_on;
    enum rstep rs;
    uint64_t auth_wait_since;
    bool deferred_logged, unack_logged; /* one RESTART_DEFERRED line per attempt */
    bool want_pipe_log, want_sensor_log;/* readers: log RECOVERED pipeline/sensor once regained */
    const char *recovery_cause;         /* "reader_restart" or "hub_restart" */
    uint32_t restarts;                  /* replacement spawns attempted */
    uint64_t rx_bad_prev;               /* malformed/oversized/policy counts of earlier instances */
    bool had_proc_at_stop, killed_at_stop, term_sent;   /* S4.6 shutdown accounting */
    /* S4.5D */
    uint64_t id_rejects_inst;           /* identity mismatches of the current instance */
    uint64_t inv_base, inv_win_ns;      /* invalid-traffic window (fixed, per instance) */
    bool have_prev_rhb;                 /* readers: previous validated heartbeat of this instance */
    uint64_t prev_sent, prev_nonok, prev_rhb_ns;
    const char *sensor_health;          /* readers: reader-side health from its heartbeat (not validity) */
};

struct ssource {
    uint32_t instance;
    uint32_t auth_seq;
    bool auth_sent, auth_ok;
    uint64_t auth_last_send_ns;
    bool up, pipeline, valid;           /* the hub's reports for `instance` (facts, not claims) */
    /* S4.5D reconciliation */
    uint32_t auth_hub_inst;             /* hub instance that ACKed the current authorization */
    bool retired;                       /* the current instance's process failed: its data is stale */
    bool have_base;                     /* hub per-source sample count baseline after the ACK */
    uint64_t cnt_base;
    uint64_t pipe_since_ns;             /* when the pipeline fact last became true */
};

struct sup {
    const struct oc_sup_opts *o;
    struct oc_clock clk;
    struct oc_flog log;
    bool log_open;
    struct oc_runlog out;
    int sfd;
    uint64_t session;
    uint32_t next_instance, next_auth_seq;
    struct schild c[C_N];
    struct ssource src[OC_SOURCE_DISTANCE + 1];
    enum phase ph;
    uint64_t phase_deadline;
    /* degraded is historical: degraded at any point in the run; never cleared (R2, notes 9o) */
    bool startup_failed, stop_requested, stopping, degraded, runtime_failed;
    /* Stage 2A A3: a STOPPING-state heartbeat of the current hub instance was accepted while
     * stopping: the final storage evidence (the hub sends it after closing its store). */
    bool hub_final_hb;
    const char *stop_reason;
    char fail_reason[96];
    char exe[PATH_MAX];
    const char *origin_tok;
    uint64_t next_hb_log, next_stat;
    uint64_t ack_unmatched, stale_events;
    enum storage storage;
    bool spawned_now;                   /* a replacement was spawned in this loop iteration */
    char sysstate[256];                 /* key of the last SYSTEM_STATE written (state, reader health, service) */
    uint64_t sysstate_ns;               /* when it was written (coalescing) */
    bool sysstate_pending;              /* a newer state waits for the coalescing interval */
    unsigned sysstate_mask;             /* claims/readiness bits of the last line written */
    enum oc_rec_state pre_stop[C_N];    /* each policy's state just before teardown stopped it */
    uint32_t storage_logged_inst;       /* hub instance whose storage recovery was logged */
    uint32_t storage_closed_inst;       /* Stage 2B: hub instance whose OWN heartbeats went from STORE_OK to
                                         * neither bit (a clean bounded-capture close); 0 = none */
    uint64_t reconciled;                /* facts changed by heartbeat evidence (events missing or late) */
    bool force_stop;                    /* S4.6: second SIGTERM/SIGINT during shutdown */
    unsigned stop_exited, stop_killed, stop_pending, stop_failed;   /* S4.6 shutdown outcome */
};

static uint64_t now_ns(struct sup *s)
{
    uint64_t t = 0;
    (void)s->clk.now_ns(s->clk.ctx, &t);   /* CLOCK_MONOTONIC */
    return t;
}

static struct schild *reader_of(struct sup *s, unsigned source)
{
    return source == OC_SOURCE_LIGHT ? &s->c[C_LIGHT] : &s->c[C_DIST];
}

/* S4.5D: lifecycle evidence gets the fallback log's critical budget (its own
 * bucket; routine lines can never take it): failure, kill, KILL_PENDING,
 * EXHAUSTED, recovery, authorization of replacements, startup and shutdown.
 * Every critical event is bounded by the restart budgets (at most 5 counted
 * failures per child per 10 minutes) or happens once per run. Routine:
 * heartbeat summaries, SYSTEM_STATE, sensor and source events, rejected or
 * stale messages, reconciliation notes. */
static bool critical_ev(const char *ev)
{
    static const char *const CRIT[] = {
        "SUPERVISOR_START", "INSTANCES", "SPAWN", "SPAWN_FAILED", "CHILD_READY", "CHILD_EXIT",
        "CHILD_KILLED", "KILL_PENDING", "KILL_SKIPPED", "REAP_ERROR", "STARTUP_COMPLETE", "STARTUP_FAILED",
        "RECOVERY_STATE", "RESTART_AUTHORIZE", "RESTART_HUB", "RESTART_DEFERRED", "RESTART_EXHAUSTED",
        "RECOVERED", "REAUTHORIZE", "REAUTHORIZED", "HUB_AUTH_FAILURE", "AUTHORIZE", "AUTH_ACK",
        "AUTH_REJECTED", "CONTROL_EOF", "CONTROL_PROTOCOL_ERROR", "PROTOCOL_VIOLATION", "CHILD_FATAL",
        "SUPERVISOR_STOPPING", "CHILD_STOP_REQUESTED", "SUPERVISOR_STOP", "SHUTDOWN_SENT", "SHUTDOWN_FORCED",
        "SUPERVISOR_COUNTERS", "STORAGE_FINAL"};
    for (size_t i = 0; i < sizeof CRIT / sizeof CRIT[0]; i++)
        if (strcmp(ev, CRIT[i]) == 0)
            return true;
    return false;
}

static void vlogev(struct sup *s, const char *ev, const struct schild *c, const char *origin, bool injected,
                   bool critical, const char *fmt, va_list ap)
{
    if (!s->log_open)
        return;
    char msg[400];
    vsnprintf(msg, sizeof msg, fmt, ap);
    struct oc_flog_event e = {.ev = ev, .comp = c != nullptr ? c->name : "supervisor",
                              .kind = "SYSTEM", .origin = origin != nullptr ? origin : "NONE",
                              .has_instance = c != nullptr,   /* allocated before spawn */
                              .instance = c != nullptr ? c->instance : 0,
                              .pid = c != nullptr ? c->sp.pid : getpid(), .injected = injected,
                              .msg = msg, .critical = critical};
    (void)oc_flog_event(&s->log, &e);
}

/* One fallback-log line. `c` (may be NULL) supplies inst/pid. */
static void logev(struct sup *s, const char *ev, const struct schild *c, const char *origin, bool injected,
                  const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlogev(s, ev, c, origin, injected, critical_ev(ev), fmt, ap);
    va_end(ap);
}

/* As logev with an explicit class (DEGRADED: critical for process failures,
 * routine for sensor/source/storage reports that a flapping sensor repeats). */
static void logev_class(struct sup *s, const char *ev, const struct schild *c, bool critical, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vlogev(s, ev, c, nullptr, false, critical, fmt, ap);
    va_end(ap);
}

static void status_text(int st, char *buf, size_t cap)
{
    if (st == -1)
        snprintf(buf, cap, "unknown");
    else if (WIFEXITED(st))
        snprintf(buf, cap, "exit:%d", WEXITSTATUS(st));
    else if (WIFSIGNALED(st))
        snprintf(buf, cap, "signal:%d", WTERMSIG(st));
    else
        snprintf(buf, cap, "raw:%d", st);
}

static void fail_startup(struct sup *s, const char *fmt, ...)
{
    if (s->startup_failed || s->ph == PH_RUNNING)
        return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s->fail_reason, sizeof s->fail_reason, fmt, ap);
    va_end(ap);
    s->startup_failed = true;
    logev(s, "STARTUP_FAILED", nullptr, nullptr, false, "reason=%s phase=%d", s->fail_reason, (int)s->ph);
}

static void mark_degraded(struct sup *s, const char *why, const struct schild *c)
{
    if (s->stopping) {
        /* Exits, EOFs and closures during an orderly shutdown are expected, not faults. A
         * genuine storage failure found while stopping (e.g. the store's close) still makes
         * the run historically degraded (Stage 2A A3); nothing is restarted. */
        if (strcmp(why, "store_fail") != 0)
            return;
        logev_class(s, "DEGRADED", c, !s->degraded, "reason=%s first=%d restart=none phase=stopping", why,
                    !s->degraded);
        s->degraded = true;
        return;
    }
    /* Every cause is evidence (rate-limited by the log), not only the first. Sensor, source and
     * storage reports are routine (a flapping sensor repeats them); everything else is a process
     * failure and critical. */
    const bool routine = strcmp(why, "sensor_fail") == 0 || strcmp(why, "source_down") == 0 ||
                         strcmp(why, "store_fail") == 0;
    logev_class(s, "DEGRADED", c, !routine || !s->degraded, "reason=%s first=%d restart=%s", why, !s->degraded,
                c != nullptr && c->rec_on ? "policy" : "not-implemented");
    s->degraded = true;
}

/* Stage 2A A3: storage reported failed for the current hub instance, by its
 * STORE_FAIL event or by its STORE_FAILED status bit. Degradation is recorded
 * once per transition into FAILED (a failure is evidence, and historical
 * degraded= must include it, also at startup and while stopping). */
static void storage_failed(struct sup *s, const struct schild *hub)
{
    if (s->storage == STG_NA || s->storage == STG_FAILED)
        return;
    s->storage = STG_FAILED;
    mark_degraded(s, "store_fail", hub);
}

/* ======================= children ======================= */

static int spawn_child(struct sup *s, enum cid id)
{
    struct schild *c = &s->c[id];
    char sess[20], inst[12], hb[12], cstat[12];
    snprintf(sess, sizeof sess, "%llx", (unsigned long long)s->session);
    snprintf(cstat, sizeof cstat, "%u", s->o->child_stat_ms);   /* S10.3: default 0 = no periodic lines */
    snprintf(inst, sizeof inst, "%u", c->instance);
    snprintf(hb, sizeof hb, "%u", s->o->heartbeat_ms);
    const char *role = id == C_HUB ? "hub" : id == C_LIGHT ? "light" : "distance";
    const char *av[32] = {"openchair", "--role", role, "--input",
                          s->o->input == OC_INPUT_LIVE ? "live" : "sim", "--supervised",
                          "--runtime-dir", s->o->runtime_dir, "--session-id", sess, "--instance", inst,
                          "--heartbeat-ms", hb, "--stat-ms", cstat};
    int n = 16;
    char cms[12], carm[12];
    if (id == C_HUB && s->o->store_dir != nullptr) {
        av[n++] = "--store-dir";
        av[n++] = s->o->store_dir;
    }
    if (id == C_HUB && oc_ui_is_pitft(s->o->ui)) {
        av[n++] = "--ui";
        av[n++] = oc_ui_kind_name(s->o->ui);
        av[n++] = "--ui-fb";
        av[n++] = s->o->ui_fb;
        av[n++] = "--ui-gpio";
        av[n++] = s->o->ui_gpio;
    } else if (id == C_HUB && s->o->ui != OC_UI_OFF) {
        av[n++] = "--ui";
        av[n++] = s->o->ui == OC_UI_CLI3 ? "cli3" : "cli";
        av[n++] = "--ui-in";
        av[n++] = s->o->ui_in;
        av[n++] = "--ui-out";
        av[n++] = s->o->ui_out;
    }
    if (id == C_HUB && s->o->capture_dir != nullptr) {
        av[n++] = "--capture-dir";
        av[n++] = s->o->capture_dir;
        if (s->o->capture_ms != 0) {
            snprintf(cms, sizeof cms, "%u", s->o->capture_ms);
            av[n++] = "--capture-ms";
            av[n++] = cms;
        }
        if (s->o->capture_arm_timeout_ms != 0) {
            snprintf(carm, sizeof carm, "%u", s->o->capture_arm_timeout_ms);
            av[n++] = "--capture-arm-timeout-ms";
            av[n++] = carm;
        }
    }
    if (id != C_HUB && s->o->i2c_dev != nullptr) {
        av[n++] = "--i2c-dev";
        av[n++] = s->o->i2c_dev;
    }
    /* Hub: base 16 + store 2 + ui 6 (capture 6 excludes both); reader: base 16 + i2c 2. */
    static_assert(16 + 2 + 6 + 1 <= 32, "child argv bound");
    av[n] = nullptr;

    struct oc_spawn_result res;
    int rc = oc_spawn_timed(s->exe, (char *const *)av, (int)s->o->spawn_timeout_ms, &c->sp, &res);
    c->spawned = true;
    if (rc != 0) {
        if (c->sp.pid > 0) {
            /* Any failure whose child could not be confirmed dead hands its pid to us. */
            c->st = CS_KILL_PENDING;      /* SIGKILLed but not yet dead: reap later, never replace */
            logev(s, "KILL_PENDING", c, nullptr, false, "spawn failed rc=%d; child not confirmed dead after SIGKILL",
                  rc);
        } else {
            c->sp.pid = -1;
        }
        logev(s, "SPAWN_FAILED", c, nullptr, false, "stage=%s errno=%d", oc_spawn_stage_name(res.stage),
              res.err);
        return rc;
    }
    rc = oc_ctl_chan_attach(&c->ch, c->sp.ctl_fd, c->role, true);
    if (rc != 0) {
        (void)oc_spawn_close_ctl(&c->sp);
        (void)kill(c->sp.pid, SIGKILL);
        c->st = CS_KILL_PENDING;
        logev(s, "SPAWN_FAILED", c, nullptr, false, "control channel attach failed rc=%d", rc);
        return rc;
    }
    c->sp.ctl_fd = -1;                    /* owned by the channel now */
    c->st = CS_RUNNING;
    logev(s, "SPAWN", c, nullptr, false, "role=%s exec=ok (spawn success is not readiness)", role);
    return 0;
}

static bool alive(const struct schild *c)
{
    return c->sp.pid > 0 && !c->reaped &&
           (c->st == CS_RUNNING || c->st == CS_KILL_PENDING || c->st == CS_KILLED);
}

static void on_ctl_msg(void *ctx, const struct oc_ctl_msg *m);
static void rec_apply(struct sup *s, struct schild *c, struct oc_rec_result x, uint64_t now);
static void sync_claims(struct sup *s, struct schild *c, uint64_t now);
static void hub_auth_failure(struct sup *s, struct schild *r, const char *why, uint64_t now);
static void reconcile_hub(struct sup *s, const struct oc_ctl_heartbeat *h, uint64_t now);
static void reconcile_storage_stopping(struct sup *s, const struct schild *hub, const struct oc_ctl_heartbeat *h);
static void reconcile_reader(struct sup *s, struct schild *c, const struct oc_ctl_heartbeat *h, uint64_t now);
static bool rec_live(const struct schild *c);
static const char *storage_tok(enum storage st);

struct msg_ctx {
    struct sup *s;
    struct schild *c;
};

/* Reads what is queued on a child's channel; on EOF/fatal closes it. */
static void service_child(struct sup *s, struct schild *c, unsigned rounds)
{
    struct msg_ctx mc = {.s = s, .c = c};
    for (unsigned r = 0; r < rounds && c->ch.open; r++) {
        int rc = oc_ctl_chan_service(&c->ch, 16, on_ctl_msg, &mc);
        if (rc == OC_CTL_CHAN_IDLE)
            return;
        if (rc == OC_CTL_CHAN_MORE)
            continue;
        if (rc == OC_CTL_CHAN_FATAL) {
            logev(s, "CONTROL_PROTOCOL_ERROR", c, nullptr, false, "wrong control protocol version");
            oc_ctl_chan_close(&c->ch);     /* the child sees EOF and exits */
            if (s->ph != PH_RUNNING)
                fail_startup(s, "%s_protocol_error", c->name);
            else if (c->rec_on && !s->stopping && !c->reaped)
                rec_apply(s, c, oc_rec_fatal(&c->rec, now_ns(s), c->instance), now_ns(s));
            else
                mark_degraded(s, "control_protocol_error", c);
        } else {
            logev(s, "CONTROL_EOF", c, nullptr, false, "rc=%d reset=%d", rc, c->ch.reset);
            oc_ctl_chan_close(&c->ch);
            /* A dying child's channel reaches EOF just before it can be reaped:
             * give its exit status OC_SUP_EOF_GRACE_MS to arrive (see sup_loop). */
            c->eof_ns = now_ns(s);
        }
        return;
    }
}

static void child_exited(struct sup *s, struct schild *c, int st)
{
    c->reaped = true;
    c->wstatus = st;
    if (c->ch.open)
        service_child(s, c, 8);           /* its last datagrams (e.g. FATAL) before EOF */
    oc_ctl_chan_close(&c->ch);
    const bool was_pending = c->st == CS_KILL_PENDING;
    const bool was_killed = was_pending || c->st == CS_KILLED;   /* by the policy or teardown */
    c->st = CS_EXITED;
    char t[32];
    status_text(st, t, sizeof t);
    logev(s, "CHILD_EXIT", c, nullptr, false, "status=%s ready=%d%s", t, c->ready,
          was_pending ? " (was KILL_PENDING)" : was_killed ? " (killed)" : "");
    if (c->source != 0)
        s->src[c->source].up = s->src[c->source].pipeline = s->src[c->source].valid = false;
    c->ready = false;
    const uint64_t now = now_ns(s);
    if (s->stopping) {
        if (c->rec_on)
            rec_apply(s, c, oc_rec_exited(&c->rec, now, c->sp.pid), now);   /* STOPPING -> STOPPED */
        return;
    }
    if (s->ph != PH_RUNNING) {
        fail_startup(s, "%s_exited_during_startup", c->name);
        return;
    }
    if (!was_killed)
        mark_degraded(s, "child_exit", c);
    if (c->rec_on)
        rec_apply(s, c, oc_rec_exited(&c->rec, now, c->sp.pid), now);       /* CRASH, or the awaited reap */
}

static void reap_all(struct sup *s)
{
    for (int i = 0; i < C_N; i++) {
        struct schild *c = &s->c[i];
        if (!alive(c))
            continue;
        int st = -1;
        pid_t r = oc_spawn_wait(c->sp.pid, &st, true);
        if (r == c->sp.pid)
            child_exited(s, c, st);
        else if (r < 0 && r != -EINTR) {
            logev(s, "REAP_ERROR", c, nullptr, false, "waitpid rc=%d", (int)r);
            c->reaped = true;              /* -ECHILD: not ours any more; never signal it again */
            c->st = CS_EXITED;
        }
    }
}

/* ======================= messages ======================= */

static bool current_instance(struct sup *s, unsigned source, uint64_t inst, const char *what)
{
    if (source < OC_SOURCE_LIGHT || source > OC_SOURCE_DISTANCE)
        return false;
    if (inst == s->src[source].instance && !s->src[source].retired)
        return true;                      /* retired: that instance's process failed (5D.1) */
    s->stale_events++;
    logev(s, "STALE_INSTANCE_EVENT", &s->c[C_HUB], nullptr, false, "event=%s source=%u inst=%llu current=%u",
          what, source, (unsigned long long)inst, s->src[source].instance);
    return false;
}

static const char *state_tok(uint8_t st)
{
    switch (st) {
    case OC_CTL_STATE_STARTING: return "STARTING";
    case OC_CTL_STATE_READY: return "READY";
    case OC_CTL_STATE_DEGRADED: return "DEGRADED";
    case OC_CTL_STATE_STOPPING: return "STOPPING";
    }
    return "?";
}

static void on_heartbeat(struct sup *s, struct schild *c, const struct oc_ctl_heartbeat *h)
{
    if (c->have_hb && (int32_t)(h->hb_seq - c->next_hb_seq) < 0) {
        c->hb_stale++;                    /* repeated or older: ignored */
        return;
    }
    if (c->have_hb && h->hb_seq != c->next_hb_seq)
        c->hb_gaps += h->hb_seq - c->next_hb_seq;
    c->have_hb = true;
    c->next_hb_seq = h->hb_seq + 1;
    c->hb_count++;
    c->hb = *h;
    c->last_hb_ns = now_ns(s);
    const bool working = h->state == OC_CTL_STATE_READY || h->state == OC_CTL_STATE_DEGRADED;
    if (!c->ready && working) {
        c->ready = true;
        logev(s, "CHILD_READY", c, nullptr, false, "process readiness: heartbeat state=%s hb_seq=%u",
              state_tok(h->state), h->hb_seq);
    }
    if (c->ready && h->state != c->last_state && c->last_state != 0)
        logev(s, "CHILD_STATE", c, nullptr, false, "state=%s (was %s)", state_tok(h->state),
              state_tok(c->last_state));
    c->last_state = h->state;
    if (c->rec_on) {
        /* Process readiness only: DEGRADED (e.g. a failed sensor) is still a working process.
         * Liveness is the heartbeat's GENERATION time (h->mono_ns, the child's CLOCK_MONOTONIC),
         * clamped by the policy to [previous, receipt]: heartbeats that queued while we were
         * blocked prove liveness only up to when they were sent. */
        rec_apply(s, c, oc_rec_heartbeat_at(&c->rec, c->last_hb_ns, h->mono_ns, h->instance, working),
                  c->last_hb_ns);
        sync_claims(s, c, c->last_hb_ns);
    }
    if (c->rec_on && c->st == CS_RUNNING && !s->stopping) {   /* S4.5D.1: level state corrects lost events */
        if (c->source == 0)
            reconcile_hub(s, h, c->last_hb_ns);
        else
            reconcile_reader(s, c, h, c->last_hb_ns);
    } else if (c->source == 0 && c->rec_on && c->st == CS_RUNNING && s->stopping) {
        reconcile_storage_stopping(s, c, h);   /* Stage 2A A3: storage only, no claims or restarts */
    }
}

static void on_event(struct sup *s, struct schild *c, const struct oc_ctl_event *e)
{
    if (c->have_ev && (int32_t)(e->ev_seq - c->next_ev_seq) < 0) {
        c->ev_stale++;                        /* repeated or older: ignored (as for heartbeats) */
        return;
    }
    if (c->have_ev && e->ev_seq != c->next_ev_seq)
        c->ev_gaps += (uint32_t)(e->ev_seq - c->next_ev_seq);
    c->have_ev = true;
    c->next_ev_seq = e->ev_seq + 1;
    const bool inj = (e->flags & OC_CTL_EVF_INJECTED) != 0;
    const unsigned src = (unsigned)(e->arg0 & 0xFFu);
    const unsigned x = (unsigned)((e->arg0 >> 8) & 0xFFu);
    switch (e->code) {
    case OC_CTL_EV_READY:
        logev(s, "CHILD_EVENT_READY", c, nullptr, inj, "the child reports it can do its job");
        break;
    case OC_CTL_EV_SOURCE_UP:
        if (current_instance(s, (unsigned)e->arg0, e->arg1, "SOURCE_UP")) {
            s->src[e->arg0].up = true;
            logev(s, "SOURCE_UP", reader_of(s, (unsigned)e->arg0), nullptr, inj, "hub accepted HELLO");
        }
        break;
    case OC_CTL_EV_FIRST_SAMPLE:
        if (current_instance(s, src, e->arg1, "FIRST_SAMPLE")) {
            if (!s->src[src].pipeline)
                s->src[src].pipe_since_ns = now_ns(s);
            s->src[src].pipeline = true;
            logev(s, "PIPELINE_UP", reader_of(s, src), s->origin_tok, inj,
                  "data-pipeline recovery: first sample at the hub status=%u%s", x,
                  x == OC_ST_OK ? "" : " (communication only, not a valid reading)");
        }
        break;
    case OC_CTL_EV_SOURCE_VALID:
        if (current_instance(s, (unsigned)e->arg0, e->arg1, "SOURCE_VALID")) {
            if (!s->src[e->arg0].valid)
                logev(s, "SENSOR_VALID", reader_of(s, (unsigned)e->arg0), s->origin_tok, inj,
                      "sensor recovery: OK sample accepted by the hub");
            s->src[e->arg0].valid = true;
        }
        break;
    case OC_CTL_EV_SOURCE_DOWN:
        if (current_instance(s, src, e->arg1, "SOURCE_DOWN")) {
            s->src[src].up = s->src[src].pipeline = s->src[src].valid = false;
            logev(s, "SOURCE_DOWN", reader_of(s, src), nullptr, inj, "hub close reason=%u", x);
            if (s->ph == PH_RUNNING)
                mark_degraded(s, "source_down", reader_of(s, src));
        }
        break;
    case OC_CTL_EV_SENSOR_FAIL:
        if (c->source != 0)
            s->src[c->source].valid = false;   /* sensor recovery ends until the next SOURCE_VALID */
        if (c->source != 0 && rec_live(c))
            c->sensor_health = "failing";      /* the current instance's own report (identity checked) */
        logev(s, "SENSOR_FAIL", c, s->origin_tok, inj, "status=%llu consecutive=%llu (hardware fault)",
              (unsigned long long)e->arg0, (unsigned long long)e->arg1);
        if (s->ph == PH_RUNNING)
            mark_degraded(s, "sensor_fail", c);
        break;
    case OC_CTL_EV_SENSOR_OK:
        /* Hardware health only: the measurement may still be invalid (no target, saturated); its
         * validity comes from the hub (SENSOR_VALID). reader_X=ok follows the next heartbeat. */
        logev(s, "SENSOR_OK", c, s->origin_tok, inj, "hardware healthy again after %llu fault samples "
              "(not a valid-measurement claim)", (unsigned long long)e->arg0);
        break;
    case OC_CTL_EV_HELLO_REJECTED:
        logev(s, "HELLO_REJECTED", c, nullptr, inj, "reject_reason=%llu", (unsigned long long)e->arg0);
        break;
    case OC_CTL_EV_STORE_FAIL:
        logev(s, "STORE_FAIL", c, nullptr, inj, "errno=%llu", (unsigned long long)e->arg0);
        if (c->source == 0)
            storage_failed(s, c);      /* degraded once per transition, in any phase */
        break;
    case OC_CTL_EV_STORE_RECOVER:
        logev(s, "STORE_RECOVER", c, nullptr, inj, "records_kept=%llu segments=%llu torn_bytes=%llu",
              (unsigned long long)e->arg0, (unsigned long long)(e->arg1 & 0xFFFFFFFFu),
              (unsigned long long)(e->arg1 >> 32));
        if (c->source == 0 && s->storage != STG_NA) {
            s->storage = STG_OK;          /* the current hub instance opened and recovered the store */
            if (c->restarts > 0 && s->ph == PH_RUNNING && s->storage_logged_inst != c->instance) {
                s->storage_logged_inst = c->instance;
                logev(s, "RECOVERED", c, nullptr, inj,
                      "level=storage (store reopened and recovered by the replacement hub; records_kept=%llu)",
                      (unsigned long long)e->arg0);
            }
        }
        break;
    case OC_CTL_EV_FATAL:
        logev(s, "CHILD_FATAL", c, nullptr, inj, "exit_code=%llu errno=%llu", (unsigned long long)e->arg0,
              (unsigned long long)e->arg1);
        /* A live reader's fatal report is a counted failure. Once it has been reaped (its last
         * datagrams are drained after the reap), the exit itself is the failure (CRASH). */
        if (c->rec_on && s->ph == PH_RUNNING && !s->stopping && !c->reaped)
            rec_apply(s, c, oc_rec_fatal(&c->rec, now_ns(s), e->instance), now_ns(s));
        break;
    default:
        break;
    }
    /* Hub reports and reader sensor reports change the facts; the claims follow. */
    if (c->source != 0)
        sync_claims(s, c, now_ns(s));
    else
        for (unsigned k = OC_SOURCE_LIGHT; k <= OC_SOURCE_DISTANCE; k++)
            sync_claims(s, reader_of(s, k), now_ns(s));
}

static void on_ack(struct sup *s, const struct oc_ctl_authorize_ack *a)
{
    struct ssource *p = a->source >= OC_SOURCE_LIGHT && a->source <= OC_SOURCE_DISTANCE ? &s->src[a->source]
                                                                                          : nullptr;
    if (p == nullptr || !p->auth_sent || p->auth_ok || a->instance != p->instance || a->auth_seq != p->auth_seq) {
        s->ack_unmatched++;
        logev(s, "ACK_UNMATCHED", &s->c[C_HUB], nullptr, false, "source=%u inst=%u auth_seq=%u result=%u",
              a->source, a->instance, a->auth_seq, a->result);
        return;
    }
    if (a->result == OC_CTL_AUTH_APPLIED || a->result == OC_CTL_AUTH_ALREADY) {
        p->auth_ok = true;
        p->auth_hub_inst = s->c[C_HUB].instance;   /* reconciliation trusts THIS hub instance only */
        p->have_base = false;
        logev(s, "AUTH_ACK", reader_of(s, a->source), nullptr, false, "auth_seq=%u result=%s", a->auth_seq,
              a->result == OC_CTL_AUTH_APPLIED ? "APPLIED" : "ALREADY");
        return;
    }
    logev(s, "AUTH_REJECTED", reader_of(s, a->source), nullptr, false, "auth_seq=%u result=%u err=%u",
          a->auth_seq, a->result, a->err);
    struct schild *r = reader_of(s, a->source);
    if (s->ph == PH_RUNNING && (r->rs == RS_AUTH_WAIT || r->rs == RS_REAUTH)) {
        /* The hub refused a current reader instance: the HUB's failure (its budget, never the
         * reader's). The authorization is re-sent with a fresh auth_seq to the next hub. */
        hub_auth_failure(s, r, "rejected", now_ns(s));
        return;
    }
    fail_startup(s, "authorization_rejected_%s", r->name);
}

static void on_ctl_msg(void *ctx, const struct oc_ctl_msg *m)
{
    struct msg_ctx *mc = ctx;
    struct sup *s = mc->s;
    struct schild *c = mc->c;
    if (c->st != CS_RUNNING)
        return;                           /* state check: nothing from a child we no longer run */
    enum oc_ctl_identity id = oc_ctl_identity_check(m, s->session, c->instance, (uint32_t)c->sp.pid);
    if (id != OC_CTL_ID_OK) {
        c->id_rejects++;
        c->id_rejects_inst++;
        if (c->id_rejects <= 3)
            logev(s, "ID_MISMATCH", c, nullptr, false, "type=%s identity=%d (ignored)",
                  oc_ctl_type_name(m->type), (int)id);
        return;
    }
    switch (m->type) {
    case OC_CTL_HEARTBEAT: on_heartbeat(s, c, &m->u.hb); break;
    case OC_CTL_EVENT: on_event(s, c, &m->u.ev); break;
    case OC_CTL_AUTHORIZE_ACK: on_ack(s, &m->u.ack); break;   /* decode allowed it only from the hub */
    default: break;
    }
}

/* ======================= recovery: readers (S4.5B) and hub (S4.5C) ======================= */
/* oc_recovery decides; this code only executes its actions and reports what
 * happened. Each child (hub, light, distance) has its OWN struct oc_rec, so its
 * own backoff and failure budget. Every policy input is fed exactly once per
 * observation:
 *   reap (child_exited)          -> oc_rec_exited       (CRASH, or the awaited reap)
 *   control EOF + grace           -> oc_rec_control_eof  (a live child closed fd 3)
 *   heartbeat (validated)         -> oc_rec_heartbeat_at (generation time; readiness)
 *   FATAL report / protocol error -> oc_rec_fatal
 *   hub refuses / does not ACK    -> oc_rec_fatal on the HUB (never on a reader)
 *   time                          -> oc_rec_tick
 * Actions: KILL only for the child's own unreaped spawn pid (policy_kill).
 * SPAWN: a hub replacement is spawned at once with a fresh instance; a reader
 * replacement authorizes a fresh instance at the hub first and is spawned only
 * after the matching ACK. Repeated ticks while an attempt is pending return
 * SPAWN again and are absorbed (rs != RS_NONE).
 *
 * Hub failure (any counted reason): both sources' facts and claims are void,
 * storage availability is unknown, and every reader that still has a live
 * process keeps its pid and instance but needs re-authorization at the next hub
 * (RS_REAUTH); a pending reader replacement (RS_AUTH_WAIT) is re-sent there.
 * When the replacement hub is process-ready, each pending authorization is sent
 * with a FRESH auth_seq and must be ACKed within --ack-timeout-ms; a refusal or
 * a missed deadline is a counted failure of the HUB. */

static enum cid cid_of(const struct sup *s, const struct schild *c)
{
    return (enum cid)(c - s->c);
}

static bool hub_available(const struct sup *s)
{
    const struct schild *h = &s->c[C_HUB];
    return h->st == CS_RUNNING && !h->reaped && h->ch.open && h->ready;
}

static bool rec_live(const struct schild *c)
{
    return c->rec_on && (c->rec.st == OC_REC_STARTING || c->rec.st == OC_REC_UP || c->rec.st == OC_REC_READY);
}

static void rec_log(struct sup *s, struct schild *c, const struct oc_rec_result *x)
{
    if (!x->changed && !x->counted)
        return;
    logev(s, "RECOVERY_STATE", c, nullptr, false,
          "from=%s to=%s reason=%s counted=%d fails_in_window=%u next_delay_ms=%llu restarts=%u",
          oc_rec_state_name(x->from), oc_rec_state_name(x->to), oc_rec_reason_name(x->reason), x->counted,
          oc_rec_fails_in_window(&c->rec, c->rec.now_max), (unsigned long long)x->next_delay_ms, c->restarts);
}

/* SIGKILL for the policy: only the child's own spawn pid, only while unreaped. */
static void policy_kill(struct sup *s, struct schild *c, pid_t pid, enum oc_rec_reason why)
{
    if (pid <= 0 || pid != c->sp.pid || c->reaped || !(c->st == CS_RUNNING || c->st == CS_KILLED)) {
        logev(s, "KILL_SKIPPED", c, nullptr, false, "reason=%s pid=%d not an owned unreaped child",
              oc_rec_reason_name(why), (int)pid);
        return;
    }
    oc_ctl_chan_close(&c->ch);            /* nothing more is accepted from this instance */
    c->eof_ns = 0;
    int rc = kill(pid, SIGKILL);
    c->st = CS_KILLED;
    logev(s, "CHILD_KILLED", c, nullptr, false, "reason=%s policy SIGKILL rc=%d", oc_rec_reason_name(why),
          rc == 0 ? 0 : -errno);
}

static void begin_replacement(struct sup *s, struct schild *c, uint64_t now);
static void send_authorize(struct sup *s, unsigned source, uint64_t now);

/* The hub failed (counted): everything that depended on it is void. */
static void hub_failed(struct sup *s, uint64_t now)
{
    if (s->storage != STG_NA)
        s->storage = STG_UNKNOWN;
    for (unsigned k = OC_SOURCE_LIGHT; k <= OC_SOURCE_DISTANCE; k++) {
        struct ssource *p = &s->src[k];
        struct schild *r = reader_of(s, k);
        p->up = p->pipeline = p->valid = false;
        p->auth_ok = p->auth_sent = false;    /* a late ACK from the dead hub is unmatched */
        p->have_base = false;
        if (r->rs == RS_NONE && rec_live(r))
            r->rs = RS_REAUTH;                /* same pid and instance, new hub */
        r->want_pipe_log = r->want_sensor_log = rec_live(r) || r->rs != RS_NONE;
        r->recovery_cause = "hub_restart";
        r->unack_logged = false;
        sync_claims(s, r, now);
    }
}

static void rec_apply(struct sup *s, struct schild *c, struct oc_rec_result x, uint64_t now)
{
    rec_log(s, c, &x);
    if (x.counted) {
        c->ready = false;                 /* old readiness and sensor state are void */
        if (c->source != 0) {
            s->src[c->source].up = s->src[c->source].pipeline = s->src[c->source].valid = false;
            s->src[c->source].retired = true;   /* events naming this instance are stale from now on */
            s->src[c->source].auth_ok = s->src[c->source].auth_sent = false;   /* a late ACK is unmatched */
            s->src[c->source].have_base = false;
            if (c->rs == RS_REAUTH)       /* its pending re-authorization is void */
                c->rs = RS_NONE;
        } else {
            hub_failed(s, now);
        }
        if (x.reason != OC_REC_R_CRASH) {  /* CRASH was reported as child_exit */
            char why[24];
            snprintf(why, sizeof why, "%s", oc_rec_reason_name(x.reason));
            for (char *q = why; *q != '\0'; q++)
                *q = (char)(*q >= 'A' && *q <= 'Z' ? *q - 'A' + 'a' : *q);
            mark_degraded(s, why, c);
        }
    }
    if (x.act == OC_REC_ACT_KILL)
        policy_kill(s, c, x.pid, x.reason);
    if (x.changed && x.to == OC_REC_KILL_PENDING) {
        if (c->st == CS_KILLED || c->st == CS_RUNNING)
            c->st = CS_KILL_PENDING;
        logev(s, "KILL_PENDING", c, nullptr, false,
              "reason=%s not reaped within %u ms of SIGKILL (blocked in the kernel?); no replacement until "
              "it is reaped",
              oc_rec_reason_name(x.reason), (unsigned)OC_SPAWN_KILL_WAIT_MS);
    }
    if (x.changed && x.to == OC_REC_EXHAUSTED) {
        logev(s, "RESTART_EXHAUSTED", c, nullptr, false,
              "fails_in_window=%u budget=%u per %u ms; %s stays down until the supervisor restarts",
              x.fails_in_window, OC_REC_MAX_FAILS, OC_REC_WINDOW_MS, c->name);
        mark_degraded(s, "restart_exhausted", c);
    }
    if (x.changed && x.to == OC_REC_READY && c->restarts > 0)
        logev(s, "RECOVERED", c, nullptr, false, "level=process (heartbeat READY/DEGRADED) restarts=%u",
              c->restarts);
    if (x.act == OC_REC_ACT_SPAWN)
        begin_replacement(s, c, now);
}

/* The hub's reports (facts) for the current instance -> the policy's claims.
 * Ordering-insensitive: a FIRST_SAMPLE that arrives before the reader's READY
 * heartbeat is applied once the reader is process-ready. */
static void sync_claims(struct sup *s, struct schild *c, uint64_t now)
{
    if (c->source == 0 || !c->rec_on || !c->rec.have_instance || c->rec.instance != s->src[c->source].instance)
        return;                           /* hub, or a replacement is being authorized */
    const struct ssource *p = &s->src[c->source];
    (void)oc_rec_pipeline(&c->rec, now, p->instance, p->pipeline);
    (void)oc_rec_sensor(&c->rec, now, p->instance, p->valid);
    if (s->ph != PH_RUNNING)
        return;
    /* RECOVERED (critical) follows a counted process failure (reader or hub restart);
     * REGAINED (routine) follows a connection or sensor loss of a healthy process, which a
     * flapping sensor can repeat without bound (review finding, 5D). */
    const char *ev = c->recovery_cause != nullptr && strcmp(c->recovery_cause, "reconnect") == 0 ? "REGAINED" : "RECOVERED";
    if (c->want_pipe_log && c->rec.pipeline) {
        c->want_pipe_log = false;
        logev(s, ev, c, s->origin_tok, false, "level=pipeline after=%s (hub SOURCE_UP + FIRST_SAMPLE)",
              c->recovery_cause);
    }
    if (c->want_sensor_log && c->rec.sensor_valid) {
        c->want_sensor_log = false;
        logev(s, ev, c, s->origin_tok, false, "level=sensor after=%s (hub SOURCE_VALID or fresh samples)",
              c->recovery_cause);
    }
}

/* Per-instance state back to "never spawned"; cumulative counters are kept. */
static void reset_instance(struct schild *c)
{
    oc_ctl_chan_close(&c->ch);
    c->rx_bad_prev += c->ch.st.rx_malformed + c->ch.st.rx_oversized + c->ch.st.rx_policy;
    oc_ctl_chan_init(&c->ch);
    c->sp = (struct oc_spawn_child){.pid = -1, .ctl_fd = -1};
    c->st = CS_IDLE;
    c->spawned = c->ready = c->have_hb = c->have_ev = c->reaped = false;
    c->next_hb_seq = c->next_ev_seq = 0;
    c->last_state = 0;
    c->hb = (struct oc_ctl_heartbeat){0};
    c->last_hb_ns = 0;
    c->wstatus = 0;
    c->eof_ns = 0;
    c->id_rejects_inst = 0;
    c->inv_base = c->inv_win_ns = 0;
    c->have_prev_rhb = false;
    c->sensor_health = nullptr;
}

/* Spawn the replacement now (hub: at once; reader: after its ACK) and report. */
static void spawn_replacement(struct sup *s, struct schild *c)
{
    const uint32_t inst = c->instance;
    reset_instance(c);
    c->instance = inst;
    c->restarts++;
    if (c->source != 0) {
        c->want_pipe_log = c->want_sensor_log = true;
        c->recovery_cause = "reader_restart";
    }
    s->spawned_now = true;                /* no further tick before the channels are serviced */
    int rc = spawn_child(s, cid_of(s, c));
    const uint64_t now = now_ns(s);
    if (rc == 0) {
        struct oc_rec_result x = oc_rec_spawned(&c->rec, now, c->sp.pid, c->instance);
        rec_apply(s, c, x, now);
        if (x.to != OC_REC_STARTING) {    /* the policy did not adopt it: never leave it unowned */
            oc_ctl_chan_close(&c->ch);
            (void)kill(c->sp.pid, SIGKILL);
            c->st = CS_KILLED;
            logev(s, "CHILD_KILLED", c, nullptr, false, "reason=not_adopted policy state=%s",
                  oc_rec_state_name(c->rec.st));
        }
        return;
    }
    /* A child that could not be confirmed dead is handed to us (CS_KILL_PENDING + pid). */
    pid_t pending = c->st == CS_KILL_PENDING ? c->sp.pid : -1;
    rec_apply(s, c, oc_rec_spawn_failed(&c->rec, now, pending), now);
}

/* The policy said SPAWN. Hub: fresh instance, spawn now. Reader: fresh
 * instance, authorize at the hub first (deferred while the hub is unavailable). */
static void begin_replacement(struct sup *s, struct schild *c, uint64_t now)
{
    if (s->stop_requested || s->stopping || s->ph != PH_RUNNING || c->rs != RS_NONE)
        return;                           /* stopping, or an attempt is already pending */
    const uint32_t old = c->instance;
    if (c->source == 0) {
        c->sp.pid = -1;
        c->instance = s->next_instance++;
        logev(s, "RESTART_HUB", c, nullptr, false, "replacement instance=%u old_instance=%u", c->instance, old);
        spawn_replacement(s, c);
        return;
    }
    if (!hub_available(s)) {
        if (!c->deferred_logged) {
            c->deferred_logged = true;
            logev(s, "RESTART_DEFERRED", c, nullptr, false,
                  "reason=hub_unavailable (not counted; retried when the hub is available)");
        }
        return;
    }
    struct ssource *p = &s->src[c->source];
    c->sp.pid = -1;                       /* the old process is reaped: nothing below names it */
    c->instance = p->instance = s->next_instance++;
    p->up = p->pipeline = p->valid = false;
    p->retired = false;
    p->have_base = false;
    p->auth_seq = s->next_auth_seq++;
    p->auth_sent = p->auth_ok = false;
    c->rs = RS_AUTH_WAIT;
    c->auth_wait_since = now;
    c->deferred_logged = c->unack_logged = false;
    logev(s, "RESTART_AUTHORIZE", c, nullptr, false, "replacement instance=%u old_instance=%u auth_seq=%u",
          c->instance, old, p->auth_seq);
    send_authorize(s, c->source, now);
}

/* A refused or unacknowledged authorization is the HUB's failure. */
static void hub_auth_failure(struct sup *s, struct schild *r, const char *why, uint64_t now)
{
    struct schild *h = &s->c[C_HUB];
    logev(s, "HUB_AUTH_FAILURE", r, nullptr, false, "reason=%s auth_seq=%u hub_inst=%u (charged to the hub)", why,
          s->src[r->source].auth_seq, h->instance);
    s->src[r->source].auth_sent = false;  /* re-sent with a fresh auth_seq to the next hub */
    if (h->rec_on && s->ph == PH_RUNNING && !s->stopping && !h->reaped)
        rec_apply(s, h, oc_rec_fatal(&h->rec, now, h->instance), now);
}

/* Readers: pending authorization (replacement or re-authorization after a hub
 * restart). Returns true if a replacement was spawned. */
static bool auth_step(struct sup *s, struct schild *c, uint64_t now)
{
    struct ssource *p = &s->src[c->source];
    if (p->auth_ok) {
        if (c->rs == RS_AUTH_WAIT) {
            c->rs = RS_NONE;
            spawn_replacement(s, c);
            return true;
        }
        c->rs = RS_NONE;                  /* RS_REAUTH: the surviving process may reconnect */
        logev(s, "REAUTHORIZED", c, nullptr, false, "auth_seq=%u hub_inst=%u (same pid and instance)",
              p->auth_seq, s->c[C_HUB].instance);
        return false;
    }
    if (!hub_available(s))
        return false;                     /* sent when the (replacement) hub is process-ready */
    if (!p->auth_sent) {
        p->auth_seq = s->next_auth_seq++; /* fresh auth_seq for this hub instance */
        c->auth_wait_since = now;
        c->unack_logged = false;
        if (c->rs == RS_REAUTH)
            logev(s, "REAUTHORIZE", c, nullptr, false, "instance=%u auth_seq=%u hub_inst=%u", c->instance,
                  p->auth_seq, s->c[C_HUB].instance);
        send_authorize(s, c->source, now);
        return false;
    }
    if (now - p->auth_last_send_ns >= (uint64_t)OC_SUP_AUTH_RESEND_MS * MS_NS)
        send_authorize(s, c->source, now);   /* same auth_seq */
    if (!c->unack_logged && now - c->auth_wait_since >= (uint64_t)s->o->ack_timeout_ms * MS_NS) {
        c->unack_logged = true;
        logev(s, "RESTART_DEFERRED", c, nullptr, false, "reason=authorization_unacknowledged after %u ms",
              s->o->ack_timeout_ms);
        hub_auth_failure(s, c, "unacknowledged", now);
    }
    return false;
}

/* S4.5D.3: protocol failures. An isolated malformed, oversized or misdirected
 * datagram or identity mismatch is counted and ignored (rx_bad / id_rejects).
 * More than OC_SUP_INVALID_MAX of them from one instance within a fixed
 * OC_SUP_INVALID_WINDOW_MS window is sustained invalid traffic: one counted
 * FATAL failure (the policy ignores further reports once the child is being
 * killed, so the same process is never counted twice). A wrong protocol
 * version is fatal at once (service_child). Stale identities (an older
 * instance's events) and repeated or older sequence numbers are not invalid:
 * they are expected around restarts and are only counted. */
static void invalid_traffic_check(struct sup *s, struct schild *c, uint64_t now)
{
    if (c->st != CS_RUNNING || !rec_live(c))
        return;
    const uint64_t inv = c->ch.st.rx_malformed + c->ch.st.rx_oversized + c->ch.st.rx_policy + c->id_rejects_inst;
    if (c->inv_win_ns == 0 || now - c->inv_win_ns >= (uint64_t)OC_SUP_INVALID_WINDOW_MS * MS_NS) {
        c->inv_win_ns = now;
        c->inv_base = inv;
        return;
    }
    if (inv - c->inv_base <= OC_SUP_INVALID_MAX)
        return;
    logev(s, "PROTOCOL_VIOLATION", c, nullptr, false,
          "invalid=%llu within %u ms (malformed=%llu oversized=%llu policy=%llu id_rejects=%llu); limit %u",
          (unsigned long long)(inv - c->inv_base), OC_SUP_INVALID_WINDOW_MS,
          (unsigned long long)c->ch.st.rx_malformed, (unsigned long long)c->ch.st.rx_oversized,
          (unsigned long long)c->ch.st.rx_policy, (unsigned long long)c->id_rejects_inst, OC_SUP_INVALID_MAX);
    c->inv_base = inv;
    rec_apply(s, c, oc_rec_fatal(&c->rec, now, c->instance), now);
}

/* Once per loop iteration for each child (RUNNING phase, not stopping).
 * Returns true if it spawned a replacement: the caller then services every
 * channel (poll timeout 0) before any further policy tick. */
static bool child_step(struct sup *s, struct schild *c, uint64_t now)
{
    if (!c->rec_on || s->ph != PH_RUNNING || s->stop_requested || s->stopping)
        return false;
    /* Drain everything already queued before any hang decision: with generation-time liveness,
     * an unread newer heartbeat must not be mistaken for silence (bounded: OC_SUP_DRAIN_ROUNDS x
     * 16 datagrams, nonblocking). */
    if (c->st == CS_RUNNING && c->ch.open) {
        service_child(s, c, OC_SUP_DRAIN_ROUNDS);
        now = now_ns(s);
        if (s->stop_requested || s->stopping || !c->rec_on)
            return false;
    }
    if (c->eof_ns != 0) {
        if (!alive(c) || c->st != CS_RUNNING) {
            c->eof_ns = 0;                /* reaped (CRASH) or already killed */
        } else if (now - c->eof_ns >= (uint64_t)OC_SUP_EOF_GRACE_MS * MS_NS) {
            c->eof_ns = 0;                /* closed fd 3 and did not exit: CONTROL_EOF */
            rec_apply(s, c, oc_rec_control_eof(&c->rec, now), now);
        }
    }
    invalid_traffic_check(s, c, now);
    s->spawned_now = false;
    if (c->source != 0 && (c->rs == RS_AUTH_WAIT || c->rs == RS_REAUTH) && auth_step(s, c, now))
        return true;
    rec_apply(s, c, oc_rec_tick(&c->rec, now), now);
    if (s->spawned_now)
        return true;                      /* a hub replacement was spawned by this tick */
    sync_claims(s, c, now);
    return false;
}

/* Earliest time child_step must run again for `c`, or UINT64_MAX. */
static uint64_t child_deadline(const struct sup *s, const struct schild *c, uint64_t now)
{
    if (!c->rec_on || s->ph != PH_RUNNING || s->stop_requested || s->stopping)
        return UINT64_MAX;
    uint64_t d = oc_rec_next_deadline(&c->rec);
    if (c->rec.st == OC_REC_BACKOFF && d <= now)
        d = UINT64_MAX;                   /* waiting for the hub / an ACK, not for time */
    if (c->eof_ns != 0 && c->st == CS_RUNNING) {
        uint64_t g = c->eof_ns + (uint64_t)OC_SUP_EOF_GRACE_MS * MS_NS;
        d = g < d ? g : d;
    }
    if ((c->rs == RS_AUTH_WAIT || c->rs == RS_REAUTH) && hub_available(s)) {
        const struct ssource *p = &s->src[c->source];
        if (!p->auth_sent || p->auth_ok)
            return now;                   /* send / act now */
        uint64_t r = p->auth_last_send_ns + (uint64_t)OC_SUP_AUTH_RESEND_MS * MS_NS;
        d = r < d ? r : d;
        if (!c->unack_logged) {
            uint64_t u = c->auth_wait_since + (uint64_t)s->o->ack_timeout_ms * MS_NS;
            d = u < d ? u : d;
        }
    }
    return d;
}

/* The first instance of each child is spawned by the startup sequence; the
 * policy adopts it here (start -> spawned). Startup-phase failures end the
 * whole startup (fail-fast, [REVIEW]); the policy acts only from
 * STARTUP_COMPLETE on. */
static void rec_adopt_initial(struct sup *s, struct schild *c, uint64_t now)
{
    const struct oc_rec_cfg cfg = {.heartbeat_ms = s->o->heartbeat_ms,
                                   .startup_grace_ms = s->o->restart_grace_ms,
                                   .ready_timeout_ms = s->o->restart_ready_ms,
                                   .kill_wait_ms = OC_SPAWN_KILL_WAIT_MS,
                                   .backoff_initial_ms = s->o->restart_backoff_ms,
                                   .backoff_cap_ms = s->o->restart_backoff_cap_ms};
    oc_rec_init(&c->rec, &cfg);
    struct oc_rec_result x = oc_rec_start(&c->rec, now);
    rec_log(s, c, &x);
    x = oc_rec_spawned(&c->rec, now, c->sp.pid, c->instance);
    rec_log(s, c, &x);
    c->rec_on = true;
}

/* Reader-side HARDWARE health (Stage 2B), distinct from (hub-validated) measurement validity:
 *   down      no live process for this reader
 *   starting  no evidence yet from the CURRENT instance (no heartbeat, or none showing a
 *             classified sample); evidence of an earlier instance never counts (reset_instance)
 *   ok        the current instance's latest heartbeat: connected, at least one classified
 *             sample, latest sample not a hardware fault (a working sensor without a usable
 *             measurement, i.e. no distance target or a saturated light code, is ok)
 *   failing   its latest heartbeat or SENSOR_FAIL: disconnected or a hardware fault
 * The evidence is as fresh as the last heartbeat; a reader that stops heartbeating is
 * found by the restart policy (HANG / NO_HEARTBEAT) and is then down. */
static const char *reader_health(const struct schild *c)
{
    if (!rec_live(c))
        return "down";
    return c->sensor_health != nullptr ? c->sensor_health : "starting";
}

static const char *storage_tok(enum storage st)
{
    switch (st) {
    case STG_NA: return "n/a";
    case STG_UNKNOWN: return "unknown";
    case STG_OK: return "ok";
    case STG_FAILED: return "failed";
    }
    return "?";
}

/* SYSTEM_STATE: the composite state (per-child policy state = process
 * readiness, per-source pipeline and sensor claims, storage). Written when it
 * changes. A LOSS (a claim or a child's process readiness going away) is
 * written at once, so invalidation is always evidenced; improvements are
 * written at most once per OC_SUP_SYSSTATE_MS and a burst of them (a restart
 * storm) is coalesced into one trailing line with the latest state, so these
 * summary lines cannot crowd lifecycle evidence out of the rate-limited log. */
static void system_state(struct sup *s, uint64_t now)
{
    if (s->ph != PH_RUNNING || !s->log_open)
        return;
    const struct schild *h = &s->c[C_HUB], *l = &s->c[C_LIGHT], *d = &s->c[C_DIST];
    const char *hl = reader_health(l), *hd = reader_health(d);
    const bool hok_l = strcmp(hl, "ok") == 0, hok_d = strcmp(hd, "ok") == 0;
    /* Stage 2B: service = hardware/service readiness, independent of measurement validity: every
     * process ready, both pipelines up, both readers' hardware healthy (fresh current-instance
     * evidence), storage ok or n/a, or unknown only after THIS hub instance's own clean close of
     * its bounded capture store (no claim, not a failure; any other unknown has no evidence). */
    const bool store_fine = s->storage == STG_OK || s->storage == STG_NA ||
                            (s->storage == STG_UNKNOWN && s->storage_closed_inst != 0 &&
                             s->storage_closed_inst == h->instance);
    const bool service = h->rec.st == OC_REC_READY && l->rec.st == OC_REC_READY && d->rec.st == OC_REC_READY &&
                         l->rec.pipeline && d->rec.pipeline && hok_l && hok_d && store_fine;
    char cur[sizeof s->sysstate];
    snprintf(cur, sizeof cur,
             "hub=%s light=%s distance=%s pipeline_l=%d pipeline_d=%d valid_l=%d valid_d=%d storage=%s|%s|%s|%d",
             oc_rec_state_name(h->rec.st), oc_rec_state_name(l->rec.st), oc_rec_state_name(d->rec.st),
             l->rec.pipeline, d->rec.pipeline, l->rec.sensor_valid, d->rec.sensor_valid, storage_tok(s->storage),
             hl, hd, service);
    if (strcmp(cur, s->sysstate) == 0) {
        s->sysstate_pending = false;
        return;
    }
    const unsigned mask = (unsigned)l->rec.pipeline | (unsigned)d->rec.pipeline << 1 |
                          (unsigned)l->rec.sensor_valid << 2 | (unsigned)d->rec.sensor_valid << 3 |
                          (unsigned)(s->storage == STG_OK) << 4 | (unsigned)(h->rec.st == OC_REC_READY) << 5 |
                          (unsigned)(l->rec.st == OC_REC_READY) << 6 | (unsigned)(d->rec.st == OC_REC_READY) << 7 |
                          (unsigned)hok_l << 8 | (unsigned)hok_d << 9 | (unsigned)service << 10;
    const bool loss = (s->sysstate_mask & ~mask) != 0;
    if (!loss && s->sysstate_ns != 0 && now - s->sysstate_ns < (uint64_t)OC_SUP_SYSSTATE_MS * MS_NS) {
        s->sysstate_pending = true;       /* written at sysstate_ns + interval (see the poll deadline) */
        return;
    }
    s->sysstate_pending = false;
    s->sysstate_ns = now;
    s->sysstate_mask = mask;
    snprintf(s->sysstate, sizeof s->sysstate, "%s", cur);
    /* complete keeps its meaning (also both measurements valid; storage ok or n/a): the
     * valid-measurement level for controlled Mechanism E experiments. service= is new and
     * appended, so existing parsers of the line are unaffected. */
    const bool full = h->rec.st == OC_REC_READY && l->rec.st == OC_REC_READY && d->rec.st == OC_REC_READY &&
                      l->rec.pipeline && d->rec.pipeline && l->rec.sensor_valid && d->rec.sensor_valid &&
                      (s->storage == STG_OK || s->storage == STG_NA);
    logev(s, "SYSTEM_STATE", nullptr, s->origin_tok, false,
          "hub=%s light=%s distance=%s pipeline_l=%d pipeline_d=%d valid_l=%d valid_d=%d storage=%s %s "
          "reader_l=%s reader_d=%s service=%s",
          oc_rec_state_name(h->rec.st), oc_rec_state_name(l->rec.st), oc_rec_state_name(d->rec.st),
          l->rec.pipeline, d->rec.pipeline, l->rec.sensor_valid, d->rec.sensor_valid, storage_tok(s->storage),
          full ? "complete" : "partial", hl, hd, service ? "ok" : "partial");
}


/* ======================= reconciliation (S4.5D.1) ======================= */
/* Level state repeated in every validated heartbeat corrects lost or late
 * events. Rules (claims are never resurrected for a stale instance):
 *  - hub ACTIVE bit clear      -> that source's pipeline and sensor facts are
 *                                 void (a lost SOURCE_DOWN).
 *  - pipeline restored only if: ACTIVE bit set, the CURRENT instance's
 *    authorization was ACKed by THIS hub instance, the instance is not
 *    retired, and the hub's per-source sample count has RISEN since a baseline
 *    taken from the first hub heartbeat after that ACK (a lost FIRST_SAMPLE).
 *    The hub's control channel is FIFO, so every heartbeat after the ACK
 *    reflects the authorization, which closed any older connection.
 *  - sensor validity restored only from FRESH evidence: between two
 *    consecutive reader heartbeats, both received after the pipeline was
 *    confirmed, the reader is READY, sent more samples, and none was non-OK
 *    (a lost SOURCE_VALID). A DEGRADED reader voids validity (a lost
 *    SENSOR_FAIL). Cumulative counters are only ever compared as deltas.
 *  - storage: STORE_FAILED bit -> failed; STORE_OK bit -> ok (a lost
 *    STORE_RECOVER / STORE_FAIL); neither -> unknown (also the normal state
 *    once a bounded capture has closed its store, PR #50 review R1; that
 *    RECONCILED line is worded neutrally and not counted, since no event
 *    exists for it). Only the current hub
 *    instance's heartbeats are accepted (identity check), so an older hub's
 *    storage state cannot return. */

static void reconcile_note(struct sup *s, const struct schild *c, const char *fact, const char *value,
                           const char *why, const char *evidence)
{
    s->reconciled++;
    logev(s, "RECONCILED", c, s->origin_tok, false, "fact=%s value=%s reason=%s %s(event missing or late)", fact,
          value, why, evidence);
}

static void reconcile_hub(struct sup *s, const struct oc_ctl_heartbeat *h, uint64_t now)
{
    const struct schild *hub = &s->c[C_HUB];
    const uint64_t bits = h->c[4];
    for (unsigned k = OC_SOURCE_LIGHT; k <= OC_SOURCE_DISTANCE; k++) {
        struct ssource *p = &s->src[k];
        struct schild *r = reader_of(s, k);
        const bool active = (bits & (k == OC_SOURCE_LIGHT ? OC_CTL_HUB_LIGHT_ACTIVE : OC_CTL_HUB_DISTANCE_ACTIVE)) != 0;
        const uint64_t cnt = h->c[k == OC_SOURCE_LIGHT ? 0 : 1];
        if (!active) {
            if (p->up || p->pipeline || p->valid) {
                p->up = p->pipeline = p->valid = false;
                reconcile_note(s, r, "pipeline", "0", "hub_inactive", "");
                if (s->ph == PH_RUNNING && rec_live(r)) {
                    if (!r->want_pipe_log && !r->want_sensor_log)
                        r->recovery_cause = "reconnect";   /* never relabel a pending counted recovery */
                    r->want_pipe_log = r->want_sensor_log = true;
                }
            }
            p->have_base = false;          /* re-baseline after a reconnect */
        } else if (!(p->auth_ok && p->auth_hub_inst == hub->instance && !p->retired)) {
            p->have_base = false;          /* not confirmed for this instance at this hub */
        } else if (!p->have_base) {
            p->have_base = true;
            p->cnt_base = cnt;
        } else if (cnt > p->cnt_base && !p->pipeline) {
            p->up = p->pipeline = true;
            p->pipe_since_ns = now;
            char ev[48];
            snprintf(ev, sizeof ev, "new_samples=+%llu ", (unsigned long long)(cnt - p->cnt_base));
            reconcile_note(s, r, "pipeline", "1", "hub_active_and_new_samples", ev);
        }
        /* Sensor validity = the HUB accepted fresh OK samples from the current instance: only the
         * hub's VALID bit, for a confirmed instance with a pipeline, restores it; its absence voids
         * it (a lost SOURCE_VALID or a lost failure report; stale validity expires). */
        const bool hub_valid = (bits & (k == OC_SOURCE_LIGHT ? OC_CTL_HUB_LIGHT_VALID : OC_CTL_HUB_DISTANCE_VALID)) != 0;
        const bool confirmed = active && p->auth_ok && p->auth_hub_inst == hub->instance && !p->retired;
        if (p->valid && !hub_valid) {
            p->valid = false;
            reconcile_note(s, r, "sensor", "0", "hub_no_fresh_valid_sample", "");
        } else if (!p->valid && hub_valid && confirmed && p->pipeline && rec_live(r)) {
            p->valid = true;
            reconcile_note(s, r, "sensor", "1", "hub_fresh_valid", "");
        }
        sync_claims(s, r, now);
    }
    if (s->storage == STG_NA)
        return;
    enum storage st = (bits & OC_CTL_HUB_STORE_FAILED) != 0 ? STG_FAILED
                      : (bits & OC_CTL_HUB_STORE_OK) != 0   ? STG_OK
                                                            : STG_UNKNOWN;
    if (st != s->storage) {
        if (st == STG_FAILED) {
            reconcile_note(s, hub, "storage", storage_tok(st), "hub_status_bits", "");
            storage_failed(s, hub);   /* Stage 2A A3: a lost STORE_FAIL is still a degradation */
            return;
        }
        if (st == STG_UNKNOWN && s->storage == STG_OK)
            s->storage_closed_inst = hub->instance;   /* this instance's own ok -> closed (Stage 2B) */
        s->storage = st;
        if (st == STG_UNKNOWN)
            /* No event announces this (a clean capture close, R1): a state change, not a lost
             * event, so it is logged neutrally and not counted in reconciled=. Same line format. */
            logev(s, "RECONCILED", hub, s->origin_tok, false,
                  "fact=storage value=unknown reason=hub_status_bits (no claim; no event expected)");
        else
            reconcile_note(s, hub, "storage", storage_tok(st), "hub_status_bits", "");
    }
    if (st == STG_OK && hub->restarts > 0 && s->ph == PH_RUNNING && s->storage_logged_inst != hub->instance) {
        s->storage_logged_inst = hub->instance;
        logev(s, "RECOVERED", hub, nullptr, false,
              "level=storage (the replacement hub reports its store open and not failed; heartbeat evidence)");
    }
}

/* Stage 2A A3 (PR #50 review F1): while stopping, the current hub instance's
 * authenticated heartbeats (identity checked in on_ctl_msg) still carry its
 * storage status, so a STORE_FAIL lost at shutdown is recovered from the
 * STORE_FAILED bit. Only storage is reconciled: pipeline and sensor claims are
 * not resurrected and nothing is restarted. A failure is never cleared while
 * stopping. Its STOPPING-state heartbeat is the final evidence: the hub sends
 * it after closing its store, so "neither bit" then means closed cleanly. */
static void reconcile_storage_stopping(struct sup *s, const struct schild *hub, const struct oc_ctl_heartbeat *h)
{
    if (s->storage == STG_NA)
        return;
    if (h->state == OC_CTL_STATE_STOPPING)
        s->hub_final_hb = true;
    const uint64_t bits = h->c[4];
    const enum storage st = (bits & OC_CTL_HUB_STORE_FAILED) != 0 ? STG_FAILED
                            : (bits & OC_CTL_HUB_STORE_OK) != 0   ? STG_OK
                                                                  : STG_UNKNOWN;
    if (st == s->storage || s->storage == STG_FAILED)
        return;
    if (st == STG_FAILED) {
        reconcile_note(s, hub, "storage", storage_tok(st), "hub_status_bits", "phase=stopping ");
        storage_failed(s, hub);
    } else if (st == STG_UNKNOWN) {
        s->storage = st;
        logev(s, "RECONCILED", hub, s->origin_tok, false,
              "fact=storage value=unknown reason=hub_status_bits phase=stopping (store closed at shutdown; "
              "no claim; no event expected)");
    } else {
        s->storage = st;
        reconcile_note(s, hub, "storage", storage_tok(st), "hub_status_bits", "phase=stopping ");
    }
}

static void reconcile_reader(struct sup *s, struct schild *c, const struct oc_ctl_heartbeat *h, uint64_t now)
{
    struct ssource *p = &s->src[c->source];
    if (p->retired || !rec_live(c) || h->instance != p->instance) {
        c->have_prev_rhb = false;
        return;
    }
    const uint64_t sent = h->c[1], nonok = h->c[3];
    if (h->state == OC_CTL_STATE_DEGRADED && p->valid) {
        p->valid = false;
        reconcile_note(s, c, "sensor", "0", "reader_degraded", "");
        if (s->ph == PH_RUNNING) {
            if (!c->want_pipe_log && !c->want_sensor_log)
                c->recovery_cause = "reconnect";           /* never relabel a pending counted recovery */
            c->want_sensor_log = true;
        }
    }
    /* Reader-side health (READY = connected and the latest read OK) is reported separately
     * (SYSTEM_STATE reader_*); it can only VOID validity above, never establish it: a healthy
     * reader does not prove the hub accepted fresh OK samples (5D focused check). */
    /* Stage 2B: "ok" needs evidence: a READY heartbeat of this instance that shows at least one
     * classified sample (attempted > 0). A READY reader that has classified nothing yet is
     * still "starting" (missing evidence never establishes health). */
    c->sensor_health = h->state == OC_CTL_STATE_DEGRADED                ? "failing"
                       : h->state == OC_CTL_STATE_READY && h->c[0] > 0 ? "ok"
                                                                        : "starting";
    c->have_prev_rhb = true;
    c->prev_sent = sent;
    c->prev_nonok = nonok;
    c->prev_rhb_ns = now;
    sync_claims(s, c, now);
}

/* ======================= startup state machine ======================= */

static void send_authorize(struct sup *s, unsigned source, uint64_t now)
{
    struct ssource *p = &s->src[source];
    struct oc_ctl_msg m = {.type = OC_CTL_AUTHORIZE};
    m.u.auth = (struct oc_ctl_authorize){.source = (uint8_t)source,
                                         .origin = oc_role_input_origin(s->o->input),
                                         .instance = p->instance, .session_id = s->session,
                                         .auth_seq = p->auth_seq};
    int rc = oc_ctl_chan_send(&s->c[C_HUB].ch, &m);
    p->auth_last_send_ns = now;
    if (!p->auth_sent)
        logev(s, "AUTHORIZE", reader_of(s, source), nullptr, false, "auth_seq=%u send=%d", p->auth_seq, rc);
    p->auth_sent = true;                  /* -EAGAIN: re-sent with the same auth_seq */
}

static void advance(struct sup *s, uint64_t now)
{
    if (s->startup_failed || s->stop_requested)
        return;
    switch (s->ph) {
    case PH_HUB:
        if (!s->c[C_HUB].ready)
            return;
        for (unsigned src = OC_SOURCE_LIGHT; src <= OC_SOURCE_DISTANCE; src++) {
            s->src[src].auth_seq = s->next_auth_seq++;
            send_authorize(s, src, now);
        }
        s->ph = PH_AUTH;
        s->phase_deadline = now + (uint64_t)s->o->ack_timeout_ms * MS_NS;
        return;
    case PH_AUTH:
        for (unsigned src = OC_SOURCE_LIGHT; src <= OC_SOURCE_DISTANCE; src++) {
            struct ssource *p = &s->src[src];
            struct schild *r = reader_of(s, src);
            if (!p->auth_ok) {
                if (now - p->auth_last_send_ns >= (uint64_t)OC_SUP_AUTH_RESEND_MS * MS_NS)
                    send_authorize(s, src, now);
                continue;
            }
            if (!r->spawned) {
                if (spawn_child(s, src == OC_SOURCE_LIGHT ? C_LIGHT : C_DIST) != 0) {
                    fail_startup(s, "spawn_%s_failed", r->name);
                    return;
                }
                rec_adopt_initial(s, r, now_ns(s));
            }
        }
        if (s->c[C_LIGHT].spawned && s->c[C_DIST].spawned) {
            s->ph = PH_READERS;
            s->phase_deadline = now + (uint64_t)s->o->startup_timeout_ms * MS_NS;
        }
        return;
    case PH_READERS:
        if (s->c[C_LIGHT].ready && s->c[C_DIST].ready && s->src[OC_SOURCE_LIGHT].pipeline &&
            s->src[OC_SOURCE_DISTANCE].pipeline) {
            s->ph = PH_RUNNING;
            s->phase_deadline = 0;
            const bool valid = s->src[OC_SOURCE_LIGHT].valid && s->src[OC_SOURCE_DISTANCE].valid;
            logev(s, "STARTUP_COMPLETE", nullptr, s->origin_tok, false,
                  "hub_inst=%u light_inst=%u distance_inst=%u sensors_valid=%d", s->c[C_HUB].instance,
                  s->c[C_LIGHT].instance, s->c[C_DIST].instance, valid);
            int rc = oc_runlog_critical(&s->out, OC_SUP_CRITICAL_MS,
                                        "STARTUP_COMPLETE role=supervisor pid=%d session=%llx origin=%s "
                                        "hub_inst=%u light_inst=%u distance_inst=%u hub_pid=%d "
                                        "light_pid=%d distance_pid=%d",
                                        (int)getpid(), (unsigned long long)s->session, s->origin_tok,
                                        s->c[C_HUB].instance, s->c[C_LIGHT].instance, s->c[C_DIST].instance,
                                        (int)s->c[C_HUB].sp.pid, (int)s->c[C_LIGHT].sp.pid,
                                        (int)s->c[C_DIST].sp.pid);
            if (rc != 0)
                fprintf(stderr, "openchair: supervisor: STARTUP_COMPLETE not delivered (%d)\n", rc);
        }
        return;
    case PH_RUNNING:
        return;
    }
}

static void check_deadline(struct sup *s, uint64_t now)
{
    if (s->startup_failed || s->ph == PH_RUNNING || s->phase_deadline == 0 || now < s->phase_deadline)
        return;
    static const char *const WHY[] = {"hub_not_ready", "authorization_timeout", "readers_not_ready", "-"};
    fail_startup(s, "%s", WHY[s->ph]);
}

/* ======================= periodic output ======================= */

static void hb_summary(struct sup *s, uint64_t now)
{
    for (int i = 0; i < C_N; i++) {
        struct schild *c = &s->c[i];
        if (c->st != CS_RUNNING || !c->have_hb)
            continue;
        const struct oc_ctl_heartbeat *h = &c->hb;
        logev(s, "HB_SUMMARY", c, nullptr, false,
              "state=%s hb=%llu gaps=%llu stale=%llu age_ms=%llu rss_kib=%u c0=%llu c1=%llu c2=%llu c3=%llu "
              "c4=%llu id_rejects=%llu rx_malformed=%llu",
              state_tok(h->state), (unsigned long long)c->hb_count, (unsigned long long)c->hb_gaps,
              (unsigned long long)c->hb_stale, (unsigned long long)((now - c->last_hb_ns) / MS_NS), h->rss_kib,
              (unsigned long long)h->c[0], (unsigned long long)h->c[1], (unsigned long long)h->c[2],
              (unsigned long long)h->c[3], (unsigned long long)h->c[4], (unsigned long long)c->id_rejects,
              (unsigned long long)c->ch.st.rx_malformed);
    }
}

static void emit_stat(struct sup *s)
{
    (void)oc_runlog_line(&s->out,
                         "STAT role=supervisor phase=%d degraded=%d hub=%s light=%s distance=%s "
                         "pipeline_l=%d pipeline_d=%d valid_l=%d valid_d=%d storage=%s",
                         (int)s->ph, s->degraded, state_tok(s->c[C_HUB].hb.state), state_tok(s->c[C_LIGHT].hb.state),
                         state_tok(s->c[C_DIST].hb.state), s->c[C_LIGHT].rec.pipeline,
                         s->c[C_DIST].rec.pipeline, s->c[C_LIGHT].rec.sensor_valid,
                         s->c[C_DIST].rec.sensor_valid, storage_tok(s->storage));
}

static void handle_signals(struct sup *s)
{
    int sigs[16];
    int n = oc_signalfd_drain(s->sfd, sigs, 16);
    for (int i = 0; i < n; i++) {
        if ((sigs[i] == SIGTERM || sigs[i] == SIGINT) && !s->stop_requested) {
            s->stop_requested = true;
            s->stop_reason = sigs[i] == SIGTERM ? "SIGTERM" : "SIGINT";
        } else if ((sigs[i] == SIGTERM || sigs[i] == SIGINT) && s->stopping && !s->force_stop) {
            s->force_stop = true;         /* S4.6: a second request skips the remaining grace */
            logev(s, "SHUTDOWN_FORCED", nullptr, nullptr, false, "second %s during shutdown: grace ended",
                  sigs[i] == SIGTERM ? "SIGTERM" : "SIGINT");
        }
    }
    reap_all(s);                          /* SIGCHLD (coalesced) or not: cheap and nonblocking */
}

static int timeout_ms(uint64_t now, uint64_t dl)
{
    if (dl <= now)
        return 0;
    uint64_t ms = (dl - now + MS_NS - 1) / MS_NS;
    return ms > 1000 ? 1000 : (int)ms;
}

/* ======================= main loop ======================= */

static void sup_loop(struct sup *s)
{
    const uint64_t t0 = now_ns(s);
    const uint64_t end = s->o->lifetime_ms != 0 ? t0 + s->o->lifetime_ms * MS_NS : 0;
    s->next_hb_log = t0 + (uint64_t)s->o->hb_log_ms * MS_NS;
    s->next_stat = s->o->stat_ms != 0 ? t0 + (uint64_t)s->o->stat_ms * MS_NS : UINT64_MAX;
    while (!s->startup_failed && !s->stop_requested) {
        uint64_t now = now_ns(s);
        if (end != 0 && now >= end) {
            s->stop_requested = true;
            s->stop_reason = "lifetime";
            break;
        }
        check_deadline(s, now);
        for (int i = 0; i < C_N; i++) {
            struct schild *c = &s->c[i];
            if (c->eof_ns == 0 || (c->rec_on && s->ph == PH_RUNNING))
                continue;                      /* readers in RUNNING: reader_step */
            if (!alive(c)) {
                c->eof_ns = 0;                 /* its exit was reaped: CHILD_EXIT said it all */
            } else if (s->ph == PH_RUNNING) {
                /* A live child that closed its control channel is no longer supervised:
                 * report once, then nothing is pending (no deadline, no spinning). */
                c->eof_ns = 0;
                mark_degraded(s, "control_eof", c);
            } else if (now - c->eof_ns >= (uint64_t)OC_SUP_EOF_GRACE_MS * MS_NS) {
                c->eof_ns = 0;
                fail_startup(s, "%s_control_eof", c->name);   /* closed fd 3 but did not exit */
            }
        }
        advance(s, now);
        if (s->startup_failed)
            break;
        bool spawned = false;
        for (int i = 0; i < C_N && !spawned; i++)   /* hub first: its failure voids the readers' claims */
            spawned = child_step(s, &s->c[i], now);
        system_state(s, now_ns(s));
        if (now >= s->next_hb_log) {
            hb_summary(s, now);
            s->next_hb_log = now + (uint64_t)s->o->hb_log_ms * MS_NS;
        }
        if (now >= s->next_stat) {
            emit_stat(s);
            s->next_stat = now + (uint64_t)s->o->stat_ms * MS_NS;
        }
        uint64_t dl = s->next_hb_log;
        if (s->next_stat < dl)
            dl = s->next_stat;
        if (end != 0 && end < dl)
            dl = end;
        if (s->phase_deadline != 0 && s->phase_deadline < dl)
            dl = s->phase_deadline;
        if (s->sysstate_pending) {
            uint64_t g = s->sysstate_ns + (uint64_t)OC_SUP_SYSSTATE_MS * MS_NS;
            dl = g < dl ? g : dl;
        }
        for (int i = 0; i < C_N; i++) {
            uint64_t r = child_deadline(s, &s->c[i], now);
            if (r < dl)
                dl = r;
        }
        for (int i = 0; i < C_N; i++)
            if (s->c[i].eof_ns != 0 && alive(&s->c[i]) && s->ph != PH_RUNNING) {
                uint64_t g = s->c[i].eof_ns + (uint64_t)OC_SUP_EOF_GRACE_MS * MS_NS;
                if (g < dl)
                    dl = g;
            }
        if (s->ph == PH_AUTH)
            for (unsigned src = OC_SOURCE_LIGHT; src <= OC_SOURCE_DISTANCE; src++)
                if (!s->src[src].auth_ok) {
                    uint64_t r = s->src[src].auth_last_send_ns + (uint64_t)OC_SUP_AUTH_RESEND_MS * MS_NS;
                    if (r < dl)
                        dl = r;
                }

        struct pollfd p[1 + C_N];
        int who[1 + C_N];
        nfds_t np = 0;
        p[np++] = (struct pollfd){.fd = s->sfd, .events = POLLIN};
        for (int i = 0; i < C_N; i++) {
            if (s->c[i].st == CS_RUNNING && s->c[i].ch.open) {
                who[np] = i;
                p[np++] = (struct pollfd){.fd = s->c[i].ch.fd, .events = POLLIN};
            }
        }
        int pr = poll(p, np, spawned ? 0 : timeout_ms(now, dl));
        if (pr < 0) {
            if (errno == EINTR)
                continue;
            fail_startup(s, "poll_failed");
            s->runtime_failed = true;          /* exit 4 even after startup completed */
            s->stop_requested = true;
            s->stop_reason = "poll_failed";
            break;
        }
        if (p[0].revents != 0)
            handle_signals(s);
        for (nfds_t j = 1; j < np; j++)
            if (p[j].revents != 0 && s->c[who[j]].ch.open)
                service_child(s, &s->c[who[j]], 1);
        reap_all(s);
    }
}

/* ======================= teardown ======================= */

/* S4.6: waits until every child in `ids` is reaped or `deadline`. Their open
 * control channels are drained meanwhile (final heartbeats, FATAL reports, EOF),
 * signals are read (a second SIGTERM/SIGINT sets force_stop) and children are
 * reaped. With honour_force a forced stop ends the wait at once (the grace
 * period); the SIGKILL wait always runs to its bound. */
static void wait_reaped(struct sup *s, const enum cid *ids, int n, uint64_t deadline, bool honour_force)
{
    for (;;) {
        bool any = false;
        for (int i = 0; i < n; i++)
            any |= alive(&s->c[ids[i]]);
        uint64_t now = now_ns(s);
        if (!any || now >= deadline || (honour_force && s->force_stop))
            return;
        struct pollfd p[1 + C_N];
        int who[1 + C_N];
        nfds_t np = 0;
        p[np++] = (struct pollfd){.fd = s->sfd, .events = POLLIN};
        for (int i = 0; i < n; i++) {
            struct schild *c = &s->c[ids[i]];
            if (c->ch.open && c->st == CS_RUNNING) {
                who[np] = ids[i];
                p[np++] = (struct pollfd){.fd = c->ch.fd, .events = POLLIN};
            }
        }
        int pr = poll(p, np, timeout_ms(now, deadline));
        if (pr > 0 && p[0].revents != 0)
            handle_signals(s);
        for (nfds_t j = 1; pr > 0 && j < np; j++)
            if (p[j].revents != 0 && s->c[who[j]].ch.open)
                service_child(s, &s->c[who[j]], OC_SUP_DRAIN_ROUNDS);
        reap_all(s);
    }
}

/* S4.6 orderly stop of one group (readers, then the hub):
 *  1. SHUTDOWN (reason NORMAL, grace_ms = --teardown-ms) to each running child; the
 *     channel stays open so its final reports are drained. A SHUTDOWN that cannot
 *     be sent falls back to control EOF (the child stops on EOF too).
 *  2. Wait up to the grace for the exits (a second signal ends the grace early).
 *  3. Anything still alive (unresponsive, SIGSTOPped, ignoring the request, or
 *     already killed by the policy) gets SIGKILL, which a stopped process cannot
 *     ignore, and up to OC_SPAWN_KILL_WAIT_MS more.
 *  4. Still alive after that: KILL_PENDING (blocked in the kernel); user space
 *     cannot always terminate a process, so it is reported, not claimed stopped. */
static void stop_group(struct sup *s, const enum cid *ids, int n)
{
    const uint32_t grace = s->o->teardown_ms < OC_CTL_MAX_GRACE_MS ? s->o->teardown_ms : OC_CTL_MAX_GRACE_MS;
    for (int i = 0; i < n; i++) {
        struct schild *c = &s->c[ids[i]];
        if (c->ch.open)
            service_child(s, c, OC_SUP_DRAIN_ROUNDS);
        if (!alive(c) || c->st == CS_KILLED || c->st == CS_KILL_PENDING)
            continue;                     /* gone, or already SIGKILLed by the policy */
        if (!c->ch.open || c->st != CS_RUNNING) {
            /* A live child whose control channel is already closed (review finding): SIGTERM is
             * its stop request (the roles turn it into the same orderly stop). */
            oc_ctl_chan_close(&c->ch);
            int rc = kill(c->sp.pid, SIGTERM);
            c->term_sent = rc == 0;
            logev(s, "SHUTDOWN_SENT", c, nullptr, false, "via=SIGTERM (control channel already closed) rc=%d grace_ms=%u",
                  rc == 0 ? 0 : -errno, grace);
            continue;
        }
        struct oc_ctl_msg m = {.type = OC_CTL_SHUTDOWN};
        m.u.shut = (struct oc_ctl_shutdown){.reason = OC_CTL_SHUT_NORMAL, .instance = c->instance,
                                            .session_id = s->session, .grace_ms = grace};
        int rc = oc_ctl_chan_send(&c->ch, &m);
        logev(s, "SHUTDOWN_SENT", c, nullptr, false, "reason=NORMAL grace_ms=%u send=%d%s", grace, rc,
              rc == 0 ? "" : " (control EOF instead)");
        if (rc != 0)
            oc_ctl_chan_close(&c->ch);    /* EOF is an equally valid stop request */
    }
    wait_reaped(s, ids, n, now_ns(s) + (uint64_t)grace * MS_NS, true);
    bool killed = false;
    for (int i = 0; i < n; i++) {
        struct schild *c = &s->c[ids[i]];
        if (!alive(c))
            continue;
        oc_ctl_chan_close(&c->ch);
        int rc = kill(c->sp.pid, SIGKILL);
        killed = true;
        c->killed_at_stop = true;
        logev(s, "CHILD_KILLED", c, nullptr, false, "reason=%s SIGKILL rc=%d (grace %u ms)",
              s->force_stop ? "second_signal" : "shutdown_grace_expired", rc == 0 ? 0 : -errno, grace);
    }
    if (killed)
        wait_reaped(s, ids, n, now_ns(s) + (uint64_t)OC_SPAWN_KILL_WAIT_MS * MS_NS, false);
    for (int i = 0; i < n; i++) {
        struct schild *c = &s->c[ids[i]];
        if (alive(c)) {
            c->st = CS_KILL_PENDING;
            logev(s, "KILL_PENDING", c, nullptr, false,
                  "still not exited %u ms after SIGKILL (blocked in the kernel?); left unreaped at exit",
                  (unsigned)OC_SPAWN_KILL_WAIT_MS);
        }
    }
}

static void teardown(struct sup *s, const char *why)
{
    s->stopping = true;
    logev(s, "SUPERVISOR_STOPPING", nullptr, nullptr, false, "reason=%s", why);
    for (int i = 0; i < C_N; i++) {
        struct schild *c = &s->c[i];
        s->pre_stop[i] = c->rec.st;       /* reported: e.g. EXHAUSTED, not the STOPPED it becomes */
        if (c->rec_on) {
            struct oc_rec_result x = oc_rec_stop(&c->rec, now_ns(s));   /* never returns an action */
            rec_log(s, c, &x);
        }
    }
    const enum cid readers[] = {C_LIGHT, C_DIST};
    const enum cid hub[] = {C_HUB};
    /* Every child is sampled once, before any group is stopped (review finding: a hub that
     * died while the readers were stopping must not drop out of the accounting). */
    for (int i = 0; i < C_N; i++) {
        struct schild *c = &s->c[i];
        c->had_proc_at_stop = alive(c);
        c->killed_at_stop = c->st == CS_KILLED || c->st == CS_KILL_PENDING;   /* by the policy already */
        c->term_sent = false;
    }
    stop_group(s, readers, 2);            /* readers first: the hub reads their BYEs and drains */
    stop_group(s, hub, 1);                /* the hub finishes its capture and closes the store */
    for (int i = 0; i < C_N; i++) {
        const struct schild *c = &s->c[i];
        if (!c->had_proc_at_stop)
            continue;
        const bool obeyed = c->reaped && ((WIFEXITED(c->wstatus) && WEXITSTATUS(c->wstatus) == 0) ||
                                          (c->term_sent && WIFSIGNALED(c->wstatus) && WTERMSIG(c->wstatus) == SIGTERM));
        if (alive(c))
            s->stop_pending++;
        else if (c->killed_at_stop)
            s->stop_killed++;
        else if (obeyed)
            s->stop_exited++;             /* exited 0 (or by the SIGTERM we sent as its stop request) */
        else
            s->stop_failed++;             /* non-zero exit or killed by a signal we did not send */
    }
}

/* ======================= entry ======================= */

static int draw_session(uint64_t *out)
{
    for (int i = 0; i < 8; i++) {
        uint64_t v = 0;
        ssize_t n = getrandom(&v, sizeof v, 0);
        if (n == (ssize_t)sizeof v && v != 0) {
            *out = v;
            return 0;
        }
        if (n < 0 && errno != EINTR)
            return -errno;
    }
    return -EIO;
}

int oc_supervisor_run(const struct oc_sup_opts *o)
{
    static struct sup sup;                /* one per process; large */
    struct sup *s = &sup;
    memset(s, 0, sizeof *s);
    s->o = o;
    s->sfd = -1;
    oc_clock_system(&s->clk);
    s->origin_tok = oc_role_origin_name(oc_role_input_origin(o->input));
    static const char *const NAMES[C_N] = {"hub", "light", "distance"};
    for (int i = 0; i < C_N; i++) {
        s->c[i].name = NAMES[i];
        s->c[i].sp = (struct oc_spawn_child){.pid = -1, .ctl_fd = -1};
        oc_ctl_chan_init(&s->c[i].ch);
    }
    s->c[C_HUB].role = OC_CTL_ROLE_HUB;
    s->c[C_LIGHT].role = OC_CTL_ROLE_LIGHT;
    s->c[C_LIGHT].source = OC_SOURCE_LIGHT;
    s->c[C_DIST].role = OC_CTL_ROLE_DISTANCE;
    s->c[C_DIST].source = OC_SOURCE_DISTANCE;

    if (oc_runlog_init(&s->out, STDOUT_FILENO) != 0) {
        fputs("openchair: supervisor: stdout unusable\n", stderr);
        return OC_ROLE_EXIT_RUNTIME;
    }
    /* Nothing but us may reap our children (oc_spawn.h). */
    struct sigaction dfl = {.sa_handler = SIG_DFL};
    sigemptyset(&dfl.sa_mask);
    (void)sigaction(SIGCHLD, &dfl, nullptr);
    int sigs[3] = {SIGTERM, SIGINT, SIGCHLD};
    s->sfd = oc_signalfd_open(sigs, 3);   /* also blocks SIGPIPE for our own writes */
    if (s->sfd < 0) {
        fprintf(stderr, "openchair: supervisor: signalfd failed (%d)\n", s->sfd);
        oc_runlog_restore(&s->out);
        return OC_ROLE_EXIT_RUNTIME;
    }
    int rc = draw_session(&s->session);
    if (rc != 0) {
        fprintf(stderr, "openchair: supervisor: no random session id (%d)\n", rc);
        close(s->sfd);
        oc_runlog_restore(&s->out);
        return OC_ROLE_EXIT_RUNTIME;
    }
    struct oc_flog_cfg lc = {.dir = o->log_dir, .burst = OC_SUP_LOG_BURST,
                             .critical_burst = OC_SUP_LOG_CRIT_BURST, .critical_rate_per_s = OC_SUP_LOG_CRIT_RATE,
                             .session_id = s->session,
                             .stderr_fd = STDERR_FILENO};
    rc = oc_flog_open(&s->log, &lc);
    if (rc != 0) {
        fprintf(stderr, "openchair: supervisor: fallback log in %s unusable (%d)\n", o->log_dir, rc);
        close(s->sfd);
        oc_runlog_restore(&s->out);
        return OC_ROLE_EXIT_CONFIG;
    }
    s->log_open = true;
    if (o->child_exe != nullptr) {
        snprintf(s->exe, sizeof s->exe, "%s", o->child_exe);
    } else {
        ssize_t n = readlink("/proc/self/exe", s->exe, sizeof s->exe - 1);
        if (n <= 0) {
            snprintf(s->exe, sizeof s->exe, "/proc/self/exe");
        } else {
            s->exe[n] = '\0';
        }
    }
    logev(s, "SUPERVISOR_START", nullptr, s->origin_tok, false,
          "input=%s exe=%s runtime_dir=%s heartbeat_ms=%u store=%d ui=%s",
          o->input == OC_INPUT_LIVE ? "live" : "sim", s->exe, o->runtime_dir, o->heartbeat_ms, o->store_dir != nullptr,
          o->ui == OC_UI_CLI3 ? "cli3" : o->ui == OC_UI_CLI ? "cli" : "off");

    /* Reader identities first, then the hub's. */
    s->next_instance = 1;
    s->next_auth_seq = 1;
    s->c[C_LIGHT].instance = s->src[OC_SOURCE_LIGHT].instance = s->next_instance++;
    s->c[C_DIST].instance = s->src[OC_SOURCE_DISTANCE].instance = s->next_instance++;
    s->c[C_HUB].instance = s->next_instance++;
    logev(s, "INSTANCES", nullptr, nullptr, false, "light=%u distance=%u hub=%u", s->c[C_LIGHT].instance,
          s->c[C_DIST].instance, s->c[C_HUB].instance);

    s->storage = o->capture_dir != nullptr || o->store_dir != nullptr ? STG_UNKNOWN : STG_NA;
    if (spawn_child(s, C_HUB) != 0) {
        fail_startup(s, "spawn_hub_failed");
    } else {
        rec_adopt_initial(s, &s->c[C_HUB], now_ns(s));
        s->ph = PH_HUB;
        s->phase_deadline = now_ns(s) + (uint64_t)o->startup_timeout_ms * MS_NS;
        sup_loop(s);
    }
    reap_all(s);

    int code = OC_ROLE_EXIT_OK;
    if (s->startup_failed) {
        code = OC_ROLE_EXIT_RUNTIME;
        (void)oc_runlog_critical(&s->out, OC_SUP_CRITICAL_MS, "STARTUP_FAILED role=supervisor reason=%s",
                                 s->fail_reason);
        teardown(s, s->fail_reason);
    } else {
        teardown(s, s->stop_reason != nullptr ? s->stop_reason : "stop");
    }
    /* S4.6 shutdown outcome: clean = every child exited by itself after SHUTDOWN/EOF;
     * forced = some needed SIGKILL but all were reaped; incomplete = a child is still
     * unreaped (KILL_PENDING) and is left behind: that is a runtime failure (exit 4). */
    const char *outcome = s->stop_pending > 0  ? "incomplete"
                          : s->stop_killed > 0 ? "forced"
                          : s->stop_failed > 0 ? "unclean"
                                               : "clean";
    if (s->stop_pending > 0 || s->runtime_failed)
        code = OC_ROLE_EXIT_RUNTIME;

    struct oc_flog_stats ls;
    oc_flog_stats(&s->log, &ls);
    char st[C_N][32];
    for (int i = 0; i < C_N; i++)
        status_text(s->c[i].reaped ? s->c[i].wstatus : -1, st[i], sizeof st[i]);
    unsigned pending = 0;
    uint64_t idrej = 0, malformed = 0, gaps = 0;
    for (int i = 0; i < C_N; i++) {
        pending += s->c[i].st == CS_KILL_PENDING;
        idrej += s->c[i].id_rejects;
        malformed += s->c[i].ch.st.rx_malformed + s->c[i].ch.st.rx_oversized + s->c[i].ch.st.rx_policy +
                     s->c[i].rx_bad_prev;
        gaps += s->c[i].hb_gaps;
    }
    /* Two lines (S4.7): a fallback-log line is at most OC_FLOG_LINE_MAX bytes and one line held
     * everything until the shutdown outcome no longer fit (its tail was truncated). The
     * counters go first; SUPERVISOR_STOP keeps the outcome and the per-child state. */
    /* Stage 2A A3: the final storage status and its evidence. Without the current hub's final
     * STOPPING heartbeat a last "ok" is reported as unconfirmed, never as a verified clean
     * close. status: n/a | failed | closed (final heartbeat: no failure, nothing open) | open
     * (final heartbeat: open and not failed) | unconfirmed. Health, not durability. */
    {
        const char *fst = s->storage == STG_NA       ? "n/a"
                          : s->storage == STG_FAILED ? "failed"
                          : !s->hub_final_hb         ? "unconfirmed"
                          : s->storage == STG_OK     ? "open"
                                                     : "closed";
        logev(s, "STORAGE_FINAL", s->storage == STG_NA ? nullptr : &s->c[C_HUB], nullptr, false,
              "storage=%s status=%s final_heartbeat=%d", storage_tok(s->storage), fst, s->hub_final_hb);
    }
    logev(s, "SUPERVISOR_COUNTERS", nullptr, nullptr, false,
          "id_rejects=%llu rx_bad=%llu hb_gaps=%llu ack_unmatched=%llu stale_events=%llu reconciled=%llu",
          (unsigned long long)idrej, (unsigned long long)malformed, (unsigned long long)gaps,
          (unsigned long long)s->ack_unmatched, (unsigned long long)s->stale_events,
          (unsigned long long)s->reconciled);
    /* The shutdown outcome comes first: if an extreme value ever made the line exceed
     * OC_FLOG_LINE_MAX, only the less critical tail would be truncated ("...[trunc]"). */
    logev(s, "SUPERVISOR_STOP", nullptr, nullptr, false,
          "exit=%d shutdown=%s exited=%u killed=%u kill_pending=%u failed=%u degraded=%d startup_complete=%d "
          "hub=%s light=%s distance=%s kill_pending=%u restarts_hub=%u restarts_light=%u restarts_distance=%u "
          "hub_policy=%s light_policy=%s distance_policy=%s storage=%s",
          code, outcome, s->stop_exited, s->stop_killed, s->stop_pending, s->stop_failed, s->degraded,
          s->ph == PH_RUNNING, st[C_HUB], st[C_LIGHT], st[C_DIST], pending, s->c[C_HUB].restarts,
          s->c[C_LIGHT].restarts, s->c[C_DIST].restarts, oc_rec_state_name(s->pre_stop[C_HUB]),
          oc_rec_state_name(s->pre_stop[C_LIGHT]), oc_rec_state_name(s->pre_stop[C_DIST]),
          storage_tok(s->storage));
    (void)oc_flog_close(&s->log);
    s->log_open = false;
    rc = oc_runlog_critical(&s->out, OC_SUP_CRITICAL_MS,
                            "SUMMARY role=supervisor exit=%d degraded=%d startup_complete=%d hub=%s light=%s "
                            "distance=%s kill_pending=%u id_rejects=%llu rx_bad=%llu hb_gaps=%llu "
                            "ack_unmatched=%llu log_file_lines=%llu log_suppressed=%llu log_lost=%llu "
                            "restarts_hub=%u restarts_light=%u restarts_distance=%u shutdown=%s",
                            code, s->degraded, s->ph == PH_RUNNING, st[C_HUB], st[C_LIGHT], st[C_DIST], pending,
                            (unsigned long long)idrej, (unsigned long long)malformed, (unsigned long long)gaps,
                            (unsigned long long)s->ack_unmatched, (unsigned long long)ls.file_lines,
                            (unsigned long long)ls.suppressed_total, (unsigned long long)ls.lost_lines,
                            s->c[C_HUB].restarts, s->c[C_LIGHT].restarts, s->c[C_DIST].restarts, outcome);
    if (rc != 0 && code == OC_ROLE_EXIT_OK)
        code = OC_ROLE_EXIT_RUNTIME;
    if (s->runtime_failed)
        code = OC_ROLE_EXIT_RUNTIME;
    close(s->sfd);
    oc_runlog_restore(&s->out);
    return code;
}

int oc_role_supervisor_main(int argc, char **argv)
{
    struct oc_sup_opts o;
    char err[160];
    if (oc_sup_parse(argc, argv, &o, err, sizeof err) != 0) {
        fprintf(stderr, "openchair: --role supervisor: %s\n", err);
        sup_usage(stderr);
        return OC_ROLE_EXIT_USAGE;
    }
    return oc_supervisor_run(&o);
}

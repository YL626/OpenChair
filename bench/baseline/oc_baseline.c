/* oc_baseline: S10.5 (#39) single-process THREADED comparison baseline for
 * Mechanism E. EXPERIMENT ONLY: built as build/<tree>/oc_baseline, never part
 * of the openchair executable, never deployed.
 *
 * ---- What it is ----
 * The supervised headless SIMULATED configuration of the multiprocess system
 * (supervisor + light + distance + hub processes), rebuilt as threads of one
 * process, reusing the same C modules wherever the work is the same:
 *   light / distance worker threads   oc_reader_backend (SIM), the reader's
 *                                     absolute-deadline tick with skipped-tick
 *                                     overrun counting, 20 ms / 50 ms periods,
 *                                     heartbeat every 1000 ms
 *   hub thread                        oc_sample_validate, oc_seq per (source,
 *                                     instance), the hub's origin/age checks,
 *                                     oc_lathist sample-to-hub latency, first-
 *                                     sample and first-valid evidence
 *   watchdog (main thread)            oc_recovery: the supervisor's policy
 *                                     (3 x 1 s heartbeat hang rule, backoff
 *                                     1..30 s, STABLE 60 s, 5 failures / 10 min)
 *   thread -> hub                     oc_bq: one bounded ring per source,
 *                                     non-blocking producers that drop and
 *                                     count when full (like a full socket)
 * Output uses the multiprocess line formats (READY session=, STAT, SUMMARY,
 * SRC, SAMPLAT, SAMPLATB), so tools/eval parses both architectures with the
 * same code; baseline-only evidence is on "BEV" lines.
 *
 * ---- Recovery inside one process ----
 *   thread exit with an error   the worker returns; the watchdog joins it,
 *                               counts CRASH and restarts it after the backoff.
 *                               Other threads are unaffected.
 *   hung worker                 detected by the same heartbeat rule. A thread
 *                               cannot be killed safely, so the KILL action
 *                               ABANDONS it: its instance is retired (the hub
 *                               rejects its samples, it stops publishing if it
 *                               resumes) and a new instance starts after the
 *                               backoff. The abandoned thread keeps its stack
 *                               and backend until it returns; one blocked
 *                               forever in the kernel would never return.
 *   process-fatal fault         (a fault no thread can contain, modelled as
 *                               SIGKILL of the process from the worker) ends
 *                               every thread; only an external restarter can
 *                               recover, and all in-memory state is lost.
 * The injected hang is cooperative (it polls the stop flag), so shutdown can
 * join it; a real uninterruptible hang could not be joined (bounded by a join
 * timeout, reported).
 *
 * ---- Not included (either side; see tools/eval/BASELINE.md) ----
 * No UI, no store, no fusion/diagnosis session (the multiprocess headless
 * configuration does not run them either), no fallback log, no hub watchdog
 * or hub restart, no serialization (one address space), LIVE input refused.
 *
 * Usage: oc_baseline --duration-ms N [--stat-ms 1000] [--heartbeat-ms 1000]
 *          [--queue-cap 256] [--light-period-ms 20] [--distance-period-ms 50]
 *          [--fault SRC:KIND:AT_MS]...   SRC light|distance, KIND exit|hang|crash
 * Exit: 0 clean stop, 2 usage, 3 runtime error (incl. a join timeout). */

#define _GNU_SOURCE

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#include "oc_bq.h"
#include "oc_clock.h"
#include "oc_hub_seq.h"
#include "oc_lathist.h"
#include "oc_reader_backend.h"
#include "oc_recovery.h"
#include "oc_role.h"
#include "oc_role_hub.h"
#include "oc_sample.h"
#include "oc_store.h"

#define MS_NS 1000000ull
#define MAX_FAULTS 16
#define MAX_ABANDONED 16
#define JOIN_TIMEOUT_MS 2000u
#define WATCHDOG_POLL_MS 20u
#define PID_BASE 100000          /* synthetic "pids" handed to oc_recovery: PID_BASE + instance */

enum fault_kind { F_EXIT = 1, F_HANG, F_CRASH };

struct fault {
    uint8_t source;
    enum fault_kind kind;
    uint64_t at_ns;              /* absolute CLOCK_MONOTONIC */
    atomic_bool used;
};

struct cfg {
    uint64_t duration_ms, stat_ms, heartbeat_ms, period_ms[OC_SOURCE_DISTANCE + 1];
    uint32_t queue_cap;
    struct fault faults[MAX_FAULTS];
    unsigned nfaults;
};

/* One worker instance. Owned by the watchdog: allocated before the thread
 * starts, freed only after it was joined. The thread reads cfg/source/
 * instance (immutable) and writes its counters (read by nobody else until
 * the join) and the atomics. */
struct worker {
    pthread_t th;
    uint8_t source;
    uint32_t instance;
    pid_t pseudo_pid;
    atomic_uint_fast64_t hb_ns;  /* last heartbeat generation time, 0 = none yet */
    atomic_bool hb_ready;
    atomic_bool retired;         /* abandoned by the watchdog */
    atomic_bool done;            /* the thread function is about to return */
    uint64_t attempted, sent, bp_drop, overruns, non_ok;
    struct oc_reader_backend be;
};

struct hub_src {
    uint32_t inst, gen;
    struct oc_seq seq;
    uint64_t st_ok, st_other, check_fail, origin_bad, cb_samples, rejected_retired, invalid;
    bool have_first, have_valid;
    struct oc_lathist lat;
    uint64_t lat_iv, first_rx_ns, last_rx_ns;
};

static struct cfg C;
static struct oc_bq Q;
static uint64_t SESSION;
static atomic_bool STOP;
static atomic_uint_fast32_t AUTH[OC_SOURCE_DISTANCE + 1];   /* current authorized instance */
static pthread_mutex_t OUT_MU = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t WD_MU = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t WD_CV;                                 /* CLOCK_MONOTONIC; worker exits */

static uint64_t now_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        abort();                 /* cannot timestamp: no measurement is possible */
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void ts_of(uint64_t ns, struct timespec *ts)
{
    ts->tv_sec = (time_t)(ns / 1000000000ull);
    ts->tv_nsec = (long)(ns % 1000000000ull);
}

/* One line, one write(2) under a mutex (lines never interleave). */
[[gnu::format(printf, 1, 2)]] static void emit(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n > sizeof buf - 2)
        n = (int)(sizeof buf - 2);
    buf[n++] = '\n';
    pthread_mutex_lock(&OUT_MU);
    for (int off = 0; off < n;) {
        ssize_t w = write(STDOUT_FILENO, buf + off, (size_t)(n - off));
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0)
            break;
        off += (int)w;
    }
    pthread_mutex_unlock(&OUT_MU);
}

static const char *src_name(unsigned s)
{
    return s == OC_SOURCE_LIGHT ? "light" : s == OC_SOURCE_DISTANCE ? "distance" : "?";
}

static unsigned ring_of(uint8_t source)
{
    return source == OC_SOURCE_LIGHT ? 0u : 1u;
}

/* ============================== worker ============================== */

static void worker_counters(const struct worker *w, const char *tag, int exit_code)
{
    const uint32_t next_seq = oc_reader_backend_next_seq(&w->be);
    if (exit_code < 0)
        emit("%s role=%s origin=SIMULATED inst=%u up=1 attempted=%" PRIu64 " sent=%" PRIu64
             " unsent_disc=0 bp_drop=%" PRIu64 " send_fail=0 overruns=%" PRIu64 " non_ok=%" PRIu64
             " next_seq=%u arch=thread",
             tag, src_name(w->source), w->instance, w->attempted, w->sent, w->bp_drop, w->overruns,
             w->non_ok, next_seq);
    else
        emit("%s role=%s origin=SIMULATED inst=%u up=1 attempted=%" PRIu64 " sent=%" PRIu64
             " unsent_disc=0 bp_drop=%" PRIu64 " send_fail=0 overruns=%" PRIu64 " non_ok=%" PRIu64
             " next_seq=%u exit=%d arch=thread",
             tag, src_name(w->source), w->instance, w->attempted, w->sent, w->bp_drop, w->overruns,
             w->non_ok, next_seq, exit_code);
}

/* The scheduled fault for this source that is due now, consumed exactly once. */
static struct fault *due_fault(uint8_t source, uint64_t t)
{
    for (unsigned k = 0; k < C.nfaults; k++) {
        struct fault *f = &C.faults[k];
        if (f->source == source && t >= f->at_ns && !atomic_load(&f->used)) {
            bool expect = false;
            if (atomic_compare_exchange_strong(&f->used, &expect, true))
                return f;
        }
    }
    return nullptr;
}

static void sleep_until(uint64_t abs_ns)
{
    struct timespec ts;
    ts_of(abs_ns, &ts);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
}

static void finish_worker(struct worker *w)
{
    oc_reader_backend_close(&w->be);
    pthread_mutex_lock(&WD_MU);
    atomic_store(&w->done, true);
    pthread_cond_signal(&WD_CV);
    pthread_mutex_unlock(&WD_MU);
}

static void *worker_main(void *arg)
{
    struct worker *w = arg;
    const uint64_t period = C.period_ms[w->source] * MS_NS, hbp = C.heartbeat_ms * MS_NS,
                   statp = C.stat_ms * MS_NS;
    struct oc_role_opts o;
    memset(&o, 0, sizeof o);
    o.role = w->source == OC_SOURCE_LIGHT ? OC_ROLE_LIGHT : OC_ROLE_DISTANCE;
    o.input = OC_INPUT_SIM;
    o.simulate = true;
    struct oc_clock clk;
    oc_clock_system(&clk);
    int exit_code = 0;
    if (oc_reader_backend_open(&w->be, &o, &clk) != 0) {
        emit("BEV ev=WORKER_ERROR src=%s inst=%u what=backend_open t_ns=%" PRIu64, src_name(w->source),
             w->instance, now_ns());
        finish_worker(w);
        return nullptr;
    }
    uint64_t t = now_ns();
    uint64_t next_tick = t + period, next_hb = t, next_stat = t + statp;
    bool connected = false;
    while (!atomic_load(&STOP) && !atomic_load(&w->retired)) {
        uint64_t wake = next_tick < next_hb ? next_tick : next_hb;
        if (next_stat < wake)
            wake = next_stat;
        sleep_until(wake);
        t = now_ns();
        struct fault *f = due_fault(w->source, t);
        if (f != nullptr) {
            const char *k = f->kind == F_EXIT ? "exit" : f->kind == F_HANG ? "hang" : "crash";
            emit("BEV ev=FAULT kind=%s src=%s inst=%u t_ns=%" PRIu64, k, src_name(w->source), w->instance, t);
            if (f->kind == F_CRASH)
                (void)kill(getpid(), SIGKILL);       /* process-fatal: no thread survives it */
            if (f->kind == F_EXIT) {
                exit_code = 3;                        /* an ordinary, contained thread error */
                break;
            }
            while (!atomic_load(&STOP))               /* F_HANG: stall without heartbeats */
                sleep_until(now_ns() + 100 * MS_NS);
            break;
        }
        if (t >= next_tick) {
            const uint64_t late = t - next_tick;     /* the reader's skipped-tick rule */
            if (late >= period) {
                w->overruns += late / period;
                next_tick += (late / period) * period;
            }
            next_tick += period;
            struct oc_bq_item it;
            int io = 0;
            if (oc_reader_backend_acquire(&w->be, &it.s, &io) != 0) {
                emit("BEV ev=WORKER_ERROR src=%s inst=%u what=clock t_ns=%" PRIu64, src_name(w->source),
                     w->instance, t);
                exit_code = 3;
                break;
            }
            w->attempted++;
            if (it.s.status != OC_ST_OK)
                w->non_ok++;
            if (atomic_load(&w->retired))
                break;
            it.instance = w->instance;
            const int prc = oc_bq_push(&Q, ring_of(w->source), &it);
            if (prc == 0) {
                w->sent++;
                connected = true;
            } else if (prc == -EAGAIN) {
                w->bp_drop++;
            }
        }
        if (t >= next_hb) {
            next_hb += hbp;
            atomic_store(&w->hb_ready, connected);
            atomic_store(&w->hb_ns, t);
        }
        if (t >= next_stat) {
            next_stat += statp;
            worker_counters(w, "STAT", -1);
        }
    }
    if (atomic_load(&w->retired))
        emit("BEV ev=ABANDONED_RETURN src=%s inst=%u t_ns=%" PRIu64, src_name(w->source), w->instance, now_ns());
    else
        worker_counters(w, "SUMMARY", exit_code);
    finish_worker(w);
    return nullptr;
}

/* =============================== hub =============================== */

static struct hub_src H[OC_SOURCE_DISTANCE + 1];

static void pct_str(const struct oc_lathist *l, uint64_t num, uint64_t den, char *out, size_t cap)
{
    uint64_t v = 0;
    const int rc = oc_lathist_quantile_us(l, num, den, &v);
    if (rc == 0)
        snprintf(out, cap, "%" PRIu64, v);
    else
        snprintf(out, cap, "%s", rc == -ERANGE ? "over" : "-");
}

/* The multiprocess hub's SAMPLAT/SAMPLATB format (oc_role_hub.c lat_flush), hub_inst=1. */
static void lat_flush(unsigned src, const char *why)
{
    struct hub_src *a = &H[src];
    if (a->lat.n == 0)
        return;
    char b[340];
    unsigned parts = 0;
    for (unsigned pos = 0; pos < OC_LATHIST_BUCKETS;) {
        if (oc_lathist_format_sparse(&a->lat, &pos, b, sizeof b) < 0)
            break;
        if (b[0] != '\0')
            parts++;
    }
    a->lat_iv++;
    char p50[24], p95[24], p99[24];
    pct_str(&a->lat, 50, 100, p50, sizeof p50);
    pct_str(&a->lat, 95, 100, p95, sizeof p95);
    pct_str(&a->lat, 99, 100, p99, sizeof p99);
    const bool ranked = a->lat.n > a->lat.neg;
    emit("SAMPLAT src=%s inst=%u gen=%u iv=%" PRIu64 " why=%s first_rx_us=%" PRIu64 " last_rx_us=%" PRIu64
         " n=%" PRIu64 " neg=%" PRIu64 " over=%" PRIu64 " min_us=%" PRIu64 " p50_us=%s p95_us=%s p99_us=%s"
         " max_us=%" PRIu64 " sum_us=%" PRIu64 " parts=%u hub_inst=1",
         src_name(src), a->inst, a->gen, a->lat_iv, why, a->first_rx_ns / 1000u, a->last_rx_ns / 1000u, a->lat.n,
         a->lat.neg, a->lat.over, ranked ? a->lat.min_us : 0, p50, p95, p99, a->lat.max_us, a->lat.sum_us, parts);
    unsigned k = 0;
    for (unsigned pos = 0; pos < OC_LATHIST_BUCKETS;) {
        if (oc_lathist_format_sparse(&a->lat, &pos, b, sizeof b) < 0 || b[0] == '\0')
            break;
        emit("SAMPLATB src=%s inst=%u gen=%u iv=%" PRIu64 " hub_inst=1 part=%u/%u b=%s", src_name(src), a->inst,
             a->gen, a->lat_iv, ++k, parts, b);
    }
    oc_lathist_reset(&a->lat);
}

static void src_line(unsigned src)
{
    const struct hub_src *a = &H[src];
    if (a->inst == 0)
        return;
    emit("SRC src=%s inst=%u gen=%u accepted=%" PRIu64 " lost=%" PRIu64 " unobs=%" PRIu64 " dup=%" PRIu64
         " regr=%" PRIu64 " ts_back=%" PRIu64 " st_ok=%" PRIu64 " st_other=%" PRIu64 " cb_samples=%" PRIu64
         " check_fail=%" PRIu64 " origin_bad=%" PRIu64 " invalid=%" PRIu64 " rejected_retired=%" PRIu64
         " hub_inst=1 arch=thread",
         src_name(src), a->inst, a->gen, a->seq.accepted, a->seq.lost, a->seq.unobserved_prefix,
         a->seq.duplicates, a->seq.regressions, a->seq.ts_backwards, a->st_ok, a->st_other, a->cb_samples,
         a->check_fail, a->origin_bad, a->invalid, a->rejected_retired);
}

static void hub_sample(const struct oc_bq_item *it, uint64_t rx)
{
    const struct oc_sample *s = &it->s;
    const unsigned src = s->source;
    if (src < OC_SOURCE_LIGHT || src > OC_SOURCE_DISTANCE || oc_sample_validate(s) != 0) {
        if (src >= OC_SOURCE_LIGHT && src <= OC_SOURCE_DISTANCE)
            H[src].invalid++;
        return;
    }
    struct hub_src *a = &H[src];
    if (it->instance != atomic_load(&AUTH[src])) {
        a->rejected_retired++;                /* an abandoned instance (like an unauthorized peer) */
        return;
    }
    if (it->instance != a->inst) {            /* a new instance: reset like the hub's generation */
        lat_flush(src, "identity");
        src_line(src);
        a->inst = it->instance;
        a->gen++;
        oc_seq_reset(&a->seq);
        a->have_first = a->have_valid = false;
    }
    const struct oc_seq_result r = oc_seq_observe(&a->seq, s->seq, s->t_mono_ns);
    if (r.verdict == OC_SEQ_DUPLICATE || r.verdict == OC_SEQ_REGRESSION)
        return;
    a->cb_samples++;
    if (a->lat.n == 0)
        a->first_rx_ns = rx;
    a->last_rx_ns = rx;
    oc_lathist_add_ns(&a->lat, s->t_mono_ns, rx);
    bool bad = s->origin != OC_ORIGIN_SIMULATED;
    if (bad)
        a->origin_bad++;
    if (s->t_mono_ns > rx || rx - s->t_mono_ns > OC_HUB_ROLE_MAX_SAMPLE_AGE_NS)
        bad = true;
    if (bad)
        a->check_fail++;
    if (s->status == OC_ST_OK)
        a->st_ok++;
    else
        a->st_other++;
    if (!a->have_first) {
        a->have_first = true;
        emit("BEV ev=FIRST_SAMPLE src=%s inst=%u t_ns=%" PRIu64, src_name(src), a->inst, rx);
    }
    if (!a->have_valid && s->status == OC_ST_OK && !bad) {
        a->have_valid = true;
        emit("BEV ev=SOURCE_VALID src=%s inst=%u t_ns=%" PRIu64, src_name(src), a->inst, rx);
    }
}

static void *hub_main(void *arg)
{
    (void)arg;
    const uint64_t statp = C.stat_ms * MS_NS;
    uint64_t next_stat = now_ns() + statp;
    for (;;) {
        struct oc_bq_item it;
        unsigned ring = 0;
        const int rc = oc_bq_pop(&Q, &it, &ring, next_stat);
        const uint64_t rx = now_ns();
        if (rc == 1)
            hub_sample(&it, rx);
        if (rx >= next_stat || rc < 0) {
            next_stat += statp;
            for (unsigned s = OC_SOURCE_LIGHT; s <= OC_SOURCE_DISTANCE; s++) {
                lat_flush(s, rc < 0 ? "exit" : "stat");
                src_line(s);
            }
            for (unsigned i = 0; i < OC_BQ_RINGS; i++) {
                struct oc_bq_stats st;
                if (oc_bq_stats(&Q, i, &st) == 0)
                    emit("BQ ring=%s pushed=%" PRIu64 " dropped=%" PRIu64 " popped=%" PRIu64 " len=%u high=%u",
                         i == 0 ? "light" : "distance", st.pushed, st.dropped, st.popped, st.len, st.high_water);
            }
        }
        if (rc < 0)
            break;
    }
    return nullptr;
}

/* ============================= watchdog ============================= */

struct slot {
    struct oc_rec rec;
    struct worker *cur;
    uint64_t seen_hb;
};

static struct slot S[OC_SOURCE_DISTANCE + 1];
static struct worker *ABANDONED[MAX_ABANDONED];
static unsigned NABANDONED;
static uint32_t NEXT_INST;
static unsigned JOIN_TIMEOUTS;

static int join_bounded(struct worker *w)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)    /* pthread_timedjoin_np uses CLOCK_REALTIME */
        return -errno;
    ts.tv_sec += JOIN_TIMEOUT_MS / 1000u;
    const int rc = pthread_timedjoin_np(w->th, nullptr, &ts);
    if (rc != 0) {
        JOIN_TIMEOUTS++;
        emit("BEV ev=JOIN_TIMEOUT src=%s inst=%u rc=%d", src_name(w->source), w->instance, rc);
        return -rc;                                 /* left running; process exit ends it */
    }
    free(w);
    return 0;
}

static void handle(unsigned src, struct oc_rec_result r, uint64_t t);

static void spawn_worker(unsigned src, uint64_t t)
{
    struct worker *w = calloc(1, sizeof *w);
    const uint32_t inst = ++NEXT_INST;
    if (w != nullptr) {
        w->source = (uint8_t)src;
        w->instance = inst;
        w->pseudo_pid = PID_BASE + (pid_t)inst;
        atomic_store(&AUTH[src], inst);
    }
    const int rc = w != nullptr ? pthread_create(&w->th, nullptr, worker_main, w) : ENOMEM;
    if (rc != 0) {
        free(w);
        emit("BEV ev=SPAWN_FAILED src=%s rc=%d t_ns=%" PRIu64, src_name(src), rc, t);
        handle(src, oc_rec_spawn_failed(&S[src].rec, t, -1), t);
        return;
    }
    S[src].cur = w;
    S[src].seen_hb = 0;
    emit("BEV ev=SPAWN src=%s inst=%u t_ns=%" PRIu64, src_name(src), inst, t);
    handle(src, oc_rec_spawned(&S[src].rec, t, w->pseudo_pid, inst), t);
}

static void handle(unsigned src, struct oc_rec_result r, uint64_t t)
{
    if (r.changed)
        emit("BEV ev=REC src=%s from=%s to=%s reason=%s counted=%d fails=%u delay_ms=%" PRIu64 " t_ns=%" PRIu64,
             src_name(src), oc_rec_state_name(r.from), oc_rec_state_name(r.to), oc_rec_reason_name(r.reason),
             r.counted ? 1 : 0, r.fails_in_window, r.next_delay_ms, t);
    if (r.counted && S[src].cur != nullptr)
        emit("BEV ev=DETECT src=%s inst=%u reason=%s t_ns=%" PRIu64, src_name(src), S[src].cur->instance,
             oc_rec_reason_name(r.reason), t);
    if (r.act == OC_REC_ACT_SPAWN) {
        spawn_worker(src, t);
    } else if (r.act == OC_REC_ACT_KILL && S[src].cur != nullptr) {
        struct worker *w = S[src].cur;              /* cannot kill a thread: abandon it */
        atomic_store(&w->retired, true);
        atomic_store(&AUTH[src], 0);
        S[src].cur = nullptr;
        if (NABANDONED < MAX_ABANDONED)
            ABANDONED[NABANDONED++] = w;
        else
            /* Bounded bookkeeping; leaks w (reported). A detached thread is never
             * joined, so if it were still inside oc_bq_push at shutdown it could
             * race oc_bq_destroy (review F6). Unreachable with the injected faults
             * (a hung worker never pushes and only 16 hangs fit a run); a real
             * design would have to keep the queue alive past such threads. */
            (void)pthread_detach(w->th);
        emit("BEV ev=ABANDON src=%s inst=%u abandoned=%u t_ns=%" PRIu64, src_name(src), w->instance, NABANDONED, t);
        handle(src, oc_rec_exited(&S[src].rec, t, w->pseudo_pid), t);
    }
}

static void watchdog_round(uint64_t t)
{
    for (unsigned src = OC_SOURCE_LIGHT; src <= OC_SOURCE_DISTANCE; src++) {
        struct slot *sl = &S[src];
        struct worker *w = sl->cur;
        if (w != nullptr && atomic_load(&w->done)) {   /* a contained thread exit */
            /* reported while still current (DETECT names it); exited never returns SPAWN */
            handle(src, oc_rec_exited(&sl->rec, t, w->pseudo_pid), t);
            sl->cur = nullptr;
            (void)join_bounded(w);
            continue;
        }
        if (w != nullptr) {
            const uint64_t hb = atomic_load(&w->hb_ns);
            if (hb != 0 && hb != sl->seen_hb) {
                sl->seen_hb = hb;
                handle(src, oc_rec_heartbeat_at(&sl->rec, t, hb, w->instance, atomic_load(&w->hb_ready)), t);
            }
        }
        handle(src, oc_rec_tick(&sl->rec, t), t);
    }
}

static int parse_u64(const char *s, uint64_t lo, uint64_t hi, uint64_t *out)
{
    char *end = nullptr;
    errno = 0;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || s[0] == '-' || v < lo || v > hi)
        return -EINVAL;
    *out = v;
    return 0;
}

static int parse_fault(const char *arg, struct fault *f)
{
    char buf[64];
    if (strlen(arg) >= sizeof buf)
        return -EINVAL;
    strcpy(buf, arg);
    char *src = strtok(buf, ":"), *kind = strtok(nullptr, ":"), *at = strtok(nullptr, ":");
    uint64_t ms = 0;
    if (src == nullptr || kind == nullptr || at == nullptr || strtok(nullptr, ":") != nullptr ||
        parse_u64(at, 0, 86400000, &ms) != 0)
        return -EINVAL;
    f->source = strcmp(src, "light") == 0 ? OC_SOURCE_LIGHT : strcmp(src, "distance") == 0 ? OC_SOURCE_DISTANCE : 0;
    f->kind = strcmp(kind, "exit") == 0 ? F_EXIT : strcmp(kind, "hang") == 0 ? F_HANG
              : strcmp(kind, "crash") == 0 ? F_CRASH : 0;
    if (f->source == 0 || f->kind == 0)
        return -EINVAL;
    f->at_ns = ms * MS_NS;                          /* relative until main adds the start time */
    atomic_init(&f->used, false);
    return 0;
}

static int parse_args(int argc, char **argv)
{
    C.duration_ms = 0;
    C.stat_ms = 1000;
    C.heartbeat_ms = 1000;
    C.queue_cap = 256;
    C.period_ms[OC_SOURCE_LIGHT] = 20;              /* the readers' SIM defaults (oc_role.c) */
    C.period_ms[OC_SOURCE_DISTANCE] = 50;
    for (int i = 1; i < argc; i++) {
        const char *k = argv[i], *v = i + 1 < argc ? argv[i + 1] : nullptr;
        uint64_t x = 0;
        if (v == nullptr)
            return -EINVAL;
        i++;
        if (strcmp(k, "--duration-ms") == 0 && parse_u64(v, 1, 86400000, &x) == 0)
            C.duration_ms = x;
        else if (strcmp(k, "--stat-ms") == 0 && parse_u64(v, 100, 60000, &x) == 0)
            C.stat_ms = x;
        else if (strcmp(k, "--heartbeat-ms") == 0 && parse_u64(v, 100, 10000, &x) == 0)
            C.heartbeat_ms = x;
        else if (strcmp(k, "--queue-cap") == 0 && parse_u64(v, 1, OC_BQ_MAX_CAP, &x) == 0)
            C.queue_cap = (uint32_t)x;
        else if (strcmp(k, "--light-period-ms") == 0 && parse_u64(v, 1, 10000, &x) == 0)
            C.period_ms[OC_SOURCE_LIGHT] = x;
        else if (strcmp(k, "--distance-period-ms") == 0 && parse_u64(v, 1, 10000, &x) == 0)
            C.period_ms[OC_SOURCE_DISTANCE] = x;
        else if (strcmp(k, "--fault") == 0 && C.nfaults < MAX_FAULTS && parse_fault(v, &C.faults[C.nfaults]) == 0)
            C.nfaults++;
        else
            return -EINVAL;
    }
    return C.duration_ms > 0 ? 0 : -EINVAL;
}

int main(int argc, char **argv)
{
    if (parse_args(argc, argv) != 0) {
        fprintf(stderr, "usage: oc_baseline --duration-ms N [--stat-ms 100..60000] [--heartbeat-ms N] "
                        "[--queue-cap 1..%u] [--light-period-ms N] [--distance-period-ms N] "
                        "[--fault light|distance:exit|hang|crash:AT_MS]...\n", OC_BQ_MAX_CAP);
        return 2;
    }
    sigset_t set;                                   /* every thread inherits the blocked set */
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    if (pthread_sigmask(SIG_BLOCK, &set, nullptr) != 0)
        return 3;
    if (getrandom(&SESSION, sizeof SESSION, 0) != (ssize_t)sizeof SESSION || SESSION == 0)
        return 3;
    pthread_condattr_t ca;
    if (pthread_condattr_init(&ca) != 0 || pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) != 0 ||
        pthread_cond_init(&WD_CV, &ca) != 0)
        return 3;
    (void)pthread_condattr_destroy(&ca);
    if (oc_bq_init(&Q, C.queue_cap) != 0)
        return 3;
    const uint64_t t0 = now_ns(), end = t0 + C.duration_ms * MS_NS;
    for (unsigned k = 0; k < C.nfaults; k++)
        C.faults[k].at_ns += t0;
    emit("READY role=baseline arch=thread origin=SIMULATED pid=%d session=%016" PRIx64 " t_ns=%" PRIu64
         " queue_cap=%u stat_ms=%" PRIu64 " heartbeat_ms=%" PRIu64,
         (int)getpid(), SESSION, t0, C.queue_cap, C.stat_ms, C.heartbeat_ms);
    pthread_t hub;
    if (pthread_create(&hub, nullptr, hub_main, nullptr) != 0)
        return 3;
    struct oc_rec_cfg rc_cfg;
    memset(&rc_cfg, 0, sizeof rc_cfg);              /* the supervisor's defaults */
    rc_cfg.heartbeat_ms = (uint32_t)C.heartbeat_ms;
    for (unsigned src = OC_SOURCE_LIGHT; src <= OC_SOURCE_DISTANCE; src++) {
        oc_rec_init(&S[src].rec, &rc_cfg);
        handle(src, oc_rec_start(&S[src].rec, t0), t0);
        handle(src, oc_rec_tick(&S[src].rec, t0), t0);
    }
    const char *why = "duration";
    for (;;) {
        const uint64_t t = now_ns();
        const struct timespec zero = {0, 0};
        if (sigtimedwait(&set, nullptr, &zero) > 0) {
            why = "signal";
            break;
        }
        if (t >= end)
            break;
        watchdog_round(t);
        uint64_t wake = t + WATCHDOG_POLL_MS * MS_NS;
        for (unsigned src = OC_SOURCE_LIGHT; src <= OC_SOURCE_DISTANCE; src++) {
            const uint64_t d = oc_rec_next_deadline(&S[src].rec);
            if (d < wake)
                wake = d > t ? d : t + 1;
        }
        if (end < wake)
            wake = end;
        struct timespec ts;
        ts_of(wake, &ts);
        pthread_mutex_lock(&WD_MU);
        (void)pthread_cond_timedwait(&WD_CV, &WD_MU, &ts);   /* woken early by a worker exit */
        pthread_mutex_unlock(&WD_MU);
    }
    const uint64_t ts_stop = now_ns();
    emit("BEV ev=STOPPING why=%s t_ns=%" PRIu64, why, ts_stop);
    atomic_store(&STOP, true);
    unsigned joined = 0;
    for (unsigned src = OC_SOURCE_LIGHT; src <= OC_SOURCE_DISTANCE; src++) {
        (void)oc_rec_stop(&S[src].rec, ts_stop);
        if (S[src].cur != nullptr && join_bounded(S[src].cur) == 0)
            joined++;
        S[src].cur = nullptr;
    }
    for (unsigned k = 0; k < NABANDONED; k++)
        if (join_bounded(ABANDONED[k]) == 0)
            joined++;
    oc_bq_close(&Q);
    (void)pthread_join(hub, nullptr);
    oc_bq_destroy(&Q);
    emit("BEV ev=STOP clean=%d joined=%u abandoned=%u join_timeouts=%u t_ns=%" PRIu64, JOIN_TIMEOUTS == 0, joined,
         NABANDONED, JOIN_TIMEOUTS, now_ns());
    (void)pthread_cond_destroy(&WD_CV);
    return JOIN_TIMEOUTS == 0 ? 0 : 3;
}

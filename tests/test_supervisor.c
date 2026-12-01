/* test_supervisor: `openchair --role supervisor` end to end (S4 slices 4C/4D).
 *
 * Each scenario runs a real supervisor process (fork/exec) whose stdout and
 * stderr go to files in a private temporary directory, and inspects its
 * fallback log and stdout. The happy paths use the real hub and readers; the
 * failure paths use tests/ctl_fake_child (--test-child-exe), which misbehaves
 * for one role and execs the real openchair for the others. Everything is
 * SIMULATED except the LIVE-wiring scenario, which runs on a host without
 * sensors and only shows that the failure is reported honestly. Nothing here
 * is hardware evidence. */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "oc_role_supervisor.h"

#ifndef OPENCHAIR_BIN
#error "OPENCHAIR_BIN must be defined"
#endif
#ifndef FAKE_CHILD_BIN
#error "FAKE_CHILD_BIN must be defined"
#endif

static int failures;
static unsigned g_scale = 1;
static bool g_valgrind;
static char g_root[64];
static char g_abs_bin[4096], g_abs_fake[4096];

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

#define RUN(test)                          \
    do {                                   \
        fprintf(stderr, "== %s\n", #test); \
        test();                            \
    } while (0)

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void nap(int ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

/* ---- one supervisor run ---- */

struct run {
    char dir[128], rt[160], log[160], cap[160], out[160], err[160], flog[200];
    pid_t pid;
    bool reaped;
    int status;
    char *text;                          /* last read of a file (owned) */
};

static char *slurp(const char *path)
{
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return strdup("");
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)(n > 0 ? n : 0) + 1);
    if (b == NULL) {
        fclose(f);
        return strdup("");
    }
    size_t got = fread(b, 1, (size_t)(n > 0 ? n : 0), f);
    b[got] = '\0';
    fclose(f);
    return b;
}

static int count_sub(const char *hay, const char *needle)
{
    int c = 0;
    for (const char *p = hay; (p = strstr(p, needle)) != NULL; p += strlen(needle))
        c++;
    return c;
}

/* Byte offset of the first line containing all of a, b (b may be NULL), or -1. */
static long line_with(const char *text, const char *a, const char *b)
{
    const char *p = text;
    while (*p != '\0') {
        const char *e = strchr(p, '\n');
        size_t len = e != NULL ? (size_t)(e - p) : strlen(p);
        char line[1024];
        size_t l = len < sizeof line - 1 ? len : sizeof line - 1;
        memcpy(line, p, l);
        line[l] = '\0';
        if (strstr(line, a) != NULL && (b == NULL || strstr(line, b) != NULL))
            return (long)(p - text);
        if (e == NULL)
            break;
        p = e + 1;
    }
    return -1;
}

static bool flog_has(struct run *r, const char *a, const char *b)
{
    char *t = slurp(r->flog);
    bool ok = line_with(t, a, b) >= 0;
    free(t);
    return ok;
}

static bool out_has(struct run *r, const char *a, const char *b)
{
    char *t = slurp(r->out);
    bool ok = line_with(t, a, b) >= 0;
    free(t);
    return ok;
}

static bool sup_exited(struct run *r)
{
    if (!r->reaped && waitpid(r->pid, &r->status, WNOHANG) == r->pid)
        r->reaped = true;
    return r->reaped;
}

#define WAIT_FOR(cond, ms)                                              \
    do {                                                                \
        uint64_t end_ = mono_ms() + (uint64_t)(ms) * g_scale;           \
        bool ok_ = false;                                               \
        while (!(ok_ = (cond)) && mono_ms() < end_)                     \
            nap(50);                                                    \
        if (!ok_) {                                                     \
            fprintf(stderr, "FAIL %s:%d: wait for %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                 \
        }                                                               \
    } while (0)

static int g_run_no;

static bool start(struct run *r, const char *fake_mode, const char *const *extra)
{
    memset(r, 0, sizeof *r);
    snprintf(r->dir, sizeof r->dir, "%s/run%d", g_root, ++g_run_no);
    snprintf(r->rt, sizeof r->rt, "%s/rt", r->dir);
    snprintf(r->log, sizeof r->log, "%s/log", r->dir);
    snprintf(r->cap, sizeof r->cap, "%s/cap", r->dir);
    snprintf(r->out, sizeof r->out, "%s/out.txt", r->dir);
    snprintf(r->err, sizeof r->err, "%s/err.txt", r->dir);
    snprintf(r->flog, sizeof r->flog, "%s/fallback.log", r->log);
    if (mkdir(r->dir, 0700) != 0 || mkdir(r->rt, 0700) != 0 || mkdir(r->log, 0700) != 0 ||
        mkdir(r->cap, 0700) != 0) {
        perror("mkdir");
        failures++;
        return false;
    }
    const char *av[48] = {"openchair", "--role", "supervisor", "--input", "sim", "--runtime-dir", r->rt,
                          "--log-dir", r->log, "--heartbeat-ms", "200", "--hb-log-ms", "2000"};
    int n = 13;
    if (fake_mode != NULL) {
        av[n++] = "--test-child-exe";
        av[n++] = g_abs_fake;
    }
    for (int i = 0; extra != NULL && extra[i] != NULL && n < 46; i++)
        av[n++] = strcmp(extra[i], "@CAP") == 0 ? r->cap : extra[i];
    av[n] = NULL;
    r->pid = fork();
    if (r->pid == 0) {
        int o = open(r->out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        int e = open(r->err, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (o < 0 || e < 0 || dup2(o, 1) != 1 || dup2(e, 2) != 2)
            _exit(126);
        if (fake_mode != NULL) {
            setenv("OC_FAKE_MODE", fake_mode, 1);
            setenv("OC_FAKE_REAL", g_abs_bin, 1);
        }
        execv(g_abs_bin, (char *const *)av);
        _exit(127);
    }
    return r->pid > 0;
}

static void stop_and_reap(struct run *r, int ms)
{
    if (!sup_exited(r)) {
        kill(r->pid, SIGTERM);
        WAIT_FOR(sup_exited(r), ms);
    }
    if (!sup_exited(r)) {
        kill(r->pid, SIGKILL);
        waitpid(r->pid, &r->status, 0);
        r->reaped = true;
        fprintf(stderr, "FAIL supervisor %d had to be SIGKILLed\n", (int)r->pid);
        failures++;
    }
}

static bool exited_with(const struct run *r, int code)
{
    return r->reaped && WIFEXITED(r->status) && WEXITSTATUS(r->status) == code;
}

static void dump(struct run *r)
{
    char *t = slurp(r->flog);
    fprintf(stderr, "---- fallback.log (%s)\n%s---- end\n", r->dir, t);
    free(t);
    t = slurp(r->err);
    fprintf(stderr, "---- stderr\n%s---- end\n", t);
    free(t);
}

/* "pid=<n>" value from the first line containing a and b, or -1. */
static pid_t pid_on(struct run *r, const char *a, const char *b)
{
    char *t = slurp(r->flog);
    long off = line_with(t, a, b);
    pid_t pid = -1;
    if (off >= 0) {
        const char *p = strstr(t + off, " pid=");
        if (p != NULL)
            pid = (pid_t)atoi(p + 5);
    }
    free(t);
    return pid;
}

static bool cmdline_has(pid_t pid, const char *needle)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/cmdline", (int)pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;
    char buf[4096];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0)
        return false;
    for (ssize_t i = 0; i < n; i++)
        if (buf[i] == '\0')
            buf[i] = ' ';
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

static int fd_count(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/fd", (int)pid);
    DIR *d = opendir(path);
    if (d == NULL)
        return -1;
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL)
        n += e->d_name[0] != '.';
    closedir(d);
    return n;
}

static long cpu_ticks(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%d/stat", (int)pid);
    int fd = open(path, O_RDONLY);      /* procfs reports size 0: read, do not stat */
    if (fd < 0)
        return -1;
    char t[1024];
    ssize_t n = read(fd, t, sizeof t - 1);
    close(fd);
    if (n <= 0)
        return -1;
    t[n] = '\0';
    const char *p = strrchr(t, ')');
    long ut = -1, st = -1;
    if (p != NULL)
        sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %ld %ld", &ut, &st);
    return ut < 0 ? -1 : ut + st;
}

static bool gone(pid_t pid)
{
    return pid > 0 && kill(pid, 0) != 0 && errno == ESRCH;
}

/* ---- scenarios ---- */

/* The supervised SIMULATED pipeline: authorization order, both streams into
 * the hub and the real oc_store (capture read-back PASS), no test-only
 * authorization flags, identity in every line, no per-heartbeat logging, an
 * idle supervisor that does not spin, and teardown by control EOF. */
static void e_supervised_pipeline(void)
{
    struct run r;
    const char *ex[] = {"--capture-dir", "@CAP", "--capture-ms", "1000", NULL};
    if (!start(&r, NULL, ex))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(out_has(&r, "CAPRESULT verdict=PASS", NULL), 15000);
    char *f = slurp(r.flog);
    /* Order: instances allocated, hub spawned and ready, each reader authorized
     * and acknowledged BEFORE it is spawned, pipeline and sensor evidence. */
    long inst = line_with(f, "ev=INSTANCES", NULL), sh = line_with(f, "ev=SPAWN ", "comp=hub");
    long rh = line_with(f, "ev=CHILD_READY", "comp=hub");
    long al = line_with(f, "ev=AUTH_ACK", "comp=light"), ad = line_with(f, "ev=AUTH_ACK", "comp=distance");
    long sl = line_with(f, "ev=SPAWN ", "comp=light"), sd = line_with(f, "ev=SPAWN ", "comp=distance");
    long pl = line_with(f, "ev=PIPELINE_UP", "comp=light"), pd = line_with(f, "ev=PIPELINE_UP", "comp=distance");
    long vl = line_with(f, "ev=SENSOR_VALID", "comp=light"), vd = line_with(f, "ev=SENSOR_VALID", "comp=distance");
    long done = line_with(f, "ev=STARTUP_COMPLETE", NULL);
    CHECK(inst >= 0 && sh > inst && rh > sh);
    CHECK(al > rh && sl > al && ad > rh && sd > ad);
    CHECK(pl > sl && pd > sd && vl > sl && vd > sd);
    CHECK(done > pl && done > pd);
    CHECK(line_with(f, "ev=AUTH_ACK", "result=APPLIED") >= 0);
    CHECK(line_with(f, "ev=PIPELINE_UP", "status=1") >= 0);
    /* Every line carries the same nonzero session. */
    const char *s1 = strstr(f, "sess=");
    char sess[24] = "";
    if (s1 != NULL)
        sscanf(s1 + 5, "%16s", sess);
    CHECK(strlen(sess) == 16 && strcmp(sess, "0000000000000000") != 0);
    char tag[32];
    snprintf(tag, sizeof tag, "sess=%s", sess);
    CHECK(count_sub(f, tag) == count_sub(f, "OCFL1 "));
    /* Distinct fresh instances; the hub was told by AUTHORIZE, not flags. */
    CHECK(line_with(f, "ev=INSTANCES", "light=1 distance=2 hub=3") >= 0);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(hub > 0 && lt > 0 && ds > 0);
    CHECK(cmdline_has(hub, "--supervised") && !cmdline_has(hub, "--unsupervised-test"));
    CHECK(!cmdline_has(hub, "--light-instance") && !cmdline_has(hub, "--distance-instance"));
    CHECK(cmdline_has(lt, "--instance 1") && cmdline_has(ds, "--instance 2"));
    CHECK(out_has(&r, "READY role=hub", "authz=SUPERVISOR"));
    char *o = slurp(r.out);
    CHECK(line_with(o, "CAPSRC src=light", NULL) >= 0 && line_with(o, "CAPSRC src=light", " ok=0 ") < 0);
    CHECK(line_with(o, "CAPSRC src=distance", NULL) >= 0 && line_with(o, "CAPSRC src=distance", " ok=0 ") < 0);
    CHECK(line_with(o, "CAPRB pass=reopen", NULL) >= 0);
    CHECK(line_with(o, "STORE_RECOVER dir=", NULL) >= 0);
    free(o);
    free(f);
    /* Idle supervision does not spin (skipped under Valgrind). */
    long c0 = cpu_ticks(r.pid);
    int fds_running = fd_count(r.pid);
    nap(3000);
    long c1 = cpu_ticks(r.pid);
    if (!g_valgrind) {
        CHECK(c0 >= 0 && c1 >= 0 && c1 - c0 < 50);
        fprintf(stderr, "  supervisor CPU over 3 s idle: %ld ticks; fds while running: %d\n", c1 - c0,
                fds_running);
    }
    /* Routine heartbeats are summarized, not logged one by one. */
    f = slurp(r.flog);
    int hb_lines = count_sub(f, "ev=HB_SUMMARY");
    CHECK(hb_lines >= 3 && hb_lines <= 3 * 6);
    CHECK(count_sub(f, "ev=HEARTBEAT") == 0);
    free(f);
    /* Teardown: SIGTERM -> control EOF -> every child exits 0 and is reaped. */
    uint64_t t0 = mono_ms();
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 10000);
    fprintf(stderr, "  teardown took %llu ms\n", (unsigned long long)(mono_ms() - t0));
    CHECK(exited_with(&r, 0));
    CHECK(gone(hub) && gone(lt) && gone(ds));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOPPING", "reason=SIGTERM"));
    CHECK(flog_has(&r, "ev=CHILD_EXIT", "comp=light") && flog_has(&r, "ev=CHILD_EXIT", "comp=hub"));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP", "hub=exit:0 light=exit:0 distance=exit:0 kill_pending=0"));
    CHECK(!flog_has(&r, "ev=CHILD_KILLED", NULL));
    CHECK(out_has(&r, "EVENT ev=CONTROL_STOP reason=CONTROL_EOF", NULL));      /* the hub saw EOF */
    CHECK(out_has(&r, "ev=control_stop CONTROL_EOF", NULL));                   /* a reader saw EOF */
    /* Readers are stopped first, so the hub reads their BYEs before it stops. */
    CHECK(out_has(&r, "EVENT ev=SOURCE_DOWN src=light", "reason=BYE"));
    CHECK(out_has(&r, "EVENT ev=SOURCE_DOWN src=distance", "reason=BYE"));
    {
        char *t = slurp(r.flog);
        long xl = line_with(t, "ev=CHILD_EXIT", "comp=light"), xh = line_with(t, "ev=CHILD_EXIT", "comp=hub");
        CHECK(xl >= 0 && xh > xl);
        free(t);
    }
    CHECK(out_has(&r, "SUMMARY role=supervisor exit=0 degraded=0 startup_complete=1", NULL));
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* A reader killed after startup: detected (CHILD_EXIT signal:9), DEGRADED, the
 * hub reports the source down, NO restart, its descriptor is released, and
 * the supervisor keeps running until asked to stop. */
static void e_reader_dies_no_restart(void)
{
    struct run r;
    if (!start(&r, NULL, NULL))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    int fds0 = fd_count(r.pid);
    CHECK(lt > 0 && kill(lt, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=CHILD_EXIT", "status=signal:9"), 5000);
    WAIT_FOR(flog_has(&r, "ev=DEGRADED", "reason=child_exit"), 2000);
    WAIT_FOR(flog_has(&r, "ev=SOURCE_DOWN", "comp=light"), 5000);
    nap(1000);
    char *f = slurp(r.flog);
    CHECK(count_sub(f, "ev=SPAWN ") == 3);                         /* no respawn */
    free(f);
    CHECK(!sup_exited(&r));
    if (!g_valgrind)
        CHECK(fd_count(r.pid) == fds0 - 1);                        /* its control fd is closed */
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 10000);
    CHECK(exited_with(&r, 0));
    CHECK(out_has(&r, "SUMMARY role=supervisor exit=0 degraded=1", NULL));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP", "light=signal:9"));
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* Startup failures: bounded, reported, everything launched is reaped, no
 * reader is spawned without a matching successful ACK. */
static void expect_startup_failure(const char *mode, const char *const *extra, const char *reason,
                                   int max_ms, int readers_spawned)
{
    struct run r;
    uint64_t t0 = mono_ms();
    if (!start(&r, mode, extra))
        return;
    WAIT_FOR(sup_exited(&r), max_ms);
    uint64_t dt = mono_ms() - t0;
    CHECK(exited_with(&r, 4));
    CHECK(flog_has(&r, "ev=STARTUP_FAILED", reason));
    CHECK(out_has(&r, "STARTUP_FAILED role=supervisor", reason));
    char *f = slurp(r.flog);
    int spawns = count_sub(f, "ev=SPAWN comp=light") + count_sub(f, "ev=SPAWN comp=distance");
    CHECK(spawns == readers_spawned);
    CHECK(count_sub(f, "ev=CHILD_EXIT") == count_sub(f, "ev=SPAWN "));   /* everything reaped */
    CHECK(line_with(f, "ev=SUPERVISOR_STOP", "kill_pending=0") >= 0);
    free(f);
    fprintf(stderr, "  %s: STARTUP_FAILED (%s) after %llu ms\n", mode != NULL ? mode : "-", reason,
            (unsigned long long)dt);
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

static void e_hub_never_acks(void)
{
    const char *ex[] = {"--ack-timeout-ms", "800", NULL};
    expect_startup_failure("hub_no_ack", ex, "reason=authorization_timeout", 8000, 0);
}

static void e_ack_with_wrong_auth_seq(void)
{
    const char *ex[] = {"--ack-timeout-ms", "800", NULL};
    expect_startup_failure("hub_bad_seq_ack", ex, "reason=authorization_timeout", 8000, 0);
    /* the unmatched ACKs were seen and ignored */
}

static void e_authorization_rejected(void)
{
    const char *ex[] = {"--ack-timeout-ms", "30000", NULL};
    expect_startup_failure("hub_reject", ex, "reason=authorization_rejected", 8000, 0);
}

static void e_hub_wrong_identity(void)
{
    const char *ex[] = {"--startup-timeout-ms", "800", NULL};
    expect_startup_failure("hub_wrong_session", ex, "reason=hub_not_ready", 8000, 0);
    expect_startup_failure("hub_wrong_pid", ex, "reason=hub_not_ready", 8000, 0);
}

static void e_reader_exits_during_startup(void)
{
    expect_startup_failure("light_exit", NULL, "reason=light_exited_during_startup", 10000, 2);
}

static void e_hub_dies_during_startup(void)
{
    expect_startup_failure("hub_exit_late", NULL, "reason=hub_exited_during_startup", 10000, 2);
}

static void e_child_exe_missing(void)
{
    struct run r;
    const char *ex[] = {"--test-child-exe", "/nonexistent/openchair-child", NULL};
    if (!start(&r, NULL, ex))
        return;
    WAIT_FOR(sup_exited(&r), 5000);
    CHECK(exited_with(&r, 4));
    CHECK(flog_has(&r, "ev=SPAWN_FAILED", "stage=EXEC errno=2"));
    CHECK(flog_has(&r, "ev=STARTUP_FAILED", "spawn_hub_failed"));
    stop_and_reap(&r, 1000);
}

/* SIGTERM while startup is still waiting: clean teardown, nothing left. */
static void e_sigterm_during_startup(void)
{
    struct run r;
    const char *ex[] = {"--ack-timeout-ms", "60000", NULL};
    if (!start(&r, "hub_no_ack", ex))
        return;
    WAIT_FOR(flog_has(&r, "ev=AUTHORIZE", NULL), 5000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 5000);
    CHECK(exited_with(&r, 0));
    CHECK(gone(hub));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP", "startup_complete=0"));
    CHECK(out_has(&r, "SUMMARY role=supervisor exit=0 degraded=0 startup_complete=0", NULL));
    stop_and_reap(&r, 1000);
}

/* A child that ignores control EOF (and SIGTERM): teardown falls back to
 * SIGKILL after --teardown-ms and still reaps it; bounded. */
static void e_teardown_sigkill_fallback(void)
{
    struct run r;
    const char *ex[] = {"--ack-timeout-ms", "60000", "--teardown-ms", "500", NULL};
    if (!start(&r, "hub_stubborn", ex))
        return;
    WAIT_FOR(flog_has(&r, "ev=AUTHORIZE", NULL), 5000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    uint64_t t0 = mono_ms();
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 5000);
    uint64_t dt = mono_ms() - t0;
    CHECK(exited_with(&r, 0));
    CHECK(flog_has(&r, "ev=CHILD_KILLED", "comp=hub"));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP", "hub=signal:9"));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP", "kill_pending=0"));
    CHECK(gone(hub));
    CHECK(dt >= 500 && dt < 500 + 1000 + 1500);
    fprintf(stderr, "  stubborn hub killed; teardown took %llu ms (teardown-ms 500)\n", (unsigned long long)dt);
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* Review finding (MAJOR): a RUNNING child that closes its control channel but
 * stays alive must be reported (DEGRADED reason=control_eof) and must not make
 * the supervisor spin; teardown still kills and reaps it. */
static void e_running_control_eof_no_spin(void)
{
    struct run r;
    const char *ex[] = {"--teardown-ms", "500", NULL};
    setenv("OC_FAKE_DETACH_MS", "2500", 1);
    bool ok = start(&r, "light_detach", ex);
    unsetenv("OC_FAKE_DETACH_MS");
    if (!ok)
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=CONTROL_EOF", "comp=light"), 8000);
    WAIT_FOR(flog_has(&r, "ev=DEGRADED", "reason=control_eof"), 3000);
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    CHECK(lt > 0 && !gone(lt));                                  /* still alive */
    long c0 = cpu_ticks(r.pid);
    nap(2000);
    long c1 = cpu_ticks(r.pid);
    if (!g_valgrind) {
        CHECK(c0 >= 0 && c1 >= 0 && c1 - c0 < 30);
        fprintf(stderr, "  supervisor CPU over 2 s with a detached live child: %ld ticks\n", c1 - c0);
    }
    char *f = slurp(r.flog);
    CHECK(count_sub(f, "reason=control_eof") == 1);              /* reported once */
    free(f);
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 5000);
    CHECK(exited_with(&r, 0));
    CHECK(flog_has(&r, "ev=CHILD_KILLED", "comp=light"));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP", "light=signal:9"));
    CHECK(gone(lt));
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* Malformed, oversized and zero-length datagrams, a stale-instance event and
 * an unsolicited ACK from the hub are counted and ignored; startup succeeds. */
static void e_noise_is_ignored(void)
{
    struct run r;
    if (!start(&r, "hub_noise", NULL))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    CHECK(flog_has(&r, "ev=STALE_INSTANCE_EVENT", "inst=999"));
    CHECK(flog_has(&r, "ev=ACK_UNMATCHED", "auth_seq=777"));
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 10000);
    CHECK(exited_with(&r, 0));
    char *o = slurp(r.out);
    long off = line_with(o, "SUMMARY role=supervisor", NULL);
    const char *rb = off >= 0 ? strstr(o + off, "rx_bad=") : NULL;
    CHECK(rb != NULL && atoi(rb + 7) >= 3);
    free(o);
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* LIVE wiring on a host without sensors: the readers cannot open the I2C
 * device and exit 3; the supervisor reports a startup failure honestly. */
static void e_live_without_hardware(void)
{
    const char *ex[] = {"--i2c-dev", "/nonexistent/i2c-oc-test", NULL};
    struct run l;
    memset(&l, 0, sizeof l);
    /* start() passes --input sim; the LIVE run is built by hand. */
    snprintf(l.dir, sizeof l.dir, "%s/live", g_root);
    snprintf(l.rt, sizeof l.rt, "%s/rt", l.dir);
    snprintf(l.log, sizeof l.log, "%s/log", l.dir);
    snprintf(l.out, sizeof l.out, "%s/out.txt", l.dir);
    snprintf(l.err, sizeof l.err, "%s/err.txt", l.dir);
    snprintf(l.flog, sizeof l.flog, "%s/fallback.log", l.log);
    CHECK(mkdir(l.dir, 0700) == 0 && mkdir(l.rt, 0700) == 0 && mkdir(l.log, 0700) == 0);
    l.pid = fork();
    if (l.pid == 0) {
        int o = open(l.out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        int e = open(l.err, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (o < 0 || e < 0 || dup2(o, 1) != 1 || dup2(e, 2) != 2)
            _exit(126);
        const char *av[] = {"openchair", "--role", "supervisor", "--input", "live", "--runtime-dir", l.rt,
                            "--log-dir", l.log, "--heartbeat-ms", "200", ex[0], ex[1], NULL};
        execv(g_abs_bin, (char *const *)av);
        _exit(127);
    }
    WAIT_FOR(sup_exited(&l), 10000);
    CHECK(exited_with(&l, 4));
    CHECK(flog_has(&l, "ev=SUPERVISOR_START", "origin=LIVE"));
    CHECK(flog_has(&l, "ev=CHILD_EXIT", "status=exit:3"));
    CHECK(flog_has(&l, "ev=STARTUP_FAILED", "exited_during_startup"));
    CHECK(out_has(&l, "READY role=hub origin=LIVE", "authz=SUPERVISOR"));
    stop_and_reap(&l, 1000);
}

/* Option parsing (no processes). */
static void e_parse(void)
{
    struct oc_sup_opts o;
    char err[160];
#define SP(rc, ...)                                                                  \
    do {                                                                             \
        char *a_[] = {"openchair", "--role", "supervisor", __VA_ARGS__, NULL};       \
        (rc) = oc_sup_parse((int)(sizeof a_ / sizeof a_[0]) - 1, a_, &o, err, sizeof err); \
    } while (0)
    int rc;
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b");
    CHECK(rc == 0 && o.input == OC_INPUT_SIM && o.heartbeat_ms == 1000 &&
          o.startup_timeout_ms == OC_SUP_STARTUP_TIMEOUT_MS && o.ack_timeout_ms == OC_SUP_ACK_TIMEOUT_MS &&
          o.spawn_timeout_ms == OC_SUP_SPAWN_TIMEOUT_MS && o.hb_log_ms == OC_SUP_HB_LOG_MS);
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a");
    CHECK(rc == -EINVAL);                                   /* --log-dir required */
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/a/log");
    CHECK(rc == -EINVAL);                                   /* inside the runtime dir */
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--i2c-dev", "/dev/i2c-1");
    CHECK(rc == -EINVAL);                                   /* LIVE only */
    SP(rc, "--input", "live", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--i2c-dev", "/dev/i2c-1");
    CHECK(rc == 0 && o.input == OC_INPUT_LIVE);
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--capture-ms", "100");
    CHECK(rc == -EINVAL);                                   /* needs --capture-dir */
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--session-id", "5");
    CHECK(rc == -EINVAL);                                   /* the supervisor draws its own */
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--ack-timeout-ms", "99");
    CHECK(rc == -EINVAL);
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--unsupervised-test");
    CHECK(rc == -EINVAL);
    SP(rc, "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b");
    CHECK(rc == -EINVAL);                                   /* input mode required */
#undef SP
}

static int rm_cb(const char *p, const struct stat *sb, int f, struct FTW *ftw)
{
    (void)sb;
    (void)f;
    (void)ftw;
    return remove(p);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    const char *sc = getenv("OC_TEST_TIME_SCALE");
    if (sc != NULL && atoi(sc) > 0)
        g_scale = (unsigned)atoi(sc);
    g_valgrind = getenv("OC_TEST_UNDER_VALGRIND") != NULL;
    if (realpath(OPENCHAIR_BIN, g_abs_bin) == NULL || realpath(FAKE_CHILD_BIN, g_abs_fake) == NULL) {
        perror("realpath");
        return 1;
    }
    snprintf(g_root, sizeof g_root, "/tmp/oc-sup-XXXXXX");
    if (mkdtemp(g_root) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    alarm(600 * g_scale);
    RUN(e_parse);
    RUN(e_supervised_pipeline);
    RUN(e_reader_dies_no_restart);
    RUN(e_hub_never_acks);
    RUN(e_ack_with_wrong_auth_seq);
    RUN(e_authorization_rejected);
    RUN(e_hub_wrong_identity);
    RUN(e_reader_exits_during_startup);
    RUN(e_hub_dies_during_startup);
    RUN(e_child_exe_missing);
    RUN(e_sigterm_during_startup);
    RUN(e_teardown_sigkill_fallback);
    RUN(e_running_control_eof_no_spin);
    RUN(e_noise_is_ignored);
    RUN(e_live_without_hardware);
    if (failures != 0) {
        fprintf(stderr, "test_supervisor: %d check(s) failed; artifacts kept in %s\n", failures, g_root);
        return 1;
    }
    nftw(g_root, rm_cb, 16, FTW_DEPTH | FTW_PHYS);
    printf("test_supervisor: all passed [SIMULATED; LIVE wiring only, no hardware]\n");
    return 0;
}

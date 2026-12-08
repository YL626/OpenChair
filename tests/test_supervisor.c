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
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "oc_ctl_msg.h"
#include "oc_role_supervisor.h"
#include "oc_store.h"

#ifndef OPENCHAIR_BIN
#error "OPENCHAIR_BIN must be defined"
#endif
#ifndef KILLSEAM_BIN
#error "KILLSEAM_BIN must be defined"
#endif
#ifndef FAKE_CHILD_BIN
#error "FAKE_CHILD_BIN must be defined"
#endif

static int failures;
static unsigned g_scale = 1;
static bool g_valgrind;
static char g_root[64];
static char g_abs_bin[4096], g_abs_fake[4096];
static const char *g_sup_bin;            /* S4.5B: NULL = g_abs_bin (the real openchair) */
static char g_abs_seam[4096];            /* S4.5B: openchair_killseam */

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

/* OC_TEST_ONLY=<substring> runs only matching scenarios (development aid). */
#define RUN(test)                                                         \
    do {                                                                  \
        const char *only_ = getenv("OC_TEST_ONLY");                       \
        if (only_ != NULL && strstr(#test, only_) == NULL)                \
            break;                                                        \
        fprintf(stderr, "== %s\n", #test);                                \
        test();                                                           \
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
    char store[160], keys[200], screen[200];   /* S10.1: @STORE, @KEYS, @SCREEN */
    int keys_fd, scr_fd;                 /* S10.1: test ends of the UI FIFOs, -1 none */
    pid_t pid;
    bool reaped;
    int status;
    bool expect_leftovers;               /* S4.6: a stuck (KILL_PENDING) child is expected */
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

/* ---- S4.6: process cleanup ----
 * Every supervisor run is the leader of its own process group; the children it
 * spawns (and fake proxies' real children) inherit that group. An interrupted
 * test (SIGTERM from `timeout`, SIGINT, SIGHUP, the SIGALRM watchdog, or any
 * exit path) kills exactly the groups of its live runs, never anything else.
 * Each supervisor also gets PR_SET_PDEATHSIG(SIGTERM), so even a SIGKILLed
 * test runner leaves supervisors that tear their children down. After a run's
 * supervisor exits, its group must drain (no leftover child) unless the test
 * expects a stuck child (KILL_PENDING). */
#define MAX_LIVE 64
static volatile pid_t g_live[MAX_LIVE];

static void live_add(pid_t pgid)
{
    for (int i = 0; i < MAX_LIVE; i++)
        if (g_live[i] == 0) {
            g_live[i] = pgid;
            return;
        }
}

static void live_del(pid_t pgid)
{
    for (int i = 0; i < MAX_LIVE; i++)
        if (g_live[i] == pgid)
            g_live[i] = 0;
}

static void kill_live_groups(void)          /* async-signal-safe */
{
    for (int i = 0; i < MAX_LIVE; i++)
        if (g_live[i] > 0) {
            (void)kill(-g_live[i], SIGKILL);
            (void)waitpid(g_live[i], NULL, WNOHANG);
        }
}

static void on_fatal_signal(int sig)
{
    kill_live_groups();
    static const char msg[] = "test_supervisor: interrupted; killed the process groups of live runs\n";
    ssize_t w = write(2, msg, sizeof msg - 1);
    (void)w;
    signal(sig, SIG_DFL);
    raise(sig);
}

static void install_cleanup(void)
{
    atexit(kill_live_groups);
    int sigs[] = {SIGTERM, SIGINT, SIGHUP, SIGALRM, SIGQUIT};
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) {
        struct sigaction sa = {.sa_handler = on_fatal_signal};
        sigemptyset(&sa.sa_mask);
        sigaction(sigs[i], &sa, NULL);
    }
}

/* True once no process of group `pgid` exists any more (waits up to ms). */
static bool group_drained(pid_t pgid, int ms)
{
    uint64_t end = mono_ms() + (uint64_t)ms * g_scale;
    for (;;) {
        if (kill(-pgid, 0) != 0 && errno == ESRCH)
            return true;
        if (mono_ms() >= end)
            return false;
        nap(50);
    }
}

static int g_sup_stdin = -1;             /* S10.1: the supervisor's stdin (a pipe), -1 = inherited */

static bool has_arg(const char *const *extra, const char *a)
{
    for (int i = 0; extra != NULL && extra[i] != NULL; i++)
        if (strcmp(extra[i], a) == 0)
            return true;
    return false;
}

/* S10.1: the UI FIFOs. The screen reader is opened before the supervisor
 * starts (unless @SCREEN_NOREADER), so the hub's nonblocking open for writing
 * finds a reader; the keys FIFO is held O_RDWR, so it never reports EOF and
 * bytes written while no hub is running stay queued in it. */
static bool ui_fifos(struct run *r, const char *const *extra)
{
    const bool k = has_arg(extra, "@KEYS"), sc = has_arg(extra, "@SCREEN"),
               nr = has_arg(extra, "@SCREEN_NOREADER");
    if (k && mkfifo(r->keys, 0600) != 0)
        return false;
    if ((sc || nr) && mkfifo(r->screen, 0600) != 0)
        return false;
    if (k && (r->keys_fd = open(r->keys, O_RDWR | O_NONBLOCK | O_CLOEXEC)) < 0)
        return false;
    if (sc && (r->scr_fd = open(r->screen, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0)
        return false;
    return true;
}

static bool start(struct run *r, const char *fake_mode, const char *const *extra)
{
    memset(r, 0, sizeof *r);
    r->keys_fd = r->scr_fd = -1;
    snprintf(r->dir, sizeof r->dir, "%s/run%d", g_root, ++g_run_no);
    snprintf(r->rt, sizeof r->rt, "%s/rt", r->dir);
    snprintf(r->log, sizeof r->log, "%s/log", r->dir);
    snprintf(r->cap, sizeof r->cap, "%s/cap", r->dir);
    snprintf(r->out, sizeof r->out, "%s/out.txt", r->dir);
    snprintf(r->err, sizeof r->err, "%s/err.txt", r->dir);
    snprintf(r->flog, sizeof r->flog, "%s/fallback.log", r->log);
    snprintf(r->store, sizeof r->store, "%s/store", r->dir);
    snprintf(r->keys, sizeof r->keys, "%s/ui-keys", r->dir);
    snprintf(r->screen, sizeof r->screen, "%s/ui-screen", r->dir);
    if (mkdir(r->dir, 0700) != 0 || mkdir(r->rt, 0700) != 0 || mkdir(r->log, 0700) != 0 ||
        mkdir(r->cap, 0700) != 0 || mkdir(r->store, 0700) != 0 || !ui_fifos(r, extra)) {
        perror("mkdir/mkfifo");
        failures++;
        return false;
    }
    /* S4.5B: the heartbeat period drives hang detection (3 periods), so it scales with slow
     * sanitizer/Valgrind runs; 200 ms at scale 1. */
    static char hb[16];
    snprintf(hb, sizeof hb, "%u", 200u * g_scale);
    const char *av[48] = {"openchair", "--role", "supervisor", "--input", "sim", "--runtime-dir", r->rt,
                          "--log-dir", r->log, "--heartbeat-ms", hb, "--hb-log-ms", "2000"};
    int n = 13;
    if (fake_mode != NULL) {
        av[n++] = "--test-child-exe";
        av[n++] = g_abs_fake;
    }
    for (int i = 0; extra != NULL && extra[i] != NULL && n < 46; i++)
        av[n++] = strcmp(extra[i], "@CAP") == 0       ? r->cap
                  : strcmp(extra[i], "@STORE") == 0   ? r->store
                  : strcmp(extra[i], "@KEYS") == 0    ? r->keys
                  : strcmp(extra[i], "@SCREEN") == 0 || strcmp(extra[i], "@SCREEN_NOREADER") == 0 ? r->screen
                                                      : extra[i];
    av[n] = NULL;
    const pid_t parent = getpid();
    r->pid = fork();
    if (r->pid == 0) {
        (void)setpgid(0, 0);                       /* the run's own process group */
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM);    /* test runner gone -> orderly teardown */
        if (getppid() != parent)
            _exit(125);
        int o = open(r->out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        int e = open(r->err, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (o < 0 || e < 0 || dup2(o, 1) != 1 || dup2(e, 2) != 2)
            _exit(126);
        if (g_sup_stdin >= 0 && dup2(g_sup_stdin, 0) != 0)
            _exit(126);
        if (fake_mode != NULL) {
            setenv("OC_FAKE_MODE", fake_mode, 1);
            setenv("OC_FAKE_REAL", g_abs_bin, 1);
        }
        execv(g_sup_bin != NULL ? g_sup_bin : g_abs_bin, (char *const *)av);
        _exit(127);
    }
    if (r->pid > 0) {
        (void)setpgid(r->pid, r->pid);             /* also from the parent: no race */
        live_add(r->pid);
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
    if (r->pid > 0) {
        if (!r->expect_leftovers && !group_drained(r->pid, 3000)) {
            fprintf(stderr, "FAIL leftover processes in the process group of supervisor %d\n", (int)r->pid);
            failures++;
        }
        (void)kill(-r->pid, SIGKILL);              /* nothing of this run survives the test */
        live_del(r->pid);
    }
    if (r->keys_fd >= 0)
        close(r->keys_fd);
    if (r->scr_fd >= 0)
        close(r->scr_fd);
    r->keys_fd = r->scr_fd = -1;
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
    CHECK(out_has(&r, "EVENT ev=CONTROL_STOP reason=SHUTDOWN", NULL));        /* S4.6: SHUTDOWN, not EOF */
    CHECK(out_has(&r, "ev=control_stop SHUTDOWN", NULL));                     /* a reader obeyed SHUTDOWN */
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
    const pid_t parent = getpid();
    l.pid = fork();
    if (l.pid == 0) {
        (void)setpgid(0, 0);                       /* S4.6: the run's own process group */
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent)
            _exit(125);
        int o = open(l.out, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        int e = open(l.err, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (o < 0 || e < 0 || dup2(o, 1) != 1 || dup2(e, 2) != 2)
            _exit(126);
        const char *av[] = {"openchair", "--role", "supervisor", "--input", "live", "--runtime-dir", l.rt,
                            "--log-dir", l.log, "--heartbeat-ms", "200", ex[0], ex[1], NULL};
        execv(g_abs_bin, (char *const *)av);
        _exit(127);
    }
    if (l.pid > 0) {
        (void)setpgid(l.pid, l.pid);
        live_add(l.pid);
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
/* ---- S4.5B: reader recovery ---- */

/* Number of lines containing a and b (b may be NULL). */
static int count_lines(const char *text, const char *a, const char *b)
{
    int n = 0;
    for (long off = 0, k; (k = line_with(text + off, a, b)) >= 0;) {
        n++;
        const char *e = strchr(text + off + k, '\n');
        if (e == NULL)
            break;
        off = (long)(e - text) + 1;
    }
    return n;
}

static int flog_count(struct run *r, const char *a, const char *b)
{
    char *t = slurp(r->flog);
    int n = count_lines(t, a, b);
    free(t);
    return n;
}

/* Offset of the first line at or after `from` containing a and b, or -1. */
static long line_from(const char *text, long from, const char *a, const char *b)
{
    if (from < 0)
        return -1;
    long k = line_with(text + from, a, b);
    return k < 0 ? -1 : from + k;
}

/* "<key><n>" from the LAST line containing a and b, or -1. */
static long long last_value(struct run *r, const char *a, const char *b, const char *key)
{
    char *t = slurp(r->flog);
    long long v = -1;
    for (long off = 0, k; (k = line_with(t + off, a, b)) >= 0;) {
        const char *ln = t + off + k, *e = strchr(ln, '\n');
        size_t len = e != NULL ? (size_t)(e - ln) : strlen(ln);
        char line[1024];
        snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), ln);
        const char *p = strstr(line, key);
        if (p != NULL)
            v = atoll(p + strlen(key));
        if (e == NULL)
            break;
        off = (long)(e - t) + 1;
    }
    free(t);
    return v;
}

/* pid of the LAST line containing a and b, or -1. */
static pid_t last_pid(struct run *r, const char *a, const char *b)
{
    return (pid_t)last_value(r, a, b, " pid=");
}

static const char *const RECOVERY_OPTS[] = {"--restart-backoff-ms", "200", NULL};

/* Common checks once reader `role` has been replaced by instance `inst`:
 * authorization ACKed before the spawn, process/pipeline/sensor recovery
 * logged separately and only after the spawn, the new process carries the
 * new instance and the same provenance, the old one is gone. */
static void expect_replaced(struct run *r, const char *role, pid_t old, unsigned inst)
{
    char comp[32], itok[24], arg[32];
    snprintf(comp, sizeof comp, "comp=%s", role);
    snprintf(itok, sizeof itok, "inst=%u", inst);
    snprintf(arg, sizeof arg, "--instance %u", inst);
    WAIT_FOR(flog_has(r, "ev=RECOVERED", "level=sensor"), 10000);
    char *f = slurp(r->flog);
    long auth = line_with(f, "ev=RESTART_AUTHORIZE", itok);
    long ack = line_from(f, auth, "ev=AUTH_ACK", itok);
    long sp = line_from(f, auth, "ev=SPAWN ", itok);
    long rp = line_from(f, sp, "ev=RECOVERED", "level=process");
    long rpl = line_from(f, sp, "ev=RECOVERED", "level=pipeline");
    long rs = line_from(f, sp, "ev=RECOVERED", "level=sensor");
    long pl = line_from(f, auth, "ev=PIPELINE_UP", comp);
    CHECK(auth >= 0 && ack > auth && sp > ack);              /* ACK before the replacement spawn */
    CHECK(rp > sp && rpl > rp && rs > rpl);                  /* process, then pipeline, then sensor */
    CHECK(pl > sp);                                          /* no pipeline claim before the spawn */
    CHECK(line_with(f, "ev=RECOVERED", comp) >= 0);
    free(f);
    pid_t np = last_pid(r, "ev=SPAWN ", comp);
    CHECK(np > 0 && np != old && !gone(np));
    CHECK(cmdline_has(np, arg) && cmdline_has(np, "--input sim") && cmdline_has(np, "--supervised"));
    CHECK(gone(old));
}

/* SIGKILL of each reader after startup: CRASH counted once, the owned child is
 * reaped, a fresh instance is authorized and ACKed before the replacement is
 * spawned, the other reader and the hub keep running (the hub keeps receiving
 * the other reader's samples), and no descriptor is leaked across the restart. */
static void e_reader_crash_recovers(void)
{
    static const char *const roles[] = {"light", "distance"};
    for (int k = 0; k < 2; k++) {
        const char *role = roles[k], *other = roles[1 - k];
        const char *okey = k == 0 ? " c1=" : " c0=";          /* hub: c0 light, c1 distance samples */
        char comp[32], ocomp[32];
        snprintf(comp, sizeof comp, "comp=%s", role);
        snprintf(ocomp, sizeof ocomp, "comp=%s", other);
        struct run r;
        if (!start(&r, NULL, RECOVERY_OPTS))
            return;
        WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
        pid_t victim = pid_on(&r, "ev=SPAWN ", comp), keep = pid_on(&r, "ev=SPAWN ", ocomp);
        pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
        int fds0 = fd_count(r.pid);
        WAIT_FOR(last_value(&r, "ev=HB_SUMMARY", "comp=hub", okey) > 0, 5000);
        CHECK(victim > 0 && kill(victim, SIGKILL) == 0);
        long long other_before = last_value(&r, "ev=HB_SUMMARY", "comp=hub", okey);
        WAIT_FOR(flog_has(&r, "ev=CHILD_EXIT", "status=signal:9"), 5000);
        WAIT_FOR(flog_has(&r, "ev=RECOVERY_STATE", "reason=CRASH"), 3000);
        expect_replaced(&r, role, victim, 4);
        CHECK(flog_count(&r, "ev=RECOVERY_STATE", "counted=1") == 1);
        CHECK(flog_has(&r, "ev=DEGRADED", comp));
        CHECK(!gone(keep) && !gone(hub));                         /* unaffected */
        CHECK(flog_count(&r, "ev=CHILD_EXIT", ocomp) == 0 && flog_count(&r, "ev=CHILD_EXIT", "comp=hub") == 0);
        WAIT_FOR(last_value(&r, "ev=HB_SUMMARY", "comp=hub", okey) > other_before, 6000);
        if (!g_valgrind)
            CHECK(fd_count(r.pid) == fds0);                       /* no descriptor leaked across restart */
        kill(r.pid, SIGTERM);
        WAIT_FOR(sup_exited(&r), 10000);
        CHECK(exited_with(&r, 0));
        CHECK(flog_count(&r, "ev=SPAWN ", comp) == 2);            /* no restart during teardown */
        CHECK(out_has(&r, "SUMMARY role=supervisor exit=0 degraded=1", NULL));
        if (failures != 0)
            dump(&r);
        stop_and_reap(&r, 1000);
    }
}

/* SIGSTOP of each reader: heartbeats stop, HANG after more than 3 periods,
 * SIGKILL of the owned (stopped) pid, reap, replacement. */
static void e_reader_sigstop_hang_recovers(void)
{
    static const char *const roles[] = {"light", "distance"};
    for (int k = 0; k < 2; k++) {
        const char *role = roles[k];
        char comp[32];
        snprintf(comp, sizeof comp, "comp=%s", role);
        struct run r;
        if (!start(&r, NULL, RECOVERY_OPTS))
            return;
        WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
        pid_t victim = pid_on(&r, "ev=SPAWN ", comp);
        uint64_t t0 = mono_ms();
        CHECK(victim > 0 && kill(victim, SIGSTOP) == 0);
        WAIT_FOR(flog_has(&r, "ev=CHILD_KILLED", "reason=HANG"), 5000);
        uint64_t dt = mono_ms() - t0;
        if (!g_valgrind && g_scale == 1)
            CHECK(dt >= 400 && dt < 600 + 200 + 1000);            /* 3 x 200 ms after the LAST heartbeat */
        fprintf(stderr, "  %s SIGSTOP -> HANG kill after %llu ms (3 x 200 ms period)\n", role,
                (unsigned long long)dt);
        WAIT_FOR(flog_has(&r, "ev=CHILD_EXIT", "status=signal:9"), 5000);
        expect_replaced(&r, role, victim, 4);
        CHECK(flog_count(&r, "ev=RECOVERY_STATE", "counted=1") == 1);
        CHECK(flog_has(&r, "ev=RECOVERY_STATE", "reason=HANG"));
        kill(r.pid, SIGTERM);
        WAIT_FOR(sup_exited(&r), 10000);
        CHECK(exited_with(&r, 0));
        if (failures != 0)
            dump(&r);
        stop_and_reap(&r, 1000);
    }
}

/* A live child that closes its control channel (light_detach, instance 1 only):
 * CONTROL_EOF counted once after the exit-status grace, SIGKILL of the owned
 * pid, a real replacement; the supervisor does not spin. */
static void e_control_eof_recovers(void)
{
    struct run r;
    setenv("OC_FAKE_DETACH_MS", "2500", 1);
    setenv("OC_FAKE_TO_INSTANCE", "1", 1);
    bool ok = start(&r, "light_detach", RECOVERY_OPTS);
    unsetenv("OC_FAKE_DETACH_MS");
    unsetenv("OC_FAKE_TO_INSTANCE");
    if (!ok)
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    WAIT_FOR(flog_has(&r, "ev=CONTROL_EOF", "comp=light"), 8000);
    WAIT_FOR(flog_has(&r, "ev=CHILD_KILLED", "reason=CONTROL_EOF"), 3000);
    expect_replaced(&r, "light", lt, 4);
    CHECK(flog_count(&r, "ev=RECOVERY_STATE", "counted=1") == 1);
    CHECK(flog_count(&r, "ev=RECOVERY_STATE", "reason=CONTROL_EOF") == 1);
    long c0 = cpu_ticks(r.pid);
    nap(2000);
    long c1 = cpu_ticks(r.pid);
    if (!g_valgrind) {
        CHECK(c0 >= 0 && c1 >= 0 && c1 - c0 < 30);
        fprintf(stderr, "  supervisor CPU over 2 s after control-EOF recovery: %ld ticks\n", c1 - c0);
    }
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 5000);
    CHECK(exited_with(&r, 0));
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* Restart storm: every replacement light reader exits at once. The budget
 * (5 failures in 10 minutes) stops it: 1 kill + 4 crashing replacements, then
 * EXHAUSTED, no further spawn; the rest of the system keeps running. */
static void e_restart_storm_exhausts(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "100", NULL};
    setenv("OC_FAKE_FROM_INSTANCE", "4", 1);
    bool ok = start(&r, "light_exit", ex);
    unsetenv("OC_FAKE_FROM_INSTANCE");
    if (!ok)
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    uint64_t t0 = mono_ms();
    CHECK(kill(lt, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=RESTART_EXHAUSTED", "comp=light"), 15000);
    fprintf(stderr, "  storm: exhausted after %llu ms (backoff 100/200/400/800 ms)\n",
            (unsigned long long)(mono_ms() - t0));
    nap(1500);
    char *f = slurp(r.flog);
    CHECK(count_lines(f, "ev=SPAWN ", "comp=light") == 5);       /* initial + 4 replacements */
    CHECK(count_lines(f, "ev=RECOVERY_STATE", "counted=1") == 5);
    CHECK(count_lines(f, "ev=RESTART_EXHAUSTED", NULL) == 1);
    for (unsigned i = 4; i <= 7; i++) {                           /* a fresh instance each time */
        char t[24];
        snprintf(t, sizeof t, "inst=%u", i);
        CHECK(line_with(f, "ev=RESTART_AUTHORIZE", t) >= 0);
    }
    CHECK(line_with(f, "ev=RESTART_AUTHORIZE", "inst=8") < 0);
    CHECK(line_from(f, line_with(f, "ev=RESTART_EXHAUSTED", NULL), "ev=SPAWN ", "comp=light") < 0);
    free(f);
    CHECK(!gone(ds) && !gone(hub) && !sup_exited(&r));
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 10000);
    CHECK(exited_with(&r, 0));
    CHECK(out_has(&r, "SUMMARY role=supervisor exit=0 degraded=1", NULL));
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* A replacement that never heartbeats (startup grace) and one that never
 * becomes ready (ready timeout): each is counted, killed by owned pid, reaped,
 * and the next attempt gets another fresh instance. */
static void e_replacement_startup_failures(void)
{
    static const char *const modes[] = {"light_silent", "light_starting"};
    static const char *const why[] = {"reason=NO_HEARTBEAT", "reason=NOT_READY"};
    for (int k = 0; k < 2; k++) {
        struct run r;
        const char *ex[] = {"--restart-backoff-ms", "200", "--restart-grace-ms", "500", "--restart-ready-ms",
                            "800", NULL};
        setenv("OC_FAKE_FROM_INSTANCE", "4", 1);
        bool ok = start(&r, modes[k], ex);
        unsetenv("OC_FAKE_FROM_INSTANCE");
        if (!ok)
            return;
        WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
        pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light");
        CHECK(kill(lt, SIGKILL) == 0);
        WAIT_FOR(flog_has(&r, "ev=CHILD_KILLED", why[k]), 8000);
        pid_t bad = last_pid(&r, "ev=SPAWN ", "comp=light");
        CHECK(bad > 0 && bad != lt);
        WAIT_FOR(gone(bad), 3000);
        WAIT_FOR(flog_has(&r, "ev=RESTART_AUTHORIZE", "inst=5"), 5000);   /* the next attempt */
        CHECK(flog_has(&r, "ev=RECOVERY_STATE", why[k]));
        CHECK(!flog_has(&r, "ev=RECOVERED", "comp=light"));
        kill(r.pid, SIGTERM);
        WAIT_FOR(sup_exited(&r), 10000);
        CHECK(exited_with(&r, 0));
        CHECK(flog_has(&r, "ev=SUPERVISOR_STOP", "kill_pending=0"));
        if (failures != 0)
            dump(&r);
        stop_and_reap(&r, 1000);
    }
}

/* Delayed termination: the HANG SIGKILL is swallowed by the test seam, so the
 * stopped reader outlives the kill wait. KILL_PENDING: no replacement and no
 * second signal while it is unreaped; once the test kills it, the reap starts
 * the backoff and a replacement follows. */
static void e_delayed_termination(void)
{
    struct run r;
    g_sup_bin = g_abs_seam;
    const char *ex[] = {"--restart-backoff-ms", "200", "--test-child-exe", g_abs_bin, NULL};
    setenv("OC_SEAM_SWALLOW_KILL_ROLE", "light", 1);
    bool ok = start(&r, NULL, ex);
    unsetenv("OC_SEAM_SWALLOW_KILL_ROLE");
    g_sup_bin = NULL;
    if (!ok)
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    CHECK(kill(lt, SIGSTOP) == 0);
    WAIT_FOR(flog_has(&r, "ev=KILL_PENDING", "comp=light"), 6000);
    nap(2000);
    CHECK(!gone(lt));
    CHECK(flog_count(&r, "ev=SPAWN ", "comp=light") == 1);       /* never replaced while unreaped */
    CHECK(!flog_has(&r, "ev=RESTART_AUTHORIZE", NULL));
    CHECK(flog_count(&r, "ev=CHILD_KILLED", "comp=light") == 1);  /* signalled once */
    CHECK(kill(lt, SIGKILL) == 0);                                /* "the kernel lets go" */
    WAIT_FOR(flog_has(&r, "ev=CHILD_EXIT", "was KILL_PENDING"), 5000);
    expect_replaced(&r, "light", lt, 4);
    CHECK(flog_count(&r, "ev=RECOVERY_STATE", "counted=1") == 1);
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 10000);
    CHECK(exited_with(&r, 0));
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* ---- S4.5C: hub recovery ---- */

/* Lines with RECOVERY_STATE for `comp` that counted a failure. */
static int counted_for(struct run *r, const char *comp)
{
    char a[64];
    snprintf(a, sizeof a, "ev=RECOVERY_STATE comp=%s ", comp);
    return flog_count(r, a, "counted=1");
}

/* Checks after the hub was replaced by instance `inst` while both readers
 * survived: fresh hub, both readers re-authorized with fresh auth_seq values
 * (> 2, the startup ones) and matching ACKs, both pipelines and sensors
 * recovered, reader pids and instances unchanged, no reader failure counted. */
static void expect_hub_replaced(struct run *r, pid_t old_hub, unsigned inst, pid_t lt, pid_t ds)
{
    char itok[24], arg[32];
    snprintf(itok, sizeof itok, "inst=%u", inst);
    snprintf(arg, sizeof arg, "--instance %u", inst);
    WAIT_FOR(flog_count(r, "ev=RECOVERED", "after=hub_restart") >= 4, 15000);   /* 2 pipelines + 2 sensors */
    char *f = slurp(r->flog);
    long rh = line_with(f, "ev=RESTART_HUB", itok);
    long sp = line_from(f, rh, "ev=SPAWN ", itok);
    long rp = line_from(f, sp, "ev=RECOVERED comp=hub", "level=process");
    long ral = line_from(f, rp, "ev=REAUTHORIZE comp=light", "inst=1");
    long rad = line_from(f, rp, "ev=REAUTHORIZE comp=distance", "inst=2");
    long okl = line_from(f, ral, "ev=REAUTHORIZED comp=light", NULL);
    long okd = line_from(f, rad, "ev=REAUTHORIZED comp=distance", NULL);
    long pl = line_from(f, okl, "ev=RECOVERED comp=light", "level=pipeline");
    long pd = line_from(f, okd, "ev=RECOVERED comp=distance", "level=pipeline");
    CHECK(rh >= 0 && sp > rh && rp > sp);
    CHECK(ral > rp && rad > rp && okl > ral && okd > rad);      /* authorized only by the ready new hub */
    CHECK(pl > okl && pd > okd);
    CHECK(line_from(f, ral, "ev=AUTH_ACK comp=light", "inst=1") > ral);
    CHECK(line_from(f, rad, "ev=AUTH_ACK comp=distance", "inst=2") > rad);
    CHECK(line_with(f, "ev=REAUTHORIZE comp=light", "auth_seq=1 ") < 0 &&
          line_with(f, "ev=REAUTHORIZE comp=light", "auth_seq=2 ") < 0);       /* fresh auth_seq */
    CHECK(line_with(f, "ev=SYSTEM_STATE", "pipeline_l=0 pipeline_d=0 valid_l=0 valid_d=0") >= 0);   /* claims voided */
    free(f);
    pid_t nh = last_pid(r, "ev=SPAWN ", "comp=hub");
    CHECK(nh > 0 && nh != old_hub && !gone(nh) && gone(old_hub));
    CHECK(cmdline_has(nh, arg) && cmdline_has(nh, "--input sim") && cmdline_has(nh, "--supervised"));
    CHECK(!gone(lt) && !gone(ds));                              /* surviving readers */
    CHECK(flog_count(r, "ev=SPAWN ", "comp=light") == 1 && flog_count(r, "ev=SPAWN ", "comp=distance") == 1);
    CHECK(counted_for(r, "light") == 0 && counted_for(r, "distance") == 0);
    WAIT_FOR(flog_has(r, "ev=SYSTEM_STATE", "hub=READY light=READY distance=READY pipeline_l=1 pipeline_d=1 "
                                            "valid_l=1 valid_d=1"), 5000);
}

static void finish(struct run *r)
{
    kill(r->pid, SIGTERM);
    WAIT_FOR(sup_exited(r), 10000);
    CHECK(exited_with(r, 0));
    if (failures != 0)
        dump(r);
    stop_and_reap(r, 1000);
}

/* SIGKILL of the hub after startup: CRASH counted for the HUB only, fresh hub
 * instance, both surviving readers re-authorized and recovered. */
static void e_hub_sigkill_recovers(void)
{
    struct run r;
    if (!start(&r, NULL, RECOVERY_OPTS))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    int fds0 = fd_count(r.pid);
    CHECK(kill(hub, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=RECOVERY_STATE comp=hub", "reason=CRASH"), 5000);
    expect_hub_replaced(&r, hub, 4, lt, ds);
    CHECK(counted_for(&r, "hub") == 1);
    if (!g_valgrind)
        CHECK(fd_count(r.pid) == fds0);
    finish(&r);
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP", "restarts_hub=1 restarts_light=0 restarts_distance=0"));
}

/* SIGSTOP of the hub: HANG after 3 periods, SIGKILL of the owned hub pid, then
 * the same recovery. */
static void e_hub_sigstop_hang_recovers(void)
{
    struct run r;
    if (!start(&r, NULL, RECOVERY_OPTS))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(kill(hub, SIGSTOP) == 0);
    WAIT_FOR(flog_has(&r, "ev=CHILD_KILLED comp=hub", "reason=HANG"), 5000);
    expect_hub_replaced(&r, hub, 4, lt, ds);
    CHECK(counted_for(&r, "hub") == 1);
    finish(&r);
}

/* A live hub that closes its control channel: CONTROL_EOF counted for the hub,
 * policy kill, recovery. */
static void e_hub_control_eof_recovers(void)
{
    struct run r;
    setenv("OC_FAKE_DETACH_MS", "2500", 1);
    setenv("OC_FAKE_TO_INSTANCE", "3", 1);
    bool ok = start(&r, "hub_detach", RECOVERY_OPTS);
    unsetenv("OC_FAKE_DETACH_MS");
    unsetenv("OC_FAKE_TO_INSTANCE");
    if (!ok)
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    WAIT_FOR(flog_has(&r, "ev=CHILD_KILLED comp=hub", "reason=CONTROL_EOF"), 8000);
    expect_hub_replaced(&r, hub, 4, lt, ds);
    CHECK(counted_for(&r, "hub") == 1);
    finish(&r);
}

/* Storage: the replacement hub reopens and recovers the store (records from
 * the first hub kept), the storage claim is ok again, and a new capture is
 * written and read back (second CAPRESULT verdict=PASS). */
/* "<key><n>" on the line starting at `off`, or -1. */
static long long value_at(const char *text, long off, const char *key)
{
    if (off < 0)
        return -1;
    const char *e = strchr(text + off, '\n');
    const size_t len = e != NULL ? (size_t)(e - (text + off)) : strlen(text + off);
    char line[1024];
    snprintf(line, sizeof line, "%.*s", (int)(len < sizeof line - 1 ? len : sizeof line - 1), text + off);
    const char *p = strstr(line, key);
    return p != NULL ? atoll(p + strlen(key)) : -1;
}

/* Stage 2A A4: every claim is checked in order and tied to its hub instance
 * (3 = first hub, 4 = replacement), so a line from an earlier phase can no
 * longer satisfy a later assertion. --capture-ms 5000: STORE_OK holds only
 * while the bounded capture's store is open (#50 R1), so each hub must reach
 * "storage=ok complete" inside its own window. */
static void e_hub_storage_recovers(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "200", "--capture-dir", "@CAP", "--capture-ms", "5000", NULL};
    if (!start(&r, NULL, ex))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(out_has(&r, "CAPRESULT verdict=PASS", NULL), 20000);
    /* phase 1 (hub inst=3): recovered, ok while open, then a clean close to unknown */
    WAIT_FOR(flog_has(&r, "ev=RECONCILED comp=hub", "fact=storage value=unknown"), 5000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(kill(hub, SIGKILL) == 0);
    expect_hub_replaced(&r, hub, 4, lt, ds);
    WAIT_FOR(flog_has(&r, "ev=RECOVERED comp=hub", "level=storage"), 5000);
    char *o = NULL;
    WAIT_FOR((free(o), o = slurp(r.out), count_lines(o, "CAPRESULT verdict=PASS", NULL) == 2), 25000);
    CHECK(count_lines(o, "STORE_RECOVER dir=", NULL) == 2);
    CHECK(count_lines(o, "CAPRB pass=reopen", NULL) >= 2);
    {
        /* the second STORE_RECOVER kept the first hub's trace records */
        long first = line_with(o, "STORE_RECOVER dir=", NULL);
        long second = line_from(o, first + 1, "STORE_RECOVER dir=", NULL);
        CHECK(value_at(o, second, "trace_kept=") > 0);
    }
    free(o);
    /* phase 3 (hub inst=4) ends with its own clean close */
    WAIT_FOR(flog_has(&r, "ev=RECONCILED comp=hub inst=4", "fact=storage value=unknown"), 5000);
    char *f = slurp(r.flog);
    const long rec1 = line_with(f, "ev=STORE_RECOVER comp=hub", "inst=3");
    const long ok1 = line_from(f, rec1, "ev=SYSTEM_STATE", "storage=ok complete");
    const long unk1 = line_from(f, ok1, "ev=RECONCILED comp=hub inst=3", "fact=storage value=unknown");
    const long died = line_from(f, unk1, "ev=CHILD_EXIT comp=hub", "inst=3");
    const long sp2 = line_from(f, died, "ev=SPAWN comp=hub", "inst=4");
    const long rec2 = line_from(f, sp2, "ev=STORE_RECOVER comp=hub", "inst=4");
    const long recov = line_from(f, rec2, "ev=RECOVERED comp=hub inst=4", "level=storage");
    const long ok2 = line_from(f, recov, "ev=SYSTEM_STATE", "storage=ok complete");
    const long unk2 = line_from(f, ok2, "ev=RECONCILED comp=hub inst=4", "fact=storage value=unknown");
    CHECK(rec1 >= 0 && ok1 > rec1 && unk1 > ok1);                 /* hub 3: ok while open, then closed */
    CHECK(died > unk1 && sp2 > died && rec2 > sp2);               /* killed, replaced, store reopened */
    CHECK(value_at(f, rec2, "records_kept=") > 0);                /* hub 4 recovered hub 3's records */
    CHECK(recov > rec2 && ok2 > recov && unk2 > ok2);             /* hub 4: ok while open, then closed */
    /* not claimed while no hub held the store: no "storage=ok" between the death and hub 4's recovery */
    {
        const long stale = line_from(f, died, "ev=SYSTEM_STATE", "storage=ok");
        CHECK(stale < 0 || stale > rec2);
    }
    CHECK(line_with(f, "ev=STORE_FAIL", NULL) < 0 && line_with(f, "storage=failed", NULL) < 0);
    free(f);
    finish(&r);
}

/* PR #50 review R1: a bounded capture closes its store at the end of the
 * window while the hub keeps running. From then on the hub's heartbeat must
 * carry neither STORE_OK nor STORE_FAILED, so the supervisor reconciles the
 * storage claim to unknown (not ok: nothing is open; not failed: nothing
 * failed). No STORE_FAIL is reported for a clean close, and the hub is not
 * counted as failed. */
static void e_capture_end_clears_store_ok(void)
{
    struct run r;
    /* 5000 ms: "storage=ok complete" must be reached while the store is still open (review F3) */
    const char *ex[] = {"--capture-dir", "@CAP", "--capture-ms", "5000", NULL};
    if (!start(&r, NULL, ex))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "storage=ok complete"), 5000);    /* open, recovered */
    WAIT_FOR(out_has(&r, "CAPRESULT verdict=PASS", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=RECONCILED comp=hub", "fact=storage value=unknown reason=hub_status_bits"), 5000);
    char *f = slurp(r.flog);
    long ok = line_with(f, "ev=SYSTEM_STATE", "storage=ok");
    long unk = line_from(f, ok, "ev=SYSTEM_STATE", "storage=unknown");
    CHECK(ok >= 0 && unk > ok);                                   /* ok while open, unknown once closed */
    CHECK(line_with(f, "ev=STORE_FAIL", NULL) < 0);
    CHECK(line_with(f, "storage=failed", NULL) < 0);
    /* neutral wording: a clean close loses no event */
    CHECK(line_with(f, "fact=storage value=unknown", "no event expected") >= 0);
    CHECK(line_with(f, "fact=storage value=unknown", "event missing or late") < 0);
    free(f);
    CHECK(counted_for(&r, "hub") == 0);
    finish(&r);
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "storage=unknown"));
}

/* R1 follow-up: a REQUESTED store that cannot be opened (a real EACCES: the
 * capture directory exists but is read-only, so oc_store_open cannot create its
 * stream directories) is reported as FAILED (STORE_FAIL with the real errno,
 * storage=failed), never unknown; the hub is not counted as failed and sensing
 * continues (both pipelines and sensor claims come up). */
static void e_capture_open_failure_reports_failed(void)
{
    if (geteuid() == 0) {                       /* root ignores the mode bits (review F4) */
        fprintf(stderr, "SKIP e_capture_open_failure_reports_failed: running as root\n");
        return;
    }
    char ro[] = "/tmp/oc-sup-rocap-XXXXXX";
    if (mkdtemp(ro) == NULL || chmod(ro, 0500) != 0) {
        CHECK(!"cannot prepare a read-only capture dir");
        return;
    }
    struct run r;
    const char *ex[] = {"--capture-dir", ro, "--capture-ms", "1000", NULL};
    if (!start(&r, NULL, ex)) {
        (void)chmod(ro, 0700);
        (void)rmdir(ro);
        return;
    }
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=STORE_FAIL comp=hub", "errno=13"), 5000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "pipeline_l=1 pipeline_d=1 valid_l=1 valid_d=1 storage=failed"),
             8000);                                                 /* sensing continues */
    CHECK(out_has(&r, "STORE_OPEN_FAILED", NULL));
    CHECK(!flog_has(&r, "ev=SYSTEM_STATE", "storage=ok"));
    CHECK(counted_for(&r, "hub") == 0);
    finish(&r);
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "storage=failed"));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "degraded=1"));      /* Stage 2A A3: historical */
    CHECK(flog_has(&r, "ev=STORAGE_FINAL", "storage=failed status=failed"));
    (void)chmod(ro, 0700);
    (void)rmdir(ro);
}

/* ---- Stage 2A A2/A3: persistent diagnostic store (--store-dir) health ---- */

static bool start_env(struct run *r, const char *mode, const char *const *extra, const char *const *env);

/* A directory under g_root for a persistent store the test prepares itself. */
static void store_dir_path(char *buf, size_t cap, const char *tag)
{
    snprintf(buf, cap, "%s/%s%d", g_root, tag, g_run_no + 1);
}

/* Fills the store at `dir` (the hub's stream configuration, src/oc_role_hub.c)
 * with ~1.4 MiB of non-result EVIDENCE records, so its newest segment ends
 * past 1,000,000 bytes. With the hub's RLIMIT_FSIZE testing control at
 * 1,000,000 (real EFBIG) every write at the end of that segment fails, while
 * the shared stdout file of the run stays far below the limit. The hub
 * appends nothing in these runs, so the first such write is oc_store_close's
 * footer (recovery keeps the newest segment active and drops its old footer). */
static bool prepare_large_store(const char *dir)
{
    if (mkdir(dir, 0700) != 0)
        return false;
    const struct oc_store_cfg cfg = {
        .dir = dir,
        .stream = {[OC_STREAM_EVIDENCE] = {4u << 20, 16}, [OC_STREAM_TRACE] = {2u << 20, 16}},
        .batch_records = 32, .batch_ms = 500};
    struct oc_store *st = NULL;
    struct oc_store_report rep;
    if (oc_store_open(&cfg, &st, &rep) != 0)
        return false;
    static uint8_t pay[1024];
    memset(pay, 0x5A, sizeof pay);
    const struct oc_prov sys = {.kind = OC_KIND_SYSTEM, .origin = OC_ORIGIN_NONE, .emitter = 9, .session_id = 1};
    bool ok = true;
    for (int i = 0; i < 1400 && ok; i++)
        ok = oc_store_append(st, OC_STREAM_EVIDENCE, OC_REC_EVENT, &sys, pay, sizeof pay, 0, NULL) == 0;
    return oc_store_close(st) == 0 && ok;
}

/* A requested persistent store that cannot be opened is FAILED with the real
 * errno (EACCES), not "no claim"; sensing continues, nothing is counted, and
 * the run ends degraded with a failed final storage status. */
static void e_store_open_failure_reports_failed(void)
{
    if (geteuid() == 0) {
        fprintf(stderr, "SKIP e_store_open_failure_reports_failed: running as root\n");
        return;
    }
    char ro[] = "/tmp/oc-sup-rostore-XXXXXX";
    if (mkdtemp(ro) == NULL || chmod(ro, 0500) != 0) {
        CHECK(!"cannot prepare a read-only store dir");
        return;
    }
    struct run r;
    const char *ex[] = {"--store-dir", ro, NULL};
    if (!start(&r, NULL, ex)) {
        (void)chmod(ro, 0700);
        (void)rmdir(ro);
        return;
    }
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=STORE_FAIL comp=hub", "errno=13"), 5000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "pipeline_l=1 pipeline_d=1 valid_l=1 valid_d=1 storage=failed"),
             8000);                                                 /* sensing continues */
    CHECK(out_has(&r, "STORE_OPEN_FAILED", NULL));
    CHECK(!flog_has(&r, "ev=SYSTEM_STATE", "storage=ok"));
    CHECK(flog_has(&r, "ev=DEGRADED comp=hub", "reason=store_fail"));
    CHECK(counted_for(&r, "hub") == 0);
    finish(&r);
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "storage=failed"));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "degraded=1"));
    CHECK(flog_has(&r, "ev=STORAGE_FINAL", "storage=failed status=failed"));
    (void)chmod(ro, 0700);
    (void)rmdir(ro);
}

/* Shared body: a healthy persistent store whose close fails at shutdown (real
 * EFBIG). drop_store_fail: the hub's STORE_FAIL event is lost on the way, so
 * only the final STOPPING heartbeat carries the failure. */
static void store_close_failure(bool drop_store_fail)
{
    char dir[160];
    store_dir_path(dir, sizeof dir, "cstore");
    if (!prepare_large_store(dir)) {
        CHECK(!"cannot prepare the persistent store");
        return;
    }
    struct run r;
    const char *ex[] = {"--store-dir", dir, NULL};
    const char *env[] = {"OC_FAKE_DROP_EVENTS", drop_store_fail ? "6" : "99", "OC_FAKE_APPEND",
                         "hub:--test-fsize-limit 1000000", NULL};
    if (!start_env(&r, "hub_proxy_drop", ex, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "storage=ok complete"), 8000);   /* healthy while running */
    finish(&r);
    char *f = slurp(r.flog);
    const long stop = line_with(f, "ev=SUPERVISOR_STOPPING", NULL);
    CHECK(stop >= 0);
    CHECK(line_with(f, "storage=failed", NULL) > stop);           /* nothing failed before the shutdown */
    if (drop_store_fail) {
        CHECK(line_with(f, "ev=STORE_FAIL", NULL) < 0);           /* the event really was lost */
        CHECK(line_from(f, stop, "ev=RECONCILED comp=hub", "fact=storage value=failed") > stop);
    } else {
        CHECK(line_from(f, stop, "ev=STORE_FAIL comp=hub", "errno=27") > stop);
    }
    CHECK(line_from(f, stop, "ev=DEGRADED comp=hub", "reason=store_fail") > stop);
    CHECK(line_from(f, stop, "ev=DEGRADED comp=hub", "phase=stopping") > stop);
    CHECK(line_from(f, stop, "ev=RESTART_HUB", NULL) < 0);          /* no restart during shutdown */
    CHECK(line_with(f, "ev=SUPERVISOR_STOP ", "storage=failed") > stop);
    CHECK(line_with(f, "ev=SUPERVISOR_STOP ", "degraded=1") > stop);
    CHECK(line_with(f, "ev=STORAGE_FINAL", "storage=failed status=failed final_heartbeat=1") > stop);
    free(f);
    CHECK(counted_for(&r, "hub") == 0);
    CHECK(out_has(&r, "STORE_CLOSE rc=-27", NULL));
}

static void e_store_close_failure_reported(void)
{
    store_close_failure(false);
}

/* F1 (PR #50 review): the STORE_FAIL found at shutdown is lost; the final
 * authenticated STOPPING heartbeat of the current hub instance still makes
 * the final storage status failed and the run degraded. */
static void e_store_close_failure_event_lost(void)
{
    store_close_failure(true);
}

/* A clean close at shutdown is not a failure: no STORE_FAIL, not degraded,
 * and the final heartbeat confirms the store was closed with no failure. */
static void e_store_clean_close(void)
{
    struct run r;
    const char *ex[] = {"--store-dir", "@STORE", NULL};
    if (!start(&r, NULL, ex))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "storage=ok complete"), 8000);
    finish(&r);
    char *f = slurp(r.flog);
    const long stop = line_with(f, "ev=SUPERVISOR_STOPPING", NULL);
    CHECK(line_with(f, "ev=STORE_FAIL", NULL) < 0 && line_with(f, "storage=failed", NULL) < 0);
    CHECK(line_with(f, "ev=DEGRADED", NULL) < 0);
    CHECK(line_from(f, stop, "ev=RECONCILED comp=hub", "fact=storage value=unknown") > stop);
    CHECK(line_with(f, "ev=SUPERVISOR_STOP ", "degraded=0") > stop);
    CHECK(line_with(f, "ev=STORAGE_FINAL", "storage=unknown status=closed final_heartbeat=1") > stop);
    /* Stage 2B review finding 1: the direct close names the same hub instance as STORAGE_FINAL,
     * so a verdict can tie the two (a close by an earlier instance is not evidence). */
    char itok[32] = "";
    const long fl = line_with(f, "ev=STORAGE_FINAL", NULL);
    const char *ip = fl >= 0 ? strstr(f + fl, " inst=") : NULL;
    unsigned inst = 0;
    CHECK(ip != NULL && sscanf(ip, " inst=%u", &inst) == 1 && inst > 0);
    snprintf(itok, sizeof itok, " inst=%u", inst);
    free(f);
    CHECK(out_has(&r, "STORE_CLOSE rc=0", NULL));
    CHECK(inst > 0 && out_has(&r, "STORE_CLOSE rc=0", itok));
}

/* The final STOPPING heartbeat never arrives: the last claim (ok) is not
 * presented as a verified clean close. */
static void e_store_final_evidence_missing(void)
{
    struct run r;
    const char *ex[] = {"--store-dir", "@STORE", NULL};
    const char *env[] = {"OC_FAKE_DROP_EVENTS", "99", "OC_FAKE_DROP_STOPPING_HB", "1", NULL};
    if (!start_env(&r, "hub_proxy_drop", ex, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "storage=ok complete"), 8000);
    finish(&r);
    CHECK(flog_has(&r, "ev=STORAGE_FINAL", "status=unconfirmed final_heartbeat=0"));
    CHECK(!flog_has(&r, "ev=STORAGE_FINAL", "status=closed"));
    CHECK(!flog_has(&r, "ev=STORE_FAIL", NULL));
    CHECK(out_has(&r, "STORE_CLOSE rc=0", NULL));                  /* the hub did close cleanly */
}

/* A replacement hub that never heartbeats: NO_HEARTBEAT counted for the hub,
 * killed by owned pid, the next attempt gets another fresh instance; the
 * readers survive throughout. */
static void e_hub_replacement_startup_failure(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "200", "--restart-grace-ms", "500", NULL};
    setenv("OC_FAKE_FROM_INSTANCE", "4", 1);
    bool ok = start(&r, "hub_silent", ex);
    unsetenv("OC_FAKE_FROM_INSTANCE");
    if (!ok)
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(kill(hub, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=CHILD_KILLED comp=hub", "reason=NO_HEARTBEAT"), 8000);
    WAIT_FOR(flog_has(&r, "ev=RESTART_HUB", "inst=5"), 5000);
    CHECK(!gone(lt) && !gone(ds) && counted_for(&r, "light") == 0 && counted_for(&r, "distance") == 0);
    CHECK(!flog_has(&r, "ev=REAUTHORIZE", NULL));               /* never sent to a hub that is not ready */
    finish(&r);
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP", "kill_pending=0"));
}

/* Delayed termination of the hub: its HANG SIGKILL is swallowed, KILL_PENDING,
 * no replacement hub while it is unreaped; after the reap, recovery. */
static void e_hub_kill_pending(void)
{
    struct run r;
    g_sup_bin = g_abs_seam;
    const char *ex[] = {"--restart-backoff-ms", "200", "--test-child-exe", g_abs_bin, NULL};
    setenv("OC_SEAM_SWALLOW_KILL_ROLE", "hub", 1);
    bool ok = start(&r, NULL, ex);
    unsetenv("OC_SEAM_SWALLOW_KILL_ROLE");
    g_sup_bin = NULL;
    if (!ok)
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(kill(hub, SIGSTOP) == 0);
    WAIT_FOR(flog_has(&r, "ev=KILL_PENDING", "comp=hub"), 6000);
    nap(2000);
    CHECK(!gone(hub) && !flog_has(&r, "ev=RESTART_HUB", NULL));
    CHECK(flog_count(&r, "ev=SPAWN ", "comp=hub") == 1 && flog_count(&r, "ev=CHILD_KILLED", "comp=hub") == 1);
    CHECK(kill(hub, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=CHILD_EXIT comp=hub", "was KILL_PENDING"), 5000);
    expect_hub_replaced(&r, hub, 4, lt, ds);
    finish(&r);
}

/* Readers knock at the replacement hub before it is authorized (AUTHORIZE held
 * by a proxy): they are rejected NOT_READY and keep retrying, and reconnect once
 * authorized. A reader that dies while its re-authorization is pending makes
 * the late ACK for its old instance stale (ACK_UNMATCHED); its replacement gets
 * a fresh instance and recovers. Only the reader's own crash is charged to it. */
static void e_hub_reauth_reconnect_and_stale_ack(void)
{
    struct run r;
    char ack[16], holdms[16];
    snprintf(ack, sizeof ack, "%u", 5000u * g_scale);
    snprintf(holdms, sizeof holdms, "%u", 1500u * g_scale);
    const char *ex[] = {"--restart-backoff-ms", "200", "--ack-timeout-ms", ack, NULL};
    setenv("OC_FAKE_HOLD_MS", holdms, 1);
    bool ok = start(&r, "hub_proxy_holdauth", ex);
    unsetenv("OC_FAKE_HOLD_MS");
    if (!ok)
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(kill(hub, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=REAUTHORIZE comp=light", "inst=1"), 8000);
    CHECK(kill(lt, SIGKILL) == 0);                              /* dies while its ACK is pending */
    WAIT_FOR(flog_has(&r, "ev=HELLO_REJECTED comp=distance", "reject_reason=8"), 8000);   /* NOT_READY */
    WAIT_FOR(flog_has(&r, "ev=REAUTHORIZED comp=distance", NULL), 8000);
    WAIT_FOR(flog_has(&r, "ev=RECOVERED comp=distance", "level=pipeline after=hub_restart"), 10000);
    WAIT_FOR(flog_has(&r, "ev=ACK_UNMATCHED", "source=1 inst=1"), 8000);   /* the old light instance */
    WAIT_FOR(flog_has(&r, "ev=RECOVERED comp=light", "level=sensor after=reader_restart"), 15000);
    char *f = slurp(r.flog);
    long ra = line_with(f, "ev=RESTART_AUTHORIZE comp=light", "inst=5");
    CHECK(ra >= 0 && line_from(f, ra, "ev=SPAWN ", "inst=5") > ra);
    CHECK(line_with(f, "ev=REAUTHORIZED comp=light", NULL) < 0);
    /* 5D.1: the hub applied the old light instance's authorization just before the
     * reader died; dropping the pending ACK locally must not let old-instance data
     * restore validity: nothing claims light's pipeline before the new spawn. */
    long crash = line_with(f, "ev=RECOVERY_STATE comp=light", "reason=CRASH");
    long sp5 = line_from(f, ra, "ev=SPAWN ", "inst=5");
    long rec = line_from(f, crash, "ev=RECONCILED comp=light", "value=1");
    long pup = line_from(f, crash, "ev=PIPELINE_UP comp=light", NULL);
    CHECK(crash >= 0 && sp5 > crash);
    CHECK(pup > sp5 && line_from(f, crash, "ev=PIPELINE_UP comp=light inst=5", NULL) == pup);   /* positive */
    CHECK(rec < 0 || line_from(f, crash, "ev=RECONCILED comp=light inst=5", "value=1") == rec);
    CHECK(line_from(f, crash, "ev=AUTH_ACK comp=light inst=1", NULL) < 0);   /* no ACK accepted for the dead one */
    free(f);
    CHECK(counted_for(&r, "light") == 1 && counted_for(&r, "distance") == 0 && counted_for(&r, "hub") == 1);
    CHECK(!gone(ds) && flog_count(&r, "ev=SPAWN ", "comp=distance") == 1);
    finish(&r);
}

/* Hub and a reader fail together: each is charged to its own budget, the
 * reader's replacement is deferred until the new hub is ready, the surviving
 * reader is re-authorized. */
static void e_hub_and_reader_simultaneous(void)
{
    struct run r;
    if (!start(&r, NULL, RECOVERY_OPTS))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(kill(hub, SIGKILL) == 0 && kill(ds, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=RECOVERED comp=distance", "level=sensor after=reader_restart"), 15000);
    WAIT_FOR(flog_has(&r, "ev=RECOVERED comp=light", "level=sensor after=hub_restart"), 15000);
    char *f = slurp(r.flog);
    long hr = line_with(f, "ev=RECOVERED comp=hub", "level=process");
    long da = line_with(f, "ev=RESTART_AUTHORIZE comp=distance", NULL);
    CHECK(hr >= 0 && da > hr);                                  /* only once the new hub is ready */
    free(f);
    CHECK(counted_for(&r, "hub") == 1 && counted_for(&r, "distance") == 1 && counted_for(&r, "light") == 0);
    CHECK(!gone(lt) && flog_count(&r, "ev=SPAWN ", "comp=light") == 1);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "hub=READY light=READY distance=READY pipeline_l=1 pipeline_d=1 "
                                             "valid_l=1 valid_d=1"), 5000);
    finish(&r);
}

/* A reader that has EXHAUSTED its budget does not stop the hub from recovering:
 * only the surviving reader is re-authorized, and the partial state is reported. */
static void e_hub_recovers_with_reader_exhausted(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "100", NULL};
    setenv("OC_FAKE_FROM_INSTANCE", "4", 1);
    setenv("OC_FAKE_TO_INSTANCE", "7", 1);
    bool ok = start(&r, "light_exit", ex);
    unsetenv("OC_FAKE_FROM_INSTANCE");
    unsetenv("OC_FAKE_TO_INSTANCE");
    if (!ok)
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(kill(pid_on(&r, "ev=SPAWN ", "comp=light"), SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=RESTART_EXHAUSTED", "comp=light"), 15000);
    CHECK(kill(hub, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=RECOVERED comp=distance", "level=sensor after=hub_restart"), 15000);
    CHECK(flog_has(&r, "ev=RESTART_HUB", "inst=8"));
    CHECK(!flog_has(&r, "ev=REAUTHORIZE comp=light", NULL));
    CHECK(!gone(ds) && counted_for(&r, "distance") == 0 && counted_for(&r, "hub") == 1);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "hub=READY light=EXHAUSTED distance=READY pipeline_l=0 pipeline_d=1 "
                                             "valid_l=0 valid_d=1 storage=n/a partial"), 5000);
    finish(&r);
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP", "hub_policy=READY light_policy=EXHAUSTED distance_policy=READY"));
}

/* SIGTERM while the hub waits in backoff: no replacement hub, nothing counted
 * after SUPERVISOR_STOPPING, the readers exit cleanly. */
static void e_shutdown_during_hub_recovery(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "3000", NULL};
    if (!start(&r, NULL, ex))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    CHECK(kill(pid_on(&r, "ev=SPAWN ", "comp=hub"), SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=RECOVERY_STATE comp=hub", "reason=CRASH"), 5000);
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 10000);
    CHECK(exited_with(&r, 0));
    char *f = slurp(r.flog);
    long stop = line_with(f, "ev=SUPERVISOR_STOPPING", NULL);
    CHECK(stop >= 0 && line_with(f, "ev=RESTART_HUB", NULL) < 0);
    CHECK(count_lines(f, "ev=SPAWN ", "comp=hub") == 1);
    CHECK(line_from(f, stop, "ev=RECOVERY_STATE", "counted=1") < 0);
    CHECK(line_with(f, "ev=SUPERVISOR_STOP", "light=exit:0 distance=exit:0") >= 0);
    CHECK(line_with(f, "ev=SUPERVISOR_STOP", "hub_policy=BACKOFF") >= 0);
    free(f);
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* ---- S4.5D: reconciliation, critical logging, protocol failures ---- */
/* The fake hub proxy's drop lists name event codes numerically. */
static_assert(OC_CTL_EV_SOURCE_DOWN == 5 && OC_CTL_EV_STORE_FAIL == 6 && OC_CTL_EV_STORE_RECOVER == 7 &&
                  OC_CTL_EV_FIRST_SAMPLE == 9 && OC_CTL_EV_SOURCE_VALID == 11,
              "update OC_FAKE_DROP_EVENTS lists");

/* Starts with fake mode `mode` and NAME=VALUE environment pairs (NULL-ended). */
static bool start_env(struct run *r, const char *mode, const char *const *extra, const char *const *env)
{
    for (int i = 0; env != NULL && env[i] != NULL; i += 2)
        setenv(env[i], env[i + 1], 1);
    bool ok = start(r, mode, extra);
    for (int i = 0; env != NULL && env[i] != NULL; i += 2)
        unsetenv(env[i]);
    return ok;
}

/* 5D.1: the hub's SOURCE_DOWN is dropped. The light reader loses its
 * connection (SIGUSR1 test control) and cannot reconnect (socket renamed away):
 * the hub heartbeat's ACTIVE bit removes the stale pipeline and sensor claims;
 * once the socket is back the reader reconnects and the claims are regained.
 * The reader process is healthy throughout: nothing is counted. */
static void e_reconcile_dropped_source_down(void)
{
    struct run r;
    const char *env[] = {"OC_FAKE_DROP_EVENTS", "5", "OC_FAKE_APPEND", "light:--drop-conn-on-sigusr1", NULL};
    if (!start_env(&r, "hub_proxy_drop", RECOVERY_OPTS, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "pipeline_l=1 pipeline_d=1 valid_l=1 valid_d=1"), 5000);
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    char sock[200], away[208];
    snprintf(sock, sizeof sock, "%s/hub.sock", r.rt);
    snprintf(away, sizeof away, "%s/hub.sock.away", r.rt);
    CHECK(rename(sock, away) == 0);
    CHECK(kill(lt, SIGUSR1) == 0);
    WAIT_FOR(flog_has(&r, "ev=RECONCILED comp=light", "fact=pipeline value=0"), 5000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "pipeline_l=0 pipeline_d=1 valid_l=0 valid_d=1"), 3000);
    CHECK(!flog_has(&r, "ev=SOURCE_DOWN comp=light", NULL));    /* the event really was dropped */
    CHECK(rename(away, sock) == 0);
    WAIT_FOR(flog_has(&r, "ev=REGAINED comp=light", "level=sensor after=reconnect"), 8000);
    CHECK(!flog_has(&r, "ev=RECOVERED comp=light", NULL));   /* routine regain, not process recovery */
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "pipeline_l=1 pipeline_d=1 valid_l=1 valid_d=1"), 3000);
    CHECK(counted_for(&r, "light") == 0 && counted_for(&r, "hub") == 0 && !gone(lt));
    finish(&r);
}

/* 5D.1: the hub's FIRST_SAMPLE, SOURCE_VALID and STORE_RECOVER events are all
 * dropped, for the first hub and for its replacement. Startup still completes
 * and every claim is reached from heartbeat evidence alone (ACTIVE bit + new
 * samples after a confirmed authorization; fresh all-OK reader samples;
 * STORE_OK bit); storage continues across the hub restart. */
static void e_reconcile_dropped_pipeline_sensor_storage(void)
{
    struct run r;
    /* R1: STORE_OK holds only while the capture's store is open, so the window must outlast the
     * heartbeat-delta reconciliation of pipeline and sensor (about 1.2 s under ASan); with 1000 ms
     * this test passed only because the closed store used to keep reporting STORE_OK. */
    const char *ex[] = {"--restart-backoff-ms", "200", "--capture-dir", "@CAP", "--capture-ms", "5000", NULL};
    const char *env[] = {"OC_FAKE_DROP_EVENTS", "7,9,11", NULL};
    if (!start_env(&r, "hub_proxy_drop", ex, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "pipeline_l=1 pipeline_d=1 valid_l=1 valid_d=1 storage=ok complete"),
             8000);
    char *f = slurp(r.flog);
    CHECK(line_with(f, "ev=PIPELINE_UP", NULL) < 0 && line_with(f, "ev=SENSOR_VALID", NULL) < 0);
    CHECK(line_with(f, "ev=STORE_RECOVER", NULL) < 0);
    CHECK(line_with(f, "ev=RECONCILED comp=light", "fact=pipeline value=1") >= 0);
    CHECK(line_with(f, "ev=RECONCILED comp=distance", "fact=pipeline value=1") >= 0);
    CHECK(line_with(f, "ev=RECONCILED comp=light", "fact=sensor value=1") >= 0);
    CHECK(line_with(f, "ev=RECONCILED comp=distance", "fact=sensor value=1") >= 0);
    CHECK(line_with(f, "ev=RECONCILED comp=hub", "fact=storage value=ok") >= 0);
    free(f);
    WAIT_FOR(out_has(&r, "CAPRESULT verdict=PASS", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(kill(hub, SIGKILL) == 0);
    expect_hub_replaced(&r, hub, 4, lt, ds);
    WAIT_FOR(flog_has(&r, "ev=RECOVERED comp=hub", "level=storage"), 5000);
    char *o = NULL;
    WAIT_FOR((free(o), o = slurp(r.out), count_lines(o, "CAPRESULT verdict=PASS", NULL) == 2), 20000);
    free(o);
    finish(&r);
}

/* 5D.1: STORE_FAIL is dropped; the hub's STORE_FAILED heartbeat bit still
 * reports the storage failure (real EFBIG from RLIMIT_FSIZE). */
static void e_reconcile_dropped_store_fail(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "200", "--capture-dir", "@CAP", "--capture-ms", "6000", NULL};
    const char *env[] = {"OC_FAKE_DROP_EVENTS", "6", "OC_FAKE_APPEND", "hub:--test-fsize-limit 10000", NULL};
    if (!start_env(&r, "hub_proxy_drop", ex, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=RECONCILED comp=hub", "fact=storage value=failed"), 15000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "storage=failed partial"), 3000);
    CHECK(!flog_has(&r, "ev=STORE_FAIL", NULL));
    CHECK(flog_has(&r, "ev=DEGRADED comp=hub", "reason=store_fail"));   /* Stage 2A A3: still a degradation */
    CHECK(counted_for(&r, "hub") == 0);                        /* a storage failure is not a process failure */
    finish(&r);
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "degraded=1"));
}

/* 5D.2: a routine flood (the distance sensor alternates OK/fault every sample
 * at 200 samples/s: SENSOR_FAIL, SENSOR_OK and DEGRADED lines far above the
 * routine rate) does not consume the critical budget: a restart storm that
 * ends EXHAUSTED and the supervisor's shutdown are fully evidenced, and the
 * suppression is accounted (routine only). */
static void e_critical_evidence_under_routine_flood(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "100", NULL};
    const char *env[] = {"OC_FAKE_FROM_INSTANCE", "4", "OC_FAKE_APPEND", "distance:--fault-every 2 --period-ms 5",
                         NULL};
    if (!start_env(&r, "light_exit", ex, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SUPPRESSED", NULL), 15000);      /* the routine budget is exhausted */
    nap(500);
    CHECK(kill(pid_on(&r, "ev=SPAWN ", "comp=light"), SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=RESTART_EXHAUSTED", "comp=light"), 20000);
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 10000);
    CHECK(exited_with(&r, 0));
    char *f = slurp(r.flog);
    CHECK(count_lines(f, "ev=RECOVERY_STATE comp=light", "counted=1") == 5);
    CHECK(count_lines(f, "ev=CHILD_EXIT comp=light", NULL) == 5);
    CHECK(count_lines(f, "ev=SPAWN comp=light", NULL) == 5);
    CHECK(count_lines(f, "ev=RESTART_EXHAUSTED", "comp=light") == 1);
    CHECK(line_with(f, "ev=SUPERVISOR_STOPPING", NULL) >= 0 && line_with(f, "ev=SUPERVISOR_STOP ", NULL) >= 0);
    CHECK(line_with(f, "ev=CHILD_EXIT comp=distance", "exit:0") >= 0 && line_with(f, "ev=CHILD_EXIT comp=hub", "exit:0") >= 0);
    {
        long last = -1;
        for (long o = line_with(f, "ev=SUPPRESSED", NULL); o >= 0; o = line_from(f, o + 1, "ev=SUPPRESSED", NULL))
            last = o;
        CHECK(last >= 0 && line_from(f, last, "ev=SUPPRESSED", "critical_total=0") == last);
    }
    CHECK(line_with(f, "ev=LOG_CLOSE", "suppressed_critical=0") >= 0);
    CHECK(line_with(f, "ev=LOG_CLOSE", "suppressed_total=0 ") < 0);   /* the flood really was suppressed */
    free(f);
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* Review regression (5D, finding 1): a sensor that flaps (fault every 200th
 * sample at 5 ms, i.e. once a second) while the hub's SOURCE_VALID events are
 * lost loses and regains validity again and again through reconciliation
 * (fresh all-OK samples). That is routine (RECONCILED / REGAINED), never
 * critical process recovery (RECOVERED), and nothing is counted, so a flapping
 * sensor cannot drain the critical budget. */
static void e_flapping_sensor_is_routine(void)
{
    struct run r;
    char app[64];                                               /* the sample period scales with the heartbeat */
    snprintf(app, sizeof app, "distance:--fault-every 200 --period-ms %u", 5u * g_scale);
    const char *env[] = {"OC_FAKE_DROP_EVENTS", "11", "OC_FAKE_APPEND", app, NULL};
    if (!start_env(&r, "hub_proxy_drop", RECOVERY_OPTS, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_count(&r, "ev=RECONCILED comp=distance", "fact=sensor value=1") >= 3, 15000 * g_scale);
    /* every restored validity rests on the hub's fresh-valid evidence */
    CHECK(flog_count(&r, "ev=RECONCILED comp=distance", "fact=sensor value=1") ==
          flog_count(&r, "ev=RECONCILED comp=distance", "reason=hub_fresh_valid"));
    CHECK(!flog_has(&r, "ev=RECOVERED comp=distance", NULL));
    CHECK(counted_for(&r, "distance") == 0);
    finish(&r);
    CHECK(flog_has(&r, "ev=LOG_CLOSE", "suppressed_critical=0"));
}

/* 5D.3: sustained invalid traffic (a malformed datagram every 20 ms from a live
 * light reader) is a protocol failure counted ONCE (FATAL), the owned pid is
 * killed and a clean replacement recovers. Isolated invalid datagrams (one per
 * second) are only counted. */
static void e_sustained_invalid_traffic(void)
{
    struct run r;
    const char *env[] = {"OC_FAKE_TO_INSTANCE", "1", "OC_FAKE_GARBAGE_MS", "20", NULL};
    if (!start_env(&r, "light_garbage", RECOVERY_OPTS, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    WAIT_FOR(flog_has(&r, "ev=PROTOCOL_VIOLATION comp=light", NULL), 10000);
    WAIT_FOR(flog_has(&r, "ev=CHILD_KILLED comp=light", "reason=FATAL"), 3000);
    expect_replaced(&r, "light", lt, 4);
    CHECK(counted_for(&r, "light") == 1 && flog_count(&r, "ev=PROTOCOL_VIOLATION", NULL) == 1);
    finish(&r);

    const char *env2[] = {"OC_FAKE_TO_INSTANCE", "1", "OC_FAKE_GARBAGE_MS", "1000", NULL};
    if (!start_env(&r, "light_garbage", RECOVERY_OPTS, env2))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    nap(6000 * (int)g_scale);
    CHECK(!flog_has(&r, "ev=PROTOCOL_VIOLATION", NULL) && counted_for(&r, "light") == 0);
    finish(&r);
    CHECK(last_value(&r, "ev=SUPERVISOR_COUNTERS", NULL, " rx_bad=") >= 4);   /* isolated ones were counted */
    CHECK(!flog_has(&r, "ev=SUPERVISOR_STOP ", "[trunc]") && !flog_has(&r, "ev=SUPERVISOR_COUNTERS", "[trunc]"));
}

/* 5D.3: complete channel draining cannot starve the others. A live light
 * reader floods valid-but-stale duplicate heartbeats (400 per heartbeat);
 * meanwhile distance and the hub are not judged hung, a killed distance reader
 * is reaped, authorized and replaced, and SIGTERM still stops everything
 * promptly. */
static void e_drain_fairness_under_flood(void)
{
    struct run r;
    const char *env[] = {"OC_FAKE_FLOOD_AFTER_MS", "1500", "OC_FAKE_FLOOD_COPIES", "400", NULL};
    if (!start_env(&r, "light_flood", RECOVERY_OPTS, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    nap(2500 * (int)g_scale);                                   /* the flood runs */
    CHECK(kill(ds, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=RECOVERED comp=distance", "level=sensor after=reader_restart"), 10000);
    nap(1500 * (int)g_scale);
    CHECK(counted_for(&r, "distance") == 1 && counted_for(&r, "light") == 0 && counted_for(&r, "hub") == 0);
    CHECK(last_value(&r, "ev=HB_SUMMARY comp=light", NULL, " stale=") > 1000);   /* the flood was real */
    uint64_t t0 = mono_ms();
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 10000);
    fprintf(stderr, "  SIGTERM under flood: stopped in %llu ms\n", (unsigned long long)(mono_ms() - t0));
    CHECK(exited_with(&r, 0) && mono_ms() - t0 < 5000u * g_scale);
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* ---- S4.5D mutation-survivor regressions (targeted) ---- */

/* Retirement: the hub replays the dead light instance's SOURCE_UP, FIRST_SAMPLE
 * and SOURCE_VALID right after its SOURCE_DOWN, i.e. after the crash and before
 * any replacement is authorized (backoff 3 s keeps that window open). They are
 * stale (the instance is retired) and claim nothing, not even a log line. */
static void e_retired_instance_events_after_crash(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "3000", NULL};
    char delay[16];
    snprintf(delay, sizeof delay, "%u", 300u * g_scale);      /* replay after the reap (review: no race) */
    const char *env[] = {"OC_FAKE_REPLAY_DELAY_MS", delay, NULL};
    if (!start_env(&r, "hub_proxy_stale_after_down", ex, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    CHECK(kill(lt, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=STALE_INSTANCE_EVENT", "event=FIRST_SAMPLE source=1 inst=1 current=1"), 5000);
    expect_replaced(&r, "light", lt, 4);
    char *f = slurp(r.flog);
    long crash = line_with(f, "ev=RECOVERY_STATE comp=light", "reason=CRASH");
    long ra = line_from(f, crash, "ev=RESTART_AUTHORIZE comp=light", NULL);
    CHECK(crash >= 0 && ra > crash);
    CHECK(line_from(f, crash, "ev=STALE_INSTANCE_EVENT", "event=SOURCE_VALID source=1 inst=1 current=1") > crash);
    long pup = line_from(f, crash, "ev=PIPELINE_UP comp=light", NULL);
    long sv = line_from(f, crash, "ev=SENSOR_VALID comp=light", NULL);
    long su = line_from(f, crash, "ev=SOURCE_UP comp=light", NULL);
    CHECK(pup > ra && sv > ra && su > ra);                       /* nothing for the dead instance */
    free(f);
    finish(&r);
}

/* Reconciliation needs NEW samples: a light reader that samples every 3 s,
 * with FIRST_SAMPLE and SOURCE_VALID dropped. ACTIVE alone is not a pipeline;
 * every pipeline restored from heartbeats shows at least one new sample. */
static void e_reconcile_needs_new_samples(void)
{
    struct run r;
    const char *env[] = {"OC_FAKE_DROP_EVENTS", "9,11", "OC_FAKE_APPEND", "light:--period-ms 3000", NULL};
    if (!start_env(&r, "hub_proxy_drop", RECOVERY_OPTS, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=RECONCILED comp=light", "fact=pipeline value=1"), 8000);
    CHECK(flog_count(&r, "ev=RECONCILED", "fact=pipeline value=1") ==
          flog_count(&r, "ev=RECONCILED", "new_samples=+") );
    CHECK(!flog_has(&r, "ev=RECONCILED", "new_samples=+0 "));
    finish(&r);
}

/* Reconciliation needs the ACK: the replacement hub applies the survivors'
 * re-authorizations at once but its ACKs are held 1.5 s; the readers reconnect
 * and deliver samples meanwhile. Pipelines (FIRST_SAMPLE dropped) are restored
 * only after the matching ACK. */
static void e_reconcile_waits_for_ack(void)
{
    struct run r;
    char ack[16], hold[16];
    snprintf(ack, sizeof ack, "%u", 5000u * g_scale);
    snprintf(hold, sizeof hold, "%u", 1500u * g_scale);
    const char *ex[] = {"--restart-backoff-ms", "200", "--ack-timeout-ms", ack, NULL};
    const char *env[] = {"OC_FAKE_DROP_EVENTS", "9,11", "OC_FAKE_HOLD_ACK_MS", hold, NULL};
    if (!start_env(&r, "hub_proxy_drop", ex, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    CHECK(kill(hub, SIGKILL) == 0);
    WAIT_FOR(flog_count(&r, "ev=REAUTHORIZED", NULL) == 2, 15000);
    /* 2 pipeline reconciliations at startup (FIRST_SAMPLE dropped) + 2 after the hub restart */
    WAIT_FOR(flog_count(&r, "ev=RECONCILED", "fact=pipeline value=1") >= 4, 8000);
    char *f = slurp(r.flog);
    long rh = line_with(f, "ev=RESTART_HUB", NULL);
    for (int k = 0; k < 2; k++) {
        const char *comp = k == 0 ? "comp=light" : "comp=distance";
        char a[64], b[64];
        snprintf(a, sizeof a, "ev=REAUTHORIZED %s", comp);
        snprintf(b, sizeof b, "ev=RECONCILED %s", comp);
        long ok = line_from(f, rh, a, NULL), rec = line_from(f, rh, b, "fact=pipeline value=1");
        CHECK(ok > rh && rec > ok);                               /* never before the matching ACK */
    }
    free(f);
    finish(&r);
}

/* A DEGRADED reader voids sensor validity even when its SENSOR_FAIL event is
 * lost (a light proxy drops it); the sensor alternates fault/OK every sample. */
static void e_reconcile_degraded_reader(void)
{
    struct run r;
    /* Alternate fault/OK every sample at 200 ms (x scale): slow enough that the routine log
     * budget is not flooded (a flood suppresses the routine RECONCILED notes this test reads). */
    char app[64];
    snprintf(app, sizeof app, "light:--fault-every 2 --period-ms %u", 200u * g_scale);
    const char *env[] = {"OC_FAKE_DROP_EVENTS", "2", "OC_FAKE_APPEND", app, NULL};
    if (!start_env(&r, "light_proxy_drop", RECOVERY_OPTS, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=RECONCILED comp=light", "fact=sensor value=0 reason=reader_degraded"), 10000);
    CHECK(!flog_has(&r, "ev=SUPPRESSED", NULL));
    CHECK(!flog_has(&r, "ev=SENSOR_FAIL comp=light", NULL));    /* the event really was lost */
    CHECK(counted_for(&r, "light") == 0);
    finish(&r);
}

/* Contract (5D focused check): sensor validity means the HUB accepted fresh OK
 * samples from the current authorized instance, not that the reader is
 * healthy. Here the light reader is healthy and sending OK samples, the hub's
 * SOURCE_VALID events are lost, and the hub heartbeat never reports a fresh
 * valid LIGHT sample (bit cleared by the proxy): validity must never be
 * restored, while reader-side health is reported as ok separately. */
static void e_validity_requires_hub_evidence(void)
{
    struct run r;
    const char *env[] = {"OC_FAKE_DROP_EVENTS", "11", "OC_FAKE_CLEAR_HUB_BITS", "16", NULL};
    if (!start_env(&r, "hub_proxy_drop", RECOVERY_OPTS, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=RECONCILED comp=distance", "fact=sensor value=1"), 8000);   /* control: distance ok */
    nap(3000 * (int)g_scale);
    CHECK(!flog_has(&r, "ev=RECONCILED comp=light", "fact=sensor value=1"));
    CHECK(!flog_has(&r, "ev=SYSTEM_STATE", "valid_l=1"));
    CHECK(flog_has(&r, "ev=SYSTEM_STATE", "pipeline_l=1 pipeline_d=1 valid_l=0 valid_d=1"));
    CHECK(flog_has(&r, "ev=SYSTEM_STATE", "reader_l=ok"));       /* reader health is not validity */
    finish(&r);
}

/* Contract: validity established by a SOURCE_VALID event does not outlive the
 * hub's evidence. After startup (events intact) the hub stops reporting a
 * fresh valid LIGHT sample, with no SENSOR_FAIL or SOURCE_DOWN: validity is
 * voided by reconciliation while the reader stays healthy. */
static void e_stale_validity_expires(void)
{
    struct run r;
    char after[16];
    snprintf(after, sizeof after, "%u", 4000u * g_scale);
    const char *env[] = {"OC_FAKE_CLEAR_HUB_BITS", "16", "OC_FAKE_CLEAR_AFTER_MS", after, NULL};
    if (!start_env(&r, "hub_proxy_drop", RECOVERY_OPTS, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SENSOR_VALID comp=light", NULL), 5000);
    WAIT_FOR(flog_has(&r, "ev=RECONCILED comp=light", "fact=sensor value=0 reason=hub_no_fresh_valid_sample"), 10000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "valid_l=0 valid_d=1"), 3000);
    CHECK(flog_has(&r, "ev=SYSTEM_STATE", "reader_l=ok"));
    CHECK(counted_for(&r, "light") == 0);
    finish(&r);
}

static long long out_last(struct run *r, const char *a, const char *b, const char *key);

/* Offset of the first line at or after `from` that contains a, b and c, or -1. */
static long line3(const char *text, long from, const char *a, const char *b, const char *c)
{
    for (long o = line_from(text, from, a, b); o >= 0; o = line_from(text, o + 1, a, b))
        if (line_with(text + o, c, NULL) == 0)
            return o;
    return -1;
}

static long long g_tree_bytes;

static int tree_add(const char *path, const struct stat *st, int flag, struct FTW *ftw)
{
    (void)path;
    (void)ftw;
    if (flag == FTW_F)
        g_tree_bytes += (long long)st->st_size;
    return 0;
}

/* Total size of the regular files under dir, or -1. */
static long long dir_bytes(const char *dir)
{
    g_tree_bytes = 0;
    return nftw(dir, tree_add, 16, FTW_PHYS) == 0 ? g_tree_bytes : -1;
}

/* ---- Stage 2B: hardware health, measurement validity, readiness ----
 * The readers classify every sample (oc_distance_health, oc_light_health):
 * only FAULT (or an input the classifier rejects) is a sensor failure. A
 * working sensor without a usable measurement (no distance target, a
 * saturated light code) is healthy hardware with no valid measurement:
 * no SENSOR_FAIL, not DEGRADED, reader_X=ok, valid_X=0. SYSTEM_STATE's
 * service= token is hardware/service readiness (every process ready, both
 * pipelines up, both readers' hardware healthy on fresh current-instance
 * evidence, storage ok or n/a); complete/partial keeps its meaning (also
 * both measurements valid). */

/* A pass-through hub proxy (drops nothing), so OC_FAKE_APPEND reaches the
 * real readers. */
static bool start_append(struct run *r, const char *app, const char *const *extra)
{
    const char *env[] = {"OC_FAKE_DROP_EVENTS", "99", "OC_FAKE_APPEND", app, NULL};
    return start_env(r, "hub_proxy_drop", extra, env);
}

/* Shared body: one reader (`role`) gives a healthy-but-invalid reading from
 * its second sample on (distance: RANGE_ERR NO_CONVERGE = no target; light:
 * SATURATED). Healthy idle operation: never a sensor failure, never
 * degraded, service ready without a valid measurement; the non-OK samples
 * are still counted (reader non_ok) and are not hardware faults. */
static void healthy_without_measurement(const char *role)
{
    struct run r;
    char app[64], fail[48], vtok[16], htok[32];
    snprintf(app, sizeof app, "%s:--sim-invalid-after-ms 1", role);
    snprintf(fail, sizeof fail, "ev=SENSOR_FAIL comp=%s", role);
    const bool light = strcmp(role, "light") == 0;
    snprintf(vtok, sizeof vtok, "valid_%s=0", light ? "l" : "d");
    snprintf(htok, sizeof htok, "reader_%s=ok", light ? "l" : "d");
    if (!start_append(&r, app, RECOVERY_OPTS))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", vtok) && flog_has(&r, "ev=SYSTEM_STATE", "service=ok"), 10000);
    nap(2000 * (int)g_scale);
    char *f = slurp(r.flog);
    const long st = line3(f, 0, "ev=SYSTEM_STATE", vtok, "service=ok");     /* one line: both */
    CHECK(st >= 0);
    CHECK(st >= 0 && line_with(f + st, htok, NULL) == 0);
    CHECK(st >= 0 && line_with(f + st, " partial ", NULL) == 0);           /* not complete */
    CHECK(line_with(f, fail, NULL) < 0);
    CHECK(line_with(f, "ev=DEGRADED", NULL) < 0);
    CHECK(line_with(f, "ev=SYSTEM_STATE", light ? "reader_l=failing" : "reader_d=failing") < 0);
    free(f);
    CHECK(counted_for(&r, role) == 0);
    finish(&r);
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "degraded=0"));
    char sum[48];
    snprintf(sum, sizeof sum, "SUMMARY role=%s", role);
    CHECK(out_last(&r, sum, NULL, " non_ok=") > 0);                            /* accounting kept */
    CHECK(out_last(&r, sum, NULL, " hw_fault=") == 0);                         /* not a hardware fault */
}

static void e_health_no_target_is_healthy(void)
{
    healthy_without_measurement("distance");
}

static void e_health_light_saturation_is_not_a_fault(void)
{
    healthy_without_measurement("light");
}

/* Shared body: the distance sensor alternates a genuine hardware fault
 * (TIMEOUT) with `then` (no target, or a valid range) every 400 ms (x scale),
 * so heartbeats see both. Each fault is a SENSOR_FAIL and degrades the run
 * (historical degraded=1); hardware health recovers (SENSOR_OK, then
 * reader_d=ok) in both cases, but only a valid range restores the
 * measurement (SENSOR_VALID, valid_d=1, complete). */
static void fault_then(bool valid_after)
{
    struct run r;
    char app[96];
    snprintf(app, sizeof app, "distance:--fault-every 2 --period-ms %u%s", 400u * g_scale,
             valid_after ? "" : " --sim-invalid-after-ms 1");
    if (!start_append(&r, app, RECOVERY_OPTS))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SENSOR_OK comp=distance", NULL), 10000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "reader_d=failing"), 10000);
    nap(3000 * (int)g_scale);
    char *f = slurp(r.flog);
    const long sf = line_with(f, "ev=SENSOR_FAIL comp=distance", "status=4");     /* TIMEOUT */
    const long fl = line_with(f, "ev=SYSTEM_STATE", "reader_d=failing");
    CHECK(sf >= 0 && fl >= 0);
    CHECK(line3(f, 0, "ev=SYSTEM_STATE", "reader_d=failing", "service=partial") == fl);   /* not ready */
    CHECK(line_from(f, sf, "ev=SENSOR_OK comp=distance", "hardware healthy again") > sf);
    CHECK(line_from(f, sf, "ev=DEGRADED comp=distance", "reason=sensor_fail") > sf);
    const long ok = line_from(f, fl, "ev=SYSTEM_STATE", "reader_d=ok");            /* hardware recovered */
    CHECK(ok > fl);
    if (valid_after) {
        /* measurement recovered: the hub accepted an OK sample after a fault (SENSOR_VALID per
         * event; a 400 ms valid spell is shorter than SYSTEM_STATE's 1 s coalescing of
         * improvements, so valid_d=1 need not appear in a SYSTEM_STATE line here) */
        const long so = line_from(f, sf, "ev=SENSOR_OK comp=distance", NULL);
        CHECK(so > sf && line_from(f, so, "ev=SENSOR_VALID comp=distance", NULL) > so);
    } else {
        CHECK(line_from(f, sf, "ev=SENSOR_VALID comp=distance", NULL) < 0);        /* hardware only */
        CHECK(line_from(f, sf, "ev=SYSTEM_STATE", "valid_d=1") < 0);
        CHECK(line_from(f, sf, "ev=SYSTEM_STATE", " complete ") < 0);
        CHECK(line3(f, fl, "ev=SYSTEM_STATE", "reader_d=ok", "service=ok") >= ok);   /* service, not validity */
    }
    free(f);
    CHECK(counted_for(&r, "distance") == 0);                                       /* no restart */
    finish(&r);
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "degraded=1"));                      /* historical */
    CHECK(out_last(&r, "SUMMARY role=distance", NULL, " hw_fault=") > 0);
}

static void e_health_fault_recovers_to_no_range(void)
{
    fault_then(false);
}

static void e_health_fault_recovers_to_valid(void)
{
    fault_then(true);
}

/* Missing evidence: a READY light reader whose heartbeats show no classified
 * sample (attempted=0; proxy) never counts as healthy, so the service is
 * never ready, while measurement validity (hub evidence) is unaffected. */
static void e_health_requires_reader_evidence(void)
{
    struct run r;
    const char *env[] = {"OC_FAKE_DROP_EVENTS", "99", "OC_FAKE_ZERO_READER_ATTEMPTED", "1", NULL};
    if (!start_env(&r, "light_proxy_drop", RECOVERY_OPTS, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "valid_l=1 valid_d=1"), 8000);
    nap(2000 * (int)g_scale);
    CHECK(flog_has(&r, "ev=SYSTEM_STATE", "reader_l=starting"));
    CHECK(!flog_has(&r, "ev=SYSTEM_STATE", "reader_l=ok"));
    CHECK(!flog_has(&r, "ev=SYSTEM_STATE", "service=ok"));
    CHECK(flog_has(&r, "ev=SYSTEM_STATE", "reader_d=ok"));                      /* control */
    finish(&r);
}

/* Previous-instance evidence: after the distance reader dies, its health is
 * gone (reader_d=down, service=partial) and only the replacement's own
 * heartbeats can make it healthy again, after its spawn and readiness. */
static void e_health_not_inherited_by_replacement(void)
{
    struct run r;
    if (!start(&r, NULL, RECOVERY_OPTS))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "service=ok"), 8000);
    pid_t ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(kill(ds, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=CHILD_READY comp=distance", "inst=4"), 10000);
    WAIT_FOR(flog_count(&r, "ev=SYSTEM_STATE", "service=ok") >= 2, 8000);
    char *f = slurp(r.flog);
    const long ce = line_with(f, "ev=CHILD_EXIT comp=distance", NULL);
    const long down = line_from(f, ce, "ev=SYSTEM_STATE", "reader_d=down");
    const long sp = line_from(f, ce, "ev=SPAWN comp=distance", "inst=4");
    const long rd = line_from(f, sp, "ev=CHILD_READY comp=distance", "inst=4");
    CHECK(ce >= 0 && down > ce && sp > ce && rd > sp);
    CHECK(down >= 0 && line_with(f + down, "service=partial", NULL) == 0);
    const long back = line_from(f, ce, "ev=SYSTEM_STATE", "reader_d=ok");
    CHECK(back > rd);                                       /* nothing healthy before the new instance */
    CHECK(line_from(f, ce, "ev=SYSTEM_STATE", "service=ok") >= back);
    free(f);
    finish(&r);
}

/* ---- S4.6: orderly shutdown, parent death, cleanup ---- */

/* SIGTERM: every policy is stopped, readers get SHUTDOWN (bounded grace) and
 * exit before the hub gets its SHUTDOWN; the hub finishes and synchronizes the
 * running capture (read back after reopen); every child exits 0 by itself:
 * shutdown=clean. */
static void e_orderly_shutdown(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "200", "--capture-dir", "@CAP", "--capture-ms", "60000",
                        "--capture-arm-timeout-ms", "60000", NULL};
    if (!start(&r, NULL, ex))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    nap(1500 * (int)g_scale);                                   /* the capture window is running */
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 15000);
    CHECK(exited_with(&r, 0));
    CHECK(gone(hub) && gone(lt) && gone(ds));
    char *f = slurp(r.flog);
    long st = line_with(f, "ev=SUPERVISOR_STOPPING", NULL);
    long shl = line_from(f, st, "ev=SHUTDOWN_SENT comp=light", NULL);
    long shd = line_from(f, st, "ev=SHUTDOWN_SENT comp=distance", NULL);
    long xl = line_from(f, st, "ev=CHILD_EXIT comp=light", "exit:0");
    long xd = line_from(f, st, "ev=CHILD_EXIT comp=distance", "exit:0");
    long shh = line_from(f, st, "ev=SHUTDOWN_SENT comp=hub", NULL);
    long xh = line_from(f, st, "ev=CHILD_EXIT comp=hub", "exit:0");
    CHECK(st >= 0 && shl > st && shd > st);
    CHECK(xl > shl && xd > shd && shh > xl && shh > xd && xh > shh);   /* readers first, then the hub */
    CHECK(line_from(f, st, "ev=RECOVERY_STATE", "counted=1") < 0);
    CHECK(line_with(f, "ev=SUPERVISOR_STOP ", "shutdown=clean exited=3 killed=0 kill_pending=0 failed=0") >= 0);
    CHECK(line_with(f, "ev=SUPERVISOR_STOP ", "[trunc]") < 0);   /* the outcome must never be cut off */
    /* R1: the capture is interrupted by the shutdown (a capture failure, not a storage failure) */
    CHECK(line_with(f, "ev=STORE_FAIL", NULL) < 0 && line_with(f, "storage=failed", NULL) < 0);
    free(f);
    char *o = slurp(r.out);
    CHECK(line_with(o, "CAPRESULT verdict=FAIL", "INTERRUPTED") >= 0);
    CHECK(line_with(o, "STORE_FAIL ", NULL) < 0);
    CHECK(line_with(o, "EVENT ev=CONTROL_STOP reason=SHUTDOWN", NULL) >= 0);
    long rb = line_with(o, "CAPRB pass=reopen done=1 rc=0", NULL);
    CHECK(rb >= 0 && line_from(o, rb, "CAPRB pass=reopen", " records=0 ") != rb);   /* data synced */
    CHECK(line_with(o, "SUMMARY role=supervisor exit=0", "shutdown=clean") >= 0);
    free(o);
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* SIGTERM in the first startup phase (the hub never becomes ready: a silent
 * initial hub that also ignores SHUTDOWN): no reader is spawned, the hub is
 * SIGKILLed after the grace and reaped; exit 0, shutdown=forced. */
static void e_sigterm_before_hub_ready(void)
{
    struct run r;
    const char *ex[] = {"--startup-timeout-ms", "60000", "--teardown-ms", "500", NULL};
    if (!start(&r, "hub_silent", ex))
        return;
    WAIT_FOR(flog_has(&r, "ev=SPAWN ", "comp=hub"), 5000);
    nap(300);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 6000);
    CHECK(exited_with(&r, 0) && gone(hub));
    CHECK(flog_count(&r, "ev=SPAWN ", "comp=light") == 0 && flog_count(&r, "ev=SPAWN ", "comp=distance") == 0);
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "startup_complete=0"));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "shutdown=forced exited=0 killed=1 kill_pending=0"));
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* SIGSTOPped children cannot obey SHUTDOWN: after the grace they are SIGKILLed
 * (which a stopped process cannot ignore) and reaped; bounded;
 * shutdown=forced. */
static void e_shutdown_escalates_stopped_children(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "200", "--teardown-ms", "500", NULL};
    if (!start(&r, NULL, ex))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub"), lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    CHECK(kill(lt, SIGSTOP) == 0 && kill(hub, SIGSTOP) == 0);
    uint64_t t0 = mono_ms();
    kill(r.pid, SIGTERM);                                       /* before any hang is detected */
    WAIT_FOR(sup_exited(&r), 8000);
    uint64_t dt = mono_ms() - t0;
    fprintf(stderr, "  shutdown with two stopped children: %llu ms (teardown-ms 500)\n", (unsigned long long)dt);
    CHECK(exited_with(&r, 0) && gone(lt) && gone(hub));
    if (!g_valgrind)
        CHECK(dt < (500u + 500u + 2u * 1000u + 1500u) * g_scale);
    CHECK(flog_has(&r, "ev=CHILD_KILLED comp=light", "reason=shutdown_grace_expired"));
    CHECK(flog_has(&r, "ev=CHILD_KILLED comp=hub", "reason=shutdown_grace_expired"));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "shutdown=forced exited=1 killed=2 kill_pending=0"));
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* A second SIGTERM during the grace period skips the rest of it. */
static void e_second_signal_skips_grace(void)
{
    struct run r;
    const char *ex[] = {"--ack-timeout-ms", "60000", "--teardown-ms", "20000", NULL};
    if (!start(&r, "hub_stubborn", ex))
        return;
    WAIT_FOR(flog_has(&r, "ev=AUTHORIZE", NULL), 5000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    uint64_t t0 = mono_ms();
    kill(r.pid, SIGTERM);
    WAIT_FOR(flog_has(&r, "ev=SHUTDOWN_SENT comp=hub", NULL), 3000);
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 6000);
    uint64_t dt = mono_ms() - t0;
    CHECK(exited_with(&r, 0) && gone(hub) && dt < 6000u * g_scale);
    CHECK(flog_has(&r, "ev=CHILD_KILLED comp=hub", "reason=second_signal"));
    fprintf(stderr, "  second SIGTERM: stopped after %llu ms (teardown-ms 20000)\n", (unsigned long long)dt);
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* A child stuck in the kernel (simulated: both its policy SIGKILL and the
 * teardown SIGKILL are swallowed by the test seam) is reported KILL_PENDING and
 * left behind: shutdown=incomplete, exit 4. User space cannot always terminate
 * a process; the supervisor says so instead of claiming a clean stop. */
static void e_shutdown_incomplete_kill_pending(void)
{
    struct run r;
    g_sup_bin = g_abs_seam;
    const char *ex[] = {"--restart-backoff-ms", "200", "--teardown-ms", "500", "--test-child-exe", g_abs_bin, NULL};
    const char *env[] = {"OC_SEAM_SWALLOW_KILL_ROLE", "light", "OC_SEAM_SWALLOW_KILL_COUNT", "2", NULL};
    bool ok = start_env(&r, NULL, ex, env);
    g_sup_bin = NULL;
    if (!ok)
        return;
    r.expect_leftovers = true;                                  /* the stuck reader survives the supervisor */
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    CHECK(kill(lt, SIGSTOP) == 0);
    WAIT_FOR(flog_has(&r, "ev=KILL_PENDING", "comp=light"), 6000);
    kill(r.pid, SIGTERM);
    /* (After the supervisor exits, the kernel sends SIGHUP + SIGCONT to its now-orphaned
     * process group because it contains a stopped member, which ends this SIMULATED stuck
     * child; a process truly blocked in the kernel would not be released that way, so its
     * later fate is not asserted.) */
    WAIT_FOR(sup_exited(&r), 10000);
    CHECK(exited_with(&r, 4));
    CHECK(flog_has(&r, "ev=KILL_PENDING", "left unreaped at exit"));
    {   /* the child was really never killed: the seam swallowed BOTH SIGKILLs */
        char *e = slurp(r.err);
        char want[96];
        snprintf(want, sizeof want, "swallowed SIGKILL to pid %d (role light), 2/2", (int)lt);
        CHECK(strstr(e, want) != NULL);
        free(e);
    }
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "shutdown=incomplete"));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "kill_pending=1"));
    CHECK(out_has(&r, "SUMMARY role=supervisor exit=4", "shutdown=incomplete"));
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);                                    /* kills the leftover (test cleanup) */
}

/* The supervisor dies unexpectedly (SIGKILL): responsive children exit by
 * themselves (control EOF), and so does a child that never reads its control
 * channel (parent-death signal); nothing of the run is left. */
static void e_parent_death_children_exit(void)
{
    for (int k = 0; k < 2; k++) {
        struct run r;
        if (!start(&r, k == 0 ? NULL : "light_deaf", RECOVERY_OPTS))
            return;
        WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
        pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
        pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
        CHECK(kill(r.pid, SIGKILL) == 0);
        WAIT_FOR(sup_exited(&r), 3000);
        uint64_t t0 = mono_ms();
        WAIT_FOR(gone(hub) && gone(lt) && gone(ds), 5000);
        fprintf(stderr, "  run %d (%s): children gone %llu ms after the supervisor's SIGKILL\n", k,
                k == 0 ? "real children" : "deaf light proxy", (unsigned long long)(mono_ms() - t0));
        if (failures != 0)
            dump(&r);
        stop_and_reap(&r, 1000);                                /* also checks the run's group drained */
    }
}

/* SIGTERM while a reader's replacement waits for its authorization ACK: no
 * replacement is spawned; the others stop cleanly. */
static void e_shutdown_during_reader_recovery(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "200", "--ack-timeout-ms", "60000", NULL};
    if (!start(&r, "hub_proxy_noack", ex))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    CHECK(kill(pid_on(&r, "ev=SPAWN ", "comp=light"), SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=RESTART_AUTHORIZE", "inst=4"), 5000);
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 10000);
    CHECK(exited_with(&r, 0));
    CHECK(flog_count(&r, "ev=SPAWN ", "comp=light") == 1);
    CHECK(flog_has(&r, "ev=RECOVERY_STATE comp=light", "to=STOPPED"));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "shutdown=clean exited=2 killed=0 kill_pending=0"));
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* Review regression (Slice 7): a hub that dies abnormally while the readers are
 * being stopped stays in the accounting and makes the shutdown not clean. The
 * light reader is SIGSTOPped so the readers' phase lasts the grace. */
static void e_shutdown_counts_abnormal_exit(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "200", "--teardown-ms", "1500", NULL};
    if (!start(&r, NULL, ex))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub"), lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    CHECK(kill(lt, SIGSTOP) == 0);
    kill(r.pid, SIGTERM);
    WAIT_FOR(flog_has(&r, "ev=SHUTDOWN_SENT comp=light", NULL), 3000);
    CHECK(kill(hub, SIGKILL) == 0);                             /* during the readers' grace */
    WAIT_FOR(sup_exited(&r), 10000);
    CHECK(exited_with(&r, 0));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "shutdown=forced exited=1 killed=1 kill_pending=0 failed=1"));
    CHECK(!flog_has(&r, "ev=SHUTDOWN_SENT comp=hub", NULL));    /* nothing to stop any more */
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* Review regression (Slice 7): a live child whose control channel is already
 * closed (light_detach) gets SIGTERM as its stop request instead of waiting for
 * the SIGKILL. Timing-dependent: if the policy kills the detached child before
 * SIGTERM reaches the supervisor (its 200 ms control-EOF grace), the case did
 * not arise and is reported, not failed. */
static void e_shutdown_stop_request_without_channel(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "200", "--teardown-ms", "3000", NULL};
    const char *env[] = {"OC_FAKE_DETACH_MS", "2500", "OC_FAKE_TO_INSTANCE", "1", NULL};
    if (!start_env(&r, "light_detach", ex, env))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=CONTROL_EOF comp=light", NULL), 8000);
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 10000);
    CHECK(exited_with(&r, 0));
    char *f = slurp(r.flog);
    long stop = line_with(f, "ev=SUPERVISOR_STOPPING", NULL);
    if (line_with(f, "ev=CHILD_KILLED comp=light", "reason=CONTROL_EOF") >= 0 &&
        line_with(f, "ev=CHILD_KILLED comp=light", "reason=CONTROL_EOF") < stop) {
        fprintf(stderr, "  inconclusive: the policy killed the detached reader first (not a failure)\n");
    } else {
        CHECK(line_from(f, stop, "ev=SHUTDOWN_SENT comp=light", "via=SIGTERM") > stop);
        CHECK(line_from(f, stop, "ev=CHILD_KILLED comp=light", NULL) < 0);   /* no SIGKILL needed */
        CHECK(line_with(f, "ev=SUPERVISOR_STOP ", "shutdown=clean exited=3 killed=0 kill_pending=0 failed=0") >= 0);
        fprintf(stderr, "  case arose: a live reader with a closed channel at shutdown (checked above)\n");
    }
    free(f);
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* The hub cannot come back (every replacement hub exits at once): its own
 * budget is exhausted after 5 failures. Meanwhile a crashed reader's
 * replacement is DEFERRED (never authorized at a hub that is not ready),
 * counted once, and its budget is untouched; the other reader survives. */
static void e_hub_unavailable_defers(void)
{
    struct run r;
    setenv("OC_FAKE_FROM_INSTANCE", "4", 1);
    bool ok = start(&r, "hub_exit", RECOVERY_OPTS);
    unsetenv("OC_FAKE_FROM_INSTANCE");
    if (!ok)
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub"), lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    pid_t ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(kill(hub, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=CHILD_EXIT", "comp=hub"), 5000);
    CHECK(kill(lt, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=RESTART_DEFERRED", "reason=hub_unavailable"), 5000);
    WAIT_FOR(flog_has(&r, "ev=RESTART_EXHAUSTED", "comp=hub"), 20000);
    long c0 = cpu_ticks(r.pid);
    nap(2000);
    long c1 = cpu_ticks(r.pid);
    if (!g_valgrind)
        CHECK(c0 >= 0 && c1 >= 0 && c1 - c0 < 30);
    char *f = slurp(r.flog);
    CHECK(count_lines(f, "ev=RESTART_DEFERRED", NULL) == 1);
    CHECK(count_lines(f, "ev=SPAWN ", "comp=light") == 1);
    CHECK(line_with(f, "ev=RESTART_AUTHORIZE", NULL) < 0 && line_with(f, "ev=REAUTHORIZE", NULL) < 0);
    CHECK(line_with(f, "ev=RESTART_EXHAUSTED", "comp=light") < 0);
    free(f);
    CHECK(counted_for(&r, "light") == 1 && counted_for(&r, "hub") == 5 && counted_for(&r, "distance") == 0);
    CHECK(!gone(ds));
    CHECK(flog_has(&r, "ev=SYSTEM_STATE", "hub=EXHAUSTED light=BACKOFF distance=READY"));
    finish(&r);
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP", "hub_policy=EXHAUSTED light_policy=BACKOFF distance_policy=READY"));
}

/* The hub never acknowledges authorizations after startup: each missed
 * --ack-timeout-ms deadline is a counted failure of the HUB (restarted with a
 * fresh instance, re-authorization re-sent with a fresh auth_seq), never of a
 * reader; no reader is spawned without its ACK; the hub's budget ends it. */
static void e_hub_unacknowledged_authorization(void)
{
    struct run r;
    char ack[16];
    snprintf(ack, sizeof ack, "%u", 1000u * g_scale);
    const char *ex[] = {"--restart-backoff-ms", "200", "--ack-timeout-ms", ack, NULL};
    if (!start(&r, "hub_proxy_noack", ex))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(kill(lt, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=RESTART_AUTHORIZE", "inst=4"), 5000);
    WAIT_FOR(flog_has(&r, "ev=HUB_AUTH_FAILURE comp=light", "reason=unacknowledged"), 8000);
    WAIT_FOR(flog_has(&r, "ev=RESTART_EXHAUSTED", "comp=hub"), 40000);
    char *f = slurp(r.flog);
    CHECK(count_lines(f, "ev=SPAWN ", "comp=light") == 1);       /* no spawn without the ACK */
    CHECK(line_with(f, "ev=AUTH_ACK comp=light", "inst=4") < 0);
    CHECK(line_with(f, "ev=REAUTHORIZE comp=distance", NULL) >= 0);
    CHECK(line_with(f, "ev=RESTART_EXHAUSTED", "comp=light") < 0);
    free(f);
    CHECK(counted_for(&r, "light") == 1 && counted_for(&r, "distance") == 0 && counted_for(&r, "hub") == 5);
    CHECK(!gone(ds) && flog_count(&r, "ev=SPAWN ", "comp=distance") == 1);
    finish(&r);
}

/* Old-instance hub events replayed after the replacement was authorized are
 * rejected as stale and claim nothing; only the new instance's events count. */
static void e_stale_instance_after_replacement(void)
{
    struct run r;
    if (!start(&r, "hub_proxy_stale", RECOVERY_OPTS))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR(flog_has(&r, "ev=SENSOR_VALID", "comp=light"), 5000);
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    CHECK(kill(lt, SIGKILL) == 0);
    expect_replaced(&r, "light", lt, 4);
    char *f = slurp(r.flog);
    long auth = line_with(f, "ev=RESTART_AUTHORIZE", "inst=4");
    long sp = line_from(f, auth, "ev=SPAWN ", "inst=4");
    CHECK(line_from(f, auth, "ev=STALE_INSTANCE_EVENT", "event=FIRST_SAMPLE source=1 inst=1 current=4") > auth);
    CHECK(line_from(f, auth, "ev=STALE_INSTANCE_EVENT", "event=SOURCE_VALID source=1 inst=1 current=4") > auth);
    long pl = line_from(f, auth, "ev=PIPELINE_UP", "comp=light");
    long sv = line_from(f, auth, "ev=SENSOR_VALID", "comp=light");
    CHECK(pl > sp && sv > sp);                                    /* nothing claimed for the old instance */
    free(f);
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 10000);
    CHECK(exited_with(&r, 0));
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* Shutdown cannot trigger a restart: SIGTERM while a crashed reader waits in
 * backoff, and the readers' own exits during teardown, spawn nothing and
 * count nothing. */
static void e_shutdown_no_restart(void)
{
    struct run r;
    const char *ex[] = {"--restart-backoff-ms", "3000", NULL};
    if (!start(&r, NULL, ex))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light");
    CHECK(kill(lt, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=RECOVERY_STATE comp=light", "reason=CRASH"), 5000);
    kill(r.pid, SIGTERM);
    WAIT_FOR(sup_exited(&r), 10000);
    CHECK(exited_with(&r, 0));
    nap(500);
    char *f = slurp(r.flog);
    long stop = line_with(f, "ev=SUPERVISOR_STOPPING", NULL);
    CHECK(stop >= 0);
    CHECK(count_lines(f, "ev=SPAWN ", "comp=light") == 1);
    CHECK(line_with(f, "ev=RESTART_AUTHORIZE", NULL) < 0);
    CHECK(line_from(f, stop, "ev=RECOVERY_STATE", "counted=1") < 0);
    CHECK(line_with(f, "ev=RECOVERY_STATE", "to=STOPPED") >= 0);
    CHECK(line_with(f, "ev=SUPERVISOR_STOP", "distance=exit:0") >= 0);
    CHECK(line_from(f, stop, "ev=RECONCILED", NULL) < 0);          /* review: not during teardown */
    free(f);
    if (failures != 0)
        dump(&r);
    stop_and_reap(&r, 1000);
}

/* "mono=<s.ns>" of the first line containing a and b, in ns, or 0. */
static uint64_t mono_of(struct run *r, const char *a, const char *b)
{
    char *t = slurp(r->flog);
    long off = line_with(t, a, b);
    uint64_t v = 0;
    if (off >= 0) {
        const char *p = strstr(t + off, " mono=");
        unsigned long long sec = 0, ns = 0;
        if (p != NULL && sscanf(p + 6, "%llu.%llu", &sec, &ns) == 2)
            v = (uint64_t)sec * 1000000000ull + (uint64_t)ns;
    }
    free(t);
    return v;
}

/* Review regression (5B): heartbeats that accumulate while the supervisor is
 * blocked in a deliberately delayed replacement spawn (test seam before exec).
 *  run 0: the healthy distance reader keeps heartbeating during a 9000 ms delay
 *         (about 45 heartbeats: more than two 16-datagram read batches, the
 *         amount one loop iteration reads without the full drain); once supervision resumes it
 *         must NOT be judged hung, killed or restarted: the newest queued
 *         heartbeat is read before any hang decision.
 *  run 1: distance is SIGSTOPped during the delay. Its queued heartbeats prove
 *         liveness only up to their GENERATION time, so the hang fires as soon
 *         as supervision resumes (< 350 ms after the spawn returns); with
 *         receipt-time liveness it would be at least 3 x 200 ms later. */
static void e_heartbeats_queued_during_slow_spawn(void)
{
    for (int k = 0; k < 2; k++) {
        struct run r;
        g_sup_bin = g_abs_seam;
        /* run 0: 9000 ms, so ~45 heartbeats (more than two 16-datagram read batches) queue up;
         * run 1: 1500 ms. */
        /* Every duration scales with the heartbeat period (200 ms x g_scale). */
        char delay[16], spto[16];
        snprintf(delay, sizeof delay, "%u", (k == 0 ? 9000u : 1500u) * g_scale);
        snprintf(spto, sizeof spto, "%u", 15000u * g_scale);
        const char *ex[] = {"--restart-backoff-ms", "200", "--spawn-timeout-ms", spto, "--test-child-exe",
                            g_abs_bin, NULL};
        setenv("OC_SEAM_EXEC_DELAY_MS", delay, 1);
        setenv("OC_SEAM_EXEC_DELAY_ROLE", "light", 1);
        setenv("OC_SEAM_EXEC_DELAY_FROM_INSTANCE", "4", 1);
        bool ok = start(&r, NULL, ex);
        unsetenv("OC_SEAM_EXEC_DELAY_MS");
        unsetenv("OC_SEAM_EXEC_DELAY_ROLE");
        unsetenv("OC_SEAM_EXEC_DELAY_FROM_INSTANCE");
        g_sup_bin = NULL;
        if (!ok)
            return;
        WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
        pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
        CHECK(kill(lt, SIGKILL) == 0);
        WAIT_FOR(flog_has(&r, "ev=AUTH_ACK", "inst=4"), 5000);    /* the spawn starts right after */
        if (k == 1) {
            nap(700 * (int)g_scale);      /* ~3 heartbeats queue unread before the stop */
            CHECK(kill(ds, SIGSTOP) == 0);
        }
        WAIT_FOR(flog_has(&r, "ev=SPAWN ", "inst=4"), 12000);
        uint64_t ack = mono_of(&r, "ev=AUTH_ACK", "inst=4"), sp = mono_of(&r, "ev=SPAWN ", "inst=4");
        CHECK(sp > ack && sp - ack >= (k == 0 ? 8900000000ull : 1400000000ull) * g_scale);   /* really blocked */
        fprintf(stderr, "  run %d: replacement spawn blocked the supervisor for %llu ms\n", k,
                (unsigned long long)((sp - ack) / 1000000u));
        if (k == 0) {
            nap(2000);
            CHECK(!flog_has(&r, "ev=CHILD_KILLED", "comp=distance"));
            CHECK(flog_count(&r, "ev=RECOVERY_STATE", "counted=1") == 1);   /* only light's CRASH */
            CHECK(flog_count(&r, "ev=SPAWN ", "comp=distance") == 1 && !gone(ds));
            expect_replaced(&r, "light", lt, 4);
        } else {
            WAIT_FOR(flog_has(&r, "ev=CHILD_KILLED", "reason=HANG"), 5000);
            uint64_t hang = mono_of(&r, "ev=CHILD_KILLED", "reason=HANG");
            CHECK(flog_has(&r, "ev=CHILD_KILLED", "comp=distance"));
            CHECK(hang > sp && hang - sp < 350000000ull * g_scale);   /* receipt time: >= 3 x 200 ms x scale */
            fprintf(stderr, "  run 1: stopped distance judged hung %llu ms after supervision resumed\n",
                    (unsigned long long)(hang > sp ? (hang - sp) / 1000000u : 0));
        }
        kill(r.pid, SIGTERM);
        WAIT_FOR(sup_exited(&r), 10000);
        CHECK(exited_with(&r, 0));
        if (failures != 0)
            dump(&r);
        stop_and_reap(&r, 1000);
    }
}

/* ---- S10.1 (#42): supervised UI and result store ---- */

/* The test's view of the hub's SCREEN output (FIFO). Every complete line must
 * be a well-formed SCREEN or SCREEN_END line; anything else (e.g. a torn
 * line) is counted in `bad`. */
static struct {
    char acc[1 << 16];
    size_t len;
    char rows[16][64];
    unsigned lines, bad;
} g_scr;

static void scr_reset(void)
{
    memset(&g_scr, 0, sizeof g_scr);
}

static void scr_pump(struct run *r)
{
    if (r->scr_fd < 0)
        return;
    for (;;) {
        ssize_t n = read(r->scr_fd, g_scr.acc + g_scr.len, sizeof g_scr.acc - 1 - g_scr.len);
        if (n <= 0)
            break;                           /* EAGAIN, or 0 = no writer right now */
        g_scr.len += (size_t)n;
        if (g_scr.len >= sizeof g_scr.acc - 1)
            break;
    }
    g_scr.acc[g_scr.len] = '\0';
    char *p = g_scr.acc, *nl;
    while ((nl = strchr(p, '\n')) != NULL) {
        *nl = '\0';
        unsigned f, row;
        char *bar = strchr(p, '|'), *end = bar != NULL ? strchr(bar + 1, '|') : NULL;
        if (sscanf(p, "SCREEN f=%u r=%u ", &f, &row) == 2 && row < 16 && bar != NULL && end != NULL &&
            end[1] == ' ' && strlen(end + 2) == (size_t)(end - bar - 1)) {
            size_t k = (size_t)(end - bar - 1) < 63 ? (size_t)(end - bar - 1) : 63;
            memcpy(g_scr.rows[row], bar + 1, k);
            g_scr.rows[row][k] = '\0';
            g_scr.lines++;
        } else if (sscanf(p, "SCREEN_END f=%u", &f) == 1) {
            g_scr.lines++;
        } else {
            g_scr.bad++;
            fprintf(stderr, "  malformed SCREEN line: \"%s\"\n", p);
        }
        p = nl + 1;
    }
    g_scr.len = strlen(p);
    memmove(g_scr.acc, p, g_scr.len);
}

static bool scr_has(const char *s)
{
    for (unsigned i = 0; i < 16; i++)
        if (strstr(g_scr.rows[i], s) != NULL)
            return true;
    return false;
}

static bool ui_key(struct run *r, char k, const char *expect, int ms)
{
    if (write(r->keys_fd, &k, 1) != 1)
        return false;
    WAIT_FOR((scr_pump(r), scr_has(expect)), ms);
    return scr_has(expect);
}

/* fdinfo "flags:" (octal; includes O_CLOEXEC), or -1. */
static long fd_flags(pid_t pid, int fd)
{
    char path[64], t[512];
    snprintf(path, sizeof path, "/proc/%d/fdinfo/%d", (int)pid, fd);
    int f = open(path, O_RDONLY);
    if (f < 0)
        return -1;
    ssize_t n = read(f, t, sizeof t - 1);
    close(f);
    if (n <= 0)
        return -1;
    t[n] = '\0';
    const char *p = strstr(t, "flags:");
    return p != NULL ? strtol(p + 6, NULL, 8) : -1;
}

/* The descriptor of `pid` that refers to `path`, or -1. */
static int find_fd(pid_t pid, const char *path)
{
    char d[64];
    snprintf(d, sizeof d, "/proc/%d/fd", (int)pid);
    DIR *dir = opendir(d);
    if (dir == NULL)
        return -1;
    int found = -1;
    struct dirent *e;
    while (found < 0 && (e = readdir(dir)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        char lp[384], tgt[512];
        snprintf(lp, sizeof lp, "%s/%s", d, e->d_name);
        ssize_t n = readlink(lp, tgt, sizeof tgt - 1);
        if (n > 0) {
            tgt[n] = '\0';
            if (strcmp(tgt, path) == 0)
                found = atoi(e->d_name);
        }
    }
    closedir(dir);
    return found;
}

/* Numeric value of `key` on the LAST stdout line containing a and b, or -1. */
static long long out_last(struct run *r, const char *a, const char *b, const char *key)
{
    char *t = slurp(r->out);
    long off = -1, at = line_with(t, a, b);
    while (at >= 0) {
        off = at;
        at = line_from(t, at + 1, a, b);
    }
    long long v = -1;
    if (off >= 0) {
        const char *e = strchr(t + off, '\n');
        const char *k = strstr(t + off, key);
        if (k != NULL && (e == NULL || k < e))
            v = atoll(k + strlen(key));
    }
    free(t);
    return v;
}

static int out_count(struct run *r, const char *a, const char *b)
{
    char *t = slurp(r->out);
    int n = count_lines(t, a, b);
    free(t);
    return n;
}

/* The supervised application: the supervisor forwards --store-dir and the UI
 * configuration to every hub instance. A result is saved through the UI; the
 * hub is SIGKILLed; keys typed while it is down are discarded by the
 * replacement, which starts idle, recovers the same store only after the old
 * hub was reaped, and shows the saved result in History. The UI descriptors
 * are the hub's own (nonblocking, close-on-exec, held by no other process);
 * the supervisor's stdin (inherited by every child) never becomes
 * nonblocking. */
static void e_sui_store_ui_recovery(void)
{
    struct run r;
    int in[2];
    CHECK(pipe2(in, O_CLOEXEC) == 0);
    g_sup_stdin = in[0];
    const char *ex[] = {"--restart-backoff-ms", "1500", "--store-dir", "@STORE", "--ui", "cli3",
                        "--ui-in", "@KEYS", "--ui-out", "@SCREEN", NULL};
    bool ok = start(&r, NULL, ex);
    g_sup_stdin = -1;
    close(in[0]);
    if (!ok) {
        close(in[1]);
        return;
    }
    scr_reset();
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR((scr_pump(&r), scr_has("> Diagnose")), 10000);
    CHECK(flog_has(&r, "ev=SUPERVISOR_START", "store=1 ui=cli3"));
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(cmdline_has(hub, "--store-dir") && cmdline_has(hub, "--ui cli3") && cmdline_has(hub, "--ui-in") &&
          cmdline_has(hub, "--ui-out"));
    CHECK(!cmdline_has(lt, "--ui") && !cmdline_has(ds, "--store-dir"));          /* hub only */
    CHECK(out_has(&r, "UI_START mode=cli3", "stale=0"));
    /* descriptor isolation */
    const long sin = fd_flags(r.pid, 0), hin = fd_flags(hub, 0);
    CHECK(sin >= 0 && (sin & O_NONBLOCK) == 0 && hin >= 0 && (hin & O_NONBLOCK) == 0);
    const int kfd = find_fd(hub, r.keys), sfd = find_fd(hub, r.screen);
    CHECK(kfd > 3 && sfd > 3);
    const long kf = fd_flags(hub, kfd), sf = fd_flags(hub, sfd);
    CHECK(kf >= 0 && (kf & O_ACCMODE) == O_RDONLY && (kf & O_NONBLOCK) && (kf & O_CLOEXEC));
    CHECK(sf >= 0 && (sf & O_ACCMODE) == O_WRONLY && (sf & O_NONBLOCK) && (sf & O_CLOEXEC));
    CHECK(find_fd(r.pid, r.keys) < 0 && find_fd(r.pid, r.screen) < 0);          /* only the hub holds them */
    CHECK(find_fd(lt, r.keys) < 0 && find_fd(ds, r.screen) < 0);
    /* a manual result (SHARK is PROPOSED: no meaning), saved */
    CHECK(ui_key(&r, 'e', "unavailable", 5000) && ui_key(&r, 'e', "Code 1", 5000) &&
          ui_key(&r, 'e', "[SAVED #", 5000));
    WAIT_FOR(out_has(&r, "DIAGRESULT", "saved=1"), 5000);
    const long long seq = out_last(&r, "DIAGRESULT", "saved=1", "store_seq=");
    CHECK(seq >= 0);                                       /* the first record of a new store is seq 0 */
    /* the hub dies; keys arrive while no hub runs */
    CHECK(kill(hub, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=CHILD_EXIT comp=hub", NULL), 5000);
    CHECK(!flog_has(&r, "ev=RESTART_HUB", NULL));                               /* still in backoff */
    CHECK(write(r.keys_fd, "ueee", 4) == 4);
    memset(g_scr.rows, 0, sizeof g_scr.rows);
    expect_hub_replaced(&r, hub, 4, lt, ds);
    {
        /* order: old hub reaped -> replacement spawned -> replacement opened the store */
        char *f = slurp(r.flog);
        long ce = line_with(f, "ev=CHILD_EXIT comp=hub", NULL);
        long rh = line_from(f, ce, "ev=RESTART_HUB", "inst=4");
        long sp = line_from(f, rh, "ev=SPAWN ", "inst=4");
        long sr = line_with(f, "ev=STORE_RECOVER comp=hub", "inst=4");
        CHECK(ce >= 0 && rh > ce && sp > rh && sr > sp);
        free(f);
    }
    WAIT_FOR(out_count(&r, "UI_START", NULL) == 2, 5000);
    CHECK(out_last(&r, "UI_START", NULL, "stale=") == 4);                       /* discarded, not keys */
    CHECK(out_count(&r, "STORE_RECOVER dir=", NULL) == 2);
    CHECK(out_last(&r, "STORE_RECOVER dir=", NULL, "ev_kept=") >= 1);
    CHECK(out_last(&r, "DIAGHIST rc=0", NULL, "valid=") >= 1);                 /* the saved result */
    WAIT_FOR((scr_pump(&r), scr_has("> Diagnose")), 5000);
    nap(500);
    scr_pump(&r);
    CHECK(scr_has("> Diagnose") && !scr_has("Code 1") && !scr_has("unavailable"));   /* idle, main menu */
    CHECK(out_count(&r, "DIAGRESULT", NULL) == 1);                             /* nothing new was produced */
    CHECK(out_count(&r, "ev=FUSION_BEGIN", NULL) == 0);                        /* no capture, ever */
    char hist[32];
    snprintf(hist, sizeof hist, "#%lld ", seq);
    CHECK(ui_key(&r, 'd', "> Manual", 5000) && ui_key(&r, 'd', "> History", 5000) && ui_key(&r, 'e', hist, 5000));
    finish(&r);
    CHECK(out_last(&r, "UIINPUT tag=FINAL", NULL, "keys=") == 3);              /* d, d, e only */
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP", "restarts_hub=1 restarts_light=0 restarts_distance=0"));
    CHECK(g_scr.bad == 0);
    close(in[1]);
}

/* Fills the store at `dir` (the hub's stream configuration) until the
 * evidence stream is at its max_segments cap: the next append is refused
 * with -EDQUOT. Returns false if the cap was not reached. */
static bool prepare_full_store(const char *dir)
{
    if (mkdir(dir, 0700) != 0)
        return false;
    const struct oc_store_cfg cfg = {
        .dir = dir,
        .stream = {[OC_STREAM_EVIDENCE] = {4u << 20, 16}, [OC_STREAM_TRACE] = {2u << 20, 16}},
        .batch_records = 32, .batch_ms = 500};
    struct oc_store *st = NULL;
    struct oc_store_report rep;
    if (oc_store_open(&cfg, &st, &rep) != 0)
        return false;
    static uint8_t pay[60000];
    memset(pay, 0x5A, sizeof pay);
    const struct oc_prov sys = {.kind = OC_KIND_SYSTEM, .origin = OC_ORIGIN_NONE, .emitter = 9, .session_id = 1};
    int rc = 0;
    for (int i = 0; i < 4000 && rc == 0; i++)
        rc = oc_store_append(st, OC_STREAM_EVIDENCE, OC_REC_EVENT, &sys, pay, sizeof pay, 0, NULL);
    /* then the space left in the newest segment, with records of a result's size, so even
     * the smallest result no longer fits */
    int rc2 = rc == -EDQUOT ? 0 : -1;
    for (int i = 0; i < 100000 && rc2 == 0; i++)
        rc2 = oc_store_append(st, OC_STREAM_EVIDENCE, OC_REC_EVENT, &sys, pay, 192, 0, NULL);
    return oc_store_close(st) == 0 && rc == -EDQUOT && rc2 == -EDQUOT;
}

/* Kacper's PR #61 review, item 3: a persistent store whose evidence stream is
 * full refuses results with -EDQUOT. That is capacity exhaustion, not a store
 * failure: results are shown [UNSAVED] and reported saved=0 store_err=-122;
 * one STORE_CAPACITY warning per hub instance; no STORE_FAIL, storage stays
 * ok, the run is not degraded; nothing in the store is rotated or deleted. */
static void e_store_evidence_full_warns_once(void)
{
    char dir[160];
    store_dir_path(dir, sizeof dir, "fullstore");
    if (!prepare_full_store(dir)) {
        CHECK(!"cannot fill the persistent store to its evidence cap");
        return;
    }
    const long long before = dir_bytes(dir);
    struct run r;
    int in[2];
    CHECK(pipe2(in, O_CLOEXEC) == 0);
    g_sup_stdin = in[0];
    const char *ex[] = {"--store-dir", dir, "--ui", "cli3", "--ui-in", "@KEYS", "--ui-out", "@SCREEN", NULL};
    bool ok = start(&r, NULL, ex);
    g_sup_stdin = -1;
    close(in[0]);
    if (!ok) {
        close(in[1]);
        return;
    }
    scr_reset();
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR((scr_pump(&r), scr_has("> Diagnose")), 10000);
    for (int k = 0; k < 2; k++) {
        CHECK(ui_key(&r, 'e', "unavailable", 5000) && ui_key(&r, 'e', "Code 1", 5000) &&
              ui_key(&r, 'e', "[UNSAVED]", 5000));
        CHECK(ui_key(&r, 'e', "> Diagnose", 5000));                 /* Done: back to the main menu */
    }
    WAIT_FOR(out_count(&r, "DIAGRESULT", "saved=0") == 2, 5000);
    CHECK(out_count(&r, "DIAGRESULT", "store_err=-122") == 2);
    CHECK(out_count(&r, "DIAGRESULT", "saved=1") == 0);
    CHECK(out_count(&r, "STORE_CAPACITY", "errno=122") == 1);       /* once per hub instance */
    CHECK(!out_has(&r, "STORE_FAIL", NULL));
    CHECK(flog_has(&r, "ev=SYSTEM_STATE", "storage=ok"));
    finish(&r);
    CHECK(!flog_has(&r, "ev=STORE_FAIL", NULL) && !flog_has(&r, "storage=failed", NULL));
    CHECK(!flog_has(&r, "ev=DEGRADED", NULL));
    CHECK(flog_has(&r, "ev=SUPERVISOR_STOP ", "degraded=0"));
    CHECK(flog_has(&r, "ev=STORAGE_FINAL", "status=closed final_heartbeat=1"));
    CHECK(out_has(&r, "STORE_CLOSE rc=0", "diag_quota=2"));
    CHECK(dir_bytes(dir) >= before);                                /* nothing rotated away */
    CHECK(g_scr.bad == 0);
    close(in[1]);
}

/* Single store owner: a hub that cannot be confirmed dead (KILL_PENDING) is
 * never replaced, so no second process opens the store; the replacement opens
 * it only after the reap. */
static void e_sui_store_kill_pending(void)
{
    struct run r;
    g_sup_bin = g_abs_seam;
    const char *ex[] = {"--restart-backoff-ms", "200", "--test-child-exe", g_abs_bin, "--store-dir", "@STORE", NULL};
    setenv("OC_SEAM_SWALLOW_KILL_ROLE", "hub", 1);
    bool ok = start(&r, NULL, ex);
    unsetenv("OC_SEAM_SWALLOW_KILL_ROLE");
    g_sup_bin = NULL;
    if (!ok)
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    CHECK(out_count(&r, "STORE_RECOVER dir=", NULL) == 1);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    pid_t lt = pid_on(&r, "ev=SPAWN ", "comp=light"), ds = pid_on(&r, "ev=SPAWN ", "comp=distance");
    CHECK(kill(hub, SIGSTOP) == 0);
    WAIT_FOR(flog_has(&r, "ev=KILL_PENDING", "comp=hub"), 6000);
    nap(2000);
    CHECK(!gone(hub) && !flog_has(&r, "ev=RESTART_HUB", NULL));
    CHECK(out_count(&r, "STORE_RECOVER dir=", NULL) == 1);                     /* no second opener */
    CHECK(kill(hub, SIGKILL) == 0);
    WAIT_FOR(flog_has(&r, "ev=CHILD_EXIT comp=hub", "was KILL_PENDING"), 5000);
    expect_hub_replaced(&r, hub, 4, lt, ds);
    WAIT_FOR(out_count(&r, "STORE_RECOVER dir=", NULL) == 2, 5000);
    char *f = slurp(r.flog);
    long ce = line_with(f, "ev=CHILD_EXIT comp=hub", "was KILL_PENDING");
    long sr = line_with(f, "ev=STORE_RECOVER comp=hub", "inst=4");
    CHECK(ce >= 0 && sr > ce);
    free(f);
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "storage=ok complete"), 5000);
    finish(&r);
}

/* A UI endpoint that cannot be opened (a screen FIFO without a reader:
 * ENXIO) is a UI failure, not a hub failure: the hub runs headless, the
 * system starts, and nothing is restarted. */
static void e_sui_endpoint_missing(void)
{
    struct run r;
    const char *ex[] = {"--ui", "cli", "--ui-in", "@KEYS", "--ui-out", "@SCREEN_NOREADER", NULL};
    if (!start(&r, NULL, ex))
        return;
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    CHECK(out_has(&r, "UI_FAIL reason=open", "errno=6"));                      /* ENXIO */
    CHECK(!out_has(&r, "UI_START", NULL));
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    CHECK(find_fd(hub, r.keys) < 0 && find_fd(hub, r.screen) < 0);              /* nothing left open */
    nap(1000);
    CHECK(!gone(hub) && flog_count(&r, "ev=SPAWN ", "comp=hub") == 1 && !flog_has(&r, "ev=CHILD_EXIT", NULL));
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "hub=READY light=READY distance=READY"), 5000);
    finish(&r);
}

/* Display backpressure and disconnection under the supervisor: with the
 * screen FIFO full, lines are dropped whole (never torn); when the consumer
 * goes away the hub gets EPIPE (SIGPIPE is blocked in the hub), goes headless
 * with UI_FAIL and keeps running; the supervisor sees no failure. */
static void e_sui_display_full_then_gone(void)
{
    struct run r;
    const char *ex[] = {"--ui", "cli", "--ui-in", "@KEYS", "--ui-out", "@SCREEN", NULL};
    if (!start(&r, NULL, ex))
        return;
    scr_reset();
    WAIT_FOR(out_has(&r, "STARTUP_COMPLETE role=supervisor", NULL), 15000);
    WAIT_FOR((scr_pump(&r), scr_has("> Diagnose")), 10000);
    pid_t hub = pid_on(&r, "ev=SPAWN ", "comp=hub");
    CHECK(fcntl(r.scr_fd, F_SETPIPE_SZ, 4096) >= 0);
    for (int i = 0; i < 60; i++) {                     /* redraws while nobody reads */
        CHECK(write(r.keys_fd, i % 2 ? "u" : "d", 1) == 1);
        nap(20);
    }
    nap(300);
    scr_pump(&r);                                      /* everything that was written */
    CHECK(g_scr.bad == 0 && g_scr.lines > 0);          /* whole lines only */
    WAIT_FOR((scr_pump(&r), scr_has("Diagnose")), 5000);     /* resynced after the drops */
    close(r.scr_fd);
    r.scr_fd = -1;
    CHECK(write(r.keys_fd, "d", 1) == 1);              /* forces a write to the closed FIFO */
    WAIT_FOR(out_has(&r, "UI_FAIL reason=display", NULL), 5000);
    nap(1000);
    CHECK(!gone(hub) && !flog_has(&r, "ev=CHILD_EXIT", NULL) && !flog_has(&r, "ev=DEGRADED", NULL));
    WAIT_FOR(flog_has(&r, "ev=SYSTEM_STATE", "hub=READY light=READY distance=READY"), 5000);
    finish(&r);
    CHECK(out_last(&r, "UISTAT tag=FINAL", NULL, "screen_dropped=") > 0);
}

#define G3 "/dev/gpiochip0:UP=17,DOWN=22,ENTER=23:active-low:pull-up"
#define G4 "/dev/gpiochip0:UP=17,DOWN=22,ENTER=23,BACK=27:active-low:pull-up"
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
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--restart-backoff-ms", "100",
       "--restart-backoff-cap-ms", "800", "--restart-grace-ms", "500", "--restart-ready-ms", "900");
    CHECK(rc == 0 && o.restart_backoff_ms == 100 && o.restart_backoff_cap_ms == 800 && o.restart_grace_ms == 500 &&
          o.restart_ready_ms == 900);
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b");
    CHECK(rc == 0 && o.restart_backoff_ms == 0 && o.restart_grace_ms == 0);   /* 0 = policy default */
    /* S10.3 (#39): --child-stat-ms forwards --stat-ms to every child; default 0 (unchanged) */
    CHECK(o.child_stat_ms == 0);
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--child-stat-ms", "250");
    CHECK(rc == 0 && o.child_stat_ms == 250);
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--child-stat-ms", "60001");
    CHECK(rc == -EINVAL);
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--child-stat-ms", "x");
    CHECK(rc == -EINVAL);
    /* C2 (S10.1-S10.3 review R3): 1..99 ms rejected (1 kHz report lines would flood the
     * inherited stdout); 0 stays the normal reporting-disabled value; 100 is the floor. */
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--child-stat-ms", "1");
    CHECK(rc == -EINVAL);
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--child-stat-ms", "99");
    CHECK(rc == -EINVAL);
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--child-stat-ms", "100");
    CHECK(rc == 0 && o.child_stat_ms == 100);
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--child-stat-ms", "0");
    CHECK(rc == 0 && o.child_stat_ms == 0);
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--restart-backoff-ms", "2000",
       "--restart-backoff-cap-ms", "1000");
    CHECK(rc == -EINVAL);                                   /* cap below the initial backoff */
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--restart-backoff-ms", "9");
    CHECK(rc == -EINVAL);
    SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", "--restart-grace-ms", "99");
    CHECK(rc == -EINVAL);
    /* S10.1 (#42): result store and UI forwarding */
#define S1(...) SP(rc, "--input", "sim", "--runtime-dir", "/tmp/a", "--log-dir", "/tmp/b", __VA_ARGS__)
    S1("--store-dir", "/tmp/st", "--ui", "cli", "--ui-in", "/tmp/u/k", "--ui-out", "/tmp/u/s");
    CHECK(rc == 0 && o.store_dir != NULL && strcmp(o.store_dir, "/tmp/st") == 0 && o.ui == OC_UI_CLI &&
          strcmp(o.ui_in, "/tmp/u/k") == 0 && strcmp(o.ui_out, "/tmp/u/s") == 0);
    S1("--ui", "cli3", "--ui-in", "/tmp/u/k", "--ui-out", "/tmp/u/s");
    CHECK(rc == 0 && o.ui == OC_UI_CLI3 && o.store_dir == NULL);
    S1("--store-dir", "/tmp/st");
    CHECK(rc == 0 && o.ui == OC_UI_OFF);
    S1("--store-dir", "st");
    CHECK(rc == -EINVAL);                                   /* absolute */
    S1("--store-dir", "/tmp/a/st");
    CHECK(rc == -EINVAL);                                   /* inside the runtime dir */
    S1("--store-dir", "/tmp/b");
    CHECK(rc == -EINVAL);                                   /* the fallback log directory */
    S1("--store-dir", "/tmp/st", "--capture-dir", "/tmp/c");
    CHECK(rc == -EINVAL);                                   /* one store per hub */
    S1("--ui", "cli");
    CHECK(rc == -EINVAL);                                   /* never the inherited stdio */
    S1("--ui", "cli", "--ui-in", "/tmp/u/k");
    CHECK(rc == -EINVAL);
    S1("--ui-in", "/tmp/u/k", "--ui-out", "/tmp/u/s");
    CHECK(rc == -EINVAL);                                   /* endpoints need --ui */
    S1("--ui", "tft", "--ui-in", "/tmp/u/k", "--ui-out", "/tmp/u/s");
    CHECK(rc == -EINVAL);
    /* Stage 2C: physical PiTFT forwarding (devices instead of FIFOs). */
    S1("--ui", "pitft3", "--ui-fb", "/dev/fb1", "--ui-gpio", G3);
    CHECK(rc == 0 && o.ui == OC_UI_PITFT3 && strcmp(o.ui_fb, "/dev/fb1") == 0 && o.ui_gpio != NULL &&
          o.ui_in == NULL);
    S1("--ui", "pitft", "--ui-fb", "/dev/fb1", "--ui-gpio", G4);
    CHECK(rc == 0 && o.ui == OC_UI_PITFT);
    S1("--ui", "pitft", "--ui-fb", "/dev/fb1", "--ui-gpio", G3);
    CHECK(rc == -EINVAL);                                   /* pitft needs BACK */
    S1("--ui", "pitft3", "--ui-fb", "/dev/fb1", "--ui-gpio", G4);
    CHECK(rc == -EINVAL);                                   /* pitft3 must not list BACK */
    S1("--ui", "pitft3", "--ui-fb", "/dev/fb1");
    CHECK(rc == -EINVAL);
    S1("--ui", "pitft3", "--ui-gpio", G3);
    CHECK(rc == -EINVAL);
    S1("--ui", "pitft3", "--ui-fb", "fb1", "--ui-gpio", G3);
    CHECK(rc == -EINVAL);                                   /* absolute */
    S1("--ui", "pitft3", "--ui-fb", "/dev/fb1", "--ui-gpio", "/dev/gpiochip0:UP=17:active-low:pull-up");
    CHECK(rc == -EINVAL && strstr(err, "ENTER") != NULL);   /* spec validated at parse */
    S1("--ui", "pitft3", "--ui-fb", "/dev/fb1", "--ui-gpio", G3, "--ui-in", "/tmp/u/k", "--ui-out", "/tmp/u/s");
    CHECK(rc == -EINVAL);                                   /* devices or FIFOs, not both */
    S1("--ui", "cli", "--ui-in", "/tmp/u/k", "--ui-out", "/tmp/u/s", "--ui-fb", "/dev/fb1");
    CHECK(rc == -EINVAL);                                   /* devices need pitft */
    S1("--ui", "pitft3", "--ui-fb", "/dev/fb1", "--ui-gpio", G3, "--capture-dir", "/tmp/c");
    CHECK(rc == -EINVAL);
    S1("--ui", "cli", "--ui-in", "/tmp/u/k", "--ui-out", "/tmp/u/k");
    CHECK(rc == -EINVAL);
    S1("--ui", "cli", "--ui-in", "u/k", "--ui-out", "/tmp/u/s");
    CHECK(rc == -EINVAL);
    S1("--ui", "cli", "--ui-in", "/tmp/a/k", "--ui-out", "/tmp/u/s");
    CHECK(rc == -EINVAL);                                   /* runtime dir */
    S1("--ui", "cli", "--ui-in", "/tmp/u/k", "--ui-out", "/tmp/u/s", "--capture-dir", "/tmp/c");
    CHECK(rc == -EINVAL);                                   /* the UI owns the capture session */
#undef S1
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
    if (realpath(OPENCHAIR_BIN, g_abs_bin) == NULL || realpath(FAKE_CHILD_BIN, g_abs_fake) == NULL ||
        realpath(KILLSEAM_BIN, g_abs_seam) == NULL) {
        perror("realpath");
        return 1;
    }
    snprintf(g_root, sizeof g_root, "/tmp/oc-sup-XXXXXX");
    if (mkdtemp(g_root) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    install_cleanup();
    alarm(900 * g_scale);
    RUN(e_parse);
    RUN(e_supervised_pipeline);
    RUN(e_hub_never_acks);
    RUN(e_ack_with_wrong_auth_seq);
    RUN(e_authorization_rejected);
    RUN(e_hub_wrong_identity);
    RUN(e_reader_exits_during_startup);
    RUN(e_hub_dies_during_startup);
    RUN(e_child_exe_missing);
    RUN(e_sigterm_during_startup);
    RUN(e_teardown_sigkill_fallback);
    RUN(e_reader_crash_recovers);
    RUN(e_reader_sigstop_hang_recovers);
    RUN(e_control_eof_recovers);
    RUN(e_restart_storm_exhausts);
    RUN(e_replacement_startup_failures);
    RUN(e_delayed_termination);
    RUN(e_hub_unavailable_defers);
    RUN(e_hub_unacknowledged_authorization);
    RUN(e_stale_instance_after_replacement);
    RUN(e_shutdown_no_restart);
    RUN(e_heartbeats_queued_during_slow_spawn);
    RUN(e_hub_sigkill_recovers);
    RUN(e_hub_sigstop_hang_recovers);
    RUN(e_hub_control_eof_recovers);
    RUN(e_hub_storage_recovers);
    RUN(e_capture_end_clears_store_ok);
    RUN(e_capture_open_failure_reports_failed);
    RUN(e_store_open_failure_reports_failed);
    RUN(e_store_close_failure_reported);
    RUN(e_store_close_failure_event_lost);
    RUN(e_store_clean_close);
    RUN(e_store_final_evidence_missing);
    RUN(e_sui_store_ui_recovery);
    RUN(e_sui_store_kill_pending);
    RUN(e_store_evidence_full_warns_once);
    RUN(e_sui_endpoint_missing);
    RUN(e_sui_display_full_then_gone);
    RUN(e_hub_replacement_startup_failure);
    RUN(e_hub_kill_pending);
    RUN(e_hub_reauth_reconnect_and_stale_ack);
    RUN(e_hub_and_reader_simultaneous);
    RUN(e_hub_recovers_with_reader_exhausted);
    RUN(e_shutdown_during_hub_recovery);
    RUN(e_reconcile_dropped_source_down);
    RUN(e_reconcile_dropped_pipeline_sensor_storage);
    RUN(e_reconcile_dropped_store_fail);
    RUN(e_critical_evidence_under_routine_flood);
    RUN(e_sustained_invalid_traffic);
    RUN(e_drain_fairness_under_flood);
    RUN(e_flapping_sensor_is_routine);
    RUN(e_retired_instance_events_after_crash);
    RUN(e_reconcile_needs_new_samples);
    RUN(e_reconcile_waits_for_ack);
    RUN(e_reconcile_degraded_reader);
    RUN(e_validity_requires_hub_evidence);
    RUN(e_stale_validity_expires);
    RUN(e_health_no_target_is_healthy);
    RUN(e_health_light_saturation_is_not_a_fault);
    RUN(e_health_fault_recovers_to_no_range);
    RUN(e_health_fault_recovers_to_valid);
    RUN(e_health_requires_reader_evidence);
    RUN(e_health_not_inherited_by_replacement);
    RUN(e_orderly_shutdown);
    RUN(e_sigterm_before_hub_ready);
    RUN(e_shutdown_escalates_stopped_children);
    RUN(e_second_signal_skips_grace);
    RUN(e_shutdown_incomplete_kill_pending);
    RUN(e_parent_death_children_exit);
    RUN(e_shutdown_during_reader_recovery);
    RUN(e_shutdown_counts_abnormal_exit);
    RUN(e_shutdown_stop_request_without_channel);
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

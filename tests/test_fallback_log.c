/* test_fallback_log: oc_fallback_log (S4 slice 2) over a REAL directory.
 *
 * Deterministic time: every scenario injects a fake monotonic and wall clock
 * through cfg.clock (the production dependency-injection point, also used by
 * the supervisor; no test-only code exists in the module).
 *
 * Fault seams (-Wl,--wrap, this binary only): write, fdatasync, fsync, openat,
 * renameat, fstat, pread and __pread_chk (the -O1 ASan build fortifies pread). Each passes straight through to the real call unless a rule is
 * armed. A rule fails (or shortens) the Nth matching call, optionally only for
 * one descriptor. Plus one real failure: RLIMIT_FSIZE -> EFBIG.
 *
 * Nothing here is a sensor measurement. */
#include "test_util.h"

#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <sys/resource.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include "oc_fallback_log.h"

/* ---------------- fault seams ---------------- */

enum fi_op { FI_NONE = 0, FI_WRITE, FI_FDATASYNC, FI_FSYNC, FI_OPENAT, FI_RENAMEAT, FI_FSTAT,
             FI_PREAD, FI_NOPS };

struct fi_rule {
    enum fi_op op;
    int skip;        /* matching calls to let through first */
    int times;       /* matching calls to fail after that (0 = rule off) */
    int err;         /* errno to fail with; 0 with FI_WRITE = short write */
    int fd;          /* -1 = any descriptor (write/fdatasync/fsync only) */
    int not_fd;      /* -1 = none; else this descriptor is never faulted */
    size_t short_n;  /* bytes to accept for a short write */
};

static struct fi_rule g_rule;
static int g_calls[FI_NOPS];    /* real calls per op (after the wrapper) */
/* Order of interesting calls: 'o' successful openat, 's' fdatasync attempt,
 * 'r' renameat attempt. Lets a test assert what happened between two calls. */
static char g_trace[4096];
static size_t g_ntrace;
static void tr(char c)
{
    if (g_ntrace + 1 < sizeof g_trace) {
        g_trace[g_ntrace++] = c;
        g_trace[g_ntrace] = '\0';
    }
}
static int g_fdatasync_fds[64]; /* descriptors passed to fdatasync, in order */
static int g_n_fdatasync;

static void fi_reset(void)
{
    memset(&g_rule, 0, sizeof g_rule);
    g_rule.fd = -1;
    g_rule.not_fd = -1;
    memset(g_calls, 0, sizeof g_calls);
    g_n_fdatasync = 0;
    g_ntrace = 0;
    g_trace[0] = '\0';
}

static void fi_arm(enum fi_op op, int skip, int times, int err, int fd)
{
    g_rule = (struct fi_rule){.op = op, .skip = skip, .times = times, .err = err, .fd = fd,
                              .not_fd = -1};
}

/* Returns true if this call must be faulted. */
static bool fi_hit(enum fi_op op, int fd)
{
    if (g_rule.op != op || g_rule.times <= 0)
        return false;
    if (g_rule.fd >= 0 && fd != g_rule.fd)
        return false;
    if (g_rule.not_fd >= 0 && fd == g_rule.not_fd)
        return false;
    if (g_rule.skip > 0) {
        g_rule.skip--;
        return false;
    }
    g_rule.times--;
    return true;
}

ssize_t __real_write(int fd, const void *buf, size_t n);
int __real_fdatasync(int fd);
int __real_fsync(int fd);
int __real_openat(int dirfd, const char *path, int flags, ...);
int __real_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath);
int __real_fstat(int fd, struct stat *st);
ssize_t __real_pread(int fd, void *buf, size_t n, off_t off);
ssize_t __real___pread_chk(int fd, void *buf, size_t n, off_t off, size_t buflen);

int __wrap_fstat(int fd, struct stat *st)
{
    if (fi_hit(FI_FSTAT, fd)) {
        errno = g_rule.err;
        return -1;
    }
    g_calls[FI_FSTAT]++;
    return __real_fstat(fd, st);
}

ssize_t __wrap_pread(int fd, void *buf, size_t n, off_t off)
{
    if (fi_hit(FI_PREAD, fd)) {
        errno = g_rule.err;
        return -1;
    }
    g_calls[FI_PREAD]++;
    return __real_pread(fd, buf, n, off);
}

ssize_t __wrap___pread_chk(int fd, void *buf, size_t n, off_t off, size_t buflen)
{
    if (fi_hit(FI_PREAD, fd)) {
        errno = g_rule.err;
        return -1;
    }
    g_calls[FI_PREAD]++;
    return __real___pread_chk(fd, buf, n, off, buflen);
}

ssize_t __wrap_write(int fd, const void *buf, size_t n)
{
    if (fi_hit(FI_WRITE, fd)) {
        if (g_rule.err == 0) {
            size_t k = g_rule.short_n < n ? g_rule.short_n : n;
            return __real_write(fd, buf, k);
        }
        errno = g_rule.err;
        return -1;
    }
    g_calls[FI_WRITE]++;
    return __real_write(fd, buf, n);
}

int __wrap_fdatasync(int fd)
{
    tr('s');
    if (g_n_fdatasync < 64)
        g_fdatasync_fds[g_n_fdatasync++] = fd;
    if (fi_hit(FI_FDATASYNC, fd)) {
        errno = g_rule.err;
        return -1;
    }
    g_calls[FI_FDATASYNC]++;
    return __real_fdatasync(fd);
}

int __wrap_fsync(int fd)
{
    if (fi_hit(FI_FSYNC, fd)) {
        errno = g_rule.err;
        return -1;
    }
    g_calls[FI_FSYNC]++;
    return __real_fsync(fd);
}

int __wrap_openat(int dirfd, const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    if (fi_hit(FI_OPENAT, -1)) {
        errno = g_rule.err;
        return -1;
    }
    int r = __real_openat(dirfd, path, flags, mode);
    if (r >= 0) {
        g_calls[FI_OPENAT]++;
        tr('o');
    }
    return r;
}

int __wrap_renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath)
{
    tr('r');
    if (fi_hit(FI_RENAMEAT, -1)) {
        errno = g_rule.err;
        return -1;
    }
    g_calls[FI_RENAMEAT]++;
    return __real_renameat(olddirfd, oldpath, newdirfd, newpath);
}

/* ---------------- fake clock ---------------- */

struct fclock {
    uint64_t mono;
    int64_t wall;
    int mono_err;
    int wall_err;
};

static int fc_mono(void *ctx, uint64_t *out)
{
    struct fclock *c = ctx;
    if (c->mono_err)
        return -c->mono_err;
    *out = c->mono;
    return 0;
}

static int fc_wall(void *ctx, int64_t *out)
{
    struct fclock *c = ctx;
    if (c->wall_err)
        return -c->wall_err;
    *out = c->wall;
    return 0;
}

/* ---------------- helpers ---------------- */

static int g_err_r = -1, g_err_w = -1;   /* the "stderr" pipe given to the log */
static char g_errbuf[65536];
static size_t g_errlen;

static void err_pipe_open(void)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC | O_NONBLOCK) == 0) {
        g_err_r = p[0];
        g_err_w = p[1];
    }
    g_errlen = 0;
    g_errbuf[0] = '\0';
}

/* Reads everything pending from the stderr pipe. The buffer keeps the most
 * recent output: when it fills, older text is discarded so the pipe never
 * backs up (a full pipe would turn the log's stderr writes into failures). */
static void err_drain(void)
{
    for (;;) {
        if (g_errlen + 1 >= sizeof g_errbuf)
            g_errlen = 0;
        ssize_t n = read(g_err_r, g_errbuf + g_errlen, sizeof g_errbuf - 1 - g_errlen);
        if (n <= 0)
            break;
        g_errlen += (size_t)n;
    }
    g_errbuf[g_errlen] = '\0';
}

/* Discards everything captured so far (each scenario starts clean). */
static void err_reset(void)
{
    err_drain();
    g_errlen = 0;
    g_errbuf[0] = '\0';
}

static void err_pipe_close(void)
{
    if (g_err_r >= 0)
        close(g_err_r);
    if (g_err_w >= 0)
        close(g_err_w);
    g_err_r = g_err_w = -1;
}

static struct oc_flog_cfg base_cfg(const char *dir, struct fclock *c)
{
    return (struct oc_flog_cfg){
        .dir = dir,
        .session_id = 0xdeadbeefull,
        .stderr_fd = g_err_w,
        .clock = {.mono_ns = fc_mono, .wall_ns = fc_wall, .ctx = c},
    };
}

static struct fclock clk0(void)
{
    return (struct fclock){.mono = 5000000123ull, .wall = 1700000000123456789ll};
}

#define MAXL 4096
static char g_lines[MAXL][OC_FLOG_LINE_MAX + 8];

/* Reads dir/name and splits it into lines (without '\n'). Returns the line
 * count, or -1. *torn is set if the file does not end in '\n'. */
static int read_lines(const char *dir, const char *name, bool *torn)
{
    char path[PATH_MAX];
    if (tu_path(path, sizeof path, dir, name) != 0)
        return -1;
    unsigned char *data;
    size_t len;
    if (tu_read_file(path, &data, &len) != 0)
        return -1;
    int n = 0;
    size_t start = 0;
    for (size_t i = 0; i < len && n < MAXL; i++) {
        if (data[i] == '\n') {
            size_t l = i - start;
            if (l > OC_FLOG_LINE_MAX)
                l = OC_FLOG_LINE_MAX;
            memcpy(g_lines[n], data + start, l);
            g_lines[n][l] = '\0';
            n++;
            start = i + 1;
        }
    }
    if (torn != NULL)
        *torn = len > 0 && data[len - 1] != '\n';
    free(data);
    return n;
}

static off_t fsize(const char *dir, const char *name)
{
    char path[PATH_MAX];
    if (tu_path(path, sizeof path, dir, name) != 0)
        return -1;
    return tu_file_size(path);
}

static bool file_exists(const char *dir, const char *name)
{
    return fsize(dir, name) >= 0;
}

static void err_drain(void);

static int emit(struct oc_flog *l, const char *ev, const char *msg)
{
    struct oc_flog_event e = {.ev = ev, .comp = "supervisor", .msg = msg};
    int r = oc_flog_event(l, &e);
    if (g_errlen > sizeof g_errbuf / 2)
        g_errlen = 0;    /* keep room; tests inspect output right after an emit */
    err_drain();
    return r;
}

static unsigned long long seq_of(const char *line)
{
    const char *p = strstr(line, "seq=");
    return p != NULL ? strtoull(p + 4, NULL, 10) : ~0ull;
}

/* ---------------- scenarios ---------------- */

static void t_format_exact(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    c.mono += 1000;
    struct oc_flog_event e = {.ev = "CHILD_DEATH", .comp = "light", .kind = "SYSTEM",
                              .origin = "SIMULATED", .has_instance = true, .instance = 7,
                              .pid = 1234, .injected = true, .msg = "status=9 signaled=1"};
    CHECK(oc_flog_event(&l, &e) == OC_FLOG_FILE);
    struct oc_flog_event d = {.ev = "STARTUP", .comp = "supervisor"};
    CHECK(oc_flog_event(&l, &d) == OC_FLOG_FILE);
    int n = read_lines(dir, "fallback.log", NULL);
    REQUIRE(n == 3);
    fprintf(stderr, "  %s\n  %s\n  %s\n", g_lines[0], g_lines[1], g_lines[2]);
    CHECK(strncmp(g_lines[0], "OCFL1 seq=0 mono=5.000000123 wall=1700000000.123 "
                              "sess=00000000deadbeef ev=LOG_OPEN comp=fallback_log inst=- pid=- "
                              "kind=SYSTEM origin=NONE inj=0 msg=reason=start file=fallback.log",
                  strlen("OCFL1 seq=0 mono=5.000000123 wall=1700000000.123 "
                         "sess=00000000deadbeef ev=LOG_OPEN comp=fallback_log inst=- pid=- "
                         "kind=SYSTEM origin=NONE inj=0 msg=reason=start file=fallback.log")) == 0);
    CHECK(strcmp(g_lines[1], "OCFL1 seq=1 mono=5.000001123 wall=1700000000.123 "
                             "sess=00000000deadbeef ev=CHILD_DEATH comp=light inst=7 pid=1234 "
                             "kind=SYSTEM origin=SIMULATED inj=1 msg=status=9 signaled=1") == 0);
    CHECK(strcmp(g_lines[2], "OCFL1 seq=2 mono=5.000001123 wall=1700000000.123 "
                             "sess=00000000deadbeef ev=STARTUP comp=supervisor inst=- pid=- "
                             "kind=SYSTEM origin=NONE inj=0 msg=") == 0);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.state == OC_FLOG_STATE_OK && st.next_seq == 3 && st.file_lines == 3);
    CHECK((off_t)st.active_bytes == fsize(dir, "fallback.log"));
    CHECK(g_calls[FI_FDATASYNC] >= 3);   /* every line synced */
    CHECK(oc_flog_close(&l) == 0);
    n = read_lines(dir, "fallback.log", NULL);
    CHECK(n == 4 && strstr(g_lines[3], " ev=LOG_CLOSE ") != NULL && seq_of(g_lines[3]) == 3);
    CHECK(n == 4 && strstr(g_lines[3], " reopens=0") != NULL && strstr(g_lines[3], " invalid=0") != NULL);
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

static void t_sanitize_and_truncate(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    CHECK(emit(&l, "EV", "a\nOCFL1 seq=99 forged\r\tb\x7f\xff" "c") == OC_FLOG_FILE);
    char big[2000];
    memset(big, 'x', sizeof big - 1);
    big[sizeof big - 1] = '\0';
    CHECK(emit(&l, "BIG", big) == OC_FLOG_FILE);
    int n = read_lines(dir, "fallback.log", NULL);
    REQUIRE(n == 3);   /* the newline in msg did not create a line */
    CHECK(strstr(g_lines[1], "msg=a?OCFL1 seq=99 forged??b??c") != NULL);
    size_t blen = strlen(g_lines[2]) + 1;   /* + '\n' */
    CHECK(blen == OC_FLOG_LINE_MAX);
    const char *tail = "...[trunc]";
    CHECK(strlen(g_lines[2]) > strlen(tail) &&
          strcmp(g_lines[2] + strlen(g_lines[2]) - strlen(tail), tail) == 0);
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

static void t_invalid_events(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    off_t before = fsize(dir, "fallback.log");
    char long_tok[OC_FLOG_TOKEN_MAX + 2];
    memset(long_tok, 'A', sizeof long_tok - 1);
    long_tok[sizeof long_tok - 1] = '\0';
    struct oc_flog_event bad[] = {
        {.ev = NULL, .comp = "x"},
        {.ev = "A B", .comp = "x"},
        {.ev = "", .comp = "x"},
        {.ev = long_tok, .comp = "x"},
        {.ev = "OK", .comp = NULL},
        {.ev = "OK", .comp = "x", .kind = "bad kind"},
        {.ev = "OK", .comp = "x", .origin = "LI\nVE"},
    };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(oc_flog_event(&l, &bad[i]) == -EINVAL);
    CHECK(oc_flog_event(&l, NULL) == -EINVAL);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.invalid == 8 && st.next_seq == 1);
    CHECK(fsize(dir, "fallback.log") == before);
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Token bucket on the injected monotonic clock; SUPPRESSED accounting when
 * logging resumes and at close; refill capped at the burst. */
static void t_rate_limit_and_suppressed_accounting(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);   /* LOG_OPEN is not rate-limited */
    int file = 0, sup = 0;
    for (int i = 0; i < 15; i++) {
        c.mono += 1000;   /* 1 us apart: no meaningful refill */
        int r = emit(&l, "BURST", "x");
        file += r == OC_FLOG_FILE;
        sup += r == OC_FLOG_SUPPRESSED;
    }
    CHECK(file == 10 && sup == 5);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.suppressed_total == 5 && st.suppressed_pending == 5);
    uint64_t first_sup = 5000000123ull + 11 * 1000ull, last_sup = 5000000123ull + 15 * 1000ull;

    c.mono += 100000000ull;   /* +100 ms: exactly one token at 10/s */
    CHECK(emit(&l, "RESUME", "y") == OC_FLOG_FILE);
    CHECK(emit(&l, "AGAIN", "z") == OC_FLOG_SUPPRESSED);
    int n = read_lines(dir, "fallback.log", NULL);
    REQUIRE(n == 1 + 10 + 2);
    const char *s = g_lines[11];
    fprintf(stderr, "  %s\n", s);
    CHECK(strstr(s, " ev=SUPPRESSED comp=fallback_log ") != NULL);
    char want[160];
    snprintf(want, sizeof want, "msg=count=5 first_mono=%llu.%09llu last_mono=%llu.%09llu total=5",
             (unsigned long long)(first_sup / 1000000000ull),
             (unsigned long long)(first_sup % 1000000000ull),
             (unsigned long long)(last_sup / 1000000000ull),
             (unsigned long long)(last_sup % 1000000000ull));
    CHECK(strstr(s, want) != NULL);
    CHECK(strstr(g_lines[12], " ev=RESUME ") != NULL);
    /* seq is contiguous ACROSS the suppressed run: suppressed events get no seq. */
    CHECK(seq_of(g_lines[11]) == seq_of(g_lines[10]) + 1);
    CHECK(seq_of(g_lines[12]) == seq_of(g_lines[11]) + 1);

    /* A 5 s idle is worth 50 tokens but refills at most `burst` (10): this
     * exercises the capped incremental refill, not the long-idle shortcut. */
    c.mono += 5ull * 1000000000ull;
    file = sup = 0;
    for (int i = 0; i < 12; i++) {
        int r = emit(&l, "AFTER_SHORT_IDLE", "x");
        file += r == OC_FLOG_FILE;
        sup += r == OC_FLOG_SUPPRESSED;
    }
    CHECK(file == 10 && sup == 2);

    /* A very long idle (1 h) also refills exactly `burst`. */
    c.mono += 3600ull * 1000000000ull;
    file = sup = 0;
    for (int i = 0; i < 12; i++) {
        int r = emit(&l, "AFTER_IDLE", "x");
        file += r == OC_FLOG_FILE;
        sup += r == OC_FLOG_SUPPRESSED;
    }
    CHECK(file == 10 && sup == 2);

    /* Pending suppressed events are accounted at close. */
    oc_flog_stats(&l, &st);
    CHECK(st.suppressed_total == 1 + 2 + 2 + 5 && st.suppressed_pending == 2);
    CHECK(oc_flog_close(&l) == 0);
    n = read_lines(dir, "fallback.log", NULL);
    REQUIRE(n >= 3);
    CHECK(strstr(g_lines[n - 2], " ev=SUPPRESSED ") != NULL &&
          strstr(g_lines[n - 2], "count=2 ") != NULL && strstr(g_lines[n - 2], "total=10") != NULL);
    CHECK(strstr(g_lines[n - 1], " ev=LOG_CLOSE ") != NULL);
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* S4.5D: the critical class has its own bucket. A routine flood cannot take
 * its tokens; a critical event may borrow a routine token when its own bucket
 * is empty; both are bounded; SUPPRESSED reports the critical share. */
static int emit_c(struct oc_flog *l, const char *ev, bool critical)
{
    struct oc_flog_event e = {.ev = ev, .comp = "t", .msg = "x", .critical = critical};
    return oc_flog_event(l, &e);
}

static void t_critical_class(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);            /* routine: 10/s, burst 10 */
    cfg.critical_rate_per_s = 1;
    cfg.critical_burst = 5;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    int file = 0, sup = 0;
    for (int i = 0; i < 50; i++) {                         /* routine flood */
        c.mono += 1000;
        int r = emit_c(&l, "ROUTINE", false);
        file += r == OC_FLOG_FILE;
        sup += r == OC_FLOG_SUPPRESSED;
    }
    CHECK(file == 10 && sup == 40);
    file = 0;
    for (int i = 0; i < 5; i++) {                          /* critical: own bucket, untouched */
        c.mono += 1000;
        file += emit_c(&l, "CRITICAL", true) == OC_FLOG_FILE;
    }
    CHECK(file == 5);
    c.mono += 1000;
    CHECK(emit_c(&l, "CRITICAL_6", true) == OC_FLOG_SUPPRESSED);   /* both buckets empty */
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.suppressed_total == 41 && st.suppressed_critical_total == 1);
    /* the first admitted critical event flushed the 40 routine ones */
    CHECK(st.suppressed_pending == 1 && st.suppressed_critical_pending == 1);
    /* +1 s: routine refills 10, critical 1. Critical uses its own token first,
     * then borrows routine tokens; routine events never take critical ones. */
    c.mono += 1000000000ull;
    CHECK(emit_c(&l, "CRIT_A", true) == OC_FLOG_FILE);     /* own token (also flushes SUPPRESSED) */
    CHECK(emit_c(&l, "CRIT_B", true) == OC_FLOG_FILE);     /* borrowed */
    oc_flog_stats(&l, &st);
    CHECK(st.suppressed_pending == 0 && st.suppressed_critical_pending == 0);
    file = 0;
    for (int i = 0; i < 20; i++)
        file += emit_c(&l, "ROUTINE2", false) == OC_FLOG_FILE;
    CHECK(file == 9);                                      /* 10 - 1 borrowed */
    CHECK(emit_c(&l, "CRIT_C", true) == OC_FLOG_SUPPRESSED);
    int n = read_lines(dir, "fallback.log", NULL);
    int k = 0;
    long sl[2] = {-1, -1};
    for (int i = 0; i < n && k < 2; i++)
        if (strstr(g_lines[i], " ev=SUPPRESSED ") != NULL)
            sl[k++] = i;
    REQUIRE(k == 2);
    fprintf(stderr, "  %s\n  %s\n", g_lines[sl[0]], g_lines[sl[1]]);
    CHECK(strstr(g_lines[sl[0]], "count=40 ") != NULL && strstr(g_lines[sl[0]], " total=40 critical=0 critical_total=0") != NULL);
    CHECK(strstr(g_lines[sl[1]], "count=1 ") != NULL && strstr(g_lines[sl[1]], " total=41 critical=1 critical_total=1") != NULL);
    CHECK(strstr(g_lines[sl[0] + 1], " ev=CRITICAL ") != NULL && strstr(g_lines[sl[1] + 1], " ev=CRIT_A ") != NULL);
    CHECK(oc_flog_close(&l) == 0);
    n = read_lines(dir, "fallback.log", NULL);
    CHECK(strstr(g_lines[n - 2], " ev=SUPPRESSED ") != NULL &&
          strstr(g_lines[n - 2], "count=12 ") != NULL && strstr(g_lines[n - 2], "total=53 critical=1 critical_total=2") != NULL);
    CHECK(strstr(g_lines[n - 1], " ev=LOG_CLOSE ") != NULL && strstr(g_lines[n - 1], "suppressed_critical=2") != NULL);
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

static void t_clock_failure(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.burst = 1;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    CHECK(emit(&l, "ONE", "") == OC_FLOG_FILE);       /* uses the only token */
    c.mono_err = EINVAL;
    c.wall_err = EINVAL;
    CHECK(emit(&l, "NOCLOCK", "") == OC_FLOG_FILE);   /* admitted, never lost */
    int n = read_lines(dir, "fallback.log", NULL);
    REQUIRE(n == 3);
    CHECK(strstr(g_lines[2], " mono=- wall=- ") != NULL);
out:
    c.mono_err = c.wall_err = 0;
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

static off_t managed_total(const char *dir, unsigned files)
{
    off_t t = 0;
    char name[64];
    for (unsigned k = 0; k < files + 2; k++) {
        if (k == 0)
            snprintf(name, sizeof name, "fallback.log");
        else
            snprintf(name, sizeof name, "fallback.log.%u", k);
        off_t s = fsize(dir, name);
        if (s > 0)
            t += s;
    }
    return t;
}

/* Rotation: active file never exceeds max_file_bytes, max_files counts the
 * active file, the oldest is discarded, the disk bound holds after EVERY
 * event, unrelated files are untouched, seq is contiguous across files. */
static void t_rotation_and_disk_bound(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    char p1[PATH_MAX], p2[PATH_MAX];
    REQUIRE(tu_path(p1, sizeof p1, dir, "fallback.log.7") == 0);
    REQUIRE(tu_path(p2, sizeof p2, dir, "other.txt") == 0);
    REQUIRE(tu_write_file(p1, "keep-7\n", 7, 0) == 0);
    REQUIRE(tu_write_file(p2, "keep-other\n", 11, 0) == 0);

    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.max_file_bytes = 4096;
    cfg.max_files = 3;
    cfg.rate_per_s = 1000000;
    cfg.burst = 1000000;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    const off_t bound = 3 * 4096;
    bool bound_ok = true, file_ok = true;
    for (int i = 0; i < 400; i++) {
        c.mono += 1000000;
        if (emit(&l, "FILL", "some message text to fill the file up quickly") != OC_FLOG_FILE)
            file_ok = false;
        if (managed_total(dir, 3) > bound ||
            fsize(dir, "fallback.log") > 4096)
            bound_ok = false;
    }
    CHECK(file_ok);
    CHECK(bound_ok);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    fprintf(stderr, "  rotations=%llu active=%zu .1=%lld .2=%lld\n",
            (unsigned long long)st.rotations, st.active_bytes,
            (long long)fsize(dir, "fallback.log.1"), (long long)fsize(dir, "fallback.log.2"));
    CHECK(st.rotations >= 3);
    CHECK(file_exists(dir, "fallback.log.1") && file_exists(dir, "fallback.log.2"));
    CHECK(!file_exists(dir, "fallback.log.3"));
    CHECK(fsize(dir, "fallback.log.1") <= 4096 && fsize(dir, "fallback.log.2") <= 4096);
    /* Unrelated files untouched. */
    CHECK(fsize(dir, "fallback.log.7") == 7 && fsize(dir, "other.txt") == 11);

    /* seq contiguous from .2 through .1 to the active file; each rotated-in
     * file starts with LOG_OPEN reason=rotate. */
    unsigned long long expect = ~0ull;
    bool contiguous = true, headers_ok = true;
    const char *order[] = {"fallback.log.2", "fallback.log.1", "fallback.log"};
    for (int f = 0; f < 3; f++) {
        int n = read_lines(dir, order[f], NULL);
        if (n <= 0) {
            contiguous = false;
            continue;
        }
        if (strstr(g_lines[0], " ev=LOG_OPEN ") == NULL || strstr(g_lines[0], "reason=rotate") == NULL)
            headers_ok = false;
        for (int i = 0; i < n; i++) {
            unsigned long long s = seq_of(g_lines[i]);
            if (expect != ~0ull && s != expect)
                contiguous = false;
            expect = s + 1;
        }
    }
    CHECK(contiguous);
    CHECK(headers_ok);
    CHECK(expect == st.next_seq);
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Reopening an existing log: a torn tail gets a '\n' before LOG_OPEN; an
 * already full file is rotated at start. */
static void t_existing_files_at_open(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    char p[PATH_MAX];
    REQUIRE(tu_path(p, sizeof p, dir, "fallback.log") == 0);
    REQUIRE(tu_write_file(p, "OCFL1 seq=0 old line\nOCFL1 seq=1 torn", 37, 0) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    bool torn = true;
    int n = read_lines(dir, "fallback.log", &torn);
    CHECK(!torn);
    REQUIRE(n == 3);
    CHECK(strcmp(g_lines[1], "OCFL1 seq=1 torn") == 0);
    CHECK(strstr(g_lines[2], " ev=LOG_OPEN ") != NULL && strstr(g_lines[2], "reason=start") != NULL);
    REQUIRE(oc_flog_close(&l) == 0);

    /* Full file at open: rotated first. */
    char filler[4096];
    memset(filler, 'f', sizeof filler);
    filler[sizeof filler - 1] = '\n';
    REQUIRE(tu_write_file(p, filler, sizeof filler, 0) == 0);
    cfg.max_file_bytes = 4096;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    CHECK(fsize(dir, "fallback.log.1") == 4096);
    n = read_lines(dir, "fallback.log", NULL);
    CHECK(n == 1 && strstr(g_lines[0], "reason=rotate via=start") != NULL);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.rotations == 1);
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* write() fails: the line goes to stderr with a notice, the fd is closed, no
 * reopen before the retry time, reopen with backoff afterwards. */
static void t_write_failure_stderr_and_reopen(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    int fds_open = tu_fd_count();
    fi_reset();
    fi_arm(FI_WRITE, 0, 1, EIO, -1);
    g_rule.fd = -1;
    /* Fail only the file write, not the stderr pipe. */
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    int r = emit(&l, "WILL_FAIL", "m1");
    err_drain();
    CHECK(r == OC_FLOG_STDERR);
    fprintf(stderr, "  stderr got: %.300s\n", g_errbuf);
    CHECK(strstr(g_errbuf, "openchair-fallback-log: ") != NULL);
    CHECK(strstr(g_errbuf, "write") != NULL && strstr(g_errbuf, "errno=5") != NULL);
    CHECK(strstr(g_errbuf, " ev=WILL_FAIL ") != NULL);
    oc_flog_stats(&l, &st);
    CHECK(st.state == OC_FLOG_STATE_FAILED && st.file_fail == 1 && st.last_errno == EIO);
    CHECK(strcmp(st.last_op, "write") == 0);
    CHECK(tu_fd_count() == fds_open - 1);   /* file descriptor released */

    /* Before the retry time: no reopen attempt, straight to stderr. */
    int opens = g_calls[FI_OPENAT];
    c.mono += 500000000ull;
    CHECK(emit(&l, "STILL_DOWN", "m2") == OC_FLOG_STDERR);
    CHECK(g_calls[FI_OPENAT] == opens);

    /* After it: reopen, LOG_OPEN reason=reopen with the counters, then FILE. */
    c.mono += 600000000ull;
    CHECK(emit(&l, "BACK", "m3") == OC_FLOG_FILE);
    oc_flog_stats(&l, &st);
    CHECK(st.state == OC_FLOG_STATE_OK && st.reopens == 1 && st.stderr_lines >= 2);
    int n = read_lines(dir, "fallback.log", NULL);
    REQUIRE(n >= 3);
    CHECK(strstr(g_lines[n - 2], " ev=LOG_OPEN ") != NULL && strstr(g_lines[n - 2], "reason=reopen") != NULL &&
          strstr(g_lines[n - 2], "file_fail=1") != NULL);
    CHECK(strstr(g_lines[n - 2], " reopens=1") != NULL);   /* counts this reopen */
    CHECK(strstr(g_lines[n - 1], " ev=BACK ") != NULL);
    /* seq is shared between stderr and file lines: no gap after BACK's LOG_OPEN. */
    CHECK(seq_of(g_lines[n - 1]) == st.next_seq - 1);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

static void t_reopen_backoff(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.retry_ms = 1000;
    cfg.retry_cap_ms = 4000;
    cfg.rate_per_s = 1000;
    cfg.burst = 1000;
    fi_reset();
    fi_arm(FI_OPENAT, 0, 100, EACCES, -1);   /* the file cannot be opened at all */
    REQUIRE(oc_flog_open(&l, &cfg) == 0);    /* still usable: stderr */
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.state == OC_FLOG_STATE_FAILED && st.last_errno == EACCES && strcmp(st.last_op, "open") == 0);
    err_drain();
    CHECK(strstr(g_errbuf, " ev=LOG_OPEN ") != NULL);   /* the start line went to stderr */

    /* Attempts happen at +1 s, +2 s later, +4 s later, then every 4 s (cap). */
    int attempts_at[8] = {0};
    int na = 0;
    int last = g_rule.times;
    for (int ms = 0; ms <= 15000 && na < 8; ms += 100) {
        c.mono = 5000000123ull + (uint64_t)ms * 1000000ull;
        CHECK(emit(&l, "TICK", "") == OC_FLOG_STDERR);
        if (g_rule.times != last) {
            attempts_at[na++] = ms;
            last = g_rule.times;
        }
    }
    fprintf(stderr, "  reopen attempts at ms: %d %d %d %d %d\n", attempts_at[0], attempts_at[1],
            attempts_at[2], attempts_at[3], attempts_at[4]);
    CHECK(na >= 5);
    CHECK(attempts_at[0] == 1000 && attempts_at[1] == 3000 && attempts_at[2] == 7000 &&
          attempts_at[3] == 11000 && attempts_at[4] == 15000);
    fi_reset();
    c.mono += 5000000000ull;
    CHECK(emit(&l, "RECOVERED", "") == OC_FLOG_FILE);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

static void t_short_write_and_eintr(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    fi_reset();
    fi_arm(FI_WRITE, 0, 2, 0, -1);   /* two short writes of 7 bytes */
    g_rule.short_n = 7;
    CHECK(emit(&l, "SHORT", "partial writes continue") == OC_FLOG_FILE);
    fi_reset();
    fi_arm(FI_WRITE, 0, 3, EINTR, -1);
    CHECK(emit(&l, "EINTR", "interrupted writes retry") == OC_FLOG_FILE);
    fi_reset();
    int n = read_lines(dir, "fallback.log", NULL);
    REQUIRE(n == 3);
    CHECK(strstr(g_lines[1], " ev=SHORT ") != NULL && strstr(g_lines[1], "msg=partial writes continue") != NULL);
    CHECK(strstr(g_lines[2], " ev=EINTR ") != NULL && strstr(g_lines[2], "msg=interrupted writes retry") != NULL);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.state == OC_FLOG_STATE_OK && st.file_fail == 0);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* fdatasync fails: never retried on the same descriptor and assumed good. */
static void t_fdatasync_failure_not_retried(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.retry_ms = 100;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    fi_reset();
    fi_arm(FI_FDATASYNC, 0, 1, EIO, -1);
    CHECK(emit(&l, "SYNC_FAIL", "") == OC_FLOG_STDERR);
    REQUIRE(g_n_fdatasync == 1);
    int bad_fd = g_fdatasync_fds[0];
    /* The failed descriptor is closed at once (nothing has been opened since,
     * so its number cannot have been reused yet). */
    errno = 0;
    CHECK(fcntl(bad_fd, F_GETFD) == -1 && errno == EBADF);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.state == OC_FLOG_STATE_FAILED && strcmp(st.last_op, "fdatasync") == 0);
    /* Documented duplicate: the line reached the file before the sync failed,
     * and it is also on stderr, with the SAME seq (evaluators dedupe by seq). */
    int n = read_lines(dir, "fallback.log", NULL);
    REQUIRE(n >= 2);
    CHECK(strstr(g_lines[n - 1], " ev=SYNC_FAIL ") != NULL);
    char want[64];
    snprintf(want, sizeof want, "OCFL1 seq=%llu ", seq_of(g_lines[n - 1]));
    CHECK(strstr(g_errbuf, want) != NULL && strstr(g_errbuf, " ev=SYNC_FAIL ") != NULL);
    c.mono += 200000000ull;
    size_t mark = g_ntrace;   /* the failed 's' is at mark - 1 */
    CHECK(emit(&l, "AFTER", "") == OC_FLOG_FILE);
    oc_flog_stats(&l, &st);
    CHECK(st.reopens == 1);
    /* Between the failed sync and the next sync there must be a successful
     * openat: no sync is ever issued again on the failed descriptor. */
    const char *after = g_trace + mark;
    const char *next_s = strchr(after, 's');
    const char *next_o = strchr(after, 'o');
    CHECK(next_s != NULL && next_o != NULL && next_o < next_s);
    CHECK(strstr(g_errbuf, "fdatasync") != NULL);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* A failed rename during rotation must not append past the bound. */
static void t_rotation_failure_keeps_bound(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.max_file_bytes = 4096;
    cfg.max_files = 2;
    cfg.rate_per_s = 1000000;
    cfg.burst = 1000000;
    cfg.retry_ms = 100;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    fi_reset();
    fi_arm(FI_RENAMEAT, 0, 1, EROFS, -1);
    int stderr_seen = 0;
    bool bound_ok = true;
    for (int i = 0; i < 60; i++) {
        int r = emit(&l, "FILL", "rotation failure fill text rotation failure fill text");
        stderr_seen += r == OC_FLOG_STDERR;
        if (fsize(dir, "fallback.log") > 4096)
            bound_ok = false;
    }
    CHECK(stderr_seen >= 1);
    CHECK(bound_ok);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.state == OC_FLOG_STATE_FAILED && strcmp(st.last_op, "rename") == 0 && st.last_errno == EROFS);
    fi_reset();
    c.mono += 200000000ull;
    CHECK(emit(&l, "ROTATE_NOW", "") == OC_FLOG_FILE);   /* reopen, rotate, write */
    oc_flog_stats(&l, &st);
    CHECK(st.rotations >= 1 && fsize(dir, "fallback.log") <= 4096 && fsize(dir, "fallback.log.1") <= 4096);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Directory fsync failure after creating a file counts as a file failure. */
static void t_dir_fsync_failure(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    fi_reset();
    fi_arm(FI_FSYNC, 0, 1, EIO, -1);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.state == OC_FLOG_STATE_FAILED && strcmp(st.last_op, "dirsync") == 0);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* File side down AND stderr unwritable: LOST, counted, no recursion. */
static void t_stderr_failure_lost(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    fi_reset();
    fi_arm(FI_OPENAT, 0, 100, EACCES, -1);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    err_drain();
    fi_arm(FI_WRITE, 0, 100, EPIPE, g_err_w);   /* every stderr write fails */
    int r = emit(&l, "NOWHERE", "");
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(r == OC_FLOG_LOST);
    CHECK(st.lost_lines >= 1 && st.stderr_fail >= 1);
    /* Exactly the stderr writes for this one line were attempted (line +
     * possibly a notice); nothing loops reporting its own failure. */
    CHECK(g_rule.times >= 100 - 2);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Real EFBIG from RLIMIT_FSIZE (SIGXFSZ ignored). */
static void t_real_efbig(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    struct rlimit old;
    bool lowered = false;
    struct sigaction ign = {0}, oldsa;
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    REQUIRE(sigaction(SIGXFSZ, &ign, &oldsa) == 0);
    REQUIRE(getrlimit(RLIMIT_FSIZE, &old) == 0);
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.rate_per_s = 1000000;
    cfg.burst = 1000000;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    struct rlimit lim = {.rlim_cur = 1000, .rlim_max = old.rlim_max};
    REQUIRE(setrlimit(RLIMIT_FSIZE, &lim) == 0);
    lowered = true;
    int r = OC_FLOG_FILE;
    for (int i = 0; i < 50 && r == OC_FLOG_FILE; i++)
        r = emit(&l, "GROW", "grow the file past the real size limit");
    (void)setrlimit(RLIMIT_FSIZE, &old);
    lowered = false;
    CHECK(r == OC_FLOG_STDERR);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.last_errno == EFBIG && st.state == OC_FLOG_STATE_FAILED);
    CHECK(fsize(dir, "fallback.log") <= 1000);
    fprintf(stderr, "  EFBIG after %llu file lines\n", (unsigned long long)st.file_lines);
out:
    if (lowered)
        (void)setrlimit(RLIMIT_FSIZE, &old);
    (void)sigaction(SIGXFSZ, &oldsa, NULL);
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

static void t_bad_config_and_lifecycle(void)
{
    char dir[PATH_MAX] = "";
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    int before = tu_fd_count();
    struct fclock c = clk0();
    struct oc_flog l;
    struct oc_flog_cfg cfg = base_cfg(dir, &c);

    struct oc_flog_cfg b = cfg;
    b.dir = NULL;
    CHECK(oc_flog_open(&l, &b) == -EINVAL);
    CHECK(oc_flog_close(&l) == 0);   /* nothing held: no-op */
    b = cfg; b.max_files = 1;
    CHECK(oc_flog_open(&l, &b) == -EINVAL);
    b = cfg; b.max_files = OC_FLOG_MAX_FILES + 1;
    CHECK(oc_flog_open(&l, &b) == -EINVAL);
    b = cfg; b.max_file_bytes = OC_FLOG_MIN_FILE_BYTES - 1;
    CHECK(oc_flog_open(&l, &b) == -EINVAL);
    b = cfg; b.name = "sub/file";
    CHECK(oc_flog_open(&l, &b) == -EINVAL);
    b = cfg; b.name = "";
    CHECK(oc_flog_open(&l, &b) == -EINVAL);
    char longname[OC_FLOG_NAME_MAX + 4];
    memset(longname, 'n', sizeof longname - 1);
    longname[sizeof longname - 1] = '\0';
    b = cfg; b.name = longname;
    CHECK(oc_flog_open(&l, &b) == -ENAMETOOLONG);
    b = cfg; b.dir = "/nonexistent/oc-flog-dir";
    CHECK(oc_flog_open(&l, &b) == -ENOENT);
    CHECK(oc_flog_open(NULL, &cfg) == -EINVAL);
    CHECK(oc_flog_open(&l, NULL) == -EINVAL);
    CHECK(tu_fd_count() == before);

    /* A zeroed, never-opened log: close is a no-op that never closes fd 0. */
    struct oc_flog z;
    memset(&z, 0, sizeof z);
    CHECK(oc_flog_close(&z) == 0);
    CHECK(fcntl(0, F_GETFD) >= 0);
    CHECK(emit(&z, "X", "") == -EINVAL);

    /* Normal lifecycle; close is idempotent; event after close is refused. */
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    CHECK(tu_fd_count() == before + 2);   /* directory + active file */
    CHECK(oc_flog_close(&l) == 0);
    CHECK(oc_flog_close(&l) == 0);
    CHECK(emit(&l, "LATE", "") == -EINVAL);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.state == OC_FLOG_STATE_CLOSED);
    CHECK(tu_fd_count() == before);
    CHECK(strcmp(oc_flog_outcome_name(OC_FLOG_SUPPRESSED), "SUPPRESSED") == 0);
    CHECK(strcmp(oc_flog_outcome_name(42), "?") == 0);
out:
    tu_rmrf(dir);
}

/* Default configuration values are the documented ones. */
static void t_defaults(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct oc_flog_cfg cfg = {.dir = dir, .stderr_fd = g_err_w};   /* system clocks */
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    CHECK(l.max_file_bytes == OC_FLOG_DEFAULT_FILE_BYTES && l.max_files == OC_FLOG_DEFAULT_FILES);
    CHECK(l.rate_per_s == OC_FLOG_DEFAULT_RATE && l.burst == OC_FLOG_DEFAULT_BURST);
    CHECK(l.crit_rate_per_s == OC_FLOG_DEFAULT_CRIT_RATE && l.crit_burst == OC_FLOG_DEFAULT_CRIT_BURST);
    CHECK(emit(&l, "REAL_CLOCK", "") == OC_FLOG_FILE);
    int n = read_lines(dir, OC_FLOG_DEFAULT_NAME, NULL);
    CHECK(n == 2 && strstr(g_lines[1], " mono=-") == NULL && strstr(g_lines[1], " wall=-") == NULL);
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Review finding 1: opens succeed but every file write fails (ENOSPC). The
 * reopen backoff must still double (1, 3, 7, 15 s), not reset on each open. */
static void t_backoff_with_persistent_write_failure(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.rate_per_s = 1000;
    cfg.burst = 1000;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    fi_reset();
    fi_arm(FI_WRITE, 0, 100000, ENOSPC, -1);
    g_rule.not_fd = g_err_w;          /* stderr keeps working */
    int at[8] = {0}, na = 0, last = g_calls[FI_OPENAT];
    for (int ms = 0; ms <= 20000; ms += 100) {
        c.mono = 5000000123ull + (uint64_t)ms * 1000000ull;
        CHECK(emit(&l, "TICK", "") == OC_FLOG_STDERR);
        if (g_calls[FI_OPENAT] != last) {
            if (na < 8)
                at[na] = ms;
            na++;
            last = g_calls[FI_OPENAT];
        }
    }
    fprintf(stderr, "  reopens with ENOSPC on every write: %d at ms %d %d %d %d\n", na, at[0], at[1],
            at[2], at[3]);
    CHECK(na == 4 && at[0] == 1000 && at[1] == 3000 && at[2] == 7000 && at[3] == 15000);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Review finding 3 (documented exception): a managed file that is ALREADY
 * larger than max_file_bytes when the log opens is rotated out unmodified;
 * every file this instance writes stays within the limit, and the oversized
 * file is gone after max_files-1 rotations. */
static void t_oversized_existing_file(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    char p[PATH_MAX];
    REQUIRE(tu_path(p, sizeof p, dir, "fallback.log") == 0);
    static char big[20000];
    memset(big, 'o', sizeof big);
    big[sizeof big - 1] = '\n';
    REQUIRE(tu_write_file(p, big, sizeof big, 0) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.max_file_bytes = 4096;
    cfg.max_files = 2;
    cfg.rate_per_s = 1000000;
    cfg.burst = 1000000;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    CHECK(fsize(dir, "fallback.log.1") == 20000);   /* kept unmodified */
    CHECK(fsize(dir, "fallback.log") <= 4096);
    bool active_ok = true;
    for (int i = 0; i < 40; i++) {
        (void)emit(&l, "FILL", "fill text fill text fill text fill text");
        if (fsize(dir, "fallback.log") > 4096)
            active_ok = false;
    }
    CHECK(active_ok);
    CHECK(fsize(dir, "fallback.log.1") <= 4096);    /* the oversized file rotated out */
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Review finding 4: when the first LOG_OPEN cannot reach the file, exactly one
 * LOG_OPEN reason=start is emitted (on stderr). */
static void t_single_log_open_line(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    fi_reset();
    fi_arm(FI_WRITE, 0, 1, EIO, -1);
    g_rule.not_fd = g_err_w;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    err_drain();
    int count = 0;
    for (const char *q = g_errbuf; (q = strstr(q, " ev=LOG_OPEN ")) != NULL; q++)
        count++;
    CHECK(count == 1);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Review finding 6: rate and burst are bounded; the refill is exact at the
 * extremes (no overflow at the maximum rate, no over-refill when
 * burst/rate exceeds the long-idle threshold). */
static void t_bucket_limits(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    struct oc_flog_cfg b = cfg;
    b.rate_per_s = OC_FLOG_MAX_RATE + 1;
    CHECK(oc_flog_open(&l, &b) == -EINVAL);
    b = cfg;
    b.critical_rate_per_s = OC_FLOG_MAX_RATE + 1;          /* S4.5D */
    CHECK(oc_flog_open(&l, &b) == -EINVAL);
    b = cfg;
    b.critical_burst = OC_FLOG_MAX_BURST + 1;
    CHECK(oc_flog_open(&l, &b) == -EINVAL);
    b = cfg;
    b.burst = OC_FLOG_MAX_BURST + 1;
    CHECK(oc_flog_open(&l, &b) == -EINVAL);

    /* burst 2000 at 1/s: after 1000 s idle exactly 1000 tokens are back. */
    b = cfg;
    b.rate_per_s = 1;
    b.burst = 2000;
    b.max_file_bytes = 8u * 1024u * 1024u;
    REQUIRE(oc_flog_open(&l, &b) == 0);
    int adm = 0;
    for (int i = 0; i < 2000; i++)
        adm += emit(&l, "DRAIN", "") == OC_FLOG_FILE;
    CHECK(adm == 2000);
    c.mono += 1000ull * 1000000000ull;
    adm = 0;
    for (int i = 0; i < 1500; i++)
        adm += emit(&l, "REFILL", "") == OC_FLOG_FILE;
    fprintf(stderr, "  burst 2000 @1/s after 1000 s: admitted %d (expect 1000)\n", adm);
    CHECK(adm == 1000);
    REQUIRE(oc_flog_close(&l) == 0);

    /* Maximum rate, burst 1, idle of several seconds: admitted (no wrap). */
    b = cfg;
    b.rate_per_s = OC_FLOG_MAX_RATE;
    b.burst = 1;
    REQUIRE(oc_flog_open(&l, &b) == 0);
    CHECK(emit(&l, "ONE", "") == OC_FLOG_FILE);
    c.mono += 8600000000ull;
    CHECK(emit(&l, "AFTER_8_6_S", "") == OC_FLOG_FILE);
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

static void big_msg(char *buf, size_t cap)
{
    memset(buf, 'B', cap - 1);
    buf[cap - 1] = '\0';
}

/* Review finding 7: SUPPRESSED and LOG_CLOSE are checked for room like any
 * other line. Each file is filled to EXACTLY max_file_bytes with 512-byte
 * lines; the next line of either kind must start a new file. */
static void t_room_before_suppressed_and_close(void)
{
    char dirA[PATH_MAX] = "", dirB[PATH_MAX] = "", dirC[PATH_MAX] = "";
    struct oc_flog l = {0};
    static char msg[1024];
    big_msg(msg, sizeof msg);
    REQUIRE(tu_mkdtemp(dirA, sizeof dirA) == 0);
    REQUIRE(tu_mkdtemp(dirB, sizeof dirB) == 0);
    REQUIRE(tu_mkdtemp(dirC, sizeof dirC) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dirA, &c);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    off_t h = fsize(dirA, "fallback.log");   /* LOG_OPEN reason=start length */
    REQUIRE(oc_flog_close(&l) == 0);
    REQUIRE(h > 0 && h < 512);
    const size_t max = (size_t)h + 8u * OC_FLOG_LINE_MAX;

    /* B: 8 full lines, one suppressed, then resume. */
    c = clk0();
    cfg = base_cfg(dirB, &c);
    cfg.max_file_bytes = max;
    cfg.burst = 8;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    for (int i = 0; i < 8; i++)
        CHECK(emit(&l, "FULL", msg) == OC_FLOG_FILE);
    CHECK((size_t)fsize(dirB, "fallback.log") == max);   /* exactly at the limit */
    CHECK(emit(&l, "DROPPED", msg) == OC_FLOG_SUPPRESSED);
    c.mono += 1000000000ull;
    CHECK(emit(&l, "RESUME", msg) == OC_FLOG_FILE);
    CHECK((size_t)fsize(dirB, "fallback.log.1") == max);
    CHECK((size_t)fsize(dirB, "fallback.log") <= max);
    int n = read_lines(dirB, "fallback.log", NULL);
    CHECK(n == 3 && strstr(g_lines[1], " ev=SUPPRESSED ") != NULL);
    REQUIRE(oc_flog_close(&l) == 0);

    /* C: 8 full lines, then close. */
    c = clk0();
    cfg = base_cfg(dirC, &c);
    cfg.max_file_bytes = max;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    for (int i = 0; i < 8; i++)
        CHECK(emit(&l, "FULL", msg) == OC_FLOG_FILE);
    CHECK((size_t)fsize(dirC, "fallback.log") == max);
    CHECK(oc_flog_close(&l) == 0);
    CHECK((size_t)fsize(dirC, "fallback.log.1") == max);
    CHECK((size_t)fsize(dirC, "fallback.log") <= max);
    n = read_lines(dirC, "fallback.log", NULL);
    CHECK(n == 2 && strstr(g_lines[1], " ev=LOG_CLOSE ") != NULL);
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dirA);
    tu_rmrf(dirB);
    tu_rmrf(dirC);
}

/* Review finding 7: directory fsync failure DURING a rotation. */
static void t_rotation_dirsync_failure(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.max_file_bytes = 4096;
    cfg.rate_per_s = 1000000;
    cfg.burst = 1000000;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    fi_reset();
    fi_arm(FI_FSYNC, 0, 1, EIO, -1);   /* the next directory fsync = the rotation's */
    struct oc_flog_stats st;
    for (int i = 0; i < 40; i++) {
        (void)emit(&l, "FILL", "rotation dirsync fill text rotation dirsync fill text");
        oc_flog_stats(&l, &st);
        if (st.state != OC_FLOG_STATE_OK)
            break;
    }
    CHECK(st.state == OC_FLOG_STATE_FAILED && strcmp(st.last_op, "dirsync") == 0);
    CHECK(fsize(dir, "fallback.log") <= 4096 && fsize(dir, "fallback.log.1") <= 4096);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Review finding 7: a failed rename of an OLDER file (.1 -> .2) during the
 * shift keeps the bound and fails the file side. */
static void t_shift_rename_failure(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.max_file_bytes = 4096;
    cfg.max_files = 3;
    cfg.rate_per_s = 1000000;
    cfg.burst = 1000000;
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    fi_reset();
    /* Rotation 1: rename .1->.2 (ENOENT, skipped) and active->.1.
     * Rotation 2: its first rename is .1->.2, which now exists: fail it. */
    fi_arm(FI_RENAMEAT, 2, 1, EROFS, -1);
    struct oc_flog_stats st;
    bool bound_ok = true;
    for (int i = 0; i < 80; i++) {
        (void)emit(&l, "FILL", "shift rename fill text shift rename fill text");
        if (managed_total(dir, 3) > 3 * 4096 || fsize(dir, "fallback.log") > 4096)
            bound_ok = false;
        oc_flog_stats(&l, &st);
        if (st.state != OC_FLOG_STATE_OK)
            break;
    }
    CHECK(bound_ok);
    CHECK(st.state == OC_FLOG_STATE_FAILED && strcmp(st.last_op, "rename") == 0 && st.last_errno == EROFS);
    CHECK(st.rotations == 1);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Review finding 7: fstat and the torn-tail pread failing at open. */
static void t_fstat_and_pread_failure(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    char p[PATH_MAX];
    REQUIRE(tu_path(p, sizeof p, dir, "fallback.log") == 0);
    REQUIRE(tu_write_file(p, "existing line\n", 14, 0) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    int before = tu_fd_count();
    struct oc_flog_stats st;
    fi_reset();
    fi_arm(FI_FSTAT, 0, 1, EIO, -1);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    oc_flog_stats(&l, &st);
    CHECK(st.state == OC_FLOG_STATE_FAILED && strcmp(st.last_op, "fstat") == 0);
    CHECK(tu_fd_count() == before + 1);   /* only the directory is held */
    REQUIRE(oc_flog_close(&l) != 0);      /* LOG_CLOSE went to stderr */
    fi_reset();
    fi_arm(FI_PREAD, 0, 1, EIO, -1);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    oc_flog_stats(&l, &st);
    CHECK(st.state == OC_FLOG_STATE_FAILED && strcmp(st.last_op, "read") == 0);
    CHECK(tu_fd_count() == before + 1);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Review finding 9: a zero stderr_fd (e.g. omitted from a designated
 * initializer) means fd 2, never stdin. fd 2 is temporarily the capture pipe. */
static void t_stderr_fd_zero_means_2(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    int saved2 = -1;
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.stderr_fd = 0;
    saved2 = fcntl(2, F_DUPFD_CLOEXEC, 10);
    REQUIRE(saved2 >= 0);
    REQUIRE(dup2(g_err_w, 2) == 2);
    fi_reset();
    fi_arm(FI_OPENAT, 0, 100, EACCES, -1);
    int rc = oc_flog_open(&l, &cfg);
    fi_reset();
    (void)dup2(saved2, 2);
    REQUIRE(rc == 0);
    err_drain();
    CHECK(strstr(g_errbuf, " ev=LOG_OPEN ") != NULL);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.stderr_fail == 0 && st.stderr_lines == 1);
out:
    fi_reset();
    if (saved2 >= 0) {
        (void)dup2(saved2, 2);
        close(saved2);
    }
    l.stderr_fd = g_err_w;   /* close's final lines must not go to the real stderr */
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Review finding 10: a SUPPRESSED line that is itself LOST keeps its count
 * pending, so the next one still accounts for those events. */
static void t_lost_suppressed_line_keeps_count(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.burst = 1;
    cfg.retry_ms = 600000;
    cfg.retry_cap_ms = 600000;
    fi_reset();
    fi_arm(FI_OPENAT, 0, 1000, EACCES, -1);   /* stderr-only log */
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    CHECK(emit(&l, "A", "") == OC_FLOG_STDERR);
    CHECK(emit(&l, "B", "") == OC_FLOG_SUPPRESSED);
    c.mono += 200000000ull;
    struct fi_rule keep = g_rule;
    fi_arm(FI_WRITE, 0, 1, EPIPE, g_err_w);   /* only the SUPPRESSED line's write */
    CHECK(emit(&l, "C", "") == OC_FLOG_STDERR);
    g_rule = keep;
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.suppressed_pending == 1 && st.lost_lines == 1);
    CHECK(emit(&l, "D", "") == OC_FLOG_SUPPRESSED);
    c.mono += 200000000ull;
    CHECK(emit(&l, "E", "") == OC_FLOG_STDERR);
    CHECK(strstr(g_errbuf, " ev=SUPPRESSED ") != NULL && strstr(g_errbuf, "count=2 ") != NULL);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Review finding 12: the '\n' terminating a torn tail is synced before the
 * file is rotated away at open. */
static void t_torn_newline_synced_before_rotate(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    char p[PATH_MAX];
    REQUIRE(tu_path(p, sizeof p, dir, "fallback.log") == 0);
    static char torn[4000];
    memset(torn, 't', sizeof torn);   /* no trailing '\n' */
    REQUIRE(tu_write_file(p, torn, sizeof torn, 0) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.max_file_bytes = 4096;
    fi_reset();
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    fprintf(stderr, "  call trace at open: %s\n", g_trace);
    /* o = open existing, s = sync of the '\n', then r = rotation renames. */
    const char *s1 = strchr(g_trace, 's');
    const char *r1 = strchr(g_trace, 'r');
    CHECK(s1 != NULL && r1 != NULL && s1 < r1);
    CHECK(fsize(dir, "fallback.log.1") == 4001);
out:
    fi_reset();
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Review finding 14: names are restricted to safe characters, and a symlink
 * in place of the log file is not followed. */
static void t_name_validation_and_nofollow(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.name = "bad name";
    CHECK(oc_flog_open(&l, &cfg) == -EINVAL);
    cfg.name = "ctl\x01name";
    CHECK(oc_flog_open(&l, &cfg) == -EINVAL);
    cfg.name = NULL;
    char target[PATH_MAX], link[PATH_MAX];
    REQUIRE(tu_path(target, sizeof target, dir, "target") == 0);
    REQUIRE(tu_path(link, sizeof link, dir, "fallback.log") == 0);
    REQUIRE(tu_write_file(target, "", 0, 0) == 0);
    REQUIRE(symlink(target, link) == 0);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    CHECK(st.state == OC_FLOG_STATE_FAILED && st.last_errno == ELOOP);
    CHECK(tu_file_size(target) == 0);   /* nothing written through the link */
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Incremental refill is capped: 5 tokens left, then 0.9 s (+9 tokens, less
 * than a full refill) must give 10, not 14. */
static void t_partial_refill_capped(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    for (int i = 0; i < 5; i++)
        CHECK(emit(&l, "HALF", "") == OC_FLOG_FILE);
    c.mono += 900000000ull;
    int adm = 0;
    for (int i = 0; i < 16; i++)
        adm += emit(&l, "TOPPED_UP", "") == OC_FLOG_FILE;
    CHECK(adm == 10);
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

/* Focused check 1: stderr is a pipe whose reader has exited. A write raises
 * SIGPIPE, whose default action kills the process. The log must survive this
 * WITHOUT changing the process-wide disposition; the caller's own signal state
 * (mask, pending SIGPIPE, installed handler) must be exactly as before.
 * Each case runs in a forked child, because a regression kills the process. */
static volatile sig_atomic_t g_sigpipe_handled;
static void on_sigpipe(int sig)
{
    (void)sig;
    g_sigpipe_handled++;
}

enum { EP_DEFAULT = 0, EP_CALLER_PENDING = 1, EP_HANDLER = 2 };

/* Returns a bitmask of failed checks (0 = all good). Runs in the child. */
static int epipe_child(const char *dir, int mode)
{
    int bad = 0;
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0)
        return 1;
    close(p[0]);                                  /* no reader: writes give EPIPE */
    struct sigaction dfl = {0}, hnd = {0}, before, after;
    dfl.sa_handler = SIG_DFL;
    hnd.sa_handler = on_sigpipe;
    sigemptyset(&dfl.sa_mask);
    sigemptyset(&hnd.sa_mask);
    sigset_t none, pipeset, mask_before, mask_after, pend;
    sigemptyset(&none);
    sigemptyset(&pipeset);
    sigaddset(&pipeset, SIGPIPE);
    (void)sigprocmask(SIG_SETMASK, &none, NULL);
    (void)sigaction(SIGPIPE, mode == EP_HANDLER ? &hnd : &dfl, NULL);
    if (mode == EP_CALLER_PENDING) {
        (void)sigprocmask(SIG_BLOCK, &pipeset, NULL);
        (void)raise(SIGPIPE);                     /* the caller's own pending SIGPIPE */
    }
    (void)sigaction(SIGPIPE, NULL, &before);
    (void)sigprocmask(SIG_BLOCK, NULL, &mask_before);

    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    cfg.stderr_fd = p[1];
    struct oc_flog l;
    fi_reset();
    fi_arm(FI_OPENAT, 0, 100, EACCES, -1);        /* file side down: every line -> stderr */
    if (oc_flog_open(&l, &cfg) != 0)
        bad |= 2;
    struct oc_flog_event e = {.ev = "EPIPE_TEST", .comp = "supervisor"};
    if (oc_flog_event(&l, &e) != OC_FLOG_LOST)    /* survived, and honestly LOST */
        bad |= 4;
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    if (st.stderr_fail < 2 || st.lost_lines < 2)  /* notice + LOG_OPEN + event */
        bad |= 8;
    (void)oc_flog_close(&l);
    fi_reset();

    (void)sigaction(SIGPIPE, NULL, &after);
    (void)sigprocmask(SIG_BLOCK, NULL, &mask_after);
    if (after.sa_handler != before.sa_handler)    /* disposition untouched */
        bad |= 16;
    if (sigismember(&mask_after, SIGPIPE) != sigismember(&mask_before, SIGPIPE))
        bad |= 32;                                /* mask restored */
    (void)sigpending(&pend);
    bool pending = sigismember(&pend, SIGPIPE) == 1;
    if (mode == EP_CALLER_PENDING ? !pending : pending)
        bad |= 64;                                /* caller's kept; ours consumed */
    if (mode == EP_HANDLER && g_sigpipe_handled != 0)
        bad |= 128;                               /* handler never ran */
    close(p[1]);
    return bad;
}

static void t_stderr_epipe_no_sigpipe(void)
{
    char dir[PATH_MAX] = "";
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    static const char *names[] = {"SIG_DFL unblocked", "caller SIGPIPE blocked+pending",
                                  "caller handler installed"};
    for (int mode = 0; mode < 3; mode++) {
        fflush(NULL);
        pid_t pid = fork();
        REQUIRE(pid >= 0);
        if (pid == 0)
            _exit(epipe_child(dir, mode));
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
        }
        if (WIFSIGNALED(st))
            fprintf(stderr, "  %s: child KILLED by signal %d\n", names[mode], WTERMSIG(st));
        else
            fprintf(stderr, "  %s: child exit %d (0 = all checks passed)\n", names[mode],
                    WEXITSTATUS(st));
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    }
out:
    tu_rmrf(dir);
}

/* Focused check 2: the PHYSICAL line bound under sustained overload. 100
 * events/s offered for 100 s at the defaults (10/s, burst 10). Admitted
 * events are bounded by burst + rate*T = 1010; each admitted event can be
 * preceded by one SUPPRESSED line, so physical lines in the file are bounded
 * by 1 (LOG_OPEN) + 2 * (burst + rate*T) when nothing rotates or fails. */
static void t_physical_line_bound(void)
{
    char dir[PATH_MAX] = "";
    struct oc_flog l = {0};
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    struct fclock c = clk0();
    struct oc_flog_cfg cfg = base_cfg(dir, &c);
    REQUIRE(oc_flog_open(&l, &cfg) == 0);
    const uint64_t t0 = c.mono;
    for (int i = 1; i <= 10000; i++) {
        c.mono = t0 + (uint64_t)i * 10000000ull;   /* every 10 ms for 100 s */
        (void)emit(&l, "LOAD", "offered at 100 events per second");
    }
    struct oc_flog_stats st;
    oc_flog_stats(&l, &st);
    int n = read_lines(dir, "fallback.log", NULL);
    int ev = 0, sup = 0, other = 0;
    for (int i = 0; i < n; i++) {
        if (strstr(g_lines[i], " ev=LOAD ") != NULL)
            ev++;
        else if (strstr(g_lines[i], " ev=SUPPRESSED ") != NULL)
            sup++;
        else
            other++;
    }
    const int bound = 1 + 2 * (10 + 10 * 100);
    fprintf(stderr, "  100 s at 100/s offered: lines=%d (events=%d suppressed_lines=%d other=%d) "
                    "bound=%d rotations=%llu suppressed_events=%llu\n",
            n, ev, sup, other, bound, (unsigned long long)st.rotations,
            (unsigned long long)st.suppressed_total);
    CHECK(st.rotations == 0 && st.file_fail == 0);
    CHECK(ev >= 1009 && ev <= 1010);              /* events: burst + rate*T */
    CHECK(sup <= ev && other == 1);               /* one SUPPRESSED per admitted event at most */
    CHECK(n <= bound);
    CHECK(n > 2 * 1000);                          /* the bound is reached, not just respected */
    CHECK((uint64_t)ev + st.suppressed_total == 10000u);   /* every offered event accounted */
out:
    (void)oc_flog_close(&l);
    tu_rmrf(dir);
}

int main(void)
{
    err_pipe_open();
    if (g_err_r < 0) {
        fprintf(stderr, "test_fallback_log: cannot create the stderr pipe\n");
        return 1;
    }
    fi_reset();
#define RUN_T(t) do { err_reset(); fi_reset(); RUN(t); } while (0)
    RUN_T(t_format_exact);
    RUN_T(t_sanitize_and_truncate);
    RUN_T(t_invalid_events);
    RUN_T(t_rate_limit_and_suppressed_accounting);
    RUN_T(t_critical_class);
    RUN_T(t_clock_failure);
    RUN_T(t_rotation_and_disk_bound);
    RUN_T(t_existing_files_at_open);
    RUN_T(t_write_failure_stderr_and_reopen);
    RUN_T(t_reopen_backoff);
    RUN_T(t_short_write_and_eintr);
    RUN_T(t_fdatasync_failure_not_retried);
    RUN_T(t_rotation_failure_keeps_bound);
    RUN_T(t_dir_fsync_failure);
    RUN_T(t_stderr_failure_lost);
    RUN_T(t_real_efbig);
    RUN_T(t_bad_config_and_lifecycle);
    RUN_T(t_defaults);
    RUN_T(t_backoff_with_persistent_write_failure);
    RUN_T(t_oversized_existing_file);
    RUN_T(t_single_log_open_line);
    RUN_T(t_bucket_limits);
    RUN_T(t_room_before_suppressed_and_close);
    RUN_T(t_rotation_dirsync_failure);
    RUN_T(t_shift_rename_failure);
    RUN_T(t_fstat_and_pread_failure);
    RUN_T(t_stderr_fd_zero_means_2);
    RUN_T(t_lost_suppressed_line_keeps_count);
    RUN_T(t_torn_newline_synced_before_rotate);
    RUN_T(t_name_validation_and_nofollow);
    RUN_T(t_partial_refill_capped);
    RUN_T(t_stderr_epipe_no_sigpipe);
    RUN_T(t_physical_line_bound);
    err_pipe_close();
    return tu_finish("test_fallback_log");
}

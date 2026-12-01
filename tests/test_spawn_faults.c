/* test_spawn_faults: oc_spawn failure paths that cannot be produced reliably
 * from outside (S4 slice 1).
 *
 * Link-time seams (-Wl,--wrap): fork, waitpid, read, __read_chk, dup2, and
 * oc_fd_sys_close_range (the close_range(2) wrapper in src/oc_fd_sys.c).
 * __read_chk: optimized builds (the -O1 ASan tree) get _FORTIFY_SOURCE from
 * the toolchain by default, which turns read() into __read_chk when the
 * buffer size is known; both must be wrapped or the seam silently misses. Each wrapper passes straight
 * through to the real function unless a rule is armed. Real fork/exec of
 * tests/spawn_helper is used everywhere else. No hardware, no sensor data. */
#include "test_util.h"

#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>

#include "oc_spawn.h"

#ifndef SPAWN_HELPER
#error "SPAWN_HELPER must be defined"
#endif

/* ---- seams ---- */

static int fi_fork_errno;          /* nonzero: fork fails with this errno */
static int fi_waitpid_eintr;       /* number of waitpid calls to fail with EINTR first */
static int fi_waitpid_calls;
static int fi_close_range_errno;   /* nonzero: close_range "fails" with this errno */
static int fi_close_range_mark = -1; /* if >= 0, the (child-side) wrapper writes 'X' here */
static int fi_read_errno;          /* nonzero: next read() fails with this errno (parent side) */
static int fi_read_eintr;          /* number of read() calls to fail with EINTR first */
static int fi_dup2_errno;          /* nonzero: dup2() fails with this errno (child side) */
static int fi_stop_before_exec;    /* nonzero: the child stops itself (SIGSTOP) just before execv */
static int fi_kill_noop;           /* nonzero: kill(pid, SIGKILL) is swallowed (a kernel-blocked child) */
static int fi_stop_before_exit;    /* nonzero: the child stops itself after writing its failure report */

pid_t __real_fork(void);
pid_t __real_waitpid(pid_t pid, int *status, int options);
int __real_oc_fd_sys_close_range(unsigned int first, unsigned int last);
ssize_t __real_read(int fd, void *buf, size_t n);
ssize_t __real___read_chk(int fd, void *buf, size_t n, size_t buflen);
int __real_dup2(int oldfd, int newfd);
int __real_execv(const char *path, char *const argv[]);
int __real_kill(pid_t pid, int sig);
[[noreturn]] void __real__exit(int code);

/* Child side: between the failure record and _exit (async-signal-safe). */
[[noreturn]] void __wrap__exit(int code)
{
    if (fi_stop_before_exit)
        raise(SIGSTOP);
    __real__exit(code);
}

/* Child side, after fork: async-signal-safe only. */
int __wrap_execv(const char *path, char *const argv[])
{
    if (fi_stop_before_exec)
        raise(SIGSTOP);
    return __real_execv(path, argv);
}

int __wrap_kill(pid_t pid, int sig)
{
    if (fi_kill_noop && sig == SIGKILL)
        return 0;                  /* "sent", but the child does not die: like D state */
    return __real_kill(pid, sig);
}

/* Returns true (with errno set) if an armed read fault fires. */
static bool fi_read_fault(void)
{
    if (fi_read_eintr > 0) {
        fi_read_eintr--;
        errno = EINTR;
        return true;
    }
    if (fi_read_errno != 0) {
        errno = fi_read_errno;
        fi_read_errno = 0;
        return true;
    }
    return false;
}

ssize_t __wrap_read(int fd, void *buf, size_t n)
{
    return fi_read_fault() ? -1 : __real_read(fd, buf, n);
}

ssize_t __wrap___read_chk(int fd, void *buf, size_t n, size_t buflen)
{
    return fi_read_fault() ? -1 : __real___read_chk(fd, buf, n, buflen);
}

/* Runs in the CHILD (oc_spawn's dup2 onto fd 3): async-signal-safe only. */
int __wrap_dup2(int oldfd, int newfd)
{
    if (fi_dup2_errno != 0) {
        errno = fi_dup2_errno;
        return -1;
    }
    return __real_dup2(oldfd, newfd);
}

pid_t __wrap_fork(void)
{
    if (fi_fork_errno != 0) {
        errno = fi_fork_errno;
        return -1;
    }
    return __real_fork();
}

pid_t __wrap_waitpid(pid_t pid, int *status, int options)
{
    fi_waitpid_calls++;
    if (fi_waitpid_eintr > 0) {
        fi_waitpid_eintr--;
        errno = EINTR;
        return -1;
    }
    return __real_waitpid(pid, status, options);
}

/* Runs in the CHILD between fork and exec: async-signal-safe only. */
int __wrap_oc_fd_sys_close_range(unsigned int first, unsigned int last)
{
    if (fi_close_range_errno != 0) {
        if (fi_close_range_mark >= 0) {
            ssize_t w = write(fi_close_range_mark, "X", 1);
            (void)w;
        }
        return -fi_close_range_errno;
    }
    return __real_oc_fd_sys_close_range(first, last);
}

static void fi_reset(void)
{
    fi_fork_errno = 0;
    fi_waitpid_eintr = 0;
    fi_waitpid_calls = 0;
    fi_close_range_errno = 0;
    fi_close_range_mark = -1;
    fi_read_errno = 0;
    fi_read_eintr = 0;
    fi_dup2_errno = 0;
    fi_stop_before_exec = 0;
    fi_kill_noop = 0;
    fi_stop_before_exit = 0;
}

/* ---- helpers ---- */

static bool under_valgrind(void)
{
    const char *s = getenv("OC_TEST_UNDER_VALGRIND");
    return s != NULL && s[0] != '\0' && s[0] != '0';
}

static int time_scale(void)
{
    const char *s = getenv("OC_TEST_TIME_SCALE");
    int v = s != NULL ? atoi(s) : 1;
    return v > 0 ? v : 1;
}

static bool no_children_left(void)
{
    errno = 0;
    return __real_waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD;
}

static bool masks_equal(const sigset_t *a, const sigset_t *b)
{
    for (int s = 1; s < 32; s++) {
        if (sigismember(a, s) != sigismember(b, s))
            return false;
    }
    return true;
}

/* ---- scenarios ---- */

static void f_fork_fails(void)
{
    fi_reset();
    sigset_t blk, before_mask, after_mask, saved;
    sigemptyset(&blk);
    sigaddset(&blk, SIGUSR2);
    REQUIRE(sigprocmask(SIG_BLOCK, &blk, &saved) == 0);
    REQUIRE(sigprocmask(SIG_BLOCK, NULL, &before_mask) == 0);
    int before = tu_fd_count();

    fi_fork_errno = EAGAIN;
    char *av[] = {"spawn_helper", "fds", NULL};
    struct oc_spawn_child c = {.pid = 1, .ctl_fd = 1};
    struct oc_spawn_result res;
    int rc = oc_spawn(SPAWN_HELPER, av, &c, &res);
    fi_reset();

    CHECK(rc == -EAGAIN);
    CHECK(res.stage == OC_SPAWN_STAGE_FORK && res.err == EAGAIN && res.status == -1);
    CHECK(c.pid == -1 && c.ctl_fd == -1);
    CHECK(tu_fd_count() == before);              /* socketpair and pipe released */
    CHECK(sigprocmask(SIG_BLOCK, NULL, &after_mask) == 0);
    CHECK(masks_equal(&before_mask, &after_mask)); /* all-signals block undone */
    CHECK(no_children_left());
    (void)sigprocmask(SIG_SETMASK, &saved, NULL);
out:;
}

static void f_wait_eintr_retried(void)
{
    fi_reset();
    char *av[] = {"spawn_helper", "exit", "5", NULL};
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    REQUIRE(oc_spawn(SPAWN_HELPER, av, &c, NULL) == 0);
    fi_waitpid_eintr = 3;
    fi_waitpid_calls = 0;
    int st = -1;
    pid_t w = oc_spawn_wait(c.pid, &st, false);
    CHECK(w == c.pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 5);
    CHECK(fi_waitpid_calls == 4);   /* 3 EINTR + 1 real */
out:
    fi_reset();
    if (c.ctl_fd >= 0)
        (void)oc_spawn_close_ctl(&c);
}

/* The exec-failure path reaps its child itself; EINTR there must not leave a
 * zombie or lose the status. */
static void f_exec_failure_reap_eintr(void)
{
    fi_reset();
    int before = tu_fd_count();
    fi_waitpid_eintr = 2;
    char *av[] = {"missing", NULL};
    struct oc_spawn_child c;
    struct oc_spawn_result res;
    int rc = oc_spawn("/nonexistent/oc-spawn-faults", av, &c, &res);
    int calls = fi_waitpid_calls;
    fi_reset();
    CHECK(rc == -ENOENT && res.stage == OC_SPAWN_STAGE_EXEC);
    CHECK(calls == 3);
    CHECK(WIFEXITED(res.status) && WEXITSTATUS(res.status) == OC_SPAWN_CHILD_FAIL_EXIT);
    CHECK(tu_fd_count() == before);
    CHECK(no_children_left());
}

/* Kernel without close_range: the /proc/self/fd sweep must close inherited
 * descriptors, including one above a lowered soft RLIMIT_NOFILE. A marker pipe
 * proves the forced-failure wrapper really ran in the child. */
static void f_close_range_unavailable_fallback(void)
{
    fi_reset();
    int mk[2] = {-1, -1};
    int a = -1;
    bool hi_open = false, lowered = false;
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    struct rlimit old;
    REQUIRE(getrlimit(RLIMIT_NOFILE, &old) == 0);
    REQUIRE(pipe(mk) == 0);   /* write end deliberately NOT CLOEXEC: the sweep must close it */
    a = open("/dev/null", O_RDONLY);
    REQUIRE(a >= 0);
    if (!under_valgrind() && old.rlim_cur > 600) {
        REQUIRE(dup2(a, 500) == 500);
        hi_open = true;
        struct rlimit lim = {.rlim_cur = 64, .rlim_max = old.rlim_max};
        REQUIRE(setrlimit(RLIMIT_NOFILE, &lim) == 0);
        lowered = true;
    }

    fi_close_range_errno = ENOSYS;
    fi_close_range_mark = mk[1];
    char *av[] = {"spawn_helper", "fds", NULL};
    struct oc_spawn_result res;
    int rc = oc_spawn(SPAWN_HELPER, av, &c, &res);
    fi_reset();
    if (lowered)
        (void)setrlimit(RLIMIT_NOFILE, &old);
    REQUIRE(rc == 0);

    char buf[512];
    struct pollfd p = {.fd = c.ctl_fd, .events = POLLIN};
    int pr = poll(&p, 1, 5000 * time_scale());
    ssize_t n = pr == 1 ? recv(c.ctl_fd, buf, sizeof buf - 1, 0) : -1;
    if (n >= 0)
        buf[n] = '\0';
    int st = -1;
    CHECK(oc_spawn_wait(c.pid, &st, false) == c.pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    (void)oc_spawn_close_ctl(&c);
    REQUIRE(n > 0);
    fprintf(stderr, "  child (fallback sweep): %s\n", buf);
    CHECK(strncmp(buf, "fds=0,1,2,3 ", 12) == 0);

    /* The wrapper ran in the child: exactly one 'X', then EOF once our copy
     * of the write end is closed (the child's copy was swept / exec'd away). */
    close(mk[1]);
    mk[1] = -1;
    char m[4];
    ssize_t mn = read(mk[0], m, sizeof m);
    CHECK(mn == 1 && m[0] == 'X');
out:
    fi_reset();
    if (c.ctl_fd >= 0)
        (void)oc_spawn_close_ctl(&c);
    if (lowered)
        (void)setrlimit(RLIMIT_NOFILE, &old);
    if (hi_open)
        close(500);
    if (a >= 0)
        close(a);
    if (mk[0] >= 0)
        close(mk[0]);
    if (mk[1] >= 0)
        close(mk[1]);
}

/* Any close_range failure (not only ENOSYS) falls back to the sweep. */
static void f_close_range_einval_fallback(void)
{
    fi_reset();
    bool hi_open = false;
    int a = open("/dev/null", O_RDONLY);
    REQUIRE(a >= 0);
    hi_open = dup2(a, 120) == 120;
    REQUIRE(hi_open);
    fi_close_range_errno = EINVAL;
    char *av[] = {"spawn_helper", "fds", NULL};
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    int rc = oc_spawn(SPAWN_HELPER, av, &c, NULL);
    fi_reset();
    REQUIRE(rc == 0);
    char buf[512];
    struct pollfd p = {.fd = c.ctl_fd, .events = POLLIN};
    ssize_t n = poll(&p, 1, 5000 * time_scale()) == 1 ? recv(c.ctl_fd, buf, sizeof buf - 1, 0) : -1;
    if (n >= 0)
        buf[n] = '\0';
    int st = -1;
    CHECK(oc_spawn_wait(c.pid, &st, false) == c.pid);
    (void)oc_spawn_close_ctl(&c);
    CHECK(n > 0 && strncmp(buf, "fds=0,1,2,3 ", 12) == 0);
out:
    fi_reset();
    if (a >= 0)
        close(a);
    if (hi_open)
        close(120);
}

/* Without close_range, a failed exec must still be reported: the sweep must
 * keep the exec-status pipe open, or the parent would read EOF and claim a
 * successful spawn of a program that never ran. */
static void f_close_range_fallback_exec_failure(void)
{
    fi_reset();
    int before = tu_fd_count();
    fi_close_range_errno = ENOSYS;
    char *av[] = {"missing", NULL};
    struct oc_spawn_child c = {.pid = 1, .ctl_fd = 1};
    struct oc_spawn_result res;
    int rc = oc_spawn("/nonexistent/oc-spawn-fallback", av, &c, &res);
    fi_reset();
    CHECK(rc == -ENOENT && res.stage == OC_SPAWN_STAGE_EXEC && res.err == ENOENT);
    CHECK(c.pid == -1 && c.ctl_fd == -1);
    CHECK(WIFEXITED(res.status) && WEXITSTATUS(res.status) == OC_SPAWN_CHILD_FAIL_EXIT);
    CHECK(tu_fd_count() == before);
    CHECK(no_children_left());
}

/* The exec-status pipe cannot be read: the child's state is unknown, so it is
 * SIGKILLed and reaped (stage REPORT). The child is parked in a long sleep so
 * only the kill can end it within the test. */
static void f_status_pipe_unreadable(void)
{
    fi_reset();
    int before = tu_fd_count();
    char *av[] = {"spawn_helper", "sleep", "60000", NULL};
    struct oc_spawn_child c = {.pid = 1, .ctl_fd = 1};
    struct oc_spawn_result res;
    fi_read_errno = EIO;
    int rc = oc_spawn(SPAWN_HELPER, av, &c, &res);
    fi_reset();
    CHECK(rc == -EIO && res.stage == OC_SPAWN_STAGE_REPORT && res.err == EIO);
    CHECK(c.pid == -1 && c.ctl_fd == -1);
    CHECK(res.status != -1 && WIFSIGNALED(res.status) && WTERMSIG(res.status) == SIGKILL);
    CHECK(tu_fd_count() == before);
    CHECK(no_children_left());
}

/* EINTR while reading the exec-status pipe is retried, not mistaken for EOF. */
static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* oc_spawn_timed behaves exactly like oc_spawn when exec happens in time. */
static void f_timed_normal_paths(void)
{
    fi_reset();
    int fds0 = tu_fd_count();
    char *av[] = {"spawn_helper", "exit", "0", NULL};
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    struct oc_spawn_result res;
    int rc = oc_spawn_timed(SPAWN_HELPER, av, 5000, &c, &res);
    CHECK(rc == 0 && res.stage == OC_SPAWN_STAGE_OK && c.pid > 0 && c.ctl_fd >= 0);
    if (rc == 0) {
        int st = -1;
        CHECK(oc_spawn_wait(c.pid, &st, false) == c.pid && WIFEXITED(st));
        (void)oc_spawn_close_ctl(&c);
    }
    char *bad[] = {"missing", NULL};
    rc = oc_spawn_timed("/nonexistent/oc-spawn-timed", bad, 5000, &c, &res);
    CHECK(rc == -ENOENT && res.stage == OC_SPAWN_STAGE_EXEC && c.pid == -1 && c.ctl_fd == -1);
    rc = oc_spawn_timed(SPAWN_HELPER, av, 0, &c, &res);
    CHECK(rc == -EINVAL && res.stage == OC_SPAWN_STAGE_ARGS && c.pid == -1);
    rc = oc_spawn_timed(SPAWN_HELPER, av, -5, &c, &res);
    CHECK(rc == -EINVAL && res.stage == OC_SPAWN_STAGE_ARGS);
    CHECK(no_children_left());
    CHECK(tu_fd_count() == fds0);
}

/* A child that never reaches exec (stopped before it): the timed spawn
 * returns after the deadline instead of blocking forever, with the child
 * killed and reaped and nothing leaked. A plain oc_spawn would block here. */
static void f_timed_child_stopped_before_exec(void)
{
    fi_reset();
    int fds0 = tu_fd_count();
    char *av[] = {"spawn_helper", "exit", "0", NULL};
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    struct oc_spawn_result res;
    fi_stop_before_exec = 1;
    uint64_t t0 = now_ms();
    int rc = oc_spawn_timed(SPAWN_HELPER, av, 300, &c, &res);
    uint64_t dt = now_ms() - t0;
    fi_reset();
    CHECK(rc == -ETIMEDOUT && res.stage == OC_SPAWN_STAGE_TIMEOUT && res.err == ETIMEDOUT);
    CHECK(res.status != -1 && WIFSIGNALED(res.status) && WTERMSIG(res.status) == SIGKILL);
    CHECK(c.pid == -1 && c.ctl_fd == -1);
    CHECK(dt >= 300 && dt < 300 + OC_SPAWN_KILL_WAIT_MS + 1000);
    fprintf(stderr, "  timed out after %llu ms (deadline 300 ms)\n", (unsigned long long)dt);
    CHECK(no_children_left());
    CHECK(tu_fd_count() == fds0);
    CHECK(strcmp(oc_spawn_stage_name(OC_SPAWN_STAGE_TIMEOUT), "TIMEOUT") == 0);
}

/* A child that cannot be killed in time (SIGKILL swallowed, as for a process
 * blocked in the kernel): bounded return with the pid handed to the caller
 * (KILL_PENDING); the caller reaps it. */
static void f_timed_kill_pending(void)
{
    fi_reset();
    int fds0 = tu_fd_count();
    char *av[] = {"spawn_helper", "exit", "0", NULL};
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    struct oc_spawn_result res;
    fi_stop_before_exec = 1;
    fi_kill_noop = 1;
    uint64_t t0 = now_ms();
    int rc = oc_spawn_timed(SPAWN_HELPER, av, 200, &c, &res);
    uint64_t dt = now_ms() - t0;
    fi_reset();
    CHECK(rc == -ETIMEDOUT && res.stage == OC_SPAWN_STAGE_TIMEOUT && res.status == -1);
    CHECK(c.pid > 0 && c.ctl_fd == -1);
    CHECK(dt >= 200 + OC_SPAWN_KILL_WAIT_MS && dt < 200 + OC_SPAWN_KILL_WAIT_MS + 1000);
    CHECK(tu_fd_count() == fds0);               /* pipe and socketpair already closed */
    if (c.pid > 0) {
        int st = -1;
        CHECK(oc_spawn_wait(c.pid, &st, true) == 0);           /* still there: pending */
        CHECK(__real_kill(c.pid, SIGKILL) == 0);
        CHECK(oc_spawn_wait(c.pid, &st, false) == c.pid && WIFSIGNALED(st));
    }
    CHECK(no_children_left());
}

/* Signals interrupting the wait neither extend nor cut short the deadline. */
static volatile sig_atomic_t g_alarms;
static void on_alarm(int sig)
{
    (void)sig;
    g_alarms++;
}

static void f_timed_deadline_survives_eintr(void)
{
    fi_reset();
    struct sigaction sa = {.sa_handler = on_alarm}, old;
    sigemptyset(&sa.sa_mask);                      /* no SA_RESTART: poll gets EINTR */
    if (sigaction(SIGALRM, &sa, &old) != 0) {
        CHECK(!"sigaction");
        return;
    }
    struct itimerval it = {.it_interval = {0, 40000}, .it_value = {0, 40000}}, off = {0};
    g_alarms = 0;
    if (setitimer(ITIMER_REAL, &it, NULL) != 0) {
        CHECK(!"setitimer");
        sigaction(SIGALRM, &old, NULL);
        return;
    }
    char *av[] = {"spawn_helper", "exit", "0", NULL};
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    struct oc_spawn_result res;
    fi_stop_before_exec = 1;
    uint64_t t0 = now_ms();
    int rc = oc_spawn_timed(SPAWN_HELPER, av, 400, &c, &res);
    uint64_t dt = now_ms() - t0;
    fi_reset();
    setitimer(ITIMER_REAL, &off, NULL);
    sigaction(SIGALRM, &old, NULL);
    CHECK(rc == -ETIMEDOUT && res.stage == OC_SPAWN_STAGE_TIMEOUT);
    CHECK(g_alarms >= 5);
    CHECK(dt >= 400 && dt < 400 + OC_SPAWN_KILL_WAIT_MS + 1000);
    fprintf(stderr, "  %d interruptions, returned after %llu ms (deadline 400 ms)\n", (int)g_alarms,
            (unsigned long long)dt);
    CHECK(no_children_left());
}

/* Focused check after slice 4: a child that reports an exec failure and then
 * stops before _exit (or is blocked in the kernel there) must not hold the
 * timed spawn in waitpid. Bounded: the child is killed and reaped; if it
 * cannot be confirmed dead, its pid is handed to the caller. */
static void f_timed_stop_after_failure_report(void)
{
    fi_reset();
    int fds0 = tu_fd_count();
    char *bad[] = {"missing", NULL};
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    struct oc_spawn_result res;
    fi_stop_before_exit = 1;
    uint64_t t0 = now_ms();
    int rc = oc_spawn_timed("/nonexistent/oc-spawn-stop-exit", bad, 300, &c, &res);
    uint64_t dt = now_ms() - t0;
    fi_reset();
    CHECK(rc == -ENOENT && res.stage == OC_SPAWN_STAGE_EXEC);    /* the real failure is kept */
    CHECK(res.status != -1 && WIFSIGNALED(res.status) && WTERMSIG(res.status) == SIGKILL);
    CHECK(c.pid == -1 && c.ctl_fd == -1);
    CHECK(dt < 300 + OC_SPAWN_KILL_WAIT_MS + 1000);
    fprintf(stderr, "  stopped-after-report child: returned after %llu ms\n", (unsigned long long)dt);
    CHECK(no_children_left());
    CHECK(tu_fd_count() == fds0);

    /* ... and when SIGKILL cannot take effect: pid handed over, never lost. */
    fi_stop_before_exit = 1;
    fi_kill_noop = 1;
    t0 = now_ms();
    rc = oc_spawn_timed("/nonexistent/oc-spawn-stop-exit", bad, 300, &c, &res);
    dt = now_ms() - t0;
    fi_reset();
    CHECK(rc == -ENOENT && res.stage == OC_SPAWN_STAGE_EXEC && res.status == -1);
    CHECK(c.pid > 0 && c.ctl_fd == -1);
    CHECK(dt < 300 + OC_SPAWN_KILL_WAIT_MS + 1000);
    if (c.pid > 0) {
        int st = -1;
        CHECK(oc_spawn_wait(c.pid, &st, true) == 0);              /* pending, still ours */
        CHECK(__real_kill(c.pid, SIGKILL) == 0);
        CHECK(oc_spawn_wait(c.pid, &st, false) == c.pid);
    }
    CHECK(no_children_left());
    CHECK(tu_fd_count() == fds0);
}

static void f_status_pipe_eintr(void)
{
    fi_reset();
    char *av[] = {"spawn_helper", "exit", "0", NULL};
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    struct oc_spawn_result res;
    fi_read_eintr = 2;
    int rc = oc_spawn(SPAWN_HELPER, av, &c, &res);
    fi_reset();
    CHECK(rc == 0 && res.stage == OC_SPAWN_STAGE_OK);
    if (rc == 0) {
        int st = -1;
        CHECK(oc_spawn_wait(c.pid, &st, false) == c.pid && WIFEXITED(st));
        (void)oc_spawn_close_ctl(&c);
    }
    /* Same with an exec failure: the record must still be read whole. */
    char *bad[] = {"missing", NULL};
    fi_read_eintr = 2;
    rc = oc_spawn("/nonexistent/oc-spawn-eintr", bad, &c, &res);
    fi_reset();
    CHECK(rc == -ENOENT && res.stage == OC_SPAWN_STAGE_EXEC);
    CHECK(no_children_left());
}

/* A child-side setup step fails (dup2 onto fd 3, forced while the parent holds
 * an unrelated fd 3 so dup2 is the path taken): stage CHILD_SETUP, the child
 * is reaped with status 127 and nothing leaks. */
static void f_child_setup_failure(void)
{
    fi_reset();
    bool opened3 = false;
    errno = 0;
    if (fcntl(3, F_GETFD) == -1 && errno == EBADF) {
        int nul = open("/dev/null", O_RDONLY);
        REQUIRE(nul >= 0);
        if (nul != 3) {
            REQUIRE(dup2(nul, 3) == 3);
            close(nul);
        }
        opened3 = true;
    }
    int before = tu_fd_count();
    fi_dup2_errno = EBUSY;
    char *av[] = {"spawn_helper", "fds", NULL};
    struct oc_spawn_child c = {.pid = 1, .ctl_fd = 1};
    struct oc_spawn_result res;
    int rc = oc_spawn(SPAWN_HELPER, av, &c, &res);
    fi_reset();
    CHECK(rc == -EBUSY && res.stage == OC_SPAWN_STAGE_CHILD_SETUP && res.err == EBUSY);
    CHECK(c.pid == -1 && c.ctl_fd == -1);
    CHECK(WIFEXITED(res.status) && WEXITSTATUS(res.status) == OC_SPAWN_CHILD_FAIL_EXIT);
    CHECK(tu_fd_count() == before);
    CHECK(no_children_left());
out:
    fi_reset();
    if (opened3)
        close(3);
}

/* Review finding: with exactly the four descriptors spawn needs left below the
 * soft limit, close_range works, so the fallback sweep must work too (it may
 * not need a fifth descriptor for /proc/self/fd while extra socket ends are
 * still open in the child). */
static void f_fallback_with_tight_rlimit(void)
{
    if (under_valgrind()) {
        fprintf(stderr, "  SKIP under valgrind\n");
        return;
    }
    fi_reset();
    bool have_old = false;
    int hi = -1, nopen = 0;
    struct rlimit old;
    REQUIRE(getrlimit(RLIMIT_NOFILE, &old) == 0);
    have_old = true;
    /* Choose the limit so that EXACTLY four slots are free below it, whatever
     * else (a sanitizer runtime, an inherited fd) is open: free = limit - open
     * descriptors below it, with every open descriptor below the limit. */
    for (int fd = 0; fd < 1024; fd++) {
        if (fcntl(fd, F_GETFD) >= 0) {
            hi = fd;
            nopen++;
        }
    }
    int holes = hi + 1 - nopen;
    if (hi < 2 || holes > 4) {
        fprintf(stderr, "  SKIP: cannot arrange exactly four free slots (hi=%d holes=%d)\n", hi, holes);
        return;
    }
    rlim_t limit = (rlim_t)(hi + 1 + (4 - holes));
    fprintf(stderr, "  open=%d highest=%d limit=%llu (4 free slots)\n", nopen, hi,
            (unsigned long long)limit);
    struct rlimit lim = {.rlim_cur = limit, .rlim_max = old.rlim_max};
    REQUIRE(setrlimit(RLIMIT_NOFILE, &lim) == 0);
    fi_close_range_errno = ENOSYS;
    char *av[] = {"spawn_helper", "exit", "0", NULL};
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    struct oc_spawn_result res;
    int rc = oc_spawn(SPAWN_HELPER, av, &c, &res);
    fi_reset();
    (void)setrlimit(RLIMIT_NOFILE, &old);
    have_old = false;
    if (rc != 0)
        fprintf(stderr, "  rc=%d stage=%s err=%d\n", rc, oc_spawn_stage_name(res.stage), res.err);
    CHECK(rc == 0 && res.stage == OC_SPAWN_STAGE_OK);
    if (rc == 0) {
        int st = -1;
        CHECK(oc_spawn_wait(c.pid, &st, false) == c.pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
        (void)oc_spawn_close_ctl(&c);
    }
out:
    fi_reset();
    if (have_old)
        (void)setrlimit(RLIMIT_NOFILE, &old);
}

int main(void)
{
    RUN(f_fork_fails);
    RUN(f_close_range_fallback_exec_failure);
    RUN(f_wait_eintr_retried);
    RUN(f_exec_failure_reap_eintr);
    RUN(f_close_range_unavailable_fallback);
    RUN(f_close_range_einval_fallback);
    RUN(f_status_pipe_unreadable);
    RUN(f_status_pipe_eintr);
    RUN(f_child_setup_failure);
    RUN(f_fallback_with_tight_rlimit);
    RUN(f_timed_normal_paths);
    RUN(f_timed_child_stopped_before_exec);
    RUN(f_timed_kill_pending);
    RUN(f_timed_deadline_survives_eintr);
    RUN(f_timed_stop_after_failure_report);
    CHECK(no_children_left());
    return tu_finish("test_spawn_faults");
}

/* test_spawn: oc_spawn over REAL fork/exec of tests/spawn_helper (S4 slice 1).
 *
 * The helper reports its post-exec descriptor set and signal state over fd 3,
 * so every descriptor assertion is made on the child as the new program sees
 * it, excluding the descriptor the helper uses to list /proc/self/fd.
 * No hardware and no sensor data are involved.
 *
 * Instrumentation-sensitive scenarios (RLIMIT_NOFILE manipulation) are skipped
 * when OC_TEST_UNDER_VALGRIND is set. Waits use OC_TEST_TIME_SCALE. */
#include "test_util.h"

#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>

#include "oc_spawn.h"

#ifndef SPAWN_HELPER
#error "SPAWN_HELPER must be defined"
#endif

static char *argv_fds[] = {"spawn_helper", "fds", NULL};
static char *argv_echo[] = {"spawn_helper", "echo", NULL};

static int time_scale(void)
{
    const char *s = getenv("OC_TEST_TIME_SCALE");
    int v = s != NULL ? atoi(s) : 1;
    return v > 0 ? v : 1;
}

static bool under_valgrind(void)
{
    const char *s = getenv("OC_TEST_UNDER_VALGRIND");
    return s != NULL && s[0] != '\0' && s[0] != '0';
}

/* recv one datagram with a timeout; returns bytes, 0 on EOF, -ETIMEDOUT, or -errno. */
static ssize_t recv_timeout(int fd, char *buf, size_t cap, int ms)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int r;
    do {
        r = poll(&p, 1, ms * time_scale());
    } while (r < 0 && errno == EINTR);
    if (r < 0)
        return -errno;
    if (r == 0)
        return -ETIMEDOUT;
    ssize_t n;
    do {
        n = recv(fd, buf, cap - 1, 0);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return -errno;
    buf[n] = '\0';
    return n;
}

struct report {
    char fds[160];
    char cloexec[64];
    int fd3type;
    int blocked;
    int ignored;
};

static int parse_report(const char *s, struct report *r)
{
    *r = (struct report){0};
    return sscanf(s, "fds=%159s cloexec=%63s fd3type=%d blocked=%d ignored=%d", r->fds,
                  r->cloexec, &r->fd3type, &r->blocked, &r->ignored) == 5
               ? 0
               : -1;
}

/* Spawns the helper in `fds` mode, collects its report, closes the channel and
 * reaps it. Returns 0 if everything succeeded and the helper exited 0. */
static int run_fds(struct report *r)
{
    struct oc_spawn_child c;
    struct oc_spawn_result res;
    int rc = oc_spawn(SPAWN_HELPER, argv_fds, &c, &res);
    if (rc != 0) {
        fprintf(stderr, "  oc_spawn: %d stage %s\n", rc, oc_spawn_stage_name(res.stage));
        return rc;
    }
    char buf[512];
    ssize_t n = recv_timeout(c.ctl_fd, buf, sizeof buf, 5000);
    int st = -1;
    (void)oc_spawn_close_ctl(&c);
    pid_t w = oc_spawn_wait(c.pid, &st, false);
    if (n <= 0) {
        fprintf(stderr, "  no report: %zd\n", n);
        return -EIO;
    }
    if (w != c.pid || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
        fprintf(stderr, "  helper status %d (w=%d)\n", st, (int)w);
        return -EIO;
    }
    if (parse_report(buf, r) != 0) {
        fprintf(stderr, "  unparsable report: %s\n", buf);
        return -EIO;
    }
    return 0;
}

static bool no_children_left(void)
{
    errno = 0;
    return waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD;
}

/* ---- scenarios ---- */

static void t_basic(void)
{
    int before = tu_fd_count();
    struct oc_spawn_child c = {.pid = 99, .ctl_fd = 99};
    struct oc_spawn_result res = {.stage = OC_SPAWN_STAGE_FORK, .err = 1, .status = 1};
    int rc = oc_spawn(SPAWN_HELPER, argv_fds, &c, &res);
    REQUIRE(rc == 0);
    CHECK(res.stage == OC_SPAWN_STAGE_OK && res.err == 0 && res.status == -1);
    CHECK(c.pid > 0 && c.ctl_fd >= 0);
    int fl = fcntl(c.ctl_fd, F_GETFD);
    CHECK(fl >= 0 && (fl & FD_CLOEXEC));
    int type = 0;
    socklen_t tl = sizeof type;
    CHECK(getsockopt(c.ctl_fd, SOL_SOCKET, SO_TYPE, &type, &tl) == 0 && type == SOCK_SEQPACKET);
    CHECK(tu_fd_count() == before + 1);   /* exactly the control fd remains */

    char buf[512];
    ssize_t n = recv_timeout(c.ctl_fd, buf, sizeof buf, 5000);
    REQUIRE(n > 0);
    fprintf(stderr, "  child: %s\n", buf);
    struct report r;
    REQUIRE(parse_report(buf, &r) == 0);
    CHECK(strcmp(r.fds, "0,1,2,3") == 0);
    CHECK(strlen(r.cloexec) == 4 && r.cloexec[3] == '0');
    CHECK(r.fd3type == SOCK_SEQPACKET);

    int st = -1;
    CHECK(oc_spawn_wait(c.pid, &st, false) == c.pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(oc_spawn_close_ctl(&c) == 0 && c.ctl_fd == -1);
    CHECK(tu_fd_count() == before);
out:
    if (c.ctl_fd >= 0 && c.ctl_fd != 99)
        (void)oc_spawn_close_ctl(&c);
}

/* Unrelated descriptors deliberately inherited WITHOUT CLOEXEC, some at high
 * numbers, plus one with CLOEXEC: the child must still see exactly {0,1,2,3}. */
static void t_inherited_descriptors(void)
{
    int before = tu_fd_count();
    int a = open("/dev/null", O_RDONLY);              /* no O_CLOEXEC on purpose */
    int p[2] = {-1, -1};
    int pr = pipe(p);                                 /* no O_CLOEXEC on purpose */
    int hi1 = a >= 0 ? dup2(a, 100) : -1;
    int hi2 = a >= 0 ? dup2(a, 250) : -1;
    int ce = open("/dev/null", O_RDONLY | O_CLOEXEC);
    REQUIRE(a >= 0 && pr == 0 && hi1 == 100 && hi2 == 250 && ce >= 0);
    CHECK((fcntl(100, F_GETFD) & FD_CLOEXEC) == 0);

    struct report r;
    REQUIRE(run_fds(&r) == 0);
    fprintf(stderr, "  child: fds=%s cloexec=%s\n", r.fds, r.cloexec);
    CHECK(strcmp(r.fds, "0,1,2,3") == 0);
    /* The parent's descriptors are untouched. */
    CHECK(fcntl(a, F_GETFD) >= 0 && fcntl(100, F_GETFD) >= 0 && fcntl(250, F_GETFD) >= 0);
out:
    if (a >= 0) close(a);
    if (p[0] >= 0) close(p[0]);
    if (p[1] >= 0) close(p[1]);
    if (hi1 >= 0) close(hi1);
    if (hi2 >= 0) close(hi2);
    if (ce >= 0) close(ce);
    CHECK(tu_fd_count() == before);
}

/* fd collision A: fd 3 is the lowest free descriptor, so the socketpair end
 * given to the child IS fd 3 (with SOCK_CLOEXEC). dup2(3,3) would not clear
 * FD_CLOEXEC; if the implementation forgot to clear it explicitly, exec would
 * close fd 3 and the helper could not report at all. */
static void t_collision_child_end_is_fd3(void)
{
    errno = 0;
    REQUIRE(fcntl(3, F_GETFD) == -1 && errno == EBADF);   /* precondition: 3 is free */
    struct report r;
    REQUIRE(run_fds(&r) == 0);
    CHECK(strcmp(r.fds, "0,1,2,3") == 0);
    CHECK(r.cloexec[3] == '0' && r.fd3type == SOCK_SEQPACKET);
out:;
}

/* fd collision B: the parent already holds an unrelated, non-CLOEXEC file on
 * fd 3. The child's fd 3 must be the control socket, not that file. */
static void t_collision_parent_holds_fd3(void)
{
    bool opened3 = false;
    int before = tu_fd_count();
    /* No O_CLOEXEC. If open() already returned 3 (3 was free) it is used as
     * is; dup2(3, 3) followed by close() would release fd 3 again. */
    int nul = open("/dev/null", O_RDWR);
    REQUIRE(nul >= 0);
    opened3 = true;
    if (nul != 3) {
        REQUIRE(dup2(nul, 3) == 3);
        close(nul);
    }
    REQUIRE((fcntl(3, F_GETFD) & FD_CLOEXEC) == 0);

    struct report r;
    REQUIRE(run_fds(&r) == 0);
    CHECK(strcmp(r.fds, "0,1,2,3") == 0 && r.fd3type == SOCK_SEQPACKET);

    struct oc_spawn_child c;
    REQUIRE(oc_spawn(SPAWN_HELPER, argv_echo, &c, NULL) == 0);
    CHECK(c.ctl_fd != 3);
    static const char ping[] = "ping-fd3-collision";
    CHECK(send(c.ctl_fd, ping, sizeof ping - 1, MSG_NOSIGNAL) == (ssize_t)(sizeof ping - 1));
    char buf[64];
    ssize_t n = recv_timeout(c.ctl_fd, buf, sizeof buf, 5000);
    CHECK(n == (ssize_t)(sizeof ping - 1) && memcmp(buf, ping, sizeof ping - 1) == 0);
    int st = -1;
    CHECK(oc_spawn_wait(c.pid, &st, false) == c.pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    (void)oc_spawn_close_ctl(&c);
    /* The parent's own fd 3 is still the file it was. */
    struct stat sb;
    CHECK(fstat(3, &sb) == 0 && S_ISCHR(sb.st_mode));
out:
    if (opened3)
        close(3);   /* only the descriptor this test created */
    CHECK(tu_fd_count() == before);
}

static void t_exec_enoent(void)
{
    int before = tu_fd_count();
    char *av[] = {"missing", NULL};
    struct oc_spawn_child c = {.pid = 5, .ctl_fd = 5};
    struct oc_spawn_result res;
    int rc = oc_spawn("/nonexistent/oc-spawn-test-binary", av, &c, &res);
    CHECK(rc == -ENOENT);
    CHECK(res.stage == OC_SPAWN_STAGE_EXEC && res.err == ENOENT);
    CHECK(res.status != -1 && WIFEXITED(res.status) &&
          WEXITSTATUS(res.status) == OC_SPAWN_CHILD_FAIL_EXIT);
    CHECK(c.pid == -1 && c.ctl_fd == -1);
    CHECK(tu_fd_count() == before);
    CHECK(no_children_left());
}

static void t_exec_eacces(void)
{
    char dir[PATH_MAX], file[PATH_MAX];
    dir[0] = '\0';
    REQUIRE(tu_mkdtemp(dir, sizeof dir) == 0);
    REQUIRE(tu_path(file, sizeof file, dir, "not-executable") == 0);
    REQUIRE(tu_write_file(file, "#!/bin/sh\nexit 0\n", 17, 0) == 0);   /* mode 0600 */
    int before = tu_fd_count();
    char *av[] = {"not-executable", NULL};
    struct oc_spawn_child c;
    struct oc_spawn_result res;
    CHECK(oc_spawn(file, av, &c, &res) == -EACCES);
    CHECK(res.stage == OC_SPAWN_STAGE_EXEC && res.err == EACCES);
    CHECK(tu_fd_count() == before);
    CHECK(no_children_left());
out:
    tu_rmrf(dir);
}

/* Success means exec succeeded, not that the program is healthy: a child that
 * exits at once is a successful spawn, reported later by wait and by EOF. */
static void t_exec_ok_then_immediate_exit(void)
{
    char *av[] = {"spawn_helper", "exit", "7", NULL};
    struct oc_spawn_child c;
    struct oc_spawn_result res;
    REQUIRE(oc_spawn(SPAWN_HELPER, av, &c, &res) == 0);
    CHECK(res.stage == OC_SPAWN_STAGE_OK);
    char buf[8];
    CHECK(recv_timeout(c.ctl_fd, buf, sizeof buf, 5000) == 0);   /* control EOF */
    int st = -1;
    CHECK(oc_spawn_wait(c.pid, &st, false) == c.pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 7);
    (void)oc_spawn_close_ctl(&c);
out:;
}

static volatile sig_atomic_t g_alarms;
static void on_alarm(int sig)
{
    (void)sig;
    g_alarms++;
}

/* A real signal (handler installed WITHOUT SA_RESTART) interrupts the blocking
 * waitpid; oc_spawn_wait must retry and still return the child's status. */
static void t_wait_interrupted_by_signal(void)
{
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    bool have_old = false;
    struct sigaction sa = {0}, old;
    sa.sa_handler = on_alarm;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    REQUIRE(sigaction(SIGALRM, &sa, &old) == 0);
    have_old = true;
    g_alarms = 0;

    char *av[] = {"spawn_helper", "sleep", "400", NULL};
    REQUIRE(oc_spawn(SPAWN_HELPER, av, &c, NULL) == 0);
    struct itimerval it = {.it_value = {.tv_sec = 0, .tv_usec = 50000}};
    REQUIRE(setitimer(ITIMER_REAL, &it, NULL) == 0);
    int st = -1;
    pid_t w = oc_spawn_wait(c.pid, &st, false);
    CHECK(w == c.pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(g_alarms >= 1);
    fprintf(stderr, "  alarms delivered during wait: %d\n", (int)g_alarms);
out:
    if (c.ctl_fd >= 0)
        (void)oc_spawn_close_ctl(&c);
    struct itimerval zero = {0};
    (void)setitimer(ITIMER_REAL, &zero, NULL);
    if (have_old)
        (void)sigaction(SIGALRM, &old, NULL);
}

static void t_wait_nohang_and_echild(void)
{
    char *av[] = {"spawn_helper", "sleep", "200", NULL};
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    REQUIRE(oc_spawn(SPAWN_HELPER, av, &c, NULL) == 0);
    CHECK(oc_spawn_wait(c.pid, NULL, true) == 0);    /* still running */
    CHECK(oc_spawn_wait(c.pid, NULL, false) == c.pid);
    CHECK(oc_spawn_wait(c.pid, NULL, false) == -ECHILD);  /* reaped exactly once */
out:
    if (c.ctl_fd >= 0)
        (void)oc_spawn_close_ctl(&c);
}

static void t_control_channel_echo(void)
{
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    REQUIRE(oc_spawn(SPAWN_HELPER, argv_echo, &c, NULL) == 0);
    static const char msg[] = "hello over fd 3";
    CHECK(send(c.ctl_fd, msg, sizeof msg - 1, MSG_NOSIGNAL) == (ssize_t)(sizeof msg - 1));
    char buf[64];
    ssize_t n = recv_timeout(c.ctl_fd, buf, sizeof buf, 5000);
    CHECK(n == (ssize_t)(sizeof msg - 1) && memcmp(buf, msg, sizeof msg - 1) == 0);
    int st = -1;
    CHECK(oc_spawn_wait(c.pid, &st, false) == c.pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
out:
    if (c.ctl_fd >= 0)
        (void)oc_spawn_close_ctl(&c);
}

/* 100 spawn / report / close / reap cycles: the parent's descriptor count does
 * not grow and every child sees exactly {0,1,2,3}. */
static void t_repeat_no_growth(void)
{
    int before = tu_fd_count();
    int bad = 0;
    for (int i = 0; i < 100; i++) {
        struct report r;
        if (run_fds(&r) != 0 || strcmp(r.fds, "0,1,2,3") != 0)
            bad++;
    }
    int after = tu_fd_count();
    fprintf(stderr, "  100 spawns: parent fds %d -> %d, bad children %d\n", before, after, bad);
    CHECK(bad == 0);
    CHECK(after == before);
    CHECK(no_children_left());
}

static int highest_open_fd(void)
{
    DIR *d = opendir("/proc/self/fd");
    if (d == NULL)
        return -1;
    int self = dirfd(d), hi = -1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        int fd = atoi(e->d_name);
        if (fd != self && fd > hi)
            hi = fd;
    }
    closedir(d);
    return hi;
}

/* Real EMFILE: with no free descriptor socketpair fails (stage SOCKETPAIR);
 * with exactly two free, socketpair succeeds and pipe2 fails (stage PIPE) and
 * the socketpair must be closed again. */
static void t_rlimit_socketpair_and_pipe_failure(void)
{
    if (under_valgrind()) {
        fprintf(stderr, "  SKIP under valgrind\n");
        return;
    }
    int fill[64];
    int nfill = 0;
    bool have_old = false;
    struct rlimit old;
    REQUIRE(getrlimit(RLIMIT_NOFILE, &old) == 0);
    have_old = true;
    int hi = highest_open_fd();
    REQUIRE(hi >= 2 && hi < 1000);
    /* Two slots above the current highest fd guarantee at least two fillers. */
    int base = tu_fd_count();
    struct rlimit lim = {.rlim_cur = (rlim_t)hi + 3, .rlim_max = old.rlim_max};
    REQUIRE(setrlimit(RLIMIT_NOFILE, &lim) == 0);
    /* Fill every free slot below the limit. */
    for (;;) {
        int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            break;
        if (nfill == 64) {
            close(fd);
            break;
        }
        fill[nfill++] = fd;
    }
    /* (tu_fd_count needs a free slot itself, so nothing is counted while full.) */
    struct oc_spawn_child c;
    struct oc_spawn_result res;
    CHECK(oc_spawn(SPAWN_HELPER, argv_fds, &c, &res) == -EMFILE);
    CHECK(res.stage == OC_SPAWN_STAGE_SOCKETPAIR && res.err == EMFILE && res.status == -1);
    CHECK(c.pid == -1 && c.ctl_fd == -1);

    /* Two free slots: socketpair fits, pipe2 does not. */
    REQUIRE(nfill >= 2);
    close(fill[--nfill]);
    close(fill[--nfill]);
    int two_free = tu_fd_count();
    CHECK(oc_spawn(SPAWN_HELPER, argv_fds, &c, &res) == -EMFILE);
    CHECK(res.stage == OC_SPAWN_STAGE_PIPE && res.err == EMFILE);
    CHECK(tu_fd_count() == two_free);     /* socketpair released */
    CHECK(two_free == base + nfill);
    CHECK(no_children_left());
out:
    while (nfill > 0)
        close(fill[--nfill]);
    if (have_old)
        (void)setrlimit(RLIMIT_NOFILE, &old);
}

/* A descriptor ABOVE a lowered soft RLIMIT_NOFILE (as the hub's
 * --test-fd-headroom produces) is still closed in the child. */
static void t_descriptor_above_rlimit(void)
{
    if (under_valgrind()) {
        fprintf(stderr, "  SKIP under valgrind\n");
        return;
    }
    bool have_old = false, hi_open = false;
    struct rlimit old;
    REQUIRE(getrlimit(RLIMIT_NOFILE, &old) == 0);
    have_old = true;
    REQUIRE(old.rlim_cur > 600);
    int a = open("/dev/null", O_RDONLY);
    REQUIRE(a >= 0);
    hi_open = dup2(a, 500) == 500;   /* no CLOEXEC */
    close(a);
    REQUIRE(hi_open);
    struct rlimit lim = {.rlim_cur = 64, .rlim_max = old.rlim_max};
    REQUIRE(setrlimit(RLIMIT_NOFILE, &lim) == 0);
    struct report r;
    int rc = run_fds(&r);
    (void)setrlimit(RLIMIT_NOFILE, &old);
    REQUIRE(rc == 0);
    CHECK(strcmp(r.fds, "0,1,2,3") == 0);
out:
    if (hi_open)
        close(500);
    if (have_old)
        (void)setrlimit(RLIMIT_NOFILE, &old);
}

static void t_bad_args(void)
{
    struct oc_spawn_child c;
    struct oc_spawn_result res;
    char *empty[] = {NULL};
    CHECK(oc_spawn(NULL, argv_fds, &c, &res) == -EINVAL && res.stage == OC_SPAWN_STAGE_ARGS);
    CHECK(c.pid == -1 && c.ctl_fd == -1);
    CHECK(oc_spawn(SPAWN_HELPER, NULL, &c, &res) == -EINVAL && res.stage == OC_SPAWN_STAGE_ARGS);
    CHECK(oc_spawn(SPAWN_HELPER, empty, &c, &res) == -EINVAL && res.stage == OC_SPAWN_STAGE_ARGS);
    CHECK(oc_spawn(SPAWN_HELPER, argv_fds, NULL, &res) == -EINVAL);
    CHECK(oc_spawn(SPAWN_HELPER, argv_fds, NULL, NULL) == -EINVAL);
    CHECK(no_children_left());
}

static void t_stdio_closed(void)
{
    int before = tu_fd_count();
    int saved = fcntl(0, F_DUPFD_CLOEXEC, 10);
    REQUIRE(saved >= 0);
    REQUIRE(close(0) == 0);
    struct oc_spawn_child c;
    struct oc_spawn_result res;
    int rc = oc_spawn(SPAWN_HELPER, argv_fds, &c, &res);
    int restored = dup2(saved, 0);
    close(saved);
    CHECK(rc == -EBADF && res.stage == OC_SPAWN_STAGE_STDIO && res.err == EBADF);
    CHECK(restored == 0);
    CHECK(tu_fd_count() == before);
    CHECK(no_children_left());
out:;
}

/* The child starts with an empty mask and default dispositions even when the
 * parent blocks and ignores signals; the parent's state is unchanged. */
static void t_signal_state(void)
{
    sigset_t blk, oldmask, now;
    sigemptyset(&blk);
    sigaddset(&blk, SIGTERM);
    sigaddset(&blk, SIGUSR2);
    sigaddset(&blk, SIGCHLD);
    REQUIRE(sigprocmask(SIG_BLOCK, &blk, &oldmask) == 0);
    struct sigaction ign = {0}, old_usr1, old_pipe;
    ign.sa_handler = SIG_IGN;
    sigemptyset(&ign.sa_mask);
    (void)sigaction(SIGUSR1, &ign, &old_usr1);
    (void)sigaction(SIGPIPE, &ign, &old_pipe);

    struct report r;
    int rc = run_fds(&r);
    CHECK(rc == 0);
    if (rc == 0) {
        fprintf(stderr, "  child: blocked=%d ignored=%d\n", r.blocked, r.ignored);
        CHECK(r.blocked == 0 && r.ignored == 0);
    }
    CHECK(sigprocmask(SIG_BLOCK, NULL, &now) == 0);
    CHECK(sigismember(&now, SIGTERM) == 1 && sigismember(&now, SIGUSR2) == 1 &&
          sigismember(&now, SIGCHLD) == 1 && sigismember(&now, SIGHUP) == 0);
    struct sigaction q;
    CHECK(sigaction(SIGUSR1, NULL, &q) == 0 && q.sa_handler == SIG_IGN);

    (void)sigaction(SIGUSR1, &old_usr1, NULL);
    (void)sigaction(SIGPIPE, &old_pipe, NULL);
    (void)sigprocmask(SIG_SETMASK, &oldmask, NULL);
out:;
}

/* The caller's stdio carries FD_CLOEXEC (review finding): the child must still
 * start with 0, 1 and 2 open, or its first open() would land on fd 0. */
static void t_stdio_cloexec_cleared(void)
{
    int fl[3];
    for (int fd = 0; fd < 3; fd++)
        fl[fd] = fcntl(fd, F_GETFD);
    REQUIRE(fl[0] >= 0 && fl[1] >= 0 && fl[2] >= 0);
    for (int fd = 0; fd < 3; fd++)
        (void)fcntl(fd, F_SETFD, fl[fd] | FD_CLOEXEC);
    struct report r;
    int rc = run_fds(&r);
    for (int fd = 0; fd < 3; fd++)
        (void)fcntl(fd, F_SETFD, fl[fd]);
    REQUIRE(rc == 0);
    fprintf(stderr, "  child: fds=%s cloexec=%s\n", r.fds, r.cloexec);
    CHECK(strcmp(r.fds, "0,1,2,3") == 0 && strcmp(r.cloexec, "0000") == 0);
    /* The parent's flags are its own business and are left as they were. */
    for (int fd = 0; fd < 3; fd++)
        CHECK(fcntl(fd, F_GETFD) == fl[fd]);
out:;
}

static void t_close_ctl_and_names(void)
{
    struct oc_spawn_child c = {.pid = -1, .ctl_fd = -1};
    CHECK(oc_spawn_close_ctl(&c) == 0 && c.ctl_fd == -1);
    CHECK(oc_spawn_close_ctl(NULL) == 0);
    REQUIRE(oc_spawn(SPAWN_HELPER, argv_echo, &c, NULL) == 0);
    CHECK(oc_spawn_close_ctl(&c) == 0 && c.ctl_fd == -1);
    CHECK(oc_spawn_close_ctl(&c) == 0);   /* idempotent */
    int st = -1;
    /* The echo child sees EOF on fd 3 and exits 3 (recv returned 0 -> send fails). */
    CHECK(oc_spawn_wait(c.pid, &st, false) == c.pid && WIFEXITED(st));
    CHECK(strcmp(oc_spawn_stage_name(OC_SPAWN_STAGE_EXEC), "EXEC") == 0);
    CHECK(strcmp(oc_spawn_stage_name(OC_SPAWN_STAGE_OK), "OK") == 0);
    CHECK(strcmp(oc_spawn_stage_name((enum oc_spawn_stage)99), "?") == 0);
out:;
}

int main(void)
{
    /* Hermetic start: a runner may leak an fd 3 into us. Park it on a high
     * CLOEXEC descriptor for the run and put it back at the end, so the
     * collision scenarios see the state they assert. */
    int parked3 = -1;
    if (fcntl(3, F_GETFD) >= 0) {
        parked3 = fcntl(3, F_DUPFD_CLOEXEC, 64);
        if (parked3 < 0 || close(3) != 0) {
            fprintf(stderr, "test_spawn: cannot free inherited fd 3: %s\n", strerror(errno));
            return 1;
        }
        fprintf(stderr, "test_spawn: inherited fd 3 parked on %d for the run\n", parked3);
    }
    RUN(t_basic);
    RUN(t_inherited_descriptors);
    RUN(t_collision_child_end_is_fd3);
    RUN(t_collision_parent_holds_fd3);
    RUN(t_exec_enoent);
    RUN(t_exec_eacces);
    RUN(t_exec_ok_then_immediate_exit);
    RUN(t_wait_interrupted_by_signal);
    RUN(t_wait_nohang_and_echild);
    RUN(t_control_channel_echo);
    RUN(t_repeat_no_growth);
    RUN(t_rlimit_socketpair_and_pipe_failure);
    RUN(t_descriptor_above_rlimit);
    RUN(t_bad_args);
    RUN(t_stdio_closed);
    RUN(t_signal_state);
    RUN(t_stdio_cloexec_cleared);
    RUN(t_close_ctl_and_names);
    CHECK(no_children_left());
    if (parked3 >= 0) {
        CHECK(dup2(parked3, 3) == 3);
        close(parked3);
    }
    return tu_finish("test_spawn");
}

#define _GNU_SOURCE   /* pipe2, F_DUPFD_CLOEXEC, syscall, NSIG (strict -std=c23 hides them) */

#include "oc_spawn.h"

#include "oc_fd_sys.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Lowest descriptor number the exec-status pipe may occupy in the child while
 * fd 3 is being set up, so placing the control socket on fd 3 can never
 * overwrite it. */
#define ESC_MIN_FD 5

/* Record the child writes on the exec-status pipe when a step fails. Same
 * process image on both ends, so native layout is fine. 8 bytes < PIPE_BUF:
 * the write is atomic. */
struct exec_report {
    int32_t stage;
    int32_t err;
};

static int finish(struct oc_spawn_result *res, enum oc_spawn_stage stage, int err, int status)
{
    if (res != NULL)
        *res = (struct oc_spawn_result){.stage = stage, .err = err, .status = status};
    return err == 0 ? 0 : -err;
}

static void close_keep_errno(int fd)
{
    int saved = errno;
    if (fd >= 0)
        (void)close(fd);   /* only ever on a descriptor we created; nothing to recover */
    errno = saved;
}

/* ======================================================================
 * Child side, between fork and exec: async-signal-safe calls only
 * (no malloc, no stdio, no locks). Every failure is reported on the
 * exec-status pipe and ends in _exit(OC_SPAWN_CHILD_FAIL_EXIT).
 * ====================================================================== */

[[noreturn]] static void child_fail(int report_fd, enum oc_spawn_stage stage, int err)
{
    struct exec_report r = {.stage = (int32_t)stage, .err = (int32_t)err};
    ssize_t w;
    do {
        w = write(report_fd, &r, sizeof r);
    } while (w < 0 && errno == EINTR);
    /* If the report cannot be written the parent sees a short read or EOF;
     * a short read is handled as STAGE_REPORT. Nothing more can be done. */
    _exit(OC_SPAWN_CHILD_FAIL_EXIT);
}

/* Layout of the records returned by getdents64(2) (stable kernel ABI). */
struct linux_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    unsigned short d_reclen;
    unsigned char d_type;
    char d_name[];
};

/* Upper bound on sweep passes. procfs lists fds by number, so one pass
 * normally suffices; the repeat is defensive, and the bound guarantees
 * termination even if some descriptor cannot be closed. */
#define SWEEP_MAX_PASSES 8

/* Fallback when close_range fails: close every fd >= 4 except `keep` by
 * listing /proc/self/fd with raw getdents64 (opendir would allocate). Passes
 * repeat from the start until one releases nothing. Only a close that released
 * a descriptor counts (Linux releases it on any error except EBADF), so a
 * descriptor that keeps returning EBADF (e.g. one protected by an
 * instrumentation tool) cannot spin the loop. Returns 0 or a negative errno
 * (-ELOOP if the bound is reached). */
static int sweep_proc_fds(int keep)
{
    int dfd = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0)
        return -errno;
    alignas(struct linux_dirent64) char buf[2048];
    for (int pass = 0;; pass++) {
        if (pass == SWEEP_MAX_PASSES) {
            (void)close(dfd);
            return -ELOOP;
        }
        int closed = 0;
        if (lseek(dfd, 0, SEEK_SET) < 0) {
            int e = errno;
            (void)close(dfd);
            return -e;
        }
        for (;;) {
            long n = syscall(SYS_getdents64, dfd, buf, sizeof buf);
            if (n < 0) {
                int e = errno;
                (void)close(dfd);
                return -e;
            }
            if (n == 0)
                break;
            for (long off = 0; off < n;) {
                const struct linux_dirent64 *d = (const struct linux_dirent64 *)(buf + off);
                off += d->d_reclen;
                const char *p = d->d_name;
                if (*p < '0' || *p > '9')
                    continue;   /* "." and ".." */
                long fd = 0;
                for (; *p >= '0' && *p <= '9'; p++)
                    fd = fd * 10 + (*p - '0');
                if (fd >= OC_SPAWN_CTL_FD + 1 && fd != keep && fd != dfd) {
                    if (close((int)fd) == 0 || errno != EBADF)
                        closed++;   /* released (Linux frees it on EINTR/EIO too) */
                }
            }
        }
        if (closed == 0)
            break;
    }
    (void)close(dfd);
    return 0;
}

/* Closes every descriptor >= 4 except `keep` (which is >= ESC_MIN_FD). */
static int close_from_4_except(int keep)
{
    const unsigned int first = OC_SPAWN_CTL_FD + 1;
    int rc = oc_fd_sys_close_range(first, (unsigned int)keep - 1u);
    if (rc == 0)
        rc = oc_fd_sys_close_range((unsigned int)keep + 1u, ~0u);
    if (rc == 0)
        return 0;
    /* Any close_range failure (ENOSYS on kernels < 5.9, or anything else):
     * the sweep is authoritative and idempotent. */
    return sweep_proc_fds(keep);
}

[[noreturn]] static void child_exec(const char *path, char *const argv[], int sock,
                                   int parent_end, int report_fd, pid_t parent)
{
    /* 1. Move the report pipe out of the way of fds 3 and 4. (After socketpair
     *    then pipe2 its write end is always >= 6 when 0..2 are open, so this
     *    is a defensive guard that does not run in practice.) */
    int rep = report_fd;
    if (rep < ESC_MIN_FD) {
        rep = fcntl(report_fd, F_DUPFD_CLOEXEC, ESC_MIN_FD);
        if (rep < 0)
            child_fail(report_fd, OC_SPAWN_STAGE_CHILD_SETUP, errno);
    }

    /* 2. Control socket onto fd 3 without FD_CLOEXEC. dup2(3, 3) is a no-op
     *    that would leave SOCK_CLOEXEC set, so the collision is handled
     *    explicitly. */
    if (sock == OC_SPAWN_CTL_FD) {
        if (fcntl(OC_SPAWN_CTL_FD, F_SETFD, 0) != 0)
            child_fail(rep, OC_SPAWN_STAGE_CHILD_SETUP, errno);
    } else if (dup2(sock, OC_SPAWN_CTL_FD) != OC_SPAWN_CTL_FD) {
        child_fail(rep, OC_SPAWN_STAGE_CHILD_SETUP, errno);
    }

    /* Release the descriptors we know are no longer needed before anything
     * else, so the fallback sweep's open("/proc/self/fd") has a free slot
     * whenever spawning was possible at all. */
    (void)close(parent_end);
    if (sock != OC_SPAWN_CTL_FD)
        (void)close(sock);

    /* 2b. The child must start with 0, 1 and 2 OPEN even if the caller set
     *     FD_CLOEXEC on them; otherwise its first open() would land on fd 0. */
    for (int fd = 0; fd < OC_SPAWN_CTL_FD; fd++) {
        if (fcntl(fd, F_SETFD, 0) != 0)
            child_fail(rep, OC_SPAWN_STAGE_CHILD_SETUP, errno);
    }

    /* 3. Close everything else >= 4 (inherited non-CLOEXEC descriptors too). */
    int rc = close_from_4_except(rep);
    if (rc < 0)
        child_fail(rep, OC_SPAWN_STAGE_CHILD_SETUP, -rc);

    /* 4. Default dispositions while every signal is still blocked (inherited
     *    from the parent's block around fork), then an empty mask. SIGKILL,
     *    SIGSTOP and libc-reserved signals reject sigaction; that is fine. */
    struct sigaction dfl;
    memset(&dfl, 0, sizeof dfl);
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    for (int s = 1; s < NSIG; s++) {
        if (s != SIGKILL && s != SIGSTOP)
            (void)sigaction(s, &dfl, NULL);
    }
    /* 4b. (S4.6) Parent-death signal: if the parent (the supervisor) dies, the child
     *     receives SIGTERM, which the roles turn into an orderly stop. It survives exec.
     *     A parent that died before this point is caught by the getppid check (the
     *     signal is still blocked, so nothing is lost by exiting here). This is a second
     *     path next to control EOF, for a child that is not reading its channel. */
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0)
        child_fail(rep, OC_SPAWN_STAGE_CHILD_SETUP, errno);
    if (getppid() != parent)
        _exit(OC_SPAWN_CHILD_FAIL_EXIT);
    sigset_t empty;
    sigemptyset(&empty);
    if (sigprocmask(SIG_SETMASK, &empty, NULL) != 0)
        child_fail(rep, OC_SPAWN_STAGE_CHILD_SETUP, errno);

    /* 5. exec. On success `rep` is closed by FD_CLOEXEC: the parent reads EOF. */
    execv(path, argv);
    child_fail(rep, OC_SPAWN_STAGE_EXEC, errno);
}

/* ======================================================================
 * Parent side
 * ====================================================================== */

static int reap_status(pid_t pid)
{
    int st = -1;
    return oc_spawn_wait(pid, &st, false) == pid ? st : -1;
}

static uint64_t mono_ms(void)
{
    struct timespec ts;
    /* CLOCK_MONOTONIC cannot fail with a valid clock id and pointer. */
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* Waits until fd is readable (or hung up) or the absolute CLOCK_MONOTONIC
 * deadline passes; EINTR re-evaluates against the same deadline. Returns 1
 * readable, 0 deadline passed, or a negative errno. */
static int wait_readable_until(int fd, uint64_t deadline_ms)
{
    for (;;) {
        uint64_t now = mono_ms();
        if (now >= deadline_ms)
            return 0;
        uint64_t left = deadline_ms - now;
        struct pollfd p = {.fd = fd, .events = POLLIN};
        int pr = poll(&p, 1, left > 60000 ? 60000 : (int)left);
        if (pr > 0)
            return 1;
        if (pr < 0 && errno != EINTR)
            return -errno;
    }
}

/* Reaps pid by deadline_ms (CLOCK_MONOTONIC); if it has not exited by then,
 * SIGKILL (unless already sent) and wait OC_SPAWN_KILL_WAIT_MS more. Waits on a
 * pidfd when available (poll wakes at exit), otherwise checks every 10 ms.
 * Returns true with *st (or -1 if the child is no longer ours) once reaped;
 * false if termination could not be confirmed: the caller must then hand the
 * pid over (KILL_PENDING), never forget it. Never blocks past the bound. */
static bool reap_bounded(pid_t pid, uint64_t deadline_ms, bool killed, int *st)
{
    int pfd = -1;
#ifdef SYS_pidfd_open
    pfd = (int)syscall(SYS_pidfd_open, pid, 0);       /* CLOEXEC by default; -1: fall back */
#endif
    bool done = false;
    *st = -1;
    for (;;) {
        int w = 0;
        pid_t r = waitpid(pid, &w, WNOHANG);
        if (r == pid) {
            *st = w;
            done = true;
            break;
        }
        if (r < 0 && errno != EINTR) {
            done = true;                                /* ECHILD: not ours any more */
            break;
        }
        uint64_t now = mono_ms();
        if (now >= deadline_ms) {
            if (killed)
                break;                                  /* termination not confirmed */
            (void)kill(pid, SIGKILL);
            killed = true;
            deadline_ms = now + OC_SPAWN_KILL_WAIT_MS;
            continue;
        }
        uint64_t left = deadline_ms - now;
        if (pfd >= 0) {
            struct pollfd p = {.fd = pfd, .events = POLLIN};
            (void)poll(&p, 1, left > 60000 ? 60000 : (int)left);
        } else {
            (void)poll(NULL, 0, left > 10 ? 10 : (int)left);
        }
    }
    if (pfd >= 0)
        close_keep_errno(pfd);
    return done;
}

/* Timed mode: finish a failure whose child must be reaped, without blocking
 * past the bound; an unconfirmed termination hands the pid to the caller. */
static int finish_reaped(struct oc_spawn_result *res, enum oc_spawn_stage stage, int err, pid_t pid,
                         uint64_t deadline_ms, bool killed, struct oc_spawn_child *out)
{
    int st = -1;
    if (!reap_bounded(pid, deadline_ms, killed, &st))
        out->pid = pid;                                 /* KILL_PENDING: the caller must reap it */
    return finish(res, stage, err, st);
}

/* The exec deadline passed: SIGKILL, release our descriptors, and reap within
 * OC_SPAWN_KILL_WAIT_MS (or hand the pid over). */
static int timed_out(pid_t pid, int ep_rd, int ctl_fd, struct oc_spawn_child *out,
                     struct oc_spawn_result *res)
{
    (void)kill(pid, SIGKILL);
    close_keep_errno(ctl_fd);
    close_keep_errno(ep_rd);
    return finish_reaped(res, OC_SPAWN_STAGE_TIMEOUT, ETIMEDOUT, pid, mono_ms() + OC_SPAWN_KILL_WAIT_MS, true,
                         out);
}

/* timeout_ms < 0: wait for the exec-status pipe without a deadline (oc_spawn). */
static int spawn_impl(const char *path, char *const argv[], int timeout_ms,
                      struct oc_spawn_child *out, struct oc_spawn_result *res)
{
    if (out != NULL)
        *out = (struct oc_spawn_child){.pid = -1, .ctl_fd = -1};
    if (out == NULL || path == NULL || argv == NULL || argv[0] == NULL || timeout_ms == 0)
        return finish(res, OC_SPAWN_STAGE_ARGS, EINVAL, -1);
    const uint64_t deadline = timeout_ms > 0 ? mono_ms() + (uint64_t)timeout_ms : 0;

    /* The child must start with 0, 1 and 2 open; and if one were closed, the
     * socketpair could land on it and be closed again by exec. */
    for (int fd = 0; fd < OC_SPAWN_CTL_FD; fd++) {
        if (fcntl(fd, F_GETFD) < 0)
            return finish(res, OC_SPAWN_STAGE_STDIO, EBADF, -1);
    }

    /* sv[0] (the lower number) goes to the child, sv[1] stays here. */
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
        return finish(res, OC_SPAWN_STAGE_SOCKETPAIR, errno, -1);

    int ep[2];
    if (pipe2(ep, O_CLOEXEC) != 0) {
        int e = errno;
        close_keep_errno(sv[0]);
        close_keep_errno(sv[1]);
        return finish(res, OC_SPAWN_STAGE_PIPE, e, -1);
    }

    /* Block every signal across fork so no parent handler can run in the child
     * before it resets dispositions. */
    sigset_t all, old;
    sigfillset(&all);
    if (sigprocmask(SIG_SETMASK, &all, &old) != 0) {
        int e = errno;
        close_keep_errno(sv[0]);
        close_keep_errno(sv[1]);
        close_keep_errno(ep[0]);
        close_keep_errno(ep[1]);
        return finish(res, OC_SPAWN_STAGE_SIGMASK, e, -1);
    }

    const pid_t parent = getpid();
    pid_t pid = fork();
    if (pid == 0)
        child_exec(path, argv, sv[0], sv[1], ep[1], parent);
    int fork_err = errno;
    /* Restoring a mask previously returned by sigprocmask cannot fail (EINVAL
     * needs a bad `how`, EFAULT a bad pointer); there is no recovery anyway. */
    (void)sigprocmask(SIG_SETMASK, &old, NULL);

    if (pid < 0) {
        close_keep_errno(sv[0]);
        close_keep_errno(sv[1]);
        close_keep_errno(ep[0]);
        close_keep_errno(ep[1]);
        return finish(res, OC_SPAWN_STAGE_FORK, fork_err, -1);
    }

    /* Our copies of the child's ends must go before reading, or EOF never comes. */
    close_keep_errno(sv[0]);
    close_keep_errno(ep[1]);

    struct exec_report rep;
    size_t got = 0;
    int read_err = 0;
    while (got < sizeof rep) {
        if (timeout_ms > 0) {
            int w = wait_readable_until(ep[0], deadline);
            if (w == 0)
                return timed_out(pid, ep[0], sv[1], out, res);
            if (w < 0) {
                read_err = -w;
                break;
            }
        }
        ssize_t n = read(ep[0], (char *)&rep + got, sizeof rep - got);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            read_err = errno;
            break;
        }
        if (n == 0)
            break;
        got += (size_t)n;
    }
    close_keep_errno(ep[0]);

    if (got == 0 && read_err == 0) {
        /* EOF with nothing written: execv succeeded. */
        out->pid = pid;
        out->ctl_fd = sv[1];
        return finish(res, OC_SPAWN_STAGE_OK, 0, -1);
    }

    close_keep_errno(sv[1]);
    if (got == sizeof rep && rep.err > 0 &&
        (rep.stage == OC_SPAWN_STAGE_CHILD_SETUP || rep.stage == OC_SPAWN_STAGE_EXEC)) {
        /* The child has written its report and is calling _exit. In timed mode
         * it must not be able to hold us here (stopped or kernel-blocked before
         * _exit): reap by the spawn deadline (at least 100 ms from now). */
        if (timeout_ms > 0) {
            uint64_t now = mono_ms(), dl = deadline > now + 100 ? deadline : now + 100;
            return finish_reaped(res, (enum oc_spawn_stage)rep.stage, rep.err, pid, dl, false, out);
        }
        return finish(res, (enum oc_spawn_stage)rep.stage, rep.err, reap_status(pid));
    }

    /* Unreadable pipe or a malformed / short record: the child's state is
     * unknown, so it is killed rather than left running unaccounted for. The
     * pid is still ours unless the caller lets something else reap children
     * (SIGCHLD = SIG_IGN, or a handler calling waitpid(-1)), which this API
     * does not support (see oc_spawn.h). */
    (void)kill(pid, SIGKILL);
    if (timeout_ms > 0)
        return finish_reaped(res, OC_SPAWN_STAGE_REPORT, read_err != 0 ? read_err : EIO, pid,
                             mono_ms() + OC_SPAWN_KILL_WAIT_MS, true, out);
    return finish(res, OC_SPAWN_STAGE_REPORT, read_err != 0 ? read_err : EIO, reap_status(pid));
}

int oc_spawn(const char *path, char *const argv[], struct oc_spawn_child *out,
             struct oc_spawn_result *res)
{
    return spawn_impl(path, argv, -1, out, res);
}

int oc_spawn_timed(const char *path, char *const argv[], int timeout_ms, struct oc_spawn_child *out,
                   struct oc_spawn_result *res)
{
    if (timeout_ms <= 0) {
        if (out != NULL)
            *out = (struct oc_spawn_child){.pid = -1, .ctl_fd = -1};
        return finish(res, OC_SPAWN_STAGE_ARGS, EINVAL, -1);
    }
    return spawn_impl(path, argv, timeout_ms, out, res);
}

pid_t oc_spawn_wait(pid_t pid, int *status, bool nohang)
{
    if (pid <= 0)
        return -EINVAL;   /* process groups / "any child" are not part of this API */
    int st = 0;
    pid_t r;
    do {
        r = waitpid(pid, &st, nohang ? WNOHANG : 0);
    } while (r < 0 && errno == EINTR);
    if (r < 0)
        return -errno;
    if (r > 0 && status != NULL)
        *status = st;
    return r;
}

int oc_spawn_close_ctl(struct oc_spawn_child *c)
{
    if (c == NULL || c->ctl_fd < 0)
        return 0;
    int fd = c->ctl_fd;
    c->ctl_fd = -1;
    return close(fd) == 0 ? 0 : -errno;
}

const char *oc_spawn_stage_name(enum oc_spawn_stage s)
{
    switch (s) {
    case OC_SPAWN_STAGE_OK: return "OK";
    case OC_SPAWN_STAGE_ARGS: return "ARGS";
    case OC_SPAWN_STAGE_STDIO: return "STDIO";
    case OC_SPAWN_STAGE_SOCKETPAIR: return "SOCKETPAIR";
    case OC_SPAWN_STAGE_PIPE: return "PIPE";
    case OC_SPAWN_STAGE_SIGMASK: return "SIGMASK";
    case OC_SPAWN_STAGE_FORK: return "FORK";
    case OC_SPAWN_STAGE_CHILD_SETUP: return "CHILD_SETUP";
    case OC_SPAWN_STAGE_EXEC: return "EXEC";
    case OC_SPAWN_STAGE_REPORT: return "REPORT";
    case OC_SPAWN_STAGE_TIMEOUT: return "TIMEOUT";
    }
    return "?";
}

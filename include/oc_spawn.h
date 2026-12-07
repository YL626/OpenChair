#ifndef OC_SPAWN_H
#define OC_SPAWN_H

/* oc_spawn: launch one child process with a private control channel on fd 3
 * (S4 slice 1, issue #16; DESIGN.md §1, IMPLEMENTATION_NOTES.md §4).
 *
 * STATUS: mechanism only. Nothing here decides WHAT to launch, WHEN to
 * restart, or what crosses the control channel; those are later S4 slices.
 *
 * ---- What oc_spawn does ----
 *  1. Checks that fds 0, 1 and 2 are open (else -EBADF, stage STDIO).
 *  2. socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC) for the control
 *     channel, and a CLOEXEC "exec-status" pipe.
 *  3. Blocks all signals, forks, and restores the caller's mask in the parent.
 *  4. In the child (async-signal-safe calls only):
 *       - puts its end of the socketpair on fd 3 WITHOUT FD_CLOEXEC. If that
 *         end already is fd 3 (fd collision), FD_CLOEXEC is cleared explicitly
 *         with fcntl, because dup2(3, 3) would not clear it;
 *       - clears FD_CLOEXEC on fds 0, 1 and 2 (the caller may have set it);
 *       - closes every descriptor >= 4 except the exec-status pipe
 *         (close_range(2); if that fails for any reason, e.g. ENOSYS on a
 *         kernel < 5.9, a getdents64 sweep of /proc/self/fd, repeated until a
 *         pass releases nothing, at most 8 passes). Descriptors inherited
 *         WITHOUT CLOEXEC are closed too, as are descriptors above a lowered
 *         RLIMIT_NOFILE;
 *       - resets every signal disposition to SIG_DFL and the mask to empty;
 *       - execv(path, argv). The environment is inherited; PATH is not searched.
 *     After a successful exec the child holds exactly fds {0, 1, 2, 3}.
 *  4b. (S4.6) The child sets PR_SET_PDEATHSIG(SIGTERM) (it survives exec) and
 *     exits at once if its parent already died: a dying supervisor's children
 *     get SIGTERM, a second stop path next to control EOF.
 *  5. In the parent, reads the exec-status pipe until EOF. EOF means exec
 *     succeeded (the pipe's write end was closed by exec, via CLOEXEC).
 *     A record on the pipe means a child-side step failed: the parent reaps
 *     the child (exit status 127) and returns the reported errno.
 *
 * ---- What success guarantees (and does not) ----
 * oc_spawn returns 0 when the exec-status pipe reached EOF with no failure
 * record: the child's execv() succeeded (not merely fork()), OR the child was
 * killed by a signal before it could exec or report (an external SIGKILL, the
 * OOM killer, a signal pending at the moment its mask is cleared). The second
 * case cannot be told apart here (glibc's posix_spawn has the same limit); it
 * shows up at once as a signal death in oc_spawn_wait. Success also does NOT
 * guarantee that the new program initialized, is healthy, or is still alive: a program that exits or crashes immediately
 * after exec is reported later, by oc_spawn_wait (and, in later slices, by
 * control-channel EOF and heartbeats). Startup health is a supervisor policy
 * (startup grace period, later slice), not a spawn result.
 *
 * ---- How startup failures are reported ----
 * Every failure returns a negative errno and, if `res` is non-NULL, fills it:
 *   stage    which step failed (enum oc_spawn_stage)
 *   err      the positive errno of that step
 *   status   the child's wait status if a child was created and has already
 *            been reaped by oc_spawn (stages CHILD_SETUP, EXEC, REPORT), else
 *            -1 (also -1 if the child could not be reaped; see SIGCHLD below)
 * On failure *out is {pid = -1, ctl_fd = -1}; no descriptor, child or zombie
 * is left behind, and the caller's signal mask is unchanged.
 *
 * ---- Ownership contract ----
 * On success the caller owns:
 *   out->pid     a live (or already exited, unreaped) child. The caller MUST
 *                reap it exactly once (oc_spawn_wait); oc_spawn never reaps a
 *                successfully spawned child.
 *   out->ctl_fd  the parent end of the control socketpair: SOCK_SEQPACKET,
 *                FD_CLOEXEC set, BLOCKING (the caller may set O_NONBLOCK).
 *                Release it with oc_spawn_close_ctl. Closing it is how the
 *                child observes the parent going away (control EOF).
 * Every other descriptor oc_spawn creates is closed before it returns. The
 * caller's descriptors are never closed or modified in the parent.
 *
 * ---- Preconditions and limits ----
 *  - SINGLE-THREADED callers only (the supervisor). If another thread forks
 *    while oc_spawn runs, that second child inherits the exec-status pipe's
 *    write end; if it does not exec, oc_spawn never sees EOF and blocks.
 *  - The parent blocks in oc_spawn until the child execs or fails. That is
 *    bounded by exec time unless the child is stopped from outside (SIGSTOP)
 *    or blocked in the kernel before exec; oc_spawn has no timeout. A caller
 *    that must stay responsive (the supervisor) uses oc_spawn_timed.
 *  - The parent's stdio (0/1/2) is inherited unchanged.
 *  - Nothing else in the process may reap this API's children: not SIGCHLD
 *    set to SIG_IGN (the kernel auto-reaps; oc_spawn_wait returns -ECHILD and
 *    a failure `status` is -1) and not a handler calling waitpid(-1). Either
 *    also breaks the guarantee that a pid passed to kill() is still ours.
 *
 * Linux-specific (close_range, /proc/self/fd, getdents64). Works on kernels
 * without close_range (< 5.9) through the /proc sweep. */

#include <stdbool.h>
#include <sys/types.h>

/* The child's control descriptor number. */
#define OC_SPAWN_CTL_FD 3

/* Exit status of a child whose setup or exec failed before the new program ran. */
#define OC_SPAWN_CHILD_FAIL_EXIT 127

enum oc_spawn_stage {
    OC_SPAWN_STAGE_OK = 0,
    OC_SPAWN_STAGE_ARGS,         /* NULL path / argv / argv[0], or NULL out */
    OC_SPAWN_STAGE_STDIO,        /* fd 0, 1 or 2 is not open in the caller */
    OC_SPAWN_STAGE_SOCKETPAIR,   /* control socketpair() failed */
    OC_SPAWN_STAGE_PIPE,         /* exec-status pipe2() failed */
    OC_SPAWN_STAGE_SIGMASK,      /* blocking signals around fork failed */
    OC_SPAWN_STAGE_FORK,         /* fork() failed; no child exists */
    OC_SPAWN_STAGE_CHILD_SETUP,  /* child: fd 3 placement or descriptor sweep failed */
    OC_SPAWN_STAGE_EXEC,         /* child: execv() failed (ENOENT, EACCES, ENOEXEC, ...) */
    OC_SPAWN_STAGE_REPORT,       /* parent: exec-status pipe unreadable or a short record;
                                    the child was SIGKILLed and reaped */
    OC_SPAWN_STAGE_TIMEOUT       /* oc_spawn_timed: no exec within the deadline; the child
                                    was SIGKILLed (see oc_spawn_timed for who reaps it) */
};

struct oc_spawn_child {
    pid_t pid;      /* -1 when not spawned */
    int ctl_fd;     /* parent end of the control channel; -1 when closed */
};

struct oc_spawn_result {
    enum oc_spawn_stage stage;
    int err;        /* positive errno; 0 on success */
    int status;     /* wait status of a child oc_spawn already reaped, else -1 */
};

/* Spawns `path` with `argv` (NULL-terminated; argv[0] non-NULL) as described
 * above. Returns 0 (exec succeeded) or a negative errno. `res` may be NULL. */
int oc_spawn(const char *path, char *const argv[], struct oc_spawn_child *out,
             struct oc_spawn_result *res);

/* The bounded variant (S4 slice 4): as oc_spawn, but every wait in the parent
 * is deadline-aware (CLOCK_MONOTONIC, re-evaluated after EINTR):
 *   - the exec-status pipe is waited for at most `timeout_ms` (>= 1); if exec
 *     has not happened by then the child is sent SIGKILL (stage TIMEOUT,
 *     -ETIMEDOUT);
 *   - EVERY reap of a failed child (TIMEOUT, CHILD_SETUP, EXEC, REPORT) is
 *     bounded: wait for its exit (pidfd, or a 10 ms check without pidfd) until
 *     the spawn deadline (at least 100 ms after a failure record arrives), then
 *     SIGKILL and at most OC_SPAWN_KILL_WAIT_MS more. A child that reported a
 *     failure and then stopped or blocked before _exit cannot hold the caller.
 * PID OWNERSHIP: when a child was created but its termination could not be
 * confirmed within those bounds (it is blocked in the kernel, where SIGKILL
 * takes effect only when the call returns), the call still returns its
 * failure code and stage with status -1, and EXCEPTIONALLY sets out->pid to
 * that pid (out->ctl_fd = -1). The caller then owns the pid and MUST reap it
 * later (KILL_PENDING; never replace it before waitpid confirms termination).
 * Otherwise *out is {pid = -1, ctl_fd = -1} on failure, as for oc_spawn.
 * Time spent WAITING in this call is at most timeout_ms + 100 +
 * OC_SPAWN_KILL_WAIT_MS ms. That is not an unconditional latency bound: the
 * fork, pipe and socket system calls themselves can block in the kernel
 * (memory pressure, a blocked filesystem), which no user-space deadline can
 * prevent. */
#define OC_SPAWN_KILL_WAIT_MS 1000
int oc_spawn_timed(const char *path, char *const argv[], int timeout_ms, struct oc_spawn_child *out,
                   struct oc_spawn_result *res);

/* waitpid(pid, status, nohang ? WNOHANG : 0), retried on EINTR. Returns the
 * reaped pid, 0 (nohang and the child has not changed state), or a negative
 * errno: -EINVAL for pid <= 0 (process-group and "any child" waits are not
 * part of this API), -ECHILD if pid is not an unreaped child of the caller.
 * Only termination is reported (no WUNTRACED/WCONTINUED). `status` may be
 * NULL; it is written only when a child was reaped. */
pid_t oc_spawn_wait(pid_t pid, int *status, bool nohang);

/* Closes c->ctl_fd if it is >= 0 and sets it to -1. Returns 0 or the negative
 * errno of close(). On Linux the descriptor is released even when close()
 * reports an error (including EINTR), so this is never retried. Does not
 * touch c->pid. NULL is a no-op. */
int oc_spawn_close_ctl(struct oc_spawn_child *c);

/* Short name of a stage ("FORK", "EXEC", ...), for logs. */
const char *oc_spawn_stage_name(enum oc_spawn_stage s);

#endif

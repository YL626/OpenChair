/* sup_kill_seam: a --wrap=kill seam for the supervisor's delayed-termination
 * test (S4 slice 5B). Linked ONLY into build/<tree>/openchair_killseam, never
 * into openchair.
 *
 * When the calling process is the supervisor (its own cmdline has
 * "--role supervisor") and OC_SEAM_SWALLOW_KILL_ROLE names a role, the first
 * OC_SEAM_SWALLOW_KILL_COUNT (default 1) SIGKILLs sent to a process whose
 * cmdline has "--role <that role>" are swallowed: nothing is sent and 0 is
 * returned. The target therefore outlives the kill wait exactly like a child
 * blocked in the kernel, and the supervisor must keep it as KILL_PENDING. A
 * line on stderr records every swallowed kill. Every other call is the real
 * kill(2).
 *
 * --wrap=execv (delayed replacement spawn): in a child forked by oc_spawn,
 * if OC_SEAM_EXEC_DELAY_MS is set and the exec argv has "--role
 * <OC_SEAM_EXEC_DELAY_ROLE>" and "--instance N" with N >= 
 * OC_SEAM_EXEC_DELAY_FROM_INSTANCE (default 0), the child sleeps that long
 * before the real execv. The supervisor is meanwhile blocked in
 * oc_spawn_timed waiting for the exec status, exactly as during a slow spawn. */
#define _GNU_SOURCE

#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

int __real_kill(pid_t pid, int sig);
int __wrap_kill(pid_t pid, int sig);
int __real_execv(const char *path, char *const argv[]);
int __wrap_execv(const char *path, char *const argv[]);

static unsigned g_swallowed;

/* True if /proc/<pid>/cmdline contains the argument pair `k`, `v`. */
static bool cmdline_pair(pid_t pid, const char *k, const char *v)
{
    char path[64], buf[4096];
    if (pid > 0)
        snprintf(path, sizeof path, "/proc/%d/cmdline", (int)pid);
    else
        snprintf(path, sizeof path, "/proc/self/cmdline");
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0)
        return false;
    buf[n] = '\0';
    for (ssize_t i = 0; i < n;) {
        const char *a = buf + i;
        size_t la = strlen(a);
        if (strcmp(a, k) == 0 && i + (ssize_t)la + 1 < n && strcmp(a + la + 1, v) == 0)
            return true;
        i += (ssize_t)la + 1;
    }
    return false;
}

int __wrap_kill(pid_t pid, int sig)
{
    const char *role = getenv("OC_SEAM_SWALLOW_KILL_ROLE");
    const char *cnt = getenv("OC_SEAM_SWALLOW_KILL_COUNT");
    unsigned limit = cnt != NULL ? (unsigned)atoi(cnt) : 1u;
    if (role != NULL && sig == SIGKILL && pid > 0 && g_swallowed < limit &&
        cmdline_pair(0, "--role", "supervisor") && cmdline_pair(pid, "--role", role)) {
        g_swallowed++;
        fprintf(stderr, "sup_kill_seam: swallowed SIGKILL to pid %d (role %s), %u/%u\n", (int)pid, role,
                g_swallowed, limit);
        return 0;
    }
    return __real_kill(pid, sig);
}

static const char *argv_after(char *const argv[], const char *k)
{
    for (int i = 0; argv[i] != NULL && argv[i + 1] != NULL; i++)
        if (strcmp(argv[i], k) == 0)
            return argv[i + 1];
    return NULL;
}

int __wrap_execv(const char *path, char *const argv[])
{
    const char *ms = getenv("OC_SEAM_EXEC_DELAY_MS"), *role = getenv("OC_SEAM_EXEC_DELAY_ROLE");
    const char *from = getenv("OC_SEAM_EXEC_DELAY_FROM_INSTANCE");
    const char *r = argv_after(argv, "--role"), *inst = argv_after(argv, "--instance");
    if (ms != NULL && role != NULL && r != NULL && inst != NULL && strcmp(r, role) == 0 &&
        strtoul(inst, NULL, 10) >= (from != NULL ? strtoul(from, NULL, 10) : 0)) {
        long d = atol(ms);
        struct timespec ts = {.tv_sec = d / 1000, .tv_nsec = (d % 1000) * 1000000L};
        while (nanosleep(&ts, &ts) != 0)
            ;
    }
    return __real_execv(path, argv);
}

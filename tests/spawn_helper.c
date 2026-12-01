/* spawn_helper: the program test_spawn / test_spawn_faults launch through
 * oc_spawn. It reports what it inherited across exec over fd 3 (the control
 * channel), so the test checks the child's real post-exec state rather than
 * the parent's view of it. No hardware, no sensor data.
 *
 *   spawn_helper fds        send one datagram describing fds and signal state
 *   spawn_helper echo       receive one datagram on fd 3 and send it back
 *   spawn_helper exit N     exit(N) at once
 *   spawn_helper sleep MS   sleep MS milliseconds, then exit 0
 *
 * `fds` report (text, one datagram):
 *   fds=0,1,2,3 cloexec=0000 fd3type=5 blocked=0 ignored=0
 * fds      every open descriptor in ascending order, EXCLUDING the one this
 *          program opened to enumerate /proc/self/fd
 * cloexec  one digit per listed fd: 1 if FD_CLOEXEC is set
 * fd3type  SO_TYPE of fd 3 (5 = SOCK_SEQPACKET), or -errno
 * blocked  number of signals 1..31 blocked in the mask it started with
 * ignored  number of signals 1..31 whose disposition is SIG_IGN
 *
 * Exit status: 0 ok; 2 usage; 3 fd 3 unusable; 4 enumeration failed. */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MAX_FDS 64

static int cmp_int(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    return (x > y) - (x < y);
}

static int report_fds(void)
{
    /* Signal state first: nothing below changes it. */
    sigset_t mask;
    if (sigprocmask(SIG_BLOCK, NULL, &mask) != 0)
        return 4;
    int blocked = 0, ignored = 0;
    for (int s = 1; s < 32; s++) {
        if (sigismember(&mask, s) == 1)
            blocked++;
        struct sigaction sa;
        if (sigaction(s, NULL, &sa) == 0 && sa.sa_handler == SIG_IGN)
            ignored++;
    }

    DIR *d = opendir("/proc/self/fd");
    if (d == NULL)
        return 4;
    int self = dirfd(d);
    int fds[MAX_FDS];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] < '0' || e->d_name[0] > '9')
            continue;
        int fd = atoi(e->d_name);
        if (fd == self)
            continue;               /* the enumeration descriptor is not inherited */
        if (n == MAX_FDS) {
            closedir(d);
            return 4;
        }
        fds[n++] = fd;
    }
    closedir(d);
    qsort(fds, (size_t)n, sizeof fds[0], cmp_int);

    char buf[512];
    size_t off = 0;
    int w = snprintf(buf, sizeof buf, "fds=");
    if (w < 0)
        return 4;
    off = (size_t)w;
    for (int i = 0; i < n && off < sizeof buf; i++) {
        w = snprintf(buf + off, sizeof buf - off, "%s%d", i ? "," : "", fds[i]);
        if (w < 0)
            return 4;
        off += (size_t)w;
    }
    if (off < sizeof buf) {
        w = snprintf(buf + off, sizeof buf - off, " cloexec=");
        off += w > 0 ? (size_t)w : 0;
    }
    for (int i = 0; i < n && off + 1 < sizeof buf; i++) {
        int fl = fcntl(fds[i], F_GETFD);
        buf[off++] = fl < 0 ? '?' : ((fl & FD_CLOEXEC) ? '1' : '0');
        buf[off] = '\0';
    }
    int type = 0;
    socklen_t tl = sizeof type;
    int fd3type = getsockopt(3, SOL_SOCKET, SO_TYPE, &type, &tl) == 0 ? type : -errno;
    if (off < sizeof buf) {
        w = snprintf(buf + off, sizeof buf - off, " fd3type=%d blocked=%d ignored=%d",
                     fd3type, blocked, ignored);
        off += w > 0 ? (size_t)w : 0;
    }
    if (off >= sizeof buf)
        return 4;
    if (send(3, buf, off, MSG_NOSIGNAL) != (ssize_t)off)
        return 3;
    return 0;
}

static int echo_once(void)
{
    char buf[256];
    ssize_t n;
    do {
        n = recv(3, buf, sizeof buf, 0);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return 3;
    if (send(3, buf, (size_t)n, MSG_NOSIGNAL) != n)
        return 3;
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "fds") == 0)
        return report_fds();
    if (argc == 2 && strcmp(argv[1], "echo") == 0)
        return echo_once();
    if (argc == 3 && strcmp(argv[1], "exit") == 0)
        return atoi(argv[2]);
    if (argc == 3 && strcmp(argv[1], "sleep") == 0) {
        long ms = atol(argv[2]);
        struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
        while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
        }
        return 0;
    }
    fprintf(stderr, "spawn_helper: usage: fds | echo | exit N | sleep MS\n");
    return 2;
}

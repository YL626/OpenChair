/* Tests for the control-channel transport (include/oc_ctl_chan.h), S4 slice 4A.
 *
 * Real AF_UNIX SOCK_SEQPACKET socketpairs (like the ones oc_spawn creates);
 * pass-through --wrap seams for recvmsg, ioctl and send only to inject EINTR /
 * EIO and to count system calls. Nothing here is a sensor measurement. */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "oc_ctl_chan.h"
#include "oc_sample.h"

static int failures;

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

#define SESSION 0x0123456789ABCDEFull

/* ---- seams ---- */
ssize_t __real_recvmsg(int fd, struct msghdr *mh, int flags);
int __real_ioctl(int fd, unsigned long req, ...);
ssize_t __real_send(int fd, const void *b, size_t n, int flags);

static unsigned g_recv_calls, g_recv_eintr, g_recv_eio, g_ioctl_fail;
static int g_send_flags_seen;

ssize_t __wrap_recvmsg(int fd, struct msghdr *mh, int flags)
{
    g_recv_calls++;
    if (g_recv_eintr > 0) {
        g_recv_eintr--;
        errno = EINTR;
        return -1;
    }
    if (g_recv_eio > 0) {
        g_recv_eio--;
        errno = EIO;
        return -1;
    }
    return __real_recvmsg(fd, mh, flags);
}

int __wrap_ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (g_ioctl_fail > 0) {
        g_ioctl_fail--;
        errno = EIO;
        return -1;
    }
    return __real_ioctl(fd, req, arg);
}

ssize_t __wrap_send(int fd, const void *b, size_t n, int flags)
{
    g_send_flags_seen = flags;
    return __real_send(fd, b, n, flags);
}

/* ---- helpers ---- */

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* sv[0] = supervisor end, sv[1] = child end, both raw. */
static bool pair(int sv[2])
{
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
        fprintf(stderr, "FAIL socketpair: %s\n", strerror(errno));
        failures++;
        return false;
    }
    return true;
}

static struct oc_ctl_msg hb(uint8_t role, uint32_t seq)
{
    struct oc_ctl_msg m = {.type = OC_CTL_HEARTBEAT};
    m.u.hb = (struct oc_ctl_heartbeat){.role = role, .state = OC_CTL_STATE_READY, .instance = 4,
                                       .session_id = SESSION, .hb_seq = seq, .pid = 1234,
                                       .mono_ns = 1, .rss_kib = 100};
    return m;
}

static struct oc_ctl_msg authz(void)
{
    struct oc_ctl_msg m = {.type = OC_CTL_AUTHORIZE};
    m.u.auth = (struct oc_ctl_authorize){.source = OC_SOURCE_LIGHT, .origin = OC_ORIGIN_SIMULATED,
                                         .instance = 5, .session_id = SESSION, .auth_seq = 1};
    return m;
}

static size_t enc(const struct oc_ctl_msg *m, uint8_t role, uint8_t dir, uint8_t *buf)
{
    struct oc_ctl_channel ch = {role, dir};
    size_t n = 0;
    if (oc_ctl_encode(m, &ch, buf, OC_CTL_RECV_CAP, &n) != 0) {
        fprintf(stderr, "FAIL encode helper\n");
        failures++;
        return 0;
    }
    return n;
}

static int lowest_free_fd(void)
{
    int fd = dup(0);
    if (fd >= 0)
        close(fd);
    return fd;
}

/* ---- scenarios ---- */

static void test_attach_checks(void)
{
    struct oc_ctl_chan c;
    oc_ctl_chan_init(&c);
    CHECK(c.fd == -1 && !c.open);
    int p[2];
    CHECK(pipe(p) == 0);
    CHECK(oc_ctl_chan_attach(&c, p[0], OC_CTL_ROLE_HUB, true) == -ENOTSOCK);
    CHECK(fcntl(p[0], F_GETFD) >= 0);          /* not taken on failure */
    close(p[0]);
    close(p[1]);
    int st[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, st) == 0);
    CHECK(oc_ctl_chan_attach(&c, st[0], OC_CTL_ROLE_HUB, true) == -EPROTOTYPE);
    CHECK(fcntl(st[0], F_GETFD) >= 0);
    close(st[0]);
    close(st[1]);
    int sv[2];
    if (!pair(sv))
        return;
    CHECK(oc_ctl_chan_attach(&c, sv[0], 0, true) == -EINVAL);
    CHECK(oc_ctl_chan_attach(&c, sv[0], 4, true) == -EINVAL);
    CHECK(oc_ctl_chan_attach(&c, -1, OC_CTL_ROLE_HUB, true) == -EINVAL);
    CHECK(oc_ctl_chan_attach(NULL, sv[0], OC_CTL_ROLE_HUB, true) == -EINVAL);
    /* A descriptor without CLOEXEC and blocking: attach sets both. */
    int raw = fcntl(sv[0], F_DUPFD, 10);
    CHECK(raw >= 0);
    close(sv[0]);
    CHECK(oc_ctl_chan_attach(&c, raw, OC_CTL_ROLE_HUB, true) == 0);
    CHECK(c.open && c.fd == raw);
    CHECK((fcntl(raw, F_GETFL) & O_NONBLOCK) != 0);
    CHECK((fcntl(raw, F_GETFD) & FD_CLOEXEC) != 0);
    CHECK(c.rx.dir == OC_CTL_TO_SUPERVISOR && c.tx.dir == OC_CTL_TO_CHILD);
    CHECK(c.rx.child_role == OC_CTL_ROLE_HUB);
    CHECK(oc_ctl_chan_attach(&c, sv[1], OC_CTL_ROLE_HUB, true) == -EINVAL);   /* already attached */
    oc_ctl_chan_close(&c);
    CHECK(c.fd == -1 && !c.open && fcntl(raw, F_GETFD) < 0);
    oc_ctl_chan_close(&c);                                                    /* idempotent */
    struct oc_ctl_chan k;
    oc_ctl_chan_init(&k);
    CHECK(oc_ctl_chan_attach(&k, sv[1], OC_CTL_ROLE_LIGHT, false) == 0);
    CHECK(k.rx.dir == OC_CTL_TO_CHILD && k.tx.dir == OC_CTL_TO_SUPERVISOR);
    oc_ctl_chan_close(&k);
    struct oc_ctl_msg m;
    CHECK(oc_ctl_chan_recv(&k, &m) == -ENOTCONN);
    CHECK(oc_ctl_chan_send(&k, &m) == -ENOTCONN);
}

/* Both directions, and the channel policy on each end. */
static void test_roundtrip_and_policy(void)
{
    int sv[2];
    if (!pair(sv))
        return;
    struct oc_ctl_chan sup, hub;
    oc_ctl_chan_init(&sup);
    oc_ctl_chan_init(&hub);
    CHECK(oc_ctl_chan_attach(&sup, sv[0], OC_CTL_ROLE_HUB, true) == 0);
    CHECK(oc_ctl_chan_attach(&hub, sv[1], OC_CTL_ROLE_HUB, false) == 0);
    struct oc_ctl_msg a = authz(), out;
    CHECK(oc_ctl_chan_send(&sup, &a) == 0 && sup.st.tx_msgs == 1);
    CHECK((g_send_flags_seen & MSG_NOSIGNAL) != 0 && (g_send_flags_seen & MSG_DONTWAIT) != 0);
    CHECK(oc_ctl_chan_recv(&hub, &out) == 0 && out.type == OC_CTL_AUTHORIZE &&
          out.u.auth.instance == 5 && hub.st.rx_msgs == 1);
    CHECK(oc_ctl_chan_recv(&hub, &out) == -EAGAIN);
    struct oc_ctl_msg h = hb(OC_CTL_ROLE_HUB, 0);
    CHECK(oc_ctl_chan_send(&hub, &h) == 0);
    CHECK(oc_ctl_chan_recv(&sup, &out) == 0 && out.type == OC_CTL_HEARTBEAT);
    /* The encoder refuses what this end may not send. */
    CHECK(oc_ctl_chan_send(&hub, &a) == -EPERM);          /* a child never sends AUTHORIZE */
    CHECK(oc_ctl_chan_send(&sup, &h) == -EPERM);          /* the supervisor never sends HEARTBEAT */
    struct oc_ctl_msg lh = hb(OC_CTL_ROLE_LIGHT, 0);
    CHECK(oc_ctl_chan_send(&hub, &lh) == -EPERM);         /* self-declared role must match */
    CHECK(hub.st.tx_msgs == 1 && hub.st.tx_errors == 0);
    /* A raw upward AUTHORIZE injected on the supervisor's end: consumed, -EPERM. */
    uint8_t buf[OC_CTL_RECV_CAP];
    size_t n = enc(&a, OC_CTL_ROLE_HUB, OC_CTL_TO_CHILD, buf);
    CHECK(send(sv[1], buf, n, 0) == (ssize_t)n);
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EPERM && sup.st.rx_policy == 1);
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EAGAIN && sup.open);
    oc_ctl_chan_close(&sup);
    oc_ctl_chan_close(&hub);
}

static void test_malformed_and_truncated(void)
{
    int sv[2];
    if (!pair(sv))
        return;
    struct oc_ctl_chan sup;
    oc_ctl_chan_init(&sup);
    CHECK(oc_ctl_chan_attach(&sup, sv[0], OC_CTL_ROLE_LIGHT, true) == 0);
    struct oc_ctl_msg out, h = hb(OC_CTL_ROLE_LIGHT, 3);
    uint8_t buf[OC_CTL_RECV_CAP];
    size_t n = enc(&h, OC_CTL_ROLE_LIGHT, OC_CTL_TO_SUPERVISOR, buf);
    /* garbage (good version, bad type), then a valid heartbeat: still aligned */
    uint8_t junk[28] = {OC_CTL_VERSION, 0x99, 24, 0};
    CHECK(send(sv[1], junk, sizeof junk, 0) == (ssize_t)sizeof junk);
    CHECK(send(sv[1], buf, n, 0) == (ssize_t)n);
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EBADMSG && sup.st.rx_malformed == 1);
    CHECK(oc_ctl_chan_recv(&sup, &out) == 0 && out.u.hb.hb_seq == 3);
    /* truncated: a 200-byte datagram whose first bytes are a valid heartbeat */
    uint8_t big[200];
    memset(big, 0, sizeof big);
    memcpy(big, buf, n);
    CHECK(send(sv[1], big, sizeof big, 0) == (ssize_t)sizeof big);
    CHECK(send(sv[1], buf, n, 0) == (ssize_t)n);
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EMSGSIZE && sup.st.rx_oversized == 1);
    CHECK(sup.st.rx_oversized_len == sizeof big);   /* the real length, not the buffer size */
    CHECK(oc_ctl_chan_recv(&sup, &out) == 0);               /* aligned after it */
    /* a short (framing) datagram is malformed, not oversized */
    CHECK(send(sv[1], buf, 10, 0) == 10);
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EMSGSIZE && sup.st.rx_malformed == 2 &&
          sup.st.rx_oversized == 1);
    /* zero-length datagram without close: malformed, channel still open */
    CHECK(send(sv[1], buf, 0, 0) == 0);
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EBADMSG && sup.st.rx_zero_len == 1 && sup.open &&
          !sup.eof);
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EAGAIN);
    /* a truncated datagram with a bad version: fatal, every later recv refused */
    big[0] = 0x07;
    CHECK(send(sv[1], big, sizeof big, 0) == (ssize_t)sizeof big);
    CHECK(send(sv[1], buf, n, 0) == (ssize_t)n);
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EPROTONOSUPPORT && sup.fatal);
    unsigned calls = g_recv_calls;
    CHECK(oc_ctl_chan_recv(&sup, &out) == -ENOTCONN && g_recv_calls == calls);
    CHECK(oc_ctl_chan_service(&sup, 4, NULL, NULL) == OC_CTL_CHAN_FATAL && g_recv_calls == calls);
    oc_ctl_chan_close(&sup);
    close(sv[1]);
}

/* POLLHUP with data still queued is not EOF; EOF is delivered only after the
 * queue is empty; nothing is read after EOF. */
static void test_pollhup_pending_then_eof(void)
{
    int sv[2];
    if (!pair(sv))
        return;
    struct oc_ctl_chan sup;
    oc_ctl_chan_init(&sup);
    CHECK(oc_ctl_chan_attach(&sup, sv[0], OC_CTL_ROLE_DISTANCE, true) == 0);
    struct oc_ctl_msg out, h = hb(OC_CTL_ROLE_DISTANCE, 1);
    uint8_t buf[OC_CTL_RECV_CAP];
    size_t n = enc(&h, OC_CTL_ROLE_DISTANCE, OC_CTL_TO_SUPERVISOR, buf);
    CHECK(send(sv[1], buf, 0, 0) == 0);
    CHECK(send(sv[1], buf, n, 0) == (ssize_t)n);
    close(sv[1]);
    struct pollfd p = {.fd = sv[0], .events = POLLIN};
    CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLHUP) != 0);
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EBADMSG && !sup.eof);   /* the zero-length one */
    CHECK(oc_ctl_chan_recv(&sup, &out) == 0 && out.u.hb.hb_seq == 1);
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EPIPE && sup.eof);
    unsigned calls = g_recv_calls;
    CHECK(oc_ctl_chan_recv(&sup, &out) == -ENOTCONN && g_recv_calls == calls);
    CHECK(oc_ctl_chan_service(&sup, 4, NULL, NULL) == OC_CTL_CHAN_EOF && g_recv_calls == calls);
    oc_ctl_chan_close(&sup);

    /* Clean EOF with nothing queued. */
    if (!pair(sv))
        return;
    oc_ctl_chan_init(&sup);
    CHECK(oc_ctl_chan_attach(&sup, sv[0], OC_CTL_ROLE_DISTANCE, true) == 0);
    close(sv[1]);
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EPIPE && sup.eof && sup.st.rx_malformed == 0);
    oc_ctl_chan_close(&sup);

    /* SIOCINQ failing after 0 + POLLHUP: treated as EOF. */
    if (!pair(sv))
        return;
    oc_ctl_chan_init(&sup);
    CHECK(oc_ctl_chan_attach(&sup, sv[0], OC_CTL_ROLE_DISTANCE, true) == 0);
    close(sv[1]);
    g_ioctl_fail = 1;
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EPIPE && sup.eof);
    g_ioctl_fail = 0;
    oc_ctl_chan_close(&sup);
}

/* ECONNRESET: the peer exits with our datagram unread after sending a final
 * event; the event is still delivered, then EOF. */
static void test_econnreset_drains(void)
{
    int sv[2];
    if (!pair(sv))
        return;
    struct oc_ctl_chan sup;
    oc_ctl_chan_init(&sup);
    CHECK(oc_ctl_chan_attach(&sup, sv[0], OC_CTL_ROLE_LIGHT, true) == 0);
    struct oc_ctl_msg shut = {.type = OC_CTL_SHUTDOWN};
    shut.u.shut = (struct oc_ctl_shutdown){.reason = OC_CTL_SHUT_NORMAL, .instance = 4,
                                           .session_id = SESSION, .grace_ms = 100};
    CHECK(oc_ctl_chan_send(&sup, &shut) == 0);              /* never read by the child */
    struct oc_ctl_msg ev = {.type = OC_CTL_EVENT};
    ev.u.ev = (struct oc_ctl_event){.role = OC_CTL_ROLE_LIGHT, .code = OC_CTL_EV_FATAL, .instance = 4,
                                    .session_id = SESSION, .ev_seq = 9, .arg0 = 4, .arg1 = 5};
    uint8_t buf[OC_CTL_RECV_CAP];
    size_t n = enc(&ev, OC_CTL_ROLE_LIGHT, OC_CTL_TO_SUPERVISOR, buf);
    CHECK(send(sv[1], buf, n, 0) == (ssize_t)n);
    close(sv[1]);
    struct oc_ctl_msg out;
    CHECK(oc_ctl_chan_recv(&sup, &out) == 0 && out.type == OC_CTL_EVENT && out.u.ev.ev_seq == 9);
    CHECK(sup.reset && sup.st.rx_resets == 1 && !sup.eof);
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EPIPE && sup.eof);
    /* Sending to the gone peer: an error, never SIGPIPE (the default
     * disposition would kill this test process). */
    oc_ctl_chan_close(&sup);
    if (!pair(sv))
        return;
    oc_ctl_chan_init(&sup);
    CHECK(oc_ctl_chan_attach(&sup, sv[0], OC_CTL_ROLE_LIGHT, true) == 0);
    close(sv[1]);
    int rc = oc_ctl_chan_send(&sup, &shut);
    CHECK(rc == -EPIPE || rc == -ECONNRESET);
    CHECK(sup.st.tx_errors == 1 && sup.st.tx_dropped == 0);
    oc_ctl_chan_close(&sup);
}

static unsigned g_delivered;
static void count_msg(void *ctx, const struct oc_ctl_msg *m)
{
    (void)ctx;
    if (m->type == OC_CTL_HEARTBEAT)
        g_delivered++;
}

/* Budgeted draining: MORE while datagrams remain, IDLE when empty, EOF once;
 * malformed datagrams count against the budget. */
static void test_service_budget(void)
{
    int sv[2];
    if (!pair(sv))
        return;
    struct oc_ctl_chan sup;
    oc_ctl_chan_init(&sup);
    CHECK(oc_ctl_chan_attach(&sup, sv[0], OC_CTL_ROLE_LIGHT, true) == 0);
    uint8_t buf[OC_CTL_RECV_CAP];
    for (uint32_t i = 0; i < 20; i++) {
        struct oc_ctl_msg h = hb(OC_CTL_ROLE_LIGHT, i);
        size_t n = enc(&h, OC_CTL_ROLE_LIGHT, OC_CTL_TO_SUPERVISOR, buf);
        CHECK(send(sv[1], buf, n, 0) == (ssize_t)n);
        if (i % 5 == 4)
            CHECK(send(sv[1], buf, 3, 0) == 3);           /* 4 malformed in total */
    }
    g_delivered = 0;
    CHECK(oc_ctl_chan_service(&sup, 8, count_msg, NULL) == OC_CTL_CHAN_MORE);
    CHECK(g_delivered + sup.st.rx_malformed == 8);
    /* 24 datagrams = exactly three budgets: the third call cannot know the
     * queue is empty (MORE); the fourth finds it empty (IDLE). */
    CHECK(oc_ctl_chan_service(&sup, 8, count_msg, NULL) == OC_CTL_CHAN_MORE);
    CHECK(oc_ctl_chan_service(&sup, 8, count_msg, NULL) == OC_CTL_CHAN_MORE);
    CHECK(g_delivered == 20 && sup.st.rx_malformed == 4);
    CHECK(oc_ctl_chan_service(&sup, 8, count_msg, NULL) == OC_CTL_CHAN_IDLE);
    CHECK(oc_ctl_chan_service(&sup, 8, count_msg, NULL) == OC_CTL_CHAN_IDLE);
    CHECK(oc_ctl_chan_service(&sup, 0, count_msg, NULL) == -EINVAL);
    /* Close with data queued: everything, then EOF. No busy loop: once EOF is
     * reported, no further recvmsg is issued. */
    struct oc_ctl_msg h = hb(OC_CTL_ROLE_LIGHT, 99);
    size_t n = enc(&h, OC_CTL_ROLE_LIGHT, OC_CTL_TO_SUPERVISOR, buf);
    CHECK(send(sv[1], buf, n, 0) == (ssize_t)n);
    close(sv[1]);
    g_delivered = 0;
    CHECK(oc_ctl_chan_service(&sup, 8, count_msg, NULL) == OC_CTL_CHAN_EOF && g_delivered == 1);
    unsigned calls = g_recv_calls;
    for (int i = 0; i < 100; i++)
        CHECK(oc_ctl_chan_service(&sup, 8, count_msg, NULL) == OC_CTL_CHAN_EOF);
    CHECK(g_recv_calls == calls);
    oc_ctl_chan_close(&sup);
}

/* Backpressure: a full buffer drops (counted), never blocks. */
static void test_send_backpressure(void)
{
    int sv[2];
    if (!pair(sv))
        return;
    struct oc_ctl_chan kid;
    oc_ctl_chan_init(&kid);
    CHECK(oc_ctl_chan_attach(&kid, sv[1], OC_CTL_ROLE_LIGHT, false) == 0);
    uint64_t t0 = mono_ms();
    int rc = 0;
    uint32_t sent = 0;
    for (uint32_t i = 0; i < 100000 && rc == 0; i++) {
        struct oc_ctl_msg h = hb(OC_CTL_ROLE_LIGHT, i);
        rc = oc_ctl_chan_send(&kid, &h);
        if (rc == 0)
            sent++;
    }
    CHECK(rc == -EAGAIN && kid.st.tx_dropped == 1 && kid.st.tx_msgs == sent && sent > 0);
    struct oc_ctl_msg h = hb(OC_CTL_ROLE_LIGHT, 0);
    CHECK(oc_ctl_chan_send(&kid, &h) == -EAGAIN && kid.st.tx_dropped == 2);
    CHECK(mono_ms() - t0 < 5000);                        /* never blocked */
    fprintf(stderr, "  %u heartbeats queued before -EAGAIN\n", sent);
    oc_ctl_chan_close(&kid);
    close(sv[0]);
}

static void test_recv_errors(void)
{
    int sv[2];
    if (!pair(sv))
        return;
    struct oc_ctl_chan sup;
    oc_ctl_chan_init(&sup);
    CHECK(oc_ctl_chan_attach(&sup, sv[0], OC_CTL_ROLE_LIGHT, true) == 0);
    uint8_t buf[OC_CTL_RECV_CAP];
    struct oc_ctl_msg out, h = hb(OC_CTL_ROLE_LIGHT, 2);
    size_t n = enc(&h, OC_CTL_ROLE_LIGHT, OC_CTL_TO_SUPERVISOR, buf);
    CHECK(send(sv[1], buf, n, 0) == (ssize_t)n);
    g_recv_eintr = 2;                                    /* retried */
    CHECK(oc_ctl_chan_recv(&sup, &out) == 0);
    g_recv_eio = 1;                                      /* returned */
    CHECK(oc_ctl_chan_recv(&sup, &out) == -EIO && sup.open && !sup.eof);
    CHECK(oc_ctl_chan_service(&sup, 4, NULL, NULL) == OC_CTL_CHAN_IDLE);
    g_recv_eio = 1;
    CHECK(oc_ctl_chan_service(&sup, 4, NULL, NULL) == -EIO);
    CHECK(oc_ctl_chan_recv(NULL, &out) == -EINVAL);
    CHECK(oc_ctl_chan_recv(&sup, NULL) == -EINVAL);
    CHECK(oc_ctl_chan_send(&sup, NULL) == -EINVAL);
    oc_ctl_chan_close(&sup);
    close(sv[1]);
}

/* No ancillary buffer: a passed descriptor is never installed. */
static void test_no_descriptor_passing(void)
{
    int sv[2];
    if (!pair(sv))
        return;
    struct oc_ctl_chan sup;
    oc_ctl_chan_init(&sup);
    CHECK(oc_ctl_chan_attach(&sup, sv[0], OC_CTL_ROLE_LIGHT, true) == 0);
    int before = lowest_free_fd();
    uint8_t buf[OC_CTL_RECV_CAP];
    struct oc_ctl_msg out, h = hb(OC_CTL_ROLE_LIGHT, 2);
    size_t n = enc(&h, OC_CTL_ROLE_LIGHT, OC_CTL_TO_SUPERVISOR, buf);
    int pass = dup(1);
    union {
        struct cmsghdr h;
        char b[CMSG_SPACE(sizeof(int))];
    } cm;
    memset(&cm, 0, sizeof cm);
    struct iovec iov = {.iov_base = buf, .iov_len = n};
    struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = cm.b,
                        .msg_controllen = sizeof cm.b};
    struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &pass, sizeof pass);
    CHECK(sendmsg(sv[1], &mh, 0) == (ssize_t)n);
    close(pass);
    CHECK(oc_ctl_chan_recv(&sup, &out) == 0);
    CHECK(lowest_free_fd() == before);
    oc_ctl_chan_close(&sup);
    close(sv[1]);
}

int main(void)
{
    signal(SIGPIPE, SIG_DFL);   /* a missing MSG_NOSIGNAL would kill the test */
    RUN(test_attach_checks);
    RUN(test_roundtrip_and_policy);
    RUN(test_malformed_and_truncated);
    RUN(test_pollhup_pending_then_eof);
    RUN(test_econnreset_drains);
    RUN(test_service_budget);
    RUN(test_send_backpressure);
    RUN(test_recv_errors);
    RUN(test_no_descriptor_passing);
    if (failures != 0) {
        fprintf(stderr, "test_ctl_chan: %d check(s) failed\n", failures);
        return 1;
    }
    printf("test_ctl_chan: all passed\n");
    return 0;
}

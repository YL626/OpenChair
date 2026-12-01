#define _GNU_SOURCE   /* SIOCINQ via linux/sockios.h is fine; poll/recvmsg flags */

#include "oc_ctl_chan.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <linux/sockios.h>   /* SIOCINQ */

void oc_ctl_chan_init(struct oc_ctl_chan *c)
{
    if (c != NULL)
        *c = (struct oc_ctl_chan){.fd = -1};
}

static bool role_ok(uint8_t r)
{
    return r == OC_CTL_ROLE_HUB || r == OC_CTL_ROLE_LIGHT || r == OC_CTL_ROLE_DISTANCE;
}

int oc_ctl_chan_attach(struct oc_ctl_chan *c, int fd, uint8_t child_role, bool supervisor_end)
{
    if (c == NULL || fd < 0 || !role_ok(child_role) || c->open)
        return -EINVAL;
    int type = 0, domain = 0;
    socklen_t len = sizeof type;
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) != 0)
        return errno == ENOTSOCK ? -ENOTSOCK : -errno;
    len = sizeof domain;
    if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) != 0)
        return -errno;
    if (type != SOCK_SEQPACKET || domain != AF_UNIX)
        return -EPROTOTYPE;
    int fl = fcntl(fd, F_GETFL);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) != 0)
        return -errno;
    int fdfl = fcntl(fd, F_GETFD);
    if (fdfl < 0 || fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC) != 0)
        return -errno;
    oc_ctl_chan_init(c);
    c->fd = fd;
    c->open = true;
    c->rx.child_role = child_role;
    c->tx.child_role = child_role;
    c->rx.dir = supervisor_end ? OC_CTL_TO_SUPERVISOR : OC_CTL_TO_CHILD;
    c->tx.dir = supervisor_end ? OC_CTL_TO_CHILD : OC_CTL_TO_SUPERVISOR;
    return 0;
}

/* recvmsg returned 0: EOF only if the peer hung up AND nothing is queued. */
static bool at_eof(int fd)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};
    int pr;
    do {
        pr = poll(&p, 1, 0);
    } while (pr < 0 && errno == EINTR);
    if (pr <= 0 || (p.revents & (POLLHUP | POLLERR)) == 0)
        return false;                       /* peer still there: a zero-length datagram */
    int inq = 0;
    if (ioctl(fd, SIOCINQ, &inq) != 0)
        return true;                        /* cannot tell; the peer is gone either way */
    return inq == 0;
}

int oc_ctl_chan_recv(struct oc_ctl_chan *c, struct oc_ctl_msg *out)
{
    if (c == NULL || out == NULL)
        return -EINVAL;
    if (!c->open || c->eof || c->fatal)
        return -ENOTCONN;

    uint8_t buf[OC_CTL_RECV_CAP];
    bool reset_retried = false;
    for (;;) {
        struct iovec iov = {.iov_base = buf, .iov_len = sizeof buf};
        struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1};   /* no ancillary buffer */
        ssize_t n = recvmsg(c->fd, &mh, MSG_DONTWAIT | MSG_TRUNC);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return -EAGAIN;
            if (errno == ECONNRESET && !reset_retried) {
                /* The peer exited with our data unread; its own datagrams may
                 * still be queued. The error is cleared by this report. */
                c->reset = true;
                c->st.rx_resets++;
                reset_retried = true;
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            if (at_eof(c->fd)) {
                c->eof = true;
                return -EPIPE;
            }
            c->st.rx_zero_len++;
            c->st.rx_malformed++;
            return -EBADMSG;
        }
        const bool truncated = (size_t)n > sizeof buf || (mh.msg_flags & MSG_TRUNC) != 0;
        struct oc_ctl_msg m;
        int rc = oc_ctl_decode_received(buf, sizeof buf, (size_t)n, mh.msg_flags, &c->rx, &m);
        switch (rc) {
        case 0:
            c->st.rx_msgs++;
            *out = m;
            return 0;
        case -EPROTONOSUPPORT:
            c->fatal = true;
            return rc;
        case -EPERM:
            c->st.rx_policy++;
            return rc;
        case -EMSGSIZE:
            if (truncated) {
                c->st.rx_oversized++;
                c->st.rx_oversized_len = (uint64_t)n;
            }
            else
                c->st.rx_malformed++;
            return rc;
        default:                            /* -EBADMSG (or -EINVAL, which cannot happen here) */
            c->st.rx_malformed++;
            return -EBADMSG;
        }
    }
}

int oc_ctl_chan_service(struct oc_ctl_chan *c, unsigned budget,
                        void (*on_msg)(void *ctx, const struct oc_ctl_msg *m), void *ctx)
{
    if (c == NULL || budget == 0)
        return -EINVAL;
    if (c->fatal)
        return OC_CTL_CHAN_FATAL;
    if (c->eof)
        return OC_CTL_CHAN_EOF;
    if (!c->open)
        return -ENOTCONN;
    for (unsigned i = 0; i < budget; i++) {
        struct oc_ctl_msg m;
        int rc = oc_ctl_chan_recv(c, &m);
        if (rc == 0) {
            if (on_msg != NULL)
                on_msg(ctx, &m);
            continue;
        }
        if (rc == -EAGAIN)
            return OC_CTL_CHAN_IDLE;
        if (rc == -EPIPE)
            return OC_CTL_CHAN_EOF;
        if (rc == -EPROTONOSUPPORT)
            return OC_CTL_CHAN_FATAL;
        if (rc == -EMSGSIZE || rc == -EBADMSG || rc == -EPERM)
            continue;                       /* consumed and counted; it used budget */
        return rc;                          /* transport failure */
    }
    return OC_CTL_CHAN_MORE;
}

int oc_ctl_chan_send(struct oc_ctl_chan *c, const struct oc_ctl_msg *m)
{
    if (c == NULL || m == NULL)
        return -EINVAL;
    if (!c->open)
        return -ENOTCONN;
    uint8_t buf[OC_CTL_MAX_MSG];
    size_t n = 0;
    int rc = oc_ctl_encode(m, &c->tx, buf, sizeof buf, &n);
    if (rc != 0)
        return rc;                          /* refused: nothing sent, nothing counted */
    ssize_t w;
    do {
        w = send(c->fd, buf, n, MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (w < 0 && errno == EINTR);
    if (w < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            c->st.tx_dropped++;
            return -EAGAIN;
        }
        int e = errno;
        c->st.tx_errors++;
        return -e;
    }
    if ((size_t)w != n) {                   /* SOCK_SEQPACKET sends whole datagrams */
        c->st.tx_errors++;
        return -EIO;
    }
    c->st.tx_msgs++;
    return 0;
}

void oc_ctl_chan_close(struct oc_ctl_chan *c)
{
    if (c == NULL || c->fd < 0)
        return;
    (void)close(c->fd);                     /* released even on EINTR (Linux); never retried */
    c->fd = -1;
    c->open = false;
}

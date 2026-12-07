#ifndef OC_CTL_CHAN_H
#define OC_CTL_CHAN_H

/* oc_ctl_chan: nonblocking transport for ONE supervisor <-> child control
 * channel (S4 slice 4A, issue #16). It owns one AF_UNIX SOCK_SEQPACKET
 * descriptor (the supervisor's end from oc_spawn, or a child's fd 3) and moves
 * oc_ctl_msg messages over it. Wire format and message meaning: oc_ctl_msg.h.
 *
 * ---- Receive rule (the oc_ctl_msg.h integration rule, implemented here) ----
 * recvmsg(MSG_DONTWAIT | MSG_TRUNC) into an OC_CTL_RECV_CAP buffer with no
 * ancillary buffer (no descriptor can be received), decoded by
 * oc_ctl_decode_received (a truncated datagram is never decoded, a bad version
 * is fatal at any size). Outcomes of oc_ctl_chan_recv:
 *   0                 one message in *out (identity NOT checked: the caller
 *                     owns the session/instance/pid expectations)
 *   -EAGAIN           nothing queued now
 *   -EMSGSIZE         an oversized/truncated or wrongly framed datagram was
 *                     consumed and counted; the channel stays aligned
 *   -EBADMSG          a malformed datagram (including a zero-length one) was
 *                     consumed and counted
 *   -EPERM            a well-formed message not allowed on this channel
 *                     (direction, role) was consumed and counted
 *   -EPROTONOSUPPORT  wrong protocol version: CONNECTION-FATAL; the channel
 *                     is marked fatal and every later recv is -ENOTCONN
 *   -EPIPE            end of file: the peer closed AND nothing is queued
 *                     (recvmsg 0, POLLHUP/POLLERR, SIOCINQ == 0). Datagrams
 *                     the peer sent before closing are always delivered first.
 *                     Later recvs are -ENOTCONN.
 *   -ENOTCONN         not attached, or already at EOF / fatal
 *   other -errno      the transport failed (e.g. -EIO); the caller decides
 * ECONNRESET is NOT EOF: the peer exited with data from us unread. It is
 * recorded (reset = true, stats.rx_resets) and the read is retried at once,
 * because the datagrams the peer sent before exiting are still queued. A
 * second consecutive ECONNRESET is returned as -ECONNRESET. If SIOCINQ itself
 * fails after a 0 with POLLHUP, the channel is treated as at EOF (the peer is
 * gone either way).
 *
 * ---- Draining without busy loops ----
 * oc_ctl_chan_service reads at most `budget` datagrams (every datagram counts,
 * malformed ones too, so a flooding peer cannot starve the caller's other
 * work) and returns IDLE (queue empty), MORE (budget used up; the descriptor
 * stays readable, so a level-triggered poll wakes again), EOF or FATAL. After
 * EOF or FATAL the caller must stop polling the descriptor and close the
 * channel (POLLHUP stays raised forever, which would otherwise spin a poll
 * loop); every later call returns at once without a system call.
 *
 * ---- Sending and backpressure ----
 * oc_ctl_chan_send encodes (refusing anything the decoder would reject) and
 * sends with MSG_DONTWAIT | MSG_NOSIGNAL (never SIGPIPE, never blocks). A full
 * socket buffer gives -EAGAIN: the message is DROPPED and counted
 * (stats.tx_dropped); nothing is queued in user space. What a drop means is
 * the caller's policy (oc_ctl_msg.h "Delivery": a child still consumes the
 * hb_seq/ev_seq number so the receiver sees a gap; the supervisor re-sends an
 * unacknowledged AUTHORIZE). A gone peer gives -EPIPE or -ECONNRESET
 * (stats.tx_errors); the receive side still drains what the peer sent.
 *
 * ---- Ownership ----
 * oc_ctl_chan_attach takes ownership of fd only when it returns 0 (it then
 * sets O_NONBLOCK on the open file description and FD_CLOEXEC on the fd); on
 * failure the caller still owns fd. oc_ctl_chan_close closes it exactly once
 * (idempotent). The struct holds no other resources; counters survive close.
 * Single-threaded use only. */

#include <stdbool.h>
#include <stdint.h>

#include "oc_ctl_msg.h"

struct oc_ctl_chan_stats {
    uint64_t rx_msgs;          /* messages delivered */
    uint64_t rx_malformed;     /* -EBADMSG and wrongly framed -EMSGSIZE (incl. zero-length) */
    uint64_t rx_oversized;     /* truncated datagrams (consumed whole, never decoded) */
    uint64_t rx_oversized_len; /* REAL length of the most recent one (MSG_TRUNC), for logs */
    uint64_t rx_zero_len;      /* zero-length datagrams (also in rx_malformed) */
    uint64_t rx_policy;        /* -EPERM: direction / role violations */
    uint64_t rx_resets;        /* ECONNRESET observed */
    uint64_t tx_msgs;          /* datagrams accepted by the kernel */
    uint64_t tx_dropped;       /* -EAGAIN: buffer full, message dropped */
    uint64_t tx_errors;        /* any other send failure */
};

struct oc_ctl_chan {
    int fd;                    /* -1 when not attached */
    bool open;                 /* attached and not closed */
    bool eof;                  /* -EPIPE was returned */
    bool fatal;                /* -EPROTONOSUPPORT was returned */
    bool reset;                /* an ECONNRESET was observed */
    struct oc_ctl_channel rx;  /* channel context for decoding what we receive */
    struct oc_ctl_channel tx;  /* ... and for encoding what we send */
    struct oc_ctl_chan_stats st;
};

enum oc_ctl_chan_status {
    OC_CTL_CHAN_IDLE = 0,      /* nothing more queued */
    OC_CTL_CHAN_MORE = 1,      /* budget exhausted; more may be queued */
    OC_CTL_CHAN_EOF = 2,       /* peer closed and everything was read */
    OC_CTL_CHAN_FATAL = 3      /* protocol version error */
};

/* Sets c to the detached state (fd -1, counters 0). */
void oc_ctl_chan_init(struct oc_ctl_chan *c);

/* Attaches fd (AF_UNIX SOCK_SEQPACKET) for the channel of a child with
 * `child_role` (enum oc_ctl_role). supervisor_end: true on the supervisor's
 * side (receives TO_SUPERVISOR, sends TO_CHILD), false on the child's fd 3.
 * Errors (fd not taken): -EINVAL (NULL, fd < 0, bad role, already attached),
 * -ENOTSOCK (not a socket), -EPROTOTYPE (not AF_UNIX SOCK_SEQPACKET),
 * -errno from fcntl/getsockopt. */
int oc_ctl_chan_attach(struct oc_ctl_chan *c, int fd, uint8_t child_role, bool supervisor_end);

/* One receive step; see the header comment for the outcomes. */
int oc_ctl_chan_recv(struct oc_ctl_chan *c, struct oc_ctl_msg *out);

/* Reads at most `budget` (>= 1) datagrams, calling on_msg for each delivered
 * message (on_msg may be NULL). Returns enum oc_ctl_chan_status, or a negative
 * errno for a transport failure / bad arguments (-EINVAL) / -ENOTCONN. */
int oc_ctl_chan_service(struct oc_ctl_chan *c, unsigned budget,
                        void (*on_msg)(void *ctx, const struct oc_ctl_msg *m), void *ctx);

/* Encodes and sends one message (nonblocking, no SIGPIPE). 0, -EAGAIN
 * (dropped), -EPIPE / -ECONNRESET (peer gone), -EINVAL / -EPERM (refused by
 * the encoder; nothing sent), -ENOTCONN (not attached), other -errno. */
int oc_ctl_chan_send(struct oc_ctl_chan *c, const struct oc_ctl_msg *m);

/* Closes the descriptor once; idempotent; keeps the counters. */
void oc_ctl_chan_close(struct oc_ctl_chan *c);

#endif

#ifndef OC_ROLE_CTL_H
#define OC_ROLE_CTL_H

/* oc_role_ctl: the CHILD side of the supervisor control channel, shared by the
 * hub and reader processes when they run with --supervised (S4 slice 4B).
 *
 * The supervisor spawns every child with its end of a SOCK_SEQPACKET
 * socketpair on fd 3 (oc_spawn). With --supervised a role:
 *   - attaches fd 3 (oc_ctl_chan; it must be an AF_UNIX SOCK_SEQPACKET socket,
 *     otherwise the role exits 3 before doing anything else);
 *   - sends a HEARTBEAT every --heartbeat-ms (default 1000) from its first
 *     loop iteration, with its state, RSS (from /proc/self/statm, opened once)
 *     and role counters (oc_ctl_msg.h);
 *   - sends EVENTs as they happen;
 *   - reads supervisor messages: SHUTDOWN for its own (session, instance)
 *     makes it stop like SIGTERM (grace handling is slice 6); AUTHORIZE is
 *     handed to the hub's handler; anything with the wrong identity is ignored
 *     and counted;
 *   - stops when the control channel reaches EOF (the supervisor closed it or
 *     died) after reading everything queued: children never outlive their
 *     supervisor's control channel. A protocol version error is fatal (FATAL
 *     event best effort, exit 4).
 * Without --supervised nothing here is used and the manual roles behave as
 * before.
 *
 * ---- Delivery and backpressure (oc_ctl_msg.h "Delivery") ----
 * Sends never block. A HEARTBEAT or EVENT that finds the socket full is
 * dropped and counted, but its hb_seq / ev_seq number is consumed, so the
 * supervisor sees the gap. Level state (child state, hub status bits) is
 * repeated in every heartbeat, so it is never lost for longer than one
 * period; the slice-4 supervisor records it (HB_SUMMARY, child state) but does
 * not yet derive pipeline state from the hub's bits (slice 5). Nothing is
 * queued in user space.
 *
 * Ownership: oc_role_ctl_open takes fd 3 (on success) and opens
 * /proc/self/statm; oc_role_ctl_close releases both. Single-threaded. */

#include <stdbool.h>
#include <stdint.h>

#include "oc_ctl_chan.h"
#include "oc_role.h"

#define OC_ROLE_CTL_FD 3
#define OC_ROLE_CTL_HB_DEFAULT_MS 1000u
#define OC_ROLE_CTL_BUDGET 8u          /* datagrams read per wake-up */

enum oc_role_ctl_stop {
    OC_ROLE_CTL_RUN = 0,
    OC_ROLE_CTL_STOP_EOF,              /* the supervisor closed the channel */
    OC_ROLE_CTL_STOP_SHUTDOWN,         /* SHUTDOWN for this instance */
    OC_ROLE_CTL_STOP_FATAL             /* version error or transport failure */
};

struct oc_role_ctl_stats {
    uint64_t hb_sent, hb_dropped, hb_failed;
    uint64_t ev_sent, ev_dropped, ev_failed;
    uint64_t rx_ignored;               /* identity mismatch or not for this role */
    uint64_t rx_authorize;
};

struct oc_role_ctl {
    bool enabled;
    struct oc_ctl_chan ch;
    uint8_t role;                      /* enum oc_ctl_role */
    uint64_t session_id;
    uint32_t instance;
    uint32_t pid;
    uint32_t hb_seq, ev_seq;           /* next numbers to use */
    uint64_t period_ns;
    uint64_t next_hb_ns;
    int statm_fd;
    long page_kib;
    enum oc_role_ctl_stop stop;
    struct oc_role_ctl_stats st;
};

/* Handler for supervisor messages other than SHUTDOWN (the hub's AUTHORIZE).
 * Called only for messages that passed decode and the session check. */
typedef void (*oc_role_ctl_msg_fn)(void *ctx, const struct oc_ctl_msg *m);

/* Disabled state (enabled = false, fds -1). */
void oc_role_ctl_init(struct oc_role_ctl *c);

/* With o->supervised: attaches fd 3 for o->role, opens /proc/self/statm and
 * schedules the first heartbeat at now_ns. 0 or a negative errno (fd 3 is not
 * a control socket: -ENOTSOCK / -EPROTOTYPE / -EBADF). Without it: 0, disabled. */
int oc_role_ctl_open(struct oc_role_ctl *c, const struct oc_role_opts *o, uint64_t now_ns);

/* Descriptor to poll for POLLIN, or -1 (disabled or channel finished). */
int oc_role_ctl_fd(const struct oc_role_ctl *c);

/* Absolute time of the next heartbeat, UINT64_MAX if disabled. */
uint64_t oc_role_ctl_next_ns(const struct oc_role_ctl *c);

/* Sends a heartbeat if one is due at now_ns (and schedules the next one,
 * skipping missed periods without bursts). c5 = the five role counters. */
void oc_role_ctl_tick(struct oc_role_ctl *c, uint64_t now_ns, uint8_t state, const uint64_t c5[5]);

/* Sends a heartbeat now regardless of the schedule (e.g. STOPPING at exit). */
void oc_role_ctl_heartbeat_now(struct oc_role_ctl *c, uint64_t now_ns, uint8_t state,
                               const uint64_t c5[5]);

/* Sends one EVENT. ev_seq is consumed even if the send fails. Returns the
 * send result (0, -EAGAIN dropped, other -errno); no-op 0 when disabled. */
int oc_role_ctl_event(struct oc_role_ctl *c, uint64_t now_ns, uint16_t code, uint8_t flags,
                      uint64_t arg0, uint64_t arg1);

/* Reads what the supervisor sent (bounded by OC_ROLE_CTL_BUDGET) and updates
 * c->stop. Returns c->stop. */
enum oc_role_ctl_stop oc_role_ctl_service(struct oc_role_ctl *c, oc_role_ctl_msg_fn fn, void *ctx);

/* Sends a reply (the hub's AUTHORIZE_ACK). 0 or the send error. */
int oc_role_ctl_send(struct oc_role_ctl *c, const struct oc_ctl_msg *m);

/* Closes fd 3 and the statm descriptor; idempotent. */
void oc_role_ctl_close(struct oc_role_ctl *c);

const char *oc_role_ctl_stop_name(enum oc_role_ctl_stop s);

#endif

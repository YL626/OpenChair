#ifndef OC_CTL_MSG_H
#define OC_CTL_MSG_H

/* oc_ctl_msg: codec for the supervisor <-> child CONTROL channel (S4 slice 3,
 * issue #16; DESIGN.md §1 "(E) control socket (fd 3)", IMPLEMENTATION_NOTES.md
 * §4 and §9f).
 *
 * The control channel is the SOCK_SEQPACKET socketpair oc_spawn gives every
 * child on fd 3. It is separate from the sensor-data plane (readers -> hub,
 * oc_ipc / oc_ipc_msg), which this module does not touch.
 *
 * STATUS: codec only. No supervisor, child loop, transport or restart policy
 * uses it yet (slice 4). [REVIEW] byte layouts.
 *
 * ---- Conventions (shared with oc_ipc_msg / oc_sample) ----
 * Pure functions: no I/O, no allocation, no globals. Every field is encoded
 * with explicit little-endian shifts at a fixed offset; no C struct is ever
 * copied to or from the wire. Every datagram is the 4-byte envelope
 *     0 u8 version (OC_CTL_VERSION)  1 u8 type  2 u16 payload_len (LE)
 * followed by exactly payload_len bytes; each type has exactly ONE legal
 * payload length; every reserved byte must be 0. Control types live in their
 * own range (0x41..0x45) and the control protocol has its own version, so a
 * data-plane datagram (types 1..5) sent on a control channel is rejected and
 * the two protocols can be versioned independently.
 *
 * ---- Messages (direction, allowed child roles) ----
 *   HEARTBEAT      0x41  child -> supervisor  hub, light, distance  payload 80  datagram 84
 *   EVENT          0x42  child -> supervisor  hub, light, distance  payload 48  datagram 52
 *   AUTHORIZE      0x43  supervisor -> child  hub only              payload 24  datagram 28
 *   AUTHORIZE_ACK  0x44  child -> supervisor  hub only              payload 24  datagram 28
 *   SHUTDOWN       0x45  supervisor -> child  hub, light, distance  payload 24  datagram 28
 * The largest datagram is 84 bytes (OC_CTL_MAX_MSG).
 *
 * HEARTBEAT payload (offset: field)
 *    0 u8 role  1 u8 state  2..3 reserved  4 u32 instance  8 u64 session_id
 *   16 u32 hb_seq  20 u32 pid  24 u64 mono_ns  32 u32 rss_kib  36..39 reserved
 *   40 u64 c0  48 u64 c1  56 u64 c2  64 u64 c3  72 u64 c4
 * Sent by every child at 1 Hz [TARGET] from its first loop iteration. hb_seq
 * counts heartbeats of this instance from 0 (a gap = heartbeats lost; a repeat
 * = duplicate). pid is the sender's getpid() (1..INT32_MAX); it is
 * INFORMATIONAL: the supervisor compares it with the pid oc_spawn returned
 * (oc_ctl_identity_check) and never sends a signal to a pid taken from a
 * message. mono_ns is the child's CLOCK_MONOTONIC at send (system-wide, so the
 * supervisor can compare it with its own clock). rss_kib is the child's
 * resident set (from /proc/self/statm). state is the child's OWN view:
 * STARTING (initializing, not yet able to do its job), READY, DEGRADED (running
 * but impaired, e.g. a sensor failing or a source down), STOPPING. Only READY
 * or DEGRADED is evidence that the child is actually working: a successful
 * spawn is NOT readiness. Counters (cumulative counts never reset within an
 * instance; c4 of the hub is a level, not a count):
 *   light/distance: c0 samples attempted, c1 sent, c2 not sent (no connection
 *                   + backpressure + send failure), c3 non-OK samples,
 *                   c4 overruns (ticks skipped because the loop was late).
 *                   Rules: c1 + c2 <= c0, c3 <= c0.
 *   hub:            c0 samples accepted from LIGHT, c1 samples accepted from
 *                   DISTANCE (over every reader instance), c2 samples lost
 *                   (sequence gaps, both sources, summed over instances),
 *                   c3 datagrams rejected (malformed, oversized, wrong type
 *                   for the state), c4 status bits: OC_CTL_HUB_LIGHT_ACTIVE (1),
 *                   OC_CTL_HUB_DISTANCE_ACTIVE (2), OC_CTL_HUB_STORE_FAILED (4:
 *                   this hub instance saw a storage failure: the requested store
 *                   failed to open, the store entered FAILED, or the bounded
 *                   capture's close, verification reopen or read-back
 *                   integrity check failed; sticky for the
 *                   instance), OC_CTL_HUB_STORE_OK (8, S4.5D, approved by Kacper
 *                   in the PR #50 review: this hub instance opened and recovered
 *                   the store, it is STILL OPEN, and it has not failed; cleared
 *                   when the bounded capture closes the store, so after a clean
 *                   capture neither storage bit is set and the supervisor
 *                   reports storage unknown). STORE_OK is a HEALTH indication,
 *                   NOT a durability guarantee: per-record durability is only
 *                   what the capture result reports (durable / uncertain),
 *                   OC_CTL_HUB_LIGHT_VALID (16) / OC_CTL_HUB_DISTANCE_VALID
 *                   (32) (S4.5D [REVIEW]: the latest sample the hub accepted
 *                   for that source on its current connection had status OK,
 *                   passed the hub's origin and age checks, and arrived within
 *                   OC_HUB_ROLE_VALID_FRESH_NS). VALID means "a fresh OK
 *                   measurement", NOT "the sensor hardware is healthy": a
 *                   VL6180X reporting no target / out of range (OC_ST_RANGE_ERR)
 *                   is not VALID even though the device works (PR #50 review
 *                   R2; the hardware-health classifier is Kacper's oc_distance
 *                   work, a required consolidation task); every other bit 0. Rule:
 *                   c4 <= 63, and STORE_FAILED and STORE_OK are never both set.
 *                   COMPATIBILITY: a decoder built before S4.5D rejects c4 > 7,
 *                   so it would treat every newer hub heartbeat as malformed
 *                   (the hub would be judged hung). This is acceptable only
 *                   because every role in a session is the same executable;
 *                   separately built or upgraded components need a protocol
 *                   version bump (OC_CTL_VERSION) first. Byte layouts and the
 *                   hub status bits were approved by Kacper in the PR #50
 *                   review on that basis: every role in a session is the same
 *                   executable, so no mixed-version peers exist.
 * c3 counts what the hub's receiver discarded (oc_hub_stats malformed +
 * oversized + violations, including connections that never sent HELLO); it
 * does NOT include samples refused for a duplicate or regressed seq or an
 * identity mismatch (those stay in the hub's per-source evidence).
 * The per-source accepted counts let the supervisor see a source deliver (or
 * stop delivering) samples; the status bits repeat level state every second,
 * so a lost EVENT is corrected within one heartbeat period.
 *
 * EVENT payload
 *    0 u8 role  1 u8 flags  2 u16 code  4 u32 instance  8 u64 session_id
 *   16 u32 ev_seq  20..23 reserved  24 u64 mono_ns  32 u64 arg0  40 u64 arg1
 * Discrete events the child detected, relayed by the supervisor to its
 * fallback log when the hub/store cannot record them. ev_seq counts events of
 * this instance from 0. flags: bit 0 OC_CTL_EVF_INJECTED (the event results
 * from a fault the child injected deliberately; DESIGN.md §4 "injected=true"),
 * every other bit 0. Codes, allowed roles and argument rules (an unused
 * argument or bit must be 0; "src | x << 8" packs a source in bits 0..7 and x
 * in bits 8..15 with bits 16..63 zero):
 *   READY          1  any       first time the child can do its job; arg0=arg1=0
 *   SENSOR_FAIL    2  readers   arg0 = non-OK sample status (2..7), arg1 = consecutive failures (>= 1)
 *   SENSOR_OK      3  readers   recovered; arg0 = failures before recovery (>= 1), arg1 = 0
 *   SOURCE_UP      4  hub       a source became ACTIVE (HELLO_ACK sent; no sample yet);
 *                               arg0 = source (1 light, 2 distance), arg1 = reader instance (<= UINT32_MAX)
 *   SOURCE_DOWN    5  hub       an ACTIVE source lost its connection;
 *                               arg0 = src | reason << 8, reason = enum oc_hub_close_reason
 *                               1..8 (EOF, RESET, BYE, ABUSE, VERSION, SUPERSEDED, SHUTDOWN,
 *                               ERROR), arg1 = instance of the connection that went down
 *   STORE_FAIL     6  hub       a storage failure (same condition as STORE_FAILED; once per hub
 *                               instance); arg0 = errno (1..4095), arg1 = 0
 *   STORE_RECOVER  7  hub       recovery at store open; arg0 = records kept (all streams),
 *                               arg1 = segments damaged or removed (bits 0..31) | torn bytes
 *                               truncated (bits 32..63), each saturated at UINT32_MAX
 *   FATAL          8  any       about to exit; arg0 = exit code (0..255), arg1 = errno (0..4095)
 *   FIRST_SAMPLE   9  hub       the first sample accepted on a connection after SOURCE_UP:
 *                               the evidence that a (re)started reader delivers data;
 *                               arg0 = src | status << 8 (that sample's status, 1..7),
 *                               arg1 = reader instance (<= UINT32_MAX)
 *   HELLO_REJECTED 10 readers   the hub answered HELLO_REJECT; arg0 = enum oc_reject_reason
 *                               (1..8, e.g. NOT_READY = authorization missing), arg1 = 0
 *   SOURCE_VALID   11 hub       a sample with status OK was accepted from this reader instance
 *                               and it is the first OK one on this connection or the first
 *                               after non-OK samples; arg0 = source, arg1 = reader instance
 *                               (<= UINT32_MAX)
 *
 * ---- Readiness and recovery: three different claims ----
 * Spawn success (oc_spawn returned 0, i.e. exec succeeded) is none of them.
 *   PROCESS READINESS of a child instance: a HEARTBEAT that passes
 *     oc_ctl_identity_check (session, instance, spawn pid) with state READY or
 *     DEGRADED (or the READY event). The process runs its loop; nothing more.
 *   DATA-PIPELINE RECOVERY of reader instance I of source S: the hub's
 *     SOURCE_UP(S, I) followed by FIRST_SAMPLE(S, I), whatever its status.
 *     Reader -> hub communication works end to end. A FIRST_SAMPLE with a
 *     non-OK status establishes communication ONLY, not a working sensor.
 *   SENSOR RECOVERY of source S (instance I): the hub's SOURCE_VALID(S, I),
 *     i.e. a fresh sample with status OK from that instance accepted by the
 *     hub (FIRST_SAMPLE with status OK is always accompanied by SOURCE_VALID).
 *     The reader's SENSOR_OK (sent when an OK reading follows a run of non-OK
 *     readings) is reader-side corroboration: SENSOR_OK without SOURCE_VALID
 *     means the sensor reads again but its data is not reaching the hub; a
 *     reader that never failed sends no SENSOR_OK, so SOURCE_VALID is the
 *     defining evidence. A later SENSOR_FAIL, or the source's DEGRADED state,
 *     ends the recovered state until the next SOURCE_VALID.
 *
 * AUTHORIZE payload (supervisor -> hub)
 *    0 u8 source  1 u8 origin  2..3 reserved  4 u32 instance  8 u64 session_id
 *   16 u32 auth_seq  20..23 reserved
 * "Accept HELLO from `source` only with this (session_id, instance) and
 * origin." `instance` is the READER's instance (the subject of the
 * authorization), not the hub's own. The hub checks, in order: session_id
 * equal to its own (else SESSION_MISMATCH), origin equal to the origin it was
 * configured with for that source (oc_hub_cfg.origin[source]; a source it does
 * not permit counts as a mismatch: ORIGIN_MISMATCH); then it applies
 * oc_hub_authorize(source, instance). AUTHORIZE never changes the hub's
 * configured origin. auth_seq is assigned by the supervisor, strictly
 * increasing within the session across all hub instances and never reused for
 * a different authorization: authorizations re-sent to a restarted hub get new
 * values. The supervisor must have the ACK (result APPLIED or ALREADY) before
 * it spawns that reader, and must re-send current authorizations to a
 * restarted hub. origin is LIVE, SIMULATED or REPLAYED (never MIXED/NONE).
 *
 * AUTHORIZE_ACK payload (hub -> supervisor)
 *    0 u8 source  1 u8 result  2..3 reserved  4 u32 instance  8 u64 session_id
 *   16 u32 auth_seq  20 u32 err
 * source, instance, session_id and auth_seq ECHO the AUTHORIZE being answered
 * (session_id too when the result is SESSION_MISMATCH, so the supervisor's
 * identity check passes and it can read the result). result: APPLIED 1,
 * ALREADY 2 (same instance again, no-op), STALE 3 (lower than an instance
 * authorized before; -ESTALE), SESSION_MISMATCH 4, ERROR 5 (oc_hub_authorize
 * failed otherwise; err = its positive errno, 1..4095), ORIGIN_MISMATCH 6.
 * Only APPLIED and ALREADY mean the authorization is in force. err must be 0
 * unless result is ERROR.
 *
 * SHUTDOWN payload (supervisor -> child)
 *    0 u8 reason  1..3 reserved  4 u32 instance  8 u64 session_id
 *   16 u32 grace_ms  20..23 reserved
 * "Stop now, cleanly." reason: NORMAL 1 (system stop), RESTART 2 (this child
 * is being replaced), HANG 3 (missed heartbeats), INJECTED 4 (deliberate
 * fault-injection test). grace_ms (1..60000) is how long the supervisor will
 * wait for the exit before SIGKILL. There is no reply: the supervisor observes
 * the exit through waitpid and control EOF. instance is the receiving child's.
 *
 * ---- Delivery (integration rule for slice 4) ----
 * Every control send is nonblocking (MSG_DONTWAIT | MSG_NOSIGNAL). A child
 * whose send fails with -EAGAIN drops that HEARTBEAT/EVENT but still consumes
 * its hb_seq/ev_seq number, so the loss is visible to the receiver as a gap
 * (never silent); level state (child state, hub status bits) is repeated in
 * every heartbeat. The supervisor re-sends an unacknowledged AUTHORIZE with
 * the same auth_seq; a SHUTDOWN it could not send does not delay the SIGKILL
 * deadline.
 *
 * ---- Structural validation vs. stateful authorization ----
 * oc_ctl_decode answers only "is this a well-formed message that may appear
 * on this channel?": envelope, exact lengths, reserved bytes, enum values,
 * argument rules and single-message counter invariants, session_id != 0, and
 * the CHANNEL policy (the direction of travel, the roles allowed to
 * send/receive the type, and that a child's self-declared role equals the
 * channel's role, which is fixed when the child is spawned). It does NOT
 * decide whether the message belongs to the current session, instance or
 * process; oc_ctl_identity_check does that, given the receiver's
 * expectations, and the supervisor/child (slice 4) owns those expectations
 * and every other stateful rule (hb_seq/ev_seq continuity, counters never
 * decreasing, auth_seq matching, restart policy). instance 0 is a legal value
 * (as on the data plane).
 *
 * ---- Errors (every function returns 0 or a negative errno) ----
 *   -EINVAL            NULL argument, an invalid channel, or an encoder given a
 *                      structurally invalid message (nothing written; a valid
 *                      message not allowed on the channel is -EPERM)
 *   -EMSGSIZE          encode: buffer too small. decode: empty or shorter than
 *                      the envelope, longer than OC_CTL_MAX_MSG, or len !=
 *                      4 + header payload_len (truncated or trailing bytes)
 *   -EPROTONOSUPPORT   first byte is not OC_CTL_VERSION. CONNECTION-FATAL: the
 *                      supervisor treats that child as failed (logged, then
 *                      stopped and restarted under the restart policy); a child
 *                      sends FATAL best effort and exits.
 *   -EBADMSG           unknown type, payload_len not the one legal length for
 *                      the type, nonzero reserved byte or flag bit, illegal enum,
 *                      argument or counter combination, zero session_id, or an
 *                      event code not allowed for the role in the payload
 *   -EPERM             well-formed, but not allowed on THIS channel: wrong
 *                      direction, a type not allowed for the channel's child
 *                      role, or a self-declared role that differs from it
 * -EMSGSIZE, -EBADMSG and -EPERM leave the channel usable (the datagram was
 * consumed whole): the receiver counts them; what repeated errors mean is
 * slice 4 policy. Decode precedence, first failure wins: NULL/channel
 * (-EINVAL); len 0 (-EMSGSIZE); version (-EPROTONOSUPPORT, at any length >= 1);
 * len < 4 or > OC_CTL_MAX_MSG, then len != 4 + payload_len (-EMSGSIZE); unknown
 * type, then payload_len wrong for the type (-EBADMSG); reserved bytes and
 * fields (-EBADMSG); channel policy (-EPERM). oc_ipc_msg checks the type before
 * the length mismatch, so an unknown type with an inconsistent length is
 * -EBADMSG there and -EMSGSIZE here; both mean "malformed, consumed, counted".
 * On any error the output buffer / struct is left unchanged.
 *
 * ---- Receiving on SOCK_SEQPACKET (integration rule for slice 4) ----
 * One recvmsg() returns exactly one datagram; if the buffer is smaller, the
 * kernel discards the rest silently unless asked. The receiver therefore
 * MUST call recvmsg(fd, &mh, MSG_DONTWAIT | MSG_TRUNC) with a buffer of
 * OC_CTL_RECV_CAP bytes (larger than OC_CTL_MAX_MSG) and NO ancillary buffer
 * (msg_control NULL, msg_controllen 0): then no descriptor can be received
 * (one sent with SCM_RIGHTS is discarded by the kernel, MSG_CTRUNC is set and
 * ignored). With MSG_TRUNC the return value n is the datagram's REAL length.
 *   n > 0: rc = oc_ctl_decode_received(buf, sizeof buf, n, mh.msg_flags, ch, &m),
 *          which implements this rule: a TRUNCATED datagram (n > the buffer
 *          size, or MSG_TRUNC in msg_flags) is never decoded, not even the
 *          prefix the buffer holds (that prefix may look like a valid
 *          message): it is -EPROTONOSUPPORT if its first byte is not
 *          OC_CTL_VERSION (the version policy is connection-fatal at any size)
 *          and -EMSGSIZE otherwise; it was consumed whole, so the channel stays
 *          aligned. Only an untruncated datagram is passed to oc_ctl_decode,
 *          with its real length, which is then <= the buffer size: no length
 *          beyond the allocated buffer ever reaches the decoder.
 *   n == 0: a zero-length datagram or EOF. It is EOF only if poll reports
 *          POLLHUP/POLLERR AND ioctl(fd, SIOCINQ) reports 0 bytes queued: the
 *          kernel raises POLLHUP while datagrams sent before the close are
 *          still queued, and those must be read (e.g. a final FATAL). Anything
 *          else is a zero-length datagram: malformed, counted, keep reading.
 *          SIOCINQ counts bytes, so zero-length datagrams queued behind the
 *          close are indistinguishable from EOF; they carry nothing.
 *   n < 0, errno ECONNRESET: the peer is gone, NOT EOF. A peer that exits
 *          with data from us still unread (an unread SHUTDOWN, a SIGKILLed or
 *          crashed child) makes the next recvmsg report ECONNRESET once, while
 *          the datagrams it sent before exiting are still queued. Record the
 *          reset and keep reading until the n == 0 EOF condition above.
 *   n < 0, errno EAGAIN/EWOULDBLOCK: nothing queued; EINTR: retry. Any other
 *          errno is a transport failure of the channel (slice 4 policy).
 * (oc_ipc_recv on the data plane decides EOF by POLLHUP alone; that
 * pre-existing difference is tracked in IMPLEMENTATION_NOTES §9f, not changed
 * here.) tests/test_ctl_msg.c checks these kernel behaviours on a real
 * socketpair.
 *
 * Ownership: all buffers and structs belong to the caller; nothing retained. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define OC_CTL_VERSION 1u
#define OC_CTL_HEADER_SIZE 4u

#define OC_CTL_HEARTBEAT_SIZE 80u
#define OC_CTL_EVENT_SIZE 48u
#define OC_CTL_AUTHORIZE_SIZE 24u
#define OC_CTL_AUTHORIZE_ACK_SIZE 24u
#define OC_CTL_SHUTDOWN_SIZE 24u

#define OC_CTL_MAX_MSG (OC_CTL_HEADER_SIZE + OC_CTL_HEARTBEAT_SIZE)   /* 84 */
#define OC_CTL_RECV_CAP 128u   /* receive buffer; see the SOCK_SEQPACKET rule above */

#define OC_CTL_MAX_GRACE_MS 60000u
#define OC_CTL_MAX_ERRNO 4095u
#define OC_CTL_MAX_PID 0x7FFFFFFFu   /* INT32_MAX */
#define OC_CTL_HB_COUNTERS 5u

/* Hub heartbeat c4 status bits. */
#define OC_CTL_HUB_LIGHT_ACTIVE 1u
#define OC_CTL_HUB_DISTANCE_ACTIVE 2u
#define OC_CTL_HUB_STORE_FAILED 4u
#define OC_CTL_HUB_STORE_OK 8u        /* S4.5D: store open and not failed; health, not durability */
#define OC_CTL_HUB_LIGHT_VALID 16u    /* S4.5D: latest accepted LIGHT sample OK, checked, fresh [REVIEW] */
#define OC_CTL_HUB_DISTANCE_VALID 32u /* S4.5D: latest accepted DISTANCE sample OK, checked, fresh [REVIEW] */

/* EVENT flags. */
#define OC_CTL_EVF_INJECTED 1u

enum oc_ctl_type {
    OC_CTL_HEARTBEAT = 0x41,
    OC_CTL_EVENT = 0x42,
    OC_CTL_AUTHORIZE = 0x43,
    OC_CTL_AUTHORIZE_ACK = 0x44,
    OC_CTL_SHUTDOWN = 0x45
};

/* Wire values of the child roles. */
enum oc_ctl_role {
    OC_CTL_ROLE_HUB = 1,
    OC_CTL_ROLE_LIGHT = 2,
    OC_CTL_ROLE_DISTANCE = 3
};

enum oc_ctl_dir {
    OC_CTL_TO_SUPERVISOR = 1,
    OC_CTL_TO_CHILD = 2
};

enum oc_ctl_state {
    OC_CTL_STATE_STARTING = 1,
    OC_CTL_STATE_READY = 2,
    OC_CTL_STATE_DEGRADED = 3,
    OC_CTL_STATE_STOPPING = 4
};

enum oc_ctl_event_code {
    OC_CTL_EV_READY = 1,
    OC_CTL_EV_SENSOR_FAIL = 2,
    OC_CTL_EV_SENSOR_OK = 3,
    OC_CTL_EV_SOURCE_UP = 4,
    OC_CTL_EV_SOURCE_DOWN = 5,
    OC_CTL_EV_STORE_FAIL = 6,
    OC_CTL_EV_STORE_RECOVER = 7,
    OC_CTL_EV_FATAL = 8,
    OC_CTL_EV_FIRST_SAMPLE = 9,
    OC_CTL_EV_HELLO_REJECTED = 10,
    OC_CTL_EV_SOURCE_VALID = 11
};

enum oc_ctl_auth_result {
    OC_CTL_AUTH_APPLIED = 1,
    OC_CTL_AUTH_ALREADY = 2,
    OC_CTL_AUTH_STALE = 3,
    OC_CTL_AUTH_SESSION_MISMATCH = 4,
    OC_CTL_AUTH_ERROR = 5,
    OC_CTL_AUTH_ORIGIN_MISMATCH = 6
};

enum oc_ctl_shutdown_reason {
    OC_CTL_SHUT_NORMAL = 1,
    OC_CTL_SHUT_RESTART = 2,
    OC_CTL_SHUT_HANG = 3,
    OC_CTL_SHUT_INJECTED = 4
};

/* The fixed context of one control channel, known to both ends from spawn:
 * which child role sits on it, and which way the message being encoded or
 * decoded travels. */
struct oc_ctl_channel {
    uint8_t child_role;     /* enum oc_ctl_role */
    uint8_t dir;            /* enum oc_ctl_dir */
};

/* Logical messages. Enumerated fields are uint8_t/uint16_t so an out-of-range
 * wire value can be represented and rejected. Reserved bytes have no member. */
struct oc_ctl_heartbeat {
    uint8_t role, state;
    uint32_t instance;
    uint64_t session_id;
    uint32_t hb_seq;
    uint32_t pid;           /* declared; 1..OC_CTL_MAX_PID; informational */
    uint64_t mono_ns;
    uint32_t rss_kib;
    uint64_t c[OC_CTL_HB_COUNTERS];
};

struct oc_ctl_event {
    uint8_t role;
    uint8_t flags;          /* OC_CTL_EVF_* */
    uint16_t code;
    uint32_t instance;
    uint64_t session_id;
    uint32_t ev_seq;
    uint64_t mono_ns;
    uint64_t arg0, arg1;
};

struct oc_ctl_authorize {
    uint8_t source;         /* enum oc_source */
    uint8_t origin;         /* enum oc_origin: LIVE, SIMULATED, REPLAYED */
    uint32_t instance;      /* the READER's instance */
    uint64_t session_id;
    uint32_t auth_seq;
};

struct oc_ctl_authorize_ack {
    uint8_t source;
    uint8_t result;         /* enum oc_ctl_auth_result */
    uint32_t instance;
    uint64_t session_id;
    uint32_t auth_seq;
    uint32_t err;           /* errno for ERROR, else 0 */
};

struct oc_ctl_shutdown {
    uint8_t reason;         /* enum oc_ctl_shutdown_reason */
    uint32_t instance;      /* the receiving child's */
    uint64_t session_id;
    uint32_t grace_ms;      /* 1..OC_CTL_MAX_GRACE_MS */
};

struct oc_ctl_msg {
    uint8_t type;           /* enum oc_ctl_type; selects the member */
    union {
        struct oc_ctl_heartbeat hb;
        struct oc_ctl_event ev;
        struct oc_ctl_authorize auth;
        struct oc_ctl_authorize_ack ack;
        struct oc_ctl_shutdown shut;
    } u;
};

/* Encodes one complete datagram of m->type into out[0..cap) and sets *n_out.
 * Refuses (-EINVAL / -EPERM, nothing written) anything oc_ctl_decode would
 * reject on the same channel. */
int oc_ctl_encode(const struct oc_ctl_msg *m, const struct oc_ctl_channel *ch, uint8_t *out,
                  size_t cap, size_t *n_out);

/* Decodes one complete datagram (len = the whole datagram) received on `ch`. */
int oc_ctl_decode(const uint8_t *buf, size_t len, const struct oc_ctl_channel *ch,
                  struct oc_ctl_msg *out);

/* ---- identity (input to the receiver's stateful checks) ---- */

enum oc_ctl_identity {
    OC_CTL_ID_OK = 0,
    OC_CTL_ID_SESSION_MISMATCH = 1,
    OC_CTL_ID_INSTANCE_MISMATCH = 2,
    OC_CTL_ID_INVALID = 3,      /* NULL or unknown type */
    OC_CTL_ID_PID_MISMATCH = 4
};

/* Compares a DECODED message with what the receiver expects, in this order:
 * session_id must equal `session`; for HEARTBEAT, EVENT and SHUTDOWN, instance
 * must equal `instance` (the child's spawn instance); for HEARTBEAT, pid must
 * equal `pid` (the pid oc_spawn returned for that child; ignored for every
 * other type, so a child checking a SHUTDOWN may pass 0). For AUTHORIZE and
 * AUTHORIZE_ACK the instance names the reader being authorized, so only the
 * session is compared (matching an ACK to the pending AUTHORIZE by auth_seq
 * is the supervisor's job). */
enum oc_ctl_identity oc_ctl_identity_check(const struct oc_ctl_msg *m, uint64_t session,
                                           uint32_t instance, uint32_t pid);

/* The receive rule above as a function. buf holds what recvmsg stored (at
 * most `cap` bytes, cap >= 1); n is recvmsg's return value (> 0, the REAL
 * length when MSG_TRUNC was passed); msg_flags is mh.msg_flags. Truncated
 * (n > cap or MSG_TRUNC set): -EPROTONOSUPPORT if buf[0] != OC_CTL_VERSION,
 * else -EMSGSIZE; nothing else of buf is read. Otherwise oc_ctl_decode(buf, n).
 * n == 0 is -EMSGSIZE (a zero-length datagram; EOF is decided by the caller as
 * described above). NULL / cap 0 / bad channel: -EINVAL. *out is written only
 * on success. */
int oc_ctl_decode_received(const uint8_t *buf, size_t cap, size_t n, int msg_flags,
                           const struct oc_ctl_channel *ch, struct oc_ctl_msg *out);

const char *oc_ctl_type_name(uint8_t type);
const char *oc_ctl_event_name(uint16_t code);

#endif

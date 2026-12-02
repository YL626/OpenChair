#ifndef OC_FALLBACK_LOG_H
#define OC_FALLBACK_LOG_H

/* oc_fallback_log: the supervisor's plain-text event log (S4 slice 2, issue
 * #16; DESIGN.md §4 "Fallback log", IMPLEMENTATION_NOTES.md §8).
 *
 * It records supervisor events, reader events relayed to the supervisor, and
 * STORE_FAIL whenever the hub or oc_store cannot. It is deliberately
 * independent of oc_store and the hub: it links nothing from them and uses no
 * oc_store types (provenance is passed as validated text tokens).
 *
 * STATUS: library only. No supervisor uses it yet (slice 4).
 *
 * ---- Line format (one event per line, '\n'-terminated, <= OC_FLOG_LINE_MAX) ----
 *   OCFL1 seq=<u64> mono=<s>.<ns9> wall=<s>.<ms3> sess=<hex16> ev=<TOKEN>
 *         comp=<token> inst=<u32|-> pid=<i32|-> kind=<token> origin=<token>
 *         inj=<0|1> msg=<text>
 * (one line; wrapped here for width). Fields are space-separated in this
 * fixed order; msg is last and runs to the end of the line.
 *   seq     per-log-instance line number, from 0, +1 for EVERY line the log
 *           formats: written to the file, to stderr, or LOST (a LOST line
 *           leaves a visible gap). Includes the log's own LOG_OPEN /
 *           SUPPRESSED / LOG_CLOSE lines. Suppressed events get no seq.
 *           seq restarts at 0 on every oc_flog_open; event identity for later
 *           evaluation is therefore (sess, seq), with sess = the supervisor's
 *           session id (a fresh random id per supervisor run). This is unique
 *           only if the session id is nonzero and the log is opened once per
 *           session. A line can appear TWICE with the same seq: in the file
 *           AND on stderr, when its write succeeded but fdatasync then failed
 *           (outcome STDERR; evaluators must de-duplicate by (sess, seq)).
 *   mono    CLOCK_MONOTONIC (or the injected clock) when the line was made;
 *           "-" if the clock failed. Rate limiting uses this clock only.
 *   wall    CLOCK_REALTIME (or injected); "-" if it failed. Wall time may be
 *           unsynchronized on the Pi; it is never used for decisions.
 *   msg     caller text with every byte outside 0x20..0x7e replaced by '?',
 *           so no caller text can end a line or forge another one. Truncated
 *           with a trailing "...[trunc]" if the line would exceed the maximum.
 * Token fields (ev, comp, kind, origin) must be 1..OC_FLOG_TOKEN_MAX bytes of
 * [A-Za-z0-9_.-]; anything else is rejected with -EINVAL and nothing is
 * written (a caller bug, not a runtime condition).
 *
 * Lines the log itself emits use comp=fallback_log kind=SYSTEM origin=NONE:
 *   LOG_OPEN    first line of every file this instance opens (or on stderr if
 *               the file failed at start; emitted once). msg: reason=start |
 *               reopen | rotate via=size|start|reopen, file=<name>, and the
 *               cumulative counters (file_fail, stderr_lines, suppressed_total,
 *               rotations, reopens; a reopen counts itself).
 *   SUPPRESSED  emitted immediately before the first line accepted after one
 *               or more suppressed events, and at close if any are pending.
 *               msg: count=<n in this run> first_mono= last_mono= total=<all>.
 *               If the SUPPRESSED line itself is LOST, its count stays pending
 *               and is reported by the next one.
 *   LOG_CLOSE   written by oc_flog_close, with every final counter.
 * LOG_OPEN, SUPPRESSED and LOG_CLOSE bypass the rate limit.
 *
 * ---- Physical line bound (what the limit actually guarantees) ----
 * The bucket limits EVENTS, not physical lines. Over any interval of length
 * T seconds:
 *     admitted events   <= burst + rate_per_s * T
 *     SUPPRESSED lines  <= admitted events (at most one before each)
 *     LOG_OPEN lines    <= 1 (start) + rotations + successful reopens
 *     LOG_CLOSE lines   <= 1
 * Rotations need max_file_bytes - 2 x OC_FLOG_LINE_MAX bytes of writes each
 * (at the defaults, under 1 per 6 minutes even at the worst-case rate), and
 * reopens happen at most once per retry delay (>= retry_ms, default 1 s).
 * At the defaults the sustained worst case is therefore about 2 x 10 = 20
 * lines/s (measured: 2008 lines in 100 s at 100 events/s offered), not 10.
 * (S4.5D: "admitted events" includes the critical class: burst + rate_per_s
 * x T becomes (burst + critical_burst) + (rate_per_s + critical_rate_per_s) x
 * T; at the defaults the sustained worst case is about 2 x 15 = 30 lines/s.)
 * NOTICE lines go only to stderr (one per file-side failure). 
 *
 * ---- Rate limit ----
 * Token bucket on the monotonic clock: capacity `burst`, refilled at
 * `rate_per_s` tokens per second (defaults 10 and 10; each at most 1,000,000,
 * which keeps the exact integer refill free of overflow). An event that finds no
 * token is SUPPRESSED: not written anywhere, counted (pending and total), and
 * its time kept for the next SUPPRESSED line. Suppression is decided before
 * the destination, so stderr output is rate-limited the same way. If the
 * monotonic clock fails, the event is ADMITTED (an event is never lost to a
 * clock fault), printed with mono=-, and the bucket is left unchanged.
 *
 * ---- Priority (S4.5D) ----
 * Events with `critical` set (lifecycle evidence: failures, kills,
 * KILL_PENDING, EXHAUSTED, recovery, shutdown) have a SECOND bucket, capacity
 * `critical_burst`, refilled at `critical_rate_per_s` (defaults 128 and 5/s).
 * A critical event takes a critical token, or borrows a routine token when its
 * own bucket is empty; a routine event never takes a critical token, so a
 * routine flood (sensor errors, repeated warnings) cannot consume the critical
 * budget. Both classes stay bounded: admitted events over T seconds are at
 * most (burst + critical_burst) + (rate_per_s + critical_rate_per_s) x T.
 * Critical events can still be suppressed when BOTH buckets are empty; that is
 * counted separately (suppressed_critical_*, and critical= / critical_total= in
 * SUPPRESSED, suppressed_critical= in LOG_CLOSE). Nothing is queued: an event
 * is written now or counted as suppressed. Nothing here guarantees persistence
 * when every output fails (LOST is counted); complete long-run evidence
 * archival is a separate requirement (issue #43).
 *
 * ---- Files, rotation and the disk bound ----
 * `max_files` counts ALL files including the active one: <name> (active),
 * <name>.1 (newest rotated) ... <name>.<max_files-1> (oldest). Before a line
 * is written, if active_size + OC_FLOG_LINE_MAX > max_file_bytes it rotates:
 * .<k> -> .<k+1> for k = max_files-2 .. 1 (renaming onto the oldest name
 * discards it), <name> -> <name>.1, a new <name> is created, and the
 * directory is fsynced. The check is made BEFORE a line is formatted, using
 * OC_FLOG_LINE_MAX rather than the actual length (rotate when fewer than
 * OC_FLOG_LINE_MAX bytes remain; at open, when fewer than two lines' worth
 * remain), so a rotation header can never take a seq out of order. Every
 * file this log WRITES therefore stays within max_file_bytes, and the managed
 * files stay within
 *     max_files * max_file_bytes   (defaults 4 x 4 MiB = 16 MiB).
 * Exception: a managed file that is ALREADY larger than max_file_bytes when
 * the log opens (left by an earlier configuration or a smaller limit) is
 * never truncated or rewritten; it is rotated out unmodified and is gone
 * after at most max_files - 1 rotations, from which point the bound holds.
 * Files with other names, including <name>.<k> for k >= max_files left by an
 * earlier configuration, are never touched or deleted and are not covered by
 * the bound. If rotation fails, the line is NOT appended (that would break the
 * bound); it goes to stderr and the file side becomes FAILED.
 *
 * ---- Durability and failure handling ----
 * File: O_RDWR | O_APPEND | O_NOFOLLOW | O_CLOEXEC (O_CREAT | O_EXCL when it
 * does not exist), mode 0600, opened relative to a directory descriptor held
 * for the log's lifetime. A symlink in place of the file is not followed
 * (ELOOP: the file side fails and lines go to stderr). Each line is written
 * whole (partial writes continued, EINTR retried) and then fdatasync'ed;
 * OC_FLOG_FILE is returned only when both succeeded (durable as far as the
 * filesystem and SD card honor flush). Creating a file also fsyncs the
 * directory. On reopen, a file whose last byte is not '\n' (a line torn by a
 * crash or a failed write) gets a synced '\n' first, so the next line starts
 * clean.
 * Any failure of open, write, fdatasync, rename or directory sync:
 *   - the file descriptor is closed and never reused (a failed fdatasync is
 *     not retried on the same descriptor and assumed to have worked);
 *   - the line goes to stderr instead (prefixed "openchair-fallback-log: "),
 *     with one stderr notice giving the operation and errno;
 *   - the file side is FAILED until a reopen succeeds. Reopen is attempted on
 *     a later event once the retry delay has passed (1 s doubling to 60 s by
 *     default, monotonic). The delay is reset only when a LOG_OPEN line has
 *     reached the file, so a file that opens but cannot be written (ENOSPC,
 *     EIO) keeps backing off. After a reopen the new file starts with
 *     LOG_OPEN reason=reopen carrying the failure counters.
 * A line that failed part-way may be partly on disk; it is reported on stderr
 * and its torn tail is terminated on reopen. The log never reports its own
 * failures through itself (no recursion): they go to stderr and to counters.
 * Failure to write stderr is counted (stderr_fail) and otherwise ignored.
 *
 * ---- SIGPIPE (stderr is a pipe whose reader has exited) ----
 * A write to such a pipe raises SIGPIPE, whose default action terminates the
 * process. The log protects itself without changing the process-wide
 * disposition: for the duration of each stderr write only, SIGPIPE is blocked
 * in the calling thread's mask; if the write fails with EPIPE and SIGPIPE was
 * not already pending, the signal it generated is consumed with a
 * zero-timeout sigtimedwait; the previous mask is then restored. The line
 * counts as LOST. A SIGPIPE that was already pending (the caller's) is left
 * pending, an installed handler is not invoked by the log's writes, and the
 * disposition is never modified. File writes (regular files) cannot raise
 * SIGPIPE. Caller contract (slice 4): this protection covers ONLY the log's
 * own writes; the supervisor must still protect its other writes (block
 * SIGPIPE as oc_signalfd_open does, and use MSG_NOSIGNAL on sockets). Like
 * the rest of this module it assumes a single-threaded caller (another
 * thread's SIGPIPE could otherwise be consumed).
 *
 * ---- Blocking (no latency claim) ----
 * Every call that emits a line performs synchronous I/O: write + fdatasync on
 * the file (on an SD card this can take tens to hundreds of milliseconds, or
 * longer under wear or contention [MEASURE]), and possibly renames and a
 * directory fsync, or a blocking write to stderr (which stalls if stderr is a
 * full pipe). Nothing here bounds the caller's latency; the supervisor's
 * responsiveness with this log in its loop must be measured, not assumed.
 *
 * ---- Ownership ----
 * struct oc_flog is caller-owned storage; its fields are private to this
 * module. The log owns the directory and file descriptors it opens (all
 * CLOEXEC) and releases them in oc_flog_close, on every path. It does not own
 * cfg->dir or the stderr descriptor; cfg strings are copied at open. Not
 * thread-safe; one writer per file set. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define OC_FLOG_LINE_MAX 512u          /* bytes including the '\n' */
#define OC_FLOG_TOKEN_MAX 32u
#define OC_FLOG_NAME_MAX 64u
#define OC_FLOG_DEFAULT_NAME "fallback.log"
#define OC_FLOG_DEFAULT_FILE_BYTES (4u * 1024u * 1024u)
#define OC_FLOG_DEFAULT_FILES 4u
#define OC_FLOG_MAX_FILES 9u
#define OC_FLOG_MIN_FILE_BYTES 4096u
#define OC_FLOG_DEFAULT_RATE 10u
#define OC_FLOG_DEFAULT_BURST 10u
#define OC_FLOG_MAX_RATE 1000000u         /* rate_per_s upper bound (refill arithmetic) */
#define OC_FLOG_MAX_BURST 1000000u        /* burst upper bound */
#define OC_FLOG_DEFAULT_CRIT_RATE 5u      /* S4.5D critical class, events per second */
#define OC_FLOG_DEFAULT_CRIT_BURST 128u   /* S4.5D critical class bucket capacity */
#define OC_FLOG_DEFAULT_RETRY_MS 1000u
#define OC_FLOG_DEFAULT_RETRY_CAP_MS 60000u

/* Injectable clocks. A NULL function means the system clock
 * (CLOCK_MONOTONIC / CLOCK_REALTIME). Both return 0 or a negative errno. */
struct oc_flog_clocks {
    int (*mono_ns)(void *ctx, uint64_t *out);
    int (*wall_ns)(void *ctx, int64_t *out);
    void *ctx;
};

struct oc_flog_cfg {
    const char *dir;            /* existing directory; required */
    const char *name;           /* base file name, [A-Za-z0-9_.-] only; NULL = OC_FLOG_DEFAULT_NAME */
    size_t max_file_bytes;      /* 0 = default; >= OC_FLOG_MIN_FILE_BYTES */
    unsigned max_files;         /* total INCLUDING the active file; 0 = default; 2..9 */
    uint32_t rate_per_s;        /* 0 = default; <= OC_FLOG_MAX_RATE */
    uint32_t burst;             /* 0 = default; <= OC_FLOG_MAX_BURST */
    uint32_t critical_rate_per_s; /* S4.5D critical class; 0 = default; <= OC_FLOG_MAX_RATE */
    uint32_t critical_burst;    /* S4.5D critical class; 0 = default; <= OC_FLOG_MAX_BURST */
    uint32_t retry_ms;          /* reopen backoff start; 0 = default */
    uint32_t retry_cap_ms;      /* reopen backoff cap; 0 = default */
    uint64_t session_id;        /* printed as sess=; 0 allowed but breaks (sess, seq) uniqueness */
    int stderr_fd;              /* where failures go; 0 = 2 (a zeroed cfg never writes to
                                   stdin); -1 = nowhere (such lines are LOST) */
    struct oc_flog_clocks clock;
};

/* One event. Strings are borrowed for the duration of the call. */
struct oc_flog_event {
    const char *ev;             /* token, e.g. "CHILD_DEATH" */
    const char *comp;           /* token: emitter / subject component */
    const char *kind;           /* token, e.g. "SYSTEM"; NULL = "SYSTEM" */
    const char *origin;         /* token, e.g. "NONE", "LIVE"; NULL = "NONE" */
    bool has_instance;
    uint32_t instance;
    pid_t pid;                  /* subject pid; <= 0 prints "-" */
    bool injected;              /* describes a deliberately injected fault */
    const char *msg;            /* free text; NULL = "" */
    bool critical;              /* S4.5D: lifecycle evidence (own budget; see "Priority") */
};

enum oc_flog_outcome {
    OC_FLOG_FILE = 0,           /* written and fdatasync'ed to the active file */
    OC_FLOG_SUPPRESSED = 1,     /* rate-limited: counted, not written */
    OC_FLOG_STDERR = 2,         /* file side failed; written to stderr instead */
    OC_FLOG_LOST = 3            /* file side failed AND the stderr write failed */
};

enum oc_flog_file_state {
    OC_FLOG_STATE_OK = 0,
    OC_FLOG_STATE_FAILED = 1,   /* no usable file descriptor; reopen pending */
    OC_FLOG_STATE_CLOSED = 2
};

struct oc_flog_stats {
    enum oc_flog_file_state state;
    uint64_t next_seq;          /* seq the next emitted line will get */
    uint64_t file_lines;        /* lines durably written to a file */
    uint64_t stderr_lines;      /* lines written to stderr instead of a file */
    uint64_t lost_lines;        /* lines neither in a file nor on stderr */
    uint64_t suppressed_total;  /* events suppressed by the rate limit */
    uint64_t suppressed_pending;/* suppressed since the last SUPPRESSED line */
    uint64_t suppressed_critical_total;   /* S4.5D: of suppressed_total, critical events */
    uint64_t suppressed_critical_pending; /* S4.5D: of suppressed_pending, critical events */
    uint64_t file_fail;         /* file-side failures (each closes the fd) */
    uint64_t stderr_fail;       /* failed stderr writes */
    uint64_t rotations;
    uint64_t reopens;           /* successful reopens after a failure */
    uint64_t invalid;           /* events rejected with -EINVAL */
    size_t active_bytes;        /* current size of the active file (if OK) */
    int last_errno;             /* errno of the most recent file-side failure */
    char last_op[16];           /* "open", "write", "fdatasync", "rename", ... */
};

/* Private state; callers must not touch the fields. A zero-initialized
 * struct is a valid "never opened" log: close is then a no-op and never
 * touches descriptor 0 (`magic` marks a log that open set up). */
struct oc_flog {
    uint32_t magic;
    char dir_path[256];
    char name[OC_FLOG_NAME_MAX];
    size_t max_file_bytes;
    unsigned max_files;
    uint32_t rate_per_s, burst;
    uint32_t retry_ms, retry_cap_ms, retry_cur_ms;
    uint64_t session_id;
    int stderr_fd;
    struct oc_flog_clocks clock;
    int dir_fd;
    int fd;
    uint64_t tokens;            /* token bucket in units of 1e-9 token (exact refill) */
    uint64_t last_refill_ns;
    bool have_refill;
    uint32_t crit_rate_per_s, crit_burst;   /* S4.5D critical class bucket */
    uint64_t crit_tokens, crit_last_refill_ns;
    bool crit_have_refill;
    uint64_t retry_at_ns;
    uint64_t sup_first_ns, sup_last_ns;
    bool sup_first_valid;
    struct oc_flog_stats st;
};

/* Validates cfg, opens the directory, then the active file (rotating first if
 * it is already full) and writes LOG_OPEN reason=start.
 * Returns 0 when the log is usable. That INCLUDES the case where the file
 * could not be opened: the log is then FAILED, writes go to stderr, and
 * reopening is retried; check oc_flog_stats. Returns a negative errno only
 * for an unusable configuration (-EINVAL), a directory that cannot be opened
 * (its errno), or a name that does not fit (-ENAMETOOLONG); nothing is then
 * held and oc_flog_close is a no-op. `l` may be uninitialized on entry but
 * must not be an OPEN log (its descriptors would leak); close it first. */
int oc_flog_open(struct oc_flog *l, const struct oc_flog_cfg *cfg);

/* Rate-limits, formats and emits one event (see the header comment).
 * Returns an enum oc_flog_outcome (>= 0), or -EINVAL for an invalid event or
 * a log that is not open (nothing written, counted in `invalid`). */
int oc_flog_event(struct oc_flog *l, const struct oc_flog_event *ev);

/* Copies the counters. Safe on an open, failed or closed log. */
void oc_flog_stats(const struct oc_flog *l, struct oc_flog_stats *out);

/* Emits a pending SUPPRESSED line and LOG_CLOSE (bypassing the rate limit),
 * then closes every descriptor. Returns 0 if the final lines reached the file,
 * or the negative errno of the last file-side failure (the lines then went to
 * stderr). Idempotent: a closed or never-opened log returns 0. */
int oc_flog_close(struct oc_flog *l);

const char *oc_flog_outcome_name(int outcome);

#endif

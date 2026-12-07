#define _GNU_SOURCE   /* O_CLOEXEC/O_DIRECTORY, pread, strerror_r (strict -std=c23 hides them) */

#include "oc_fallback_log.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* Depends on nothing but libc: no oc_store, no hub (DESIGN.md §4). */

#define FLOG_MAGIC 0x474F4C46u          /* "FLOG" */
#define NS_PER_S ((uint64_t)1000000000u)
#define TOKEN ((uint64_t)1000000000u)    /* one token in bucket units (1e-9 token) */
#define STDERR_PREFIX "openchair-fallback-log: "
#define TRUNC_TAIL "...[trunc]"

/* ---------------------------------------------------------------- clocks */

static int sys_mono(void *ctx, uint64_t *out)
{
    (void)ctx;
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return -errno;
    *out = (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
    return 0;
}

static int sys_wall(void *ctx, int64_t *out)
{
    (void)ctx;
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
        return -errno;
    *out = (int64_t)ts.tv_sec * (int64_t)NS_PER_S + (int64_t)ts.tv_nsec;
    return 0;
}

static bool now_mono(const struct oc_flog *l, uint64_t *out)
{
    return l->clock.mono_ns(l->clock.ctx, out) == 0;
}

/* ---------------------------------------------------------------- tokens */

static bool token_char(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '.' || c == '-';
}

static bool valid_token(const char *s)
{
    if (s == NULL)
        return false;
    size_t n = 0;
    for (; s[n] != '\0'; n++) {
        if (!token_char((unsigned char)s[n]) || n >= OC_FLOG_TOKEN_MAX)
            return false;
    }
    return n > 0;
}

/* Copies src into dst (cap >= 1) replacing bytes outside 0x20..0x7e by '?'. */
static void sanitize_copy(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    for (; src[i] != '\0' && i + 1 < cap; i++) {
        unsigned char c = (unsigned char)src[i];
        dst[i] = (c >= 0x20 && c <= 0x7e) ? (char)c : '?';
    }
    dst[i] = '\0';
}

/* ------------------------------------------------------------ raw output */

/* Writes the whole buffer: continues after partial writes, retries EINTR.
 * Returns 0 or a negative errno (a zero-byte write counts as -EIO so a
 * misbehaving descriptor cannot loop forever; EAGAIN is a failure, never a
 * spin). */
static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0) {
        ssize_t n = write(fd, buf, len);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (n == 0)
            return -EIO;
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Writes to stderr without ever being killed by SIGPIPE (a pipe whose reader
 * has exited), and without touching the process-wide SIGPIPE disposition:
 * SIGPIPE is blocked in this thread's mask for the duration of the write
 * only. If the write fails with EPIPE and SIGPIPE was not already pending,
 * the one the write generated is consumed with a zero-timeout sigtimedwait,
 * so it is never delivered later. A SIGPIPE that was pending before the call
 * belongs to the caller and is left pending. The mask is then restored. */
static int write_no_sigpipe(int fd, const char *buf, size_t len)
{
    sigset_t pipeset, old, pending;
    sigemptyset(&pipeset);
    sigaddset(&pipeset, SIGPIPE);
    bool was_pending = sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1;
    bool masked = sigprocmask(SIG_BLOCK, &pipeset, &old) == 0;
    int rc = write_all(fd, buf, len);
    if (rc == -EPIPE && masked && !was_pending) {
        const struct timespec zero = {0, 0};
        while (sigtimedwait(&pipeset, NULL, &zero) < 0 && errno == EINTR) {
        }
    }
    if (masked)
        (void)sigprocmask(SIG_SETMASK, &old, NULL);   /* restoring a returned mask cannot fail */
    return rc;
}

/* stderr is the last resort: a failure is counted and never reported further
 * (no recursion). Returns true if the bytes were written. */
static bool stderr_put(struct oc_flog *l, const char *buf, size_t len)
{
    if (l->stderr_fd < 0 || write_no_sigpipe(l->stderr_fd, buf, len) != 0) {
        l->st.stderr_fail++;
        return false;
    }
    return true;
}

/* ---------------------------------------------------------- file failure */

static void close_fd(int *fd)
{
    if (*fd >= 0) {
        (void)close(*fd);   /* Linux releases the descriptor even on error */
        *fd = -1;
    }
}

/* Every file-side failure ends here: the descriptor is dropped (never reused
 * after a failed write or sync), the state becomes FAILED, a reopen is
 * scheduled with backoff, and one notice goes to stderr. */
static void file_fail(struct oc_flog *l, const char *op, int err)
{
    close_fd(&l->fd);
    l->st.state = OC_FLOG_STATE_FAILED;
    l->st.file_fail++;
    l->st.last_errno = err;
    snprintf(l->st.last_op, sizeof l->st.last_op, "%s", op);
    l->st.active_bytes = 0;

    uint64_t now;
    l->retry_at_ns = now_mono(l, &now) ? now + (uint64_t)l->retry_cur_ms * 1000000ull : 0;
    uint64_t next = (uint64_t)l->retry_cur_ms * 2u;
    l->retry_cur_ms = next > l->retry_cap_ms ? l->retry_cap_ms : (uint32_t)next;

    char ebuf[96];
    const char *es = strerror_r(err, ebuf, sizeof ebuf);   /* GNU variant */
    char dir[sizeof l->dir_path];
    sanitize_copy(dir, sizeof dir, l->dir_path);   /* the name is token-safe already */
    char notice[OC_FLOG_LINE_MAX + 128];
    int n = snprintf(notice, sizeof notice,
                     STDERR_PREFIX "NOTICE file-side failure op=%s errno=%d (%s) path=%s/%s; "
                                   "lines go to stderr until a reopen succeeds\n",
                     op, err, es, dir, l->name);
    if (n > 0)
        (void)stderr_put(l, notice, (size_t)n < sizeof notice ? (size_t)n : sizeof notice - 1);
}

/* ---------------------------------------------------------------- lines */

struct line_in {
    const char *ev, *comp, *kind, *origin, *msg;
    bool has_instance;
    uint32_t instance;
    pid_t pid;
    bool injected;
};

/* Formats one line (seq taken here) into buf; returns its length including
 * the '\n' (always <= OC_FLOG_LINE_MAX). */
static size_t format_line(struct oc_flog *l, const struct line_in *in, char *buf)
{
    char mono[32] = "-", wall[32] = "-", inst[16] = "-", pid[16] = "-";
    uint64_t m;
    if (now_mono(l, &m))
        snprintf(mono, sizeof mono, "%" PRIu64 ".%09" PRIu64, m / NS_PER_S, m % NS_PER_S);
    int64_t w;
    if (l->clock.wall_ns(l->clock.ctx, &w) == 0 && w >= 0)
        snprintf(wall, sizeof wall, "%" PRId64 ".%03" PRId64, w / (int64_t)NS_PER_S,
                 (w % (int64_t)NS_PER_S) / 1000000);
    if (in->has_instance)
        snprintf(inst, sizeof inst, "%" PRIu32, in->instance);
    if (in->pid > 0)
        snprintf(pid, sizeof pid, "%ld", (long)in->pid);

    uint64_t seq = l->st.next_seq++;
    int n = snprintf(buf, OC_FLOG_LINE_MAX,
                     "OCFL1 seq=%" PRIu64 " mono=%s wall=%s sess=%016" PRIx64
                     " ev=%s comp=%s inst=%s pid=%s kind=%s origin=%s inj=%d msg=",
                     seq, mono, wall, l->session_id, in->ev, in->comp, inst, pid, in->kind,
                     in->origin, in->injected ? 1 : 0);
    /* The fixed part is < 300 bytes with tokens <= 32: it always fits. */
    size_t off = (size_t)n;
    const size_t limit = OC_FLOG_LINE_MAX - 1;   /* room for '\n' */
    const char *msg = in->msg != NULL ? in->msg : "";
    size_t mlen = strlen(msg);
    bool trunc = off + mlen > limit;
    size_t keep = trunc ? limit - off - (sizeof TRUNC_TAIL - 1) : mlen;
    for (size_t i = 0; i < keep; i++) {
        unsigned char c = (unsigned char)msg[i];
        buf[off++] = (c >= 0x20 && c <= 0x7e) ? (char)c : '?';
    }
    if (trunc) {
        memcpy(buf + off, TRUNC_TAIL, sizeof TRUNC_TAIL - 1);
        off += sizeof TRUNC_TAIL - 1;
    }
    buf[off++] = '\n';
    return off;
}

/* Formats and emits one line to the file if it is usable, else to stderr.
 * No rate limit, no rotation, no reopen here (callers do that first). */
static int put_line(struct oc_flog *l, const struct line_in *in)
{
    char buf[sizeof STDERR_PREFIX - 1 + OC_FLOG_LINE_MAX];
    const size_t pfx = sizeof STDERR_PREFIX - 1;
    memcpy(buf, STDERR_PREFIX, pfx);
    size_t len = format_line(l, in, buf + pfx);

    if (l->st.state == OC_FLOG_STATE_OK && l->fd >= 0) {
        int rc = write_all(l->fd, buf + pfx, len);
        if (rc == 0) {
            if (fdatasync(l->fd) == 0) {
                l->st.active_bytes += len;
                l->st.file_lines++;
                return OC_FLOG_FILE;
            }
            /* A failed sync is never retried on this descriptor. */
            file_fail(l, "fdatasync", errno);
        } else {
            file_fail(l, "write", -rc);
        }
    }
    if (stderr_put(l, buf, pfx + len)) {
        l->st.stderr_lines++;
        return OC_FLOG_STDERR;
    }
    l->st.lost_lines++;
    return OC_FLOG_LOST;
}

static int put_system_line(struct oc_flog *l, const char *ev, const char *msg)
{
    struct line_in in = {.ev = ev, .comp = "fallback_log", .kind = "SYSTEM", .origin = "NONE",
                         .msg = msg};
    return put_line(l, &in);
}

/* `reason` is start, reopen or rotate; `via` (rotate only) says what caused
 * the rotation: size, start or reopen. The reopen backoff is reset only when
 * this line reaches the FILE: a descriptor that opens but cannot be written
 * (ENOSPC, EIO) keeps backing off. */
static int put_log_open(struct oc_flog *l, const char *reason, const char *via)
{
    char msg[256];
    snprintf(msg, sizeof msg,
             "reason=%s%s%s file=%s file_fail=%" PRIu64 " stderr_lines=%" PRIu64
             " suppressed_total=%" PRIu64 " rotations=%" PRIu64 " reopens=%" PRIu64,
             reason, via != NULL ? " via=" : "", via != NULL ? via : "", l->name, l->st.file_fail,
             l->st.stderr_lines, l->st.suppressed_total, l->st.rotations, l->st.reopens);
    int r = put_system_line(l, "LOG_OPEN", msg);
    if (r == OC_FLOG_FILE)
        l->retry_cur_ms = l->retry_ms;
    return r;
}

/* ------------------------------------------------------- files, rotation */

#define ROT_NAME_CAP (OC_FLOG_NAME_MAX + 12)   /* name + '.' + any unsigned + NUL */

static void rotated_name(const struct oc_flog *l, unsigned k, char out[ROT_NAME_CAP])
{
    snprintf(out, ROT_NAME_CAP, "%s.%u", l->name, k);
}

/* Shifts the rotated files, renames the active one to .1, creates a fresh
 * active file, syncs the directory and writes LOG_OPEN reason=rotate via=`via`.
 * Returns true if that LOG_OPEN line was emitted (to the file or stderr). On
 * failure the file side is FAILED (bound preserved: nothing appended). */
static bool rotate(struct oc_flog *l, const char *via)
{
    char src[ROT_NAME_CAP], dst[ROT_NAME_CAP];
    for (unsigned k = l->max_files - 2; k >= 1; k--) {
        rotated_name(l, k, src);
        rotated_name(l, k + 1, dst);
        if (renameat(l->dir_fd, src, l->dir_fd, dst) != 0 && errno != ENOENT) {
            file_fail(l, "rename", errno);
            return false;
        }
    }
    rotated_name(l, 1, dst);
    if (renameat(l->dir_fd, l->name, l->dir_fd, dst) != 0) {
        file_fail(l, "rename", errno);
        return false;
    }
    close_fd(&l->fd);
    int fd = openat(l->dir_fd, l->name,
                    O_RDWR | O_APPEND | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) {
        file_fail(l, "open", errno);
        return false;
    }
    l->fd = fd;
    if (fsync(l->dir_fd) != 0) {
        file_fail(l, "dirsync", errno);
        return false;
    }
    l->st.active_bytes = 0;
    l->st.rotations++;
    (void)put_log_open(l, "rotate", via);
    return true;
}

/* Rotates first if the next line might not fit: decided BEFORE a line is
 * formatted, using the maximum line length, so the active file never exceeds
 * max_file_bytes and a rotation header never takes a seq out of order. */
static void ensure_room(struct oc_flog *l)
{
    if (l->st.state == OC_FLOG_STATE_OK && l->st.active_bytes + OC_FLOG_LINE_MAX > l->max_file_bytes)
        (void)rotate(l, "size");
}

/* Opens (or creates) the active file and writes LOG_OPEN `reason` (or, if it
 * must rotate first, LOG_OPEN reason=rotate via=`reason`). A torn tail is
 * terminated with a synced '\n' first. Symlinks are not followed. Returns
 * true if a LOG_OPEN line was emitted (file or stderr); failures leave the
 * file side FAILED. */
static bool open_active(struct oc_flog *l, const char *reason)
{
    const int flags = O_RDWR | O_APPEND | O_NOFOLLOW | O_CLOEXEC;
    bool created = false;
    int fd = openat(l->dir_fd, l->name, flags);
    if (fd < 0 && errno == ENOENT) {
        fd = openat(l->dir_fd, l->name, flags | O_CREAT | O_EXCL, 0600);
        created = true;
    }
    if (fd < 0) {
        file_fail(l, "open", errno);
        return false;
    }
    l->fd = fd;
    if (created && fsync(l->dir_fd) != 0) {
        file_fail(l, "dirsync", errno);
        return false;
    }
    struct stat sb;
    if (fstat(fd, &sb) != 0) {
        file_fail(l, "fstat", errno);
        return false;
    }
    size_t size = (size_t)sb.st_size;
    if (size > 0) {
        char last;
        ssize_t r = pread(fd, &last, 1, (off_t)size - 1);
        if (r != 1) {
            file_fail(l, "read", r < 0 ? errno : EIO);
            return false;
        }
        if (last != '\n') {
            /* Synced now: a rotation may follow and close this descriptor. */
            int rc = write_all(fd, "\n", 1);
            if (rc != 0) {
                file_fail(l, "write", -rc);
                return false;
            }
            if (fdatasync(fd) != 0) {
                file_fail(l, "fdatasync", errno);
                return false;
            }
            size++;
        }
    }
    l->st.state = OC_FLOG_STATE_OK;
    l->st.active_bytes = size;
    if (strcmp(reason, "reopen") == 0)
        l->st.reopens++;   /* counted before LOG_OPEN so the line includes it */
    /* Room for LOG_OPEN plus the line that follows it. */
    if (size + 2u * OC_FLOG_LINE_MAX > l->max_file_bytes)
        return rotate(l, reason);
    (void)put_log_open(l, reason, NULL);
    return true;
}

static void maybe_reopen(struct oc_flog *l, bool mono_ok, uint64_t now)
{
    if (l->st.state != OC_FLOG_STATE_FAILED)
        return;
    if (mono_ok && now < l->retry_at_ns)
        return;
    (void)open_active(l, "reopen");
}

/* --------------------------------------------------------- suppression */

/* Refills one bucket up to `now` (exact integer arithmetic, capped at burst). */
static void refill(uint64_t *tokens, uint64_t *last, bool *have, uint32_t rate, uint32_t burst, uint64_t now)
{
    const uint64_t cap = (uint64_t)burst * TOKEN;   /* <= 1e6 * 1e9 = 1e15 */
    if (!*have) {
        *have = true;
    } else if (now > *last) {
        uint64_t dt = now - *last;
        /* Time to refill an empty bucket completely. For any shorter dt,
         * dt * rate < cap <= 1e15, so the product cannot overflow. */
        uint64_t full_ns = cap / rate + 1u;
        if (dt >= full_ns) {
            *tokens = cap;
        } else {
            uint64_t add = dt * rate;
            *tokens = (cap - *tokens < add) ? cap : *tokens + add;
        }
    }
    *last = now > *last ? now : *last;
}

/* Token buckets. Returns true if the event may be emitted. A routine event
 * takes a routine token. A critical event takes a critical token, or, if its
 * own bucket is empty, borrows a routine token; a routine event never takes a
 * critical token, so a routine flood cannot starve lifecycle evidence. A failed
 * clock admits the event and leaves the buckets unchanged. */
static bool admit(struct oc_flog *l, bool mono_ok, uint64_t now, bool critical)
{
    if (!mono_ok)
        return true;
    refill(&l->tokens, &l->last_refill_ns, &l->have_refill, l->rate_per_s, l->burst, now);
    refill(&l->crit_tokens, &l->crit_last_refill_ns, &l->crit_have_refill, l->crit_rate_per_s, l->crit_burst,
           now);
    uint64_t *bucket = nullptr;
    if (critical && l->crit_tokens >= TOKEN)
        bucket = &l->crit_tokens;
    else if (l->tokens >= TOKEN)
        bucket = &l->tokens;
    if (bucket == nullptr) {
        l->st.suppressed_total++;
        l->st.suppressed_pending++;
        if (critical) {
            l->st.suppressed_critical_total++;
            l->st.suppressed_critical_pending++;
        }
        if (!l->sup_first_valid) {
            l->sup_first_ns = now;
            l->sup_first_valid = true;
        }
        l->sup_last_ns = now;
        return false;
    }
    *bucket -= TOKEN;
    return true;
}

static void flush_suppressed(struct oc_flog *l)
{
    if (l->st.suppressed_pending == 0)
        return;
    char msg[192];
    snprintf(msg, sizeof msg,
             "count=%" PRIu64 " first_mono=%" PRIu64 ".%09" PRIu64 " last_mono=%" PRIu64
             ".%09" PRIu64 " total=%" PRIu64 " critical=%" PRIu64 " critical_total=%" PRIu64,
             l->st.suppressed_pending, l->sup_first_ns / NS_PER_S, l->sup_first_ns % NS_PER_S,
             l->sup_last_ns / NS_PER_S, l->sup_last_ns % NS_PER_S, l->st.suppressed_total,
             l->st.suppressed_critical_pending, l->st.suppressed_critical_total);
    ensure_room(l);
    if (put_system_line(l, "SUPPRESSED", msg) == OC_FLOG_LOST)
        return;   /* keep it pending: the next SUPPRESSED line still accounts for it */
    l->st.suppressed_pending = 0;
    l->st.suppressed_critical_pending = 0;
    l->sup_first_valid = false;
}

/* ---------------------------------------------------------------- API */

int oc_flog_open(struct oc_flog *l, const struct oc_flog_cfg *cfg)
{
    if (l == NULL)
        return -EINVAL;
    memset(l, 0, sizeof *l);
    l->dir_fd = -1;
    l->fd = -1;
    l->st.state = OC_FLOG_STATE_CLOSED;
    if (cfg == NULL || cfg->dir == NULL || cfg->dir[0] == '\0')
        return -EINVAL;

    const char *name = cfg->name != NULL ? cfg->name : OC_FLOG_DEFAULT_NAME;
    for (const char *q = name; *q != '\0'; q++) {
        if (!token_char((unsigned char)*q))
            return -EINVAL;   /* also excludes '/' */
    }
    if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return -EINVAL;
    if (cfg->rate_per_s > OC_FLOG_MAX_RATE || cfg->burst > OC_FLOG_MAX_BURST ||
        cfg->critical_rate_per_s > OC_FLOG_MAX_RATE || cfg->critical_burst > OC_FLOG_MAX_BURST)
        return -EINVAL;
    if (strlen(name) + 3 > OC_FLOG_NAME_MAX)   /* room for ".N" and NUL */
        return -ENAMETOOLONG;
    if (strlen(cfg->dir) >= sizeof l->dir_path)
        return -ENAMETOOLONG;
    size_t fbytes = cfg->max_file_bytes ? cfg->max_file_bytes : OC_FLOG_DEFAULT_FILE_BYTES;
    unsigned files = cfg->max_files ? cfg->max_files : OC_FLOG_DEFAULT_FILES;
    if (fbytes < OC_FLOG_MIN_FILE_BYTES || files < 2 || files > OC_FLOG_MAX_FILES)
        return -EINVAL;

    int dfd = open(cfg->dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0)
        return -errno;

    snprintf(l->dir_path, sizeof l->dir_path, "%s", cfg->dir);
    snprintf(l->name, sizeof l->name, "%s", name);
    l->max_file_bytes = fbytes;
    l->max_files = files;
    l->rate_per_s = cfg->rate_per_s ? cfg->rate_per_s : OC_FLOG_DEFAULT_RATE;
    l->burst = cfg->burst ? cfg->burst : OC_FLOG_DEFAULT_BURST;
    l->crit_rate_per_s = cfg->critical_rate_per_s ? cfg->critical_rate_per_s : OC_FLOG_DEFAULT_CRIT_RATE;
    l->crit_burst = cfg->critical_burst ? cfg->critical_burst : OC_FLOG_DEFAULT_CRIT_BURST;
    l->retry_ms = cfg->retry_ms ? cfg->retry_ms : OC_FLOG_DEFAULT_RETRY_MS;
    l->retry_cap_ms = cfg->retry_cap_ms ? cfg->retry_cap_ms : OC_FLOG_DEFAULT_RETRY_CAP_MS;
    if (l->retry_cap_ms < l->retry_ms)
        l->retry_cap_ms = l->retry_ms;
    l->retry_cur_ms = l->retry_ms;
    l->session_id = cfg->session_id;
    l->stderr_fd = cfg->stderr_fd == 0 ? 2 : cfg->stderr_fd;   /* 0 = stderr, never stdin */
    l->clock = cfg->clock;
    if (l->clock.mono_ns == NULL)
        l->clock.mono_ns = sys_mono;
    if (l->clock.wall_ns == NULL)
        l->clock.wall_ns = sys_wall;
    l->dir_fd = dfd;
    l->tokens = (uint64_t)l->burst * TOKEN;
    l->crit_tokens = (uint64_t)l->crit_burst * TOKEN;
    uint64_t now;
    if (now_mono(l, &now)) {
        l->last_refill_ns = l->crit_last_refill_ns = now;
        l->have_refill = l->crit_have_refill = true;
    }
    l->magic = FLOG_MAGIC;
    l->st.state = OC_FLOG_STATE_FAILED;   /* until the file is open */
    if (!open_active(l, "start"))
        (void)put_log_open(l, "start", NULL);   /* the file failed first: stderr */
    return 0;
}

int oc_flog_event(struct oc_flog *l, const struct oc_flog_event *ev)
{
    if (l == NULL)
        return -EINVAL;
    if (l->magic != FLOG_MAGIC || l->st.state == OC_FLOG_STATE_CLOSED || ev == NULL) {
        l->st.invalid++;
        return -EINVAL;
    }
    struct line_in in = {
        .ev = ev->ev,
        .comp = ev->comp,
        .kind = ev->kind != NULL ? ev->kind : "SYSTEM",
        .origin = ev->origin != NULL ? ev->origin : "NONE",
        .msg = ev->msg,
        .has_instance = ev->has_instance,
        .instance = ev->instance,
        .pid = ev->pid,
        .injected = ev->injected,
    };
    if (!valid_token(in.ev) || !valid_token(in.comp) || !valid_token(in.kind) ||
        !valid_token(in.origin)) {
        l->st.invalid++;
        return -EINVAL;
    }
    uint64_t now = 0;
    bool mono_ok = now_mono(l, &now);
    if (!admit(l, mono_ok, now, ev->critical))
        return OC_FLOG_SUPPRESSED;
    maybe_reopen(l, mono_ok, now);
    flush_suppressed(l);
    ensure_room(l);
    return put_line(l, &in);
}

void oc_flog_stats(const struct oc_flog *l, struct oc_flog_stats *out)
{
    if (out == NULL)
        return;
    if (l == NULL || l->magic != FLOG_MAGIC) {
        memset(out, 0, sizeof *out);
        out->state = OC_FLOG_STATE_CLOSED;
        if (l != NULL)
            out->invalid = l->st.invalid;
        return;
    }
    *out = l->st;
}

int oc_flog_close(struct oc_flog *l)
{
    if (l == NULL || l->magic != FLOG_MAGIC || l->st.state == OC_FLOG_STATE_CLOSED)
        return 0;
    flush_suppressed(l);
    char msg[256];
    snprintf(msg, sizeof msg,
             "file_lines=%" PRIu64 " stderr_lines=%" PRIu64 " lost_lines=%" PRIu64
             " suppressed_total=%" PRIu64 " file_fail=%" PRIu64 " stderr_fail=%" PRIu64
             " rotations=%" PRIu64 " reopens=%" PRIu64 " invalid=%" PRIu64 " suppressed_critical=%" PRIu64,
             l->st.file_lines, l->st.stderr_lines, l->st.lost_lines, l->st.suppressed_total,
             l->st.file_fail, l->st.stderr_fail, l->st.rotations, l->st.reopens, l->st.invalid,
             l->st.suppressed_critical_total);
    ensure_room(l);
    int r = put_system_line(l, "LOG_CLOSE", msg);
    int rc = r == OC_FLOG_FILE ? 0 : -(l->st.last_errno != 0 ? l->st.last_errno : EIO);
    close_fd(&l->fd);
    close_fd(&l->dir_fd);
    l->st.state = OC_FLOG_STATE_CLOSED;
    l->st.active_bytes = 0;
    return rc;
}

const char *oc_flog_outcome_name(int outcome)
{
    switch (outcome) {
    case OC_FLOG_FILE: return "FILE";
    case OC_FLOG_SUPPRESSED: return "SUPPRESSED";
    case OC_FLOG_STDERR: return "STDERR";
    case OC_FLOG_LOST: return "LOST";
    default: return "?";
    }
}

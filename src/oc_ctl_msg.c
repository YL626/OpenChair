#include "oc_ctl_msg.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>   /* MSG_TRUNC */

#include "oc_hub.h"      /* enum oc_hub_close_reason (SOURCE_DOWN reason) */
#include "oc_ipc_msg.h"  /* enum oc_reject_reason (HELLO_REJECTED) */
#include "oc_sample.h"   /* enum oc_source, enum oc_origin, enum oc_sample_status */

/* Wire values borrowed from other modules' enums: renumbering them must break
 * the build, not silently change the control protocol. */
static_assert(OC_SOURCE_LIGHT == 1 && OC_SOURCE_DISTANCE == 2, "source wire values");
static_assert(OC_ORIGIN_LIVE == 1 && OC_ORIGIN_SIMULATED == 2 && OC_ORIGIN_REPLAYED == 3,
              "origin wire values");
static_assert(OC_ST_OK == 1 && OC_ST_SATURATED == 2 && OC_ST_IO_ERR == 7, "status wire values");
static_assert(OC_HUB_CLOSE_EOF == 1 && OC_HUB_CLOSE_ERROR == 8, "SOURCE_DOWN reason wire values");
static_assert(OC_REJECT_MALFORMED == 1 && OC_REJECT_NOT_READY == 8, "reject reason wire values");

/* ---- little-endian helpers (explicit shifts; never struct layout) ---- */

static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void put_u64(uint8_t *p, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get_u32(const uint8_t *p)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; i++)
        v |= (uint32_t)p[i] << (8 * i);
    return v;
}

static uint64_t get_u64(const uint8_t *p)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static bool zero_bytes(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (p[i] != 0)
            return false;
    }
    return true;
}

/* ---- per-type tables ---- */

static uint16_t payload_len_for(uint8_t type)
{
    switch (type) {
    case OC_CTL_HEARTBEAT: return OC_CTL_HEARTBEAT_SIZE;
    case OC_CTL_EVENT: return OC_CTL_EVENT_SIZE;
    case OC_CTL_AUTHORIZE: return OC_CTL_AUTHORIZE_SIZE;
    case OC_CTL_AUTHORIZE_ACK: return OC_CTL_AUTHORIZE_ACK_SIZE;
    case OC_CTL_SHUTDOWN: return OC_CTL_SHUTDOWN_SIZE;
    default: return 0;
    }
}

static uint8_t dir_for(uint8_t type)
{
    switch (type) {
    case OC_CTL_HEARTBEAT:
    case OC_CTL_EVENT:
    case OC_CTL_AUTHORIZE_ACK: return OC_CTL_TO_SUPERVISOR;
    default: return OC_CTL_TO_CHILD;
    }
}

static bool role_ok(uint8_t r)
{
    return r == OC_CTL_ROLE_HUB || r == OC_CTL_ROLE_LIGHT || r == OC_CTL_ROLE_DISTANCE;
}

static bool is_reader(uint8_t r)
{
    return r == OC_CTL_ROLE_LIGHT || r == OC_CTL_ROLE_DISTANCE;
}

static bool source_ok(uint64_t v)
{
    return v == OC_SOURCE_LIGHT || v == OC_SOURCE_DISTANCE;
}

/* arg = src | x << 8 with src a source, x in [lo, hi], bits 16..63 zero. */
static bool packed_src_ok(uint64_t arg, unsigned lo, unsigned hi)
{
    const uint64_t x = (arg >> 8) & 0xFFu;
    return (arg >> 16) == 0 && source_ok(arg & 0xFFu) && x >= lo && x <= hi;
}

static bool sample_origin_ok(uint8_t v)
{
    return v == OC_ORIGIN_LIVE || v == OC_ORIGIN_SIMULATED || v == OC_ORIGIN_REPLAYED;
}

static bool channel_ok(const struct oc_ctl_channel *ch)
{
    return ch != NULL && role_ok(ch->child_role) &&
           (ch->dir == OC_CTL_TO_SUPERVISOR || ch->dir == OC_CTL_TO_CHILD);
}

/* ---- structural legality of the logical messages (shared by encode/decode) ---- */

static bool heartbeat_ok(const struct oc_ctl_heartbeat *m)
{
    if (!role_ok(m->role) || m->state < OC_CTL_STATE_STARTING || m->state > OC_CTL_STATE_STOPPING)
        return false;
    if (m->session_id == 0 || m->pid == 0 || m->pid > OC_CTL_MAX_PID)
        return false;
    const uint64_t *c = m->c;
    if (m->role == OC_CTL_ROLE_HUB) { /* c4: status bits; STORE_FAILED and STORE_OK exclude each other */
        const uint64_t both = OC_CTL_HUB_STORE_FAILED | OC_CTL_HUB_STORE_OK;
        return c[4] <= (OC_CTL_HUB_LIGHT_ACTIVE | OC_CTL_HUB_DISTANCE_ACTIVE | both | OC_CTL_HUB_LIGHT_VALID |
                        OC_CTL_HUB_DISTANCE_VALID) &&
               (c[4] & both) != both;
    }
    /* Reader: sent + not sent <= attempted (written to avoid overflow), non-OK <= attempted. */
    return c[1] <= c[0] && c[2] <= c[0] - c[1] && c[3] <= c[0];
}

static bool event_ok(const struct oc_ctl_event *m)
{
    if (!role_ok(m->role) || m->session_id == 0 || (m->flags & ~OC_CTL_EVF_INJECTED) != 0)
        return false;
    const uint64_t a0 = m->arg0, a1 = m->arg1;
    const bool hub = m->role == OC_CTL_ROLE_HUB;
    switch (m->code) {
    case OC_CTL_EV_READY:
        return a0 == 0 && a1 == 0;
    case OC_CTL_EV_SENSOR_FAIL:
        return is_reader(m->role) && a0 >= OC_ST_SATURATED && a0 <= OC_ST_IO_ERR && a1 >= 1;
    case OC_CTL_EV_SENSOR_OK:
        return is_reader(m->role) && a0 >= 1 && a1 == 0;
    case OC_CTL_EV_SOURCE_UP:
        return hub && source_ok(a0) && a1 <= UINT32_MAX;
    case OC_CTL_EV_SOURCE_DOWN:
        return hub && packed_src_ok(a0, OC_HUB_CLOSE_EOF, OC_HUB_CLOSE_ERROR) && a1 <= UINT32_MAX;
    case OC_CTL_EV_STORE_FAIL:
        return hub && a0 >= 1 && a0 <= OC_CTL_MAX_ERRNO && a1 == 0;
    case OC_CTL_EV_STORE_RECOVER:
        return hub;
    case OC_CTL_EV_FATAL:
        return a0 <= 255u && a1 <= OC_CTL_MAX_ERRNO;
    case OC_CTL_EV_FIRST_SAMPLE:
        return hub && packed_src_ok(a0, OC_ST_OK, OC_ST_IO_ERR) && a1 <= UINT32_MAX;
    case OC_CTL_EV_HELLO_REJECTED:
        return is_reader(m->role) && a0 >= OC_REJECT_MALFORMED && a0 <= OC_REJECT_NOT_READY && a1 == 0;
    case OC_CTL_EV_SOURCE_VALID:
        return hub && source_ok(a0) && a1 <= UINT32_MAX;
    default:
        return false;
    }
}

static bool authorize_ok(const struct oc_ctl_authorize *m)
{
    return source_ok(m->source) && sample_origin_ok(m->origin) && m->session_id != 0;
}

static bool ack_ok(const struct oc_ctl_authorize_ack *m)
{
    if (!source_ok(m->source) || m->session_id == 0)
        return false;
    if (m->result < OC_CTL_AUTH_APPLIED || m->result > OC_CTL_AUTH_ORIGIN_MISMATCH)
        return false;
    if (m->result == OC_CTL_AUTH_ERROR)
        return m->err >= 1 && m->err <= OC_CTL_MAX_ERRNO;
    return m->err == 0;
}

static bool shutdown_ok(const struct oc_ctl_shutdown *m)
{
    return m->reason >= OC_CTL_SHUT_NORMAL && m->reason <= OC_CTL_SHUT_INJECTED &&
           m->session_id != 0 && m->grace_ms >= 1 && m->grace_ms <= OC_CTL_MAX_GRACE_MS;
}

static bool msg_ok(const struct oc_ctl_msg *m)
{
    switch (m->type) {
    case OC_CTL_HEARTBEAT: return heartbeat_ok(&m->u.hb);
    case OC_CTL_EVENT: return event_ok(&m->u.ev);
    case OC_CTL_AUTHORIZE: return authorize_ok(&m->u.auth);
    case OC_CTL_AUTHORIZE_ACK: return ack_ok(&m->u.ack);
    case OC_CTL_SHUTDOWN: return shutdown_ok(&m->u.shut);
    default: return false;
    }
}

/* Channel policy for a structurally valid message: direction, the roles that
 * may use the type, and a child's self-declared role. */
static bool channel_allows(const struct oc_ctl_msg *m, const struct oc_ctl_channel *ch)
{
    if (dir_for(m->type) != ch->dir)
        return false;
    switch (m->type) {
    case OC_CTL_HEARTBEAT: return m->u.hb.role == ch->child_role;
    case OC_CTL_EVENT: return m->u.ev.role == ch->child_role;
    case OC_CTL_AUTHORIZE:
    case OC_CTL_AUTHORIZE_ACK: return ch->child_role == OC_CTL_ROLE_HUB;
    default: return true;   /* SHUTDOWN: any child */
    }
}

/* ---- encode ---- */

static void encode_payload(const struct oc_ctl_msg *m, uint8_t *p)
{
    switch (m->type) {
    case OC_CTL_HEARTBEAT: {
        const struct oc_ctl_heartbeat *h = &m->u.hb;
        p[0] = h->role;
        p[1] = h->state;
        put_u32(p + 4, h->instance);
        put_u64(p + 8, h->session_id);
        put_u32(p + 16, h->hb_seq);
        put_u32(p + 20, h->pid);
        put_u64(p + 24, h->mono_ns);
        put_u32(p + 32, h->rss_kib);
        for (unsigned k = 0; k < OC_CTL_HB_COUNTERS; k++)
            put_u64(p + 40 + 8 * k, h->c[k]);
        break;
    }
    case OC_CTL_EVENT: {
        const struct oc_ctl_event *e = &m->u.ev;
        p[0] = e->role;
        p[1] = e->flags;
        put_u16(p + 2, e->code);
        put_u32(p + 4, e->instance);
        put_u64(p + 8, e->session_id);
        put_u32(p + 16, e->ev_seq);
        put_u64(p + 24, e->mono_ns);
        put_u64(p + 32, e->arg0);
        put_u64(p + 40, e->arg1);
        break;
    }
    case OC_CTL_AUTHORIZE: {
        const struct oc_ctl_authorize *a = &m->u.auth;
        p[0] = a->source;
        p[1] = a->origin;
        put_u32(p + 4, a->instance);
        put_u64(p + 8, a->session_id);
        put_u32(p + 16, a->auth_seq);
        break;
    }
    case OC_CTL_AUTHORIZE_ACK: {
        const struct oc_ctl_authorize_ack *a = &m->u.ack;
        p[0] = a->source;
        p[1] = a->result;
        put_u32(p + 4, a->instance);
        put_u64(p + 8, a->session_id);
        put_u32(p + 16, a->auth_seq);
        put_u32(p + 20, a->err);
        break;
    }
    default: {   /* OC_CTL_SHUTDOWN (msg_ok has rejected anything else) */
        const struct oc_ctl_shutdown *s = &m->u.shut;
        p[0] = s->reason;
        put_u32(p + 4, s->instance);
        put_u64(p + 8, s->session_id);
        put_u32(p + 16, s->grace_ms);
        break;
    }
    }
}

int oc_ctl_encode(const struct oc_ctl_msg *m, const struct oc_ctl_channel *ch, uint8_t *out,
                  size_t cap, size_t *n_out)
{
    if (m == NULL || out == NULL || n_out == NULL || !channel_ok(ch))
        return -EINVAL;
    if (!msg_ok(m))
        return -EINVAL;
    if (!channel_allows(m, ch))
        return -EPERM;
    const uint16_t pl = payload_len_for(m->type);
    const size_t total = (size_t)OC_CTL_HEADER_SIZE + pl;
    if (cap < total)
        return -EMSGSIZE;
    uint8_t tmp[OC_CTL_MAX_MSG];
    memset(tmp, 0, total);   /* every reserved byte is 0 */
    tmp[0] = OC_CTL_VERSION;
    tmp[1] = m->type;
    put_u16(tmp + 2, pl);
    encode_payload(m, tmp + OC_CTL_HEADER_SIZE);
    memcpy(out, tmp, total);
    *n_out = total;
    return 0;
}

/* ---- decode ---- */

/* Parses the payload of `type` into *m and checks its reserved bytes.
 * Returns false if a reserved byte is nonzero. */
static bool decode_payload(uint8_t type, const uint8_t *p, struct oc_ctl_msg *m)
{
    memset(m, 0, sizeof *m);
    m->type = type;
    switch (type) {
    case OC_CTL_HEARTBEAT: {
        if (!zero_bytes(p + 2, 2) || !zero_bytes(p + 36, 4))
            return false;
        struct oc_ctl_heartbeat *h = &m->u.hb;
        h->role = p[0];
        h->state = p[1];
        h->instance = get_u32(p + 4);
        h->session_id = get_u64(p + 8);
        h->hb_seq = get_u32(p + 16);
        h->pid = get_u32(p + 20);
        h->mono_ns = get_u64(p + 24);
        h->rss_kib = get_u32(p + 32);
        for (unsigned k = 0; k < OC_CTL_HB_COUNTERS; k++)
            h->c[k] = get_u64(p + 40 + 8 * k);
        return true;
    }
    case OC_CTL_EVENT: {
        if (!zero_bytes(p + 20, 4))
            return false;
        struct oc_ctl_event *e = &m->u.ev;
        e->role = p[0];
        e->flags = p[1];   /* undefined flag bits are rejected by event_ok */
        e->code = get_u16(p + 2);
        e->instance = get_u32(p + 4);
        e->session_id = get_u64(p + 8);
        e->ev_seq = get_u32(p + 16);
        e->mono_ns = get_u64(p + 24);
        e->arg0 = get_u64(p + 32);
        e->arg1 = get_u64(p + 40);
        return true;
    }
    case OC_CTL_AUTHORIZE: {
        if (!zero_bytes(p + 2, 2) || !zero_bytes(p + 20, 4))
            return false;
        struct oc_ctl_authorize *a = &m->u.auth;
        a->source = p[0];
        a->origin = p[1];
        a->instance = get_u32(p + 4);
        a->session_id = get_u64(p + 8);
        a->auth_seq = get_u32(p + 16);
        return true;
    }
    case OC_CTL_AUTHORIZE_ACK: {
        if (!zero_bytes(p + 2, 2))
            return false;
        struct oc_ctl_authorize_ack *a = &m->u.ack;
        a->source = p[0];
        a->result = p[1];
        a->instance = get_u32(p + 4);
        a->session_id = get_u64(p + 8);
        a->auth_seq = get_u32(p + 16);
        a->err = get_u32(p + 20);
        return true;
    }
    default: {   /* OC_CTL_SHUTDOWN */
        if (!zero_bytes(p + 1, 3) || !zero_bytes(p + 20, 4))
            return false;
        struct oc_ctl_shutdown *s = &m->u.shut;
        s->reason = p[0];
        s->instance = get_u32(p + 4);
        s->session_id = get_u64(p + 8);
        s->grace_ms = get_u32(p + 16);
        return true;
    }
    }
}

int oc_ctl_decode(const uint8_t *buf, size_t len, const struct oc_ctl_channel *ch,
                  struct oc_ctl_msg *out)
{
    if (buf == NULL || out == NULL || !channel_ok(ch))
        return -EINVAL;
    if (len == 0)
        return -EMSGSIZE;
    /* Version first, for any length: the rest cannot be interpreted otherwise. */
    if (buf[0] != OC_CTL_VERSION)
        return -EPROTONOSUPPORT;
    if (len < OC_CTL_HEADER_SIZE || len > OC_CTL_MAX_MSG)
        return -EMSGSIZE;
    if (len != (size_t)OC_CTL_HEADER_SIZE + get_u16(buf + 2))
        return -EMSGSIZE;                 /* truncated, or bytes after the payload */
    const uint8_t type = buf[1];
    const uint16_t want = payload_len_for(type);
    if (want == 0)
        return -EBADMSG;                  /* unknown type (incl. every data-plane type) */
    if (get_u16(buf + 2) != want)
        return -EBADMSG;                  /* each type has exactly one legal length */

    struct oc_ctl_msg m;
    if (!decode_payload(type, buf + OC_CTL_HEADER_SIZE, &m) || !msg_ok(&m))
        return -EBADMSG;
    if (!channel_allows(&m, ch))
        return -EPERM;
    *out = m;
    return 0;
}

int oc_ctl_decode_received(const uint8_t *buf, size_t cap, size_t n, int msg_flags,
                           const struct oc_ctl_channel *ch, struct oc_ctl_msg *out)
{
    if (buf == NULL || cap == 0 || out == NULL || !channel_ok(ch))
        return -EINVAL;
    if (n == 0)
        return -EMSGSIZE;
    if (n > cap || (msg_flags & MSG_TRUNC) != 0) {
        /* Truncated: never decode the prefix. Only the version byte is read. */
        return buf[0] != OC_CTL_VERSION ? -EPROTONOSUPPORT : -EMSGSIZE;
    }
    return oc_ctl_decode(buf, n, ch, out);   /* n <= cap */
}

/* ---- identity ---- */

enum oc_ctl_identity oc_ctl_identity_check(const struct oc_ctl_msg *m, uint64_t session,
                                           uint32_t instance, uint32_t pid)
{
    if (m == NULL)
        return OC_CTL_ID_INVALID;
    uint64_t s;
    uint32_t inst;
    bool check_inst = true;
    switch (m->type) {
    case OC_CTL_HEARTBEAT: s = m->u.hb.session_id; inst = m->u.hb.instance; break;
    case OC_CTL_EVENT: s = m->u.ev.session_id; inst = m->u.ev.instance; break;
    case OC_CTL_SHUTDOWN: s = m->u.shut.session_id; inst = m->u.shut.instance; break;
    case OC_CTL_AUTHORIZE: s = m->u.auth.session_id; inst = 0; check_inst = false; break;
    case OC_CTL_AUTHORIZE_ACK: s = m->u.ack.session_id; inst = 0; check_inst = false; break;
    default: return OC_CTL_ID_INVALID;
    }
    if (s != session)
        return OC_CTL_ID_SESSION_MISMATCH;
    if (check_inst && inst != instance)
        return OC_CTL_ID_INSTANCE_MISMATCH;
    if (m->type == OC_CTL_HEARTBEAT && m->u.hb.pid != pid)
        return OC_CTL_ID_PID_MISMATCH;
    return OC_CTL_ID_OK;
}

/* ---- names ---- */

const char *oc_ctl_type_name(uint8_t type)
{
    switch (type) {
    case OC_CTL_HEARTBEAT: return "HEARTBEAT";
    case OC_CTL_EVENT: return "EVENT";
    case OC_CTL_AUTHORIZE: return "AUTHORIZE";
    case OC_CTL_AUTHORIZE_ACK: return "AUTHORIZE_ACK";
    case OC_CTL_SHUTDOWN: return "SHUTDOWN";
    default: return "?";
    }
}

const char *oc_ctl_event_name(uint16_t code)
{
    switch (code) {
    case OC_CTL_EV_READY: return "READY";
    case OC_CTL_EV_SENSOR_FAIL: return "SENSOR_FAIL";
    case OC_CTL_EV_SENSOR_OK: return "SENSOR_OK";
    case OC_CTL_EV_SOURCE_UP: return "SOURCE_UP";
    case OC_CTL_EV_SOURCE_DOWN: return "SOURCE_DOWN";
    case OC_CTL_EV_STORE_FAIL: return "STORE_FAIL";
    case OC_CTL_EV_STORE_RECOVER: return "STORE_RECOVER";
    case OC_CTL_EV_FATAL: return "FATAL";
    case OC_CTL_EV_FIRST_SAMPLE: return "FIRST_SAMPLE";
    case OC_CTL_EV_HELLO_REJECTED: return "HELLO_REJECTED";
    case OC_CTL_EV_SOURCE_VALID: return "SOURCE_VALID";
    default: return "?";
    }
}

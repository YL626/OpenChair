/* Tests for the supervisor <-> child control-message codec (include/oc_ctl_msg.h),
 * S4 slice 3.
 *
 * Every input is a synthetic byte string or struct built here; nothing is a
 * sensor measurement. One scenario uses a real AF_UNIX SOCK_SEQPACKET
 * socketpair to check the kernel behaviour the integration rule relies on
 * (MSG_TRUNC, zero-length datagrams vs EOF, POLLHUP and ECONNRESET with data
 * still queued, SCM_RIGHTS without an ancillary buffer). No file or hardware is touched.
 *
 * Error contract under test: 0 or a negative errno; on any error the output
 * buffer / struct is left byte-for-byte unchanged. */
#define _GNU_SOURCE

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <linux/sockios.h>   /* SIOCINQ */

#include "oc_ctl_msg.h"
#include "oc_ipc_msg.h"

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

#define SESSION 0x1122334455667788ull

static const struct oc_ctl_channel CH_LIGHT_UP = {OC_CTL_ROLE_LIGHT, OC_CTL_TO_SUPERVISOR};
static const struct oc_ctl_channel CH_LIGHT_DOWN = {OC_CTL_ROLE_LIGHT, OC_CTL_TO_CHILD};
static const struct oc_ctl_channel CH_DIST_UP = {OC_CTL_ROLE_DISTANCE, OC_CTL_TO_SUPERVISOR};
static const struct oc_ctl_channel CH_HUB_UP = {OC_CTL_ROLE_HUB, OC_CTL_TO_SUPERVISOR};
static const struct oc_ctl_channel CH_HUB_DOWN = {OC_CTL_ROLE_HUB, OC_CTL_TO_CHILD};

/* ---- golden datagrams (hand-written from the documented offsets) ---- */

static const uint8_t golden_hb[84] = {
    0x01, 0x41, 0x50, 0x00,                                  /* v1, HEARTBEAT, 80 */
    0x02, 0x02, 0x00, 0x00,                                  /* role light, READY, rsv */
    0x0D, 0x0C, 0x0B, 0x0A,                                  /* instance */
    0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,          /* session */
    0x04, 0x03, 0x02, 0x01,                                  /* hb_seq */
    0x34, 0x12, 0x00, 0x00,                                  /* pid */
    0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,          /* mono_ns */
    0x00, 0x20, 0x00, 0x00,                                  /* rss_kib */
    0x00, 0x00, 0x00, 0x00,                                  /* rsv */
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF0,          /* c0 attempted */
    0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,          /* c1 sent */
    0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00, 0x00,          /* c2 not sent */
    0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,          /* c3 non-OK */
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};         /* c4 overruns */

static const uint8_t golden_ev[52] = {
    0x01, 0x42, 0x30, 0x00,                                  /* v1, EVENT, 48 */
    0x03, 0x00, 0x02, 0x00,                                  /* role distance, flags 0, SENSOR_FAIL */
    0x09, 0x00, 0x00, 0x00,                                  /* instance */
    0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,          /* session */
    0x05, 0x00, 0x00, 0x00,                                  /* ev_seq */
    0x00, 0x00, 0x00, 0x00,                                  /* rsv */
    0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,          /* mono_ns */
    0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,          /* arg0 = TIMEOUT */
    0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};         /* arg1 = 3 */

/* Hub event with the INJECTED flag and a packed argument. */
static const uint8_t golden_ev_hub[52] = {
    0x01, 0x42, 0x30, 0x00,                                  /* v1, EVENT, 48 */
    0x01, 0x01, 0x09, 0x00,                                  /* role hub, INJECTED, FIRST_SAMPLE */
    0x02, 0x00, 0x00, 0x00,                                  /* hub instance */
    0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,          /* session */
    0x11, 0x00, 0x00, 0x00,                                  /* ev_seq */
    0x00, 0x00, 0x00, 0x00,                                  /* rsv */
    0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,          /* mono_ns */
    0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,          /* arg0 = light | TIMEOUT << 8 */
    0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};         /* arg1 = reader instance 7 */

static const uint8_t golden_auth[28] = {
    0x01, 0x43, 0x18, 0x00,                                  /* v1, AUTHORIZE, 24 */
    0x01, 0x02, 0x00, 0x00,                                  /* light, SIMULATED, rsv */
    0x07, 0x00, 0x00, 0x00,                                  /* reader instance */
    0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,          /* session */
    0x03, 0x00, 0x00, 0x00,                                  /* auth_seq */
    0x00, 0x00, 0x00, 0x00};                                 /* rsv */

static const uint8_t golden_ack[28] = {
    0x01, 0x44, 0x18, 0x00,                                  /* v1, AUTHORIZE_ACK, 24 */
    0x01, 0x01, 0x00, 0x00,                                  /* light, APPLIED, rsv */
    0x07, 0x00, 0x00, 0x00,
    0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
    0x03, 0x00, 0x00, 0x00,                                  /* auth_seq */
    0x00, 0x00, 0x00, 0x00};                                 /* err */

static const uint8_t golden_shut[28] = {
    0x01, 0x45, 0x18, 0x00,                                  /* v1, SHUTDOWN, 24 */
    0x02, 0x00, 0x00, 0x00,                                  /* RESTART, rsv */
    0x0D, 0x0C, 0x0B, 0x0A,                                  /* instance */
    0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11,
    0xD0, 0x07, 0x00, 0x00,                                  /* grace 2000 ms */
    0x00, 0x00, 0x00, 0x00};                                 /* rsv */

static struct oc_ctl_msg good_hb(void)
{
    struct oc_ctl_msg m = {.type = OC_CTL_HEARTBEAT};
    m.u.hb = (struct oc_ctl_heartbeat){
        .role = OC_CTL_ROLE_LIGHT, .state = OC_CTL_STATE_READY, .instance = 0x0A0B0C0D,
        .session_id = SESSION, .hb_seq = 0x01020304, .pid = 0x1234,
        .mono_ns = 0x0102030405060708ull, .rss_kib = 0x2000,
        .c = {0xF000000000000000ull, 0x100, 0xFFFFFFFFull, 0x0102030405060708ull, UINT64_MAX}};
    return m;
}

static struct oc_ctl_msg good_ev(void)
{
    struct oc_ctl_msg m = {.type = OC_CTL_EVENT};
    m.u.ev = (struct oc_ctl_event){
        .role = OC_CTL_ROLE_DISTANCE, .code = OC_CTL_EV_SENSOR_FAIL, .instance = 9,
        .session_id = SESSION, .ev_seq = 5, .mono_ns = 0x0102030405060708ull, .arg0 = 4,
        .arg1 = 3};
    return m;
}

static struct oc_ctl_msg good_ev_hub(void)
{
    struct oc_ctl_msg m = {.type = OC_CTL_EVENT};
    m.u.ev = (struct oc_ctl_event){
        .role = OC_CTL_ROLE_HUB, .flags = OC_CTL_EVF_INJECTED, .code = OC_CTL_EV_FIRST_SAMPLE,
        .instance = 2, .session_id = SESSION, .ev_seq = 0x11, .mono_ns = 0x0102030405060708ull,
        .arg0 = OC_SOURCE_LIGHT | (OC_ST_TIMEOUT << 8), .arg1 = 7};
    return m;
}

static struct oc_ctl_msg good_auth(void)
{
    struct oc_ctl_msg m = {.type = OC_CTL_AUTHORIZE};
    m.u.auth = (struct oc_ctl_authorize){.source = OC_SOURCE_LIGHT, .origin = OC_ORIGIN_SIMULATED,
                                         .instance = 7, .session_id = SESSION, .auth_seq = 3};
    return m;
}

static struct oc_ctl_msg good_ack(void)
{
    struct oc_ctl_msg m = {.type = OC_CTL_AUTHORIZE_ACK};
    m.u.ack = (struct oc_ctl_authorize_ack){.source = OC_SOURCE_LIGHT, .result = OC_CTL_AUTH_APPLIED,
                                            .instance = 7, .session_id = SESSION, .auth_seq = 3};
    return m;
}

static struct oc_ctl_msg good_shut(void)
{
    struct oc_ctl_msg m = {.type = OC_CTL_SHUTDOWN};
    m.u.shut = (struct oc_ctl_shutdown){.reason = OC_CTL_SHUT_RESTART, .instance = 0x0A0B0C0D,
                                        .session_id = SESSION, .grace_ms = 2000};
    return m;
}

struct golden {
    const char *name;
    const uint8_t *bytes;
    size_t len;
    struct oc_ctl_channel ch;
    struct oc_ctl_msg (*make)(void);
};

static const struct golden G[] = {
    {"HEARTBEAT", golden_hb, sizeof golden_hb, {OC_CTL_ROLE_LIGHT, OC_CTL_TO_SUPERVISOR}, good_hb},
    {"EVENT", golden_ev, sizeof golden_ev, {OC_CTL_ROLE_DISTANCE, OC_CTL_TO_SUPERVISOR}, good_ev},
    {"AUTHORIZE", golden_auth, sizeof golden_auth, {OC_CTL_ROLE_HUB, OC_CTL_TO_CHILD}, good_auth},
    {"AUTHORIZE_ACK", golden_ack, sizeof golden_ack, {OC_CTL_ROLE_HUB, OC_CTL_TO_SUPERVISOR}, good_ack},
    {"SHUTDOWN", golden_shut, sizeof golden_shut, {OC_CTL_ROLE_LIGHT, OC_CTL_TO_CHILD}, good_shut},
    {"EVENT(hub)", golden_ev_hub, sizeof golden_ev_hub, {OC_CTL_ROLE_HUB, OC_CTL_TO_SUPERVISOR}, good_ev_hub},
};
#define NG (sizeof G / sizeof G[0])

/* Field-by-field equality of two logical messages (the structs have padding,
 * so memcmp of them is not meaningful). */
static bool msg_eq(const struct oc_ctl_msg *a, const struct oc_ctl_msg *b)
{
    if (a->type != b->type)
        return false;
    switch (a->type) {
    case OC_CTL_HEARTBEAT: {
        const struct oc_ctl_heartbeat *x = &a->u.hb, *y = &b->u.hb;
        for (unsigned k = 0; k < OC_CTL_HB_COUNTERS; k++) {
            if (x->c[k] != y->c[k])
                return false;
        }
        return x->role == y->role && x->state == y->state && x->instance == y->instance &&
               x->session_id == y->session_id && x->hb_seq == y->hb_seq && x->pid == y->pid &&
               x->mono_ns == y->mono_ns && x->rss_kib == y->rss_kib;
    }
    case OC_CTL_EVENT: {
        const struct oc_ctl_event *x = &a->u.ev, *y = &b->u.ev;
        return x->role == y->role && x->flags == y->flags && x->code == y->code &&
               x->instance == y->instance && x->session_id == y->session_id &&
               x->ev_seq == y->ev_seq && x->mono_ns == y->mono_ns && x->arg0 == y->arg0 &&
               x->arg1 == y->arg1;
    }
    case OC_CTL_AUTHORIZE: {
        const struct oc_ctl_authorize *x = &a->u.auth, *y = &b->u.auth;
        return x->source == y->source && x->origin == y->origin && x->instance == y->instance &&
               x->session_id == y->session_id && x->auth_seq == y->auth_seq;
    }
    case OC_CTL_AUTHORIZE_ACK: {
        const struct oc_ctl_authorize_ack *x = &a->u.ack, *y = &b->u.ack;
        return x->source == y->source && x->result == y->result && x->instance == y->instance &&
               x->session_id == y->session_id && x->auth_seq == y->auth_seq && x->err == y->err;
    }
    case OC_CTL_SHUTDOWN: {
        const struct oc_ctl_shutdown *x = &a->u.shut, *y = &b->u.shut;
        return x->reason == y->reason && x->instance == y->instance &&
               x->session_id == y->session_id && x->grace_ms == y->grace_ms;
    }
    default:
        return false;
    }
}

/* Decodes and checks the result; on error verifies `out` is untouched. */
static void expect_decode(const uint8_t *buf, size_t len, const struct oc_ctl_channel *ch, int want,
                          int line)
{
    struct oc_ctl_msg out, before;
    memset(&out, 0xA5, sizeof out);
    memcpy(&before, &out, sizeof out);
    int rc = oc_ctl_decode(buf, len, ch, &out);
    if (rc != want) {
        fprintf(stderr, "FAIL line %d: decode len %zu -> %d, want %d\n", line, len, rc, want);
        failures++;
    }
    if (rc != 0 && memcmp(&out, &before, sizeof out) != 0) {
        fprintf(stderr, "FAIL line %d: output modified on error %d\n", line, rc);
        failures++;
    }
}
#define EXPECT(buf, len, ch, want) expect_decode((buf), (len), (ch), (want), __LINE__)

/* Copy of golden g with payload byte `off` set to v; returns the length. */
static size_t mutated(const struct golden *g, size_t off, uint8_t v, uint8_t *out)
{
    memcpy(out, g->bytes, g->len);
    out[OC_CTL_HEADER_SIZE + off] = v;
    return g->len;
}

static void put_le(uint8_t *p, uint64_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* ---- scenarios ---- */

static void test_constants(void)
{
    CHECK(OC_CTL_MAX_MSG == 84u);
    CHECK(OC_CTL_HB_COUNTERS == 5u && OC_CTL_MAX_PID == 0x7FFFFFFFu);
    CHECK(OC_CTL_RECV_CAP > OC_CTL_MAX_MSG);
    CHECK(sizeof golden_hb == OC_CTL_HEADER_SIZE + OC_CTL_HEARTBEAT_SIZE);
    CHECK(sizeof golden_ev == OC_CTL_HEADER_SIZE + OC_CTL_EVENT_SIZE);
    CHECK(sizeof golden_auth == OC_CTL_HEADER_SIZE + OC_CTL_AUTHORIZE_SIZE);
    CHECK(sizeof golden_ack == OC_CTL_HEADER_SIZE + OC_CTL_AUTHORIZE_ACK_SIZE);
    CHECK(sizeof golden_shut == OC_CTL_HEADER_SIZE + OC_CTL_SHUTDOWN_SIZE);
    /* No overlap with the data-plane types. */
    CHECK((int)OC_CTL_HEARTBEAT > (int)OC_MSG_BYE && OC_CTL_HEADER_SIZE == OC_MSG_HEADER_SIZE);
    CHECK(strcmp(oc_ctl_type_name(OC_CTL_AUTHORIZE), "AUTHORIZE") == 0);
    CHECK(strcmp(oc_ctl_type_name(0x99), "?") == 0);
    CHECK(strcmp(oc_ctl_event_name(OC_CTL_EV_STORE_FAIL), "STORE_FAIL") == 0);
    CHECK(strcmp(oc_ctl_event_name(OC_CTL_EV_FIRST_SAMPLE), "FIRST_SAMPLE") == 0);
    CHECK(strcmp(oc_ctl_event_name(OC_CTL_EV_HELLO_REJECTED), "HELLO_REJECTED") == 0);
    CHECK(strcmp(oc_ctl_event_name(0), "?") == 0);
    CHECK(strcmp(oc_ctl_event_name(OC_CTL_EV_SOURCE_VALID), "SOURCE_VALID") == 0);
    CHECK(strcmp(oc_ctl_event_name(12), "?") == 0);
}

static void test_golden_encode(void)
{
    for (size_t i = 0; i < NG; i++) {
        uint8_t buf[OC_CTL_RECV_CAP];
        size_t n = 0;
        struct oc_ctl_msg m = G[i].make();
        int rc = oc_ctl_encode(&m, &G[i].ch, buf, sizeof buf, &n);
        CHECK(rc == 0);
        CHECK(n == G[i].len);
        if (rc != 0 || n != G[i].len || memcmp(buf, G[i].bytes, n) != 0) {
            fprintf(stderr, "  golden encode mismatch: %s\n", G[i].name);
            failures++;
        }
    }
}

static void test_golden_decode_roundtrip(void)
{
    for (size_t i = 0; i < NG; i++) {
        struct oc_ctl_msg out;
        memset(&out, 0, sizeof out);
        CHECK(oc_ctl_decode(G[i].bytes, G[i].len, &G[i].ch, &out) == 0);
        struct oc_ctl_msg want = G[i].make();
        if (!msg_eq(&out, &want)) {
            fprintf(stderr, "  decoded fields differ: %s\n", G[i].name);
            failures++;
        }
    }
}

/* Extremes survive a round trip: instance 0 and UINT32_MAX, the largest pid,
 * full 64-bit counters (within the reader invariants), every hub status bit. */
static void test_extreme_values_roundtrip(void)
{
    struct oc_ctl_msg m = good_hb();
    m.u.hb.instance = 0;
    m.u.hb.hb_seq = UINT32_MAX;
    m.u.hb.pid = OC_CTL_MAX_PID;
    m.u.hb.mono_ns = UINT64_MAX;
    m.u.hb.rss_kib = UINT32_MAX;
    m.u.hb.session_id = UINT64_MAX;
    m.u.hb.c[0] = UINT64_MAX;
    m.u.hb.c[1] = UINT64_MAX - 5;
    m.u.hb.c[2] = 5;                 /* c1 + c2 == c0 exactly */
    m.u.hb.c[3] = UINT64_MAX;        /* c3 == c0 */
    m.u.hb.c[4] = UINT64_MAX;
    uint8_t buf[OC_CTL_RECV_CAP];
    size_t n;
    CHECK(oc_ctl_encode(&m, &CH_LIGHT_UP, buf, sizeof buf, &n) == 0);
    struct oc_ctl_msg out;
    CHECK(oc_ctl_decode(buf, n, &CH_LIGHT_UP, &out) == 0);
    CHECK(msg_eq(&out, &m));
    /* Every counter lands at its own offset (c4 included). */
    for (unsigned k = 1; k < OC_CTL_HB_COUNTERS; k++) {
        struct oc_ctl_msg z = good_hb();
        for (unsigned j = 0; j < OC_CTL_HB_COUNTERS; j++)
            z.u.hb.c[j] = 0;
        z.u.hb.c[0] = 0x55;   /* keeps c1, c2, c3 = 0x55 within the invariants */
        z.u.hb.c[k] = 0x55;
        CHECK(oc_ctl_encode(&z, &CH_LIGHT_UP, buf, sizeof buf, &n) == 0);
        CHECK(n == OC_CTL_MAX_MSG);
        for (unsigned j = 0; j < 8 * OC_CTL_HB_COUNTERS; j++) {
            uint8_t want = (j % 8 == 0 && (j / 8 == 0 || j / 8 == k)) ? 0x55 : 0;
            if (buf[OC_CTL_HEADER_SIZE + 40 + j] != want) {
                fprintf(stderr, "FAIL counter %u: byte %u = 0x%02x\n", k, j, buf[OC_CTL_HEADER_SIZE + 40 + j]);
                failures++;
            }
        }
    }

    /* Hub: per-source counts are independent, all status bits set. */
    struct oc_ctl_msg h = good_hb();
    h.u.hb.role = OC_CTL_ROLE_HUB;
    h.u.hb.c[0] = 3;
    h.u.hb.c[1] = UINT64_MAX;
    h.u.hb.c[2] = UINT64_MAX;
    h.u.hb.c[3] = UINT64_MAX;
    h.u.hb.c[4] = OC_CTL_HUB_LIGHT_ACTIVE | OC_CTL_HUB_DISTANCE_ACTIVE | OC_CTL_HUB_STORE_OK | OC_CTL_HUB_LIGHT_VALID |
                  OC_CTL_HUB_DISTANCE_VALID;                 /* S4.5D */
    CHECK(oc_ctl_encode(&h, &CH_HUB_UP, buf, sizeof buf, &n) == 0);
    CHECK(oc_ctl_decode(buf, n, &CH_HUB_UP, &out) == 0 && msg_eq(&out, &h));

    struct oc_ctl_msg a = good_auth();
    a.u.auth.instance = UINT32_MAX;
    a.u.auth.origin = OC_ORIGIN_LIVE;
    a.u.auth.source = OC_SOURCE_DISTANCE;
    CHECK(oc_ctl_encode(&a, &CH_HUB_DOWN, buf, sizeof buf, &n) == 0);
    CHECK(oc_ctl_decode(buf, n, &CH_HUB_DOWN, &out) == 0 && out.u.auth.instance == UINT32_MAX);
}

static void test_truncated_trailing_oversized(void)
{
    for (size_t i = 0; i < NG; i++) {
        for (size_t len = 0; len < G[i].len; len++)
            EXPECT(G[i].bytes, len, &G[i].ch, -EMSGSIZE);   /* every truncation */
        uint8_t buf[256];
        memcpy(buf, G[i].bytes, G[i].len);
        buf[G[i].len] = 0;
        EXPECT(buf, G[i].len + 1, &G[i].ch, -EMSGSIZE);       /* one trailing byte */
    }
    /* Oversized datagrams whose header is self-consistent are still rejected. */
    uint8_t big[256];
    memset(big, 0, sizeof big);
    for (size_t len = OC_CTL_MAX_MSG + 1; len <= sizeof big; len += 7) {
        big[0] = OC_CTL_VERSION;
        big[1] = OC_CTL_HEARTBEAT;
        put_le(big + 2, len - OC_CTL_HEADER_SIZE, 2);
        EXPECT(big, len, &CH_LIGHT_UP, -EMSGSIZE);
    }
    /* Exactly the maximum (the heartbeat) is fine. */
    EXPECT(golden_hb, OC_CTL_MAX_MSG, &CH_LIGHT_UP, 0);
}

/* A length consistent with the header but not the one legal length for the type. */
static void test_wrong_payload_length_for_type(void)
{
    uint8_t buf[OC_CTL_MAX_MSG];
    const struct {
        uint8_t type;
        uint16_t pl;
        struct oc_ctl_channel ch;
    } cases[] = {
        {OC_CTL_AUTHORIZE, 25, {OC_CTL_ROLE_HUB, OC_CTL_TO_CHILD}},
        {OC_CTL_AUTHORIZE, 23, {OC_CTL_ROLE_HUB, OC_CTL_TO_CHILD}},
        {OC_CTL_AUTHORIZE_ACK, 72, {OC_CTL_ROLE_HUB, OC_CTL_TO_SUPERVISOR}},
        {OC_CTL_HEARTBEAT, 48, {OC_CTL_ROLE_LIGHT, OC_CTL_TO_SUPERVISOR}},
        {OC_CTL_HEARTBEAT, 72, {OC_CTL_ROLE_LIGHT, OC_CTL_TO_SUPERVISOR}},
        {OC_CTL_EVENT, 72, {OC_CTL_ROLE_LIGHT, OC_CTL_TO_SUPERVISOR}},
        {OC_CTL_SHUTDOWN, 0, {OC_CTL_ROLE_LIGHT, OC_CTL_TO_CHILD}},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        memset(buf, 0, sizeof buf);
        buf[0] = OC_CTL_VERSION;
        buf[1] = cases[i].type;
        put_le(buf + 2, cases[i].pl, 2);
        EXPECT(buf, OC_CTL_HEADER_SIZE + cases[i].pl, &cases[i].ch, -EBADMSG);
    }
}

static void test_version_and_unknown_types(void)
{
    uint8_t buf[OC_CTL_MAX_MSG];
    const uint8_t bad_versions[] = {0x00, 0x02, 0x7F, 0xFF};
    for (size_t i = 0; i < NG; i++) {
        for (size_t v = 0; v < sizeof bad_versions; v++) {
            memcpy(buf, G[i].bytes, G[i].len);
            buf[0] = bad_versions[v];
            EXPECT(buf, G[i].len, &G[i].ch, -EPROTONOSUPPORT);
            EXPECT(buf, 1, &G[i].ch, -EPROTONOSUPPORT);   /* checked first, any length */
            EXPECT(buf, 3, &G[i].ch, -EPROTONOSUPPORT);
        }
    }
    uint8_t one = OC_CTL_VERSION;
    EXPECT(&one, 1, &CH_LIGHT_UP, -EMSGSIZE);
    /* Unknown types with a consistent length, including every data-plane type. */
    const uint8_t types[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x40, 0x46, 0x80, 0xFF};
    for (size_t t = 0; t < sizeof types; t++) {
        memset(buf, 0, sizeof buf);
        buf[0] = OC_CTL_VERSION;
        buf[1] = types[t];
        put_le(buf + 2, 24, 2);
        EXPECT(buf, 28, &CH_LIGHT_UP, -EBADMSG);
    }
}

/* Real data-plane datagrams sent on a control channel are rejected. */
static void test_data_plane_messages_rejected(void)
{
    uint8_t buf[OC_IPC_MAX_MSG];
    size_t n = 0;
    struct oc_hello h = {.source = OC_SOURCE_LIGHT, .origin = OC_ORIGIN_SIMULATED,
                         .session_id = SESSION, .instance = 7, .pid = 1234};
    CHECK(oc_ipc_encode_hello(&h, buf, sizeof buf, &n) == 0);
    EXPECT(buf, n, &CH_LIGHT_UP, -EBADMSG);
    EXPECT(buf, n, &CH_HUB_DOWN, -EBADMSG);
    struct oc_sample s = {.t_mono_ns = 1, .seq = 1, .source = OC_SOURCE_LIGHT,
                          .origin = OC_ORIGIN_SIMULATED, .status = OC_ST_OK, .value = 5};
    CHECK(oc_msg_sample_encode(&s, buf, sizeof buf, &n) == 0);
    EXPECT(buf, n, &CH_LIGHT_UP, -EBADMSG);
}

static void test_reserved_bytes(void)
{
    const struct {
        size_t g;
        size_t offs[8];
        size_t n;
    } res[] = {
        {0, {2, 3, 36, 37, 38, 39}, 6},
        {1, {20, 21, 22, 23}, 4},
        {5, {20, 21, 22, 23}, 4},
        {2, {2, 3, 20, 21, 22, 23}, 6},
        {3, {2, 3}, 2},
        {4, {1, 2, 3, 20, 21, 22, 23}, 7},
    };
    uint8_t buf[OC_CTL_MAX_MSG];
    for (size_t i = 0; i < sizeof res / sizeof res[0]; i++) {
        const struct golden *g = &G[res[i].g];
        for (size_t k = 0; k < res[i].n; k++) {
            size_t len = mutated(g, res[i].offs[k], 0x01, buf);
            EXPECT(buf, len, &g->ch, -EBADMSG);
            len = mutated(g, res[i].offs[k], 0x80, buf);
            EXPECT(buf, len, &g->ch, -EBADMSG);
        }
    }
}

/* Every enum and constrained field, out of range, one at a time. */
static void test_field_validation(void)
{
    uint8_t buf[OC_CTL_MAX_MSG];
    const struct golden *hb = &G[0], *ev = &G[1], *au = &G[2], *ak = &G[3], *sh = &G[4];
    /* HEARTBEAT: role, state, session 0, pid 0 */
    EXPECT(buf, mutated(hb, 0, 0, buf), &hb->ch, -EBADMSG);
    EXPECT(buf, mutated(hb, 0, 4, buf), &hb->ch, -EBADMSG);
    EXPECT(buf, mutated(hb, 1, 0, buf), &hb->ch, -EBADMSG);
    EXPECT(buf, mutated(hb, 1, 5, buf), &hb->ch, -EBADMSG);
    memcpy(buf, golden_hb, sizeof golden_hb);
    memset(buf + 4 + 8, 0, 8);
    EXPECT(buf, sizeof golden_hb, &hb->ch, -EBADMSG);
    memcpy(buf, golden_hb, sizeof golden_hb);
    memset(buf + 4 + 20, 0, 4);
    EXPECT(buf, sizeof golden_hb, &hb->ch, -EBADMSG);
    /* pid: 1..INT32_MAX (never a negative pid_t such as -1) */
    memcpy(buf, golden_hb, sizeof golden_hb);
    put_le(buf + 4 + 20, OC_CTL_MAX_PID, 4);
    EXPECT(buf, sizeof golden_hb, &hb->ch, 0);
    put_le(buf + 4 + 20, (uint64_t)OC_CTL_MAX_PID + 1, 4);
    EXPECT(buf, sizeof golden_hb, &hb->ch, -EBADMSG);
    put_le(buf + 4 + 20, UINT32_MAX, 4);
    EXPECT(buf, sizeof golden_hb, &hb->ch, -EBADMSG);

    /* Reader counter invariants: c1 + c2 <= c0, c3 <= c0 (overflow-safe); c4 free. */
    const struct {
        uint64_t c[5];
        int want;
    } rc[] = {
        {{10, 4, 6, 10, UINT64_MAX}, 0},
        {{0, 0, 0, 0, 0}, 0},
        {{10, 11, 0, 0, 0}, -EBADMSG},
        {{10, 4, 7, 0, 0}, -EBADMSG},
        {{10, 0, 11, 0, 0}, -EBADMSG},
        {{10, 0, 0, 11, 0}, -EBADMSG},
        {{0, UINT64_MAX, UINT64_MAX, 0, 0}, -EBADMSG},
        {{UINT64_MAX, UINT64_MAX, 1, 0, 0}, -EBADMSG},             /* sum would wrap to 0 */
        {{UINT64_MAX, 1, UINT64_MAX, 0, 0}, -EBADMSG},
        {{UINT64_MAX, UINT64_MAX, 0, UINT64_MAX, UINT64_MAX}, 0},
    };
    for (size_t i = 0; i < sizeof rc / sizeof rc[0]; i++) {
        memcpy(buf, golden_hb, sizeof golden_hb);
        for (unsigned k = 0; k < 5; k++)
            put_le(buf + 4 + 40 + 8 * k, rc[i].c[k], 8);
        int before = failures;
        EXPECT(buf, sizeof golden_hb, &hb->ch, rc[i].want);
        buf[4] = OC_CTL_ROLE_DISTANCE;
        EXPECT(buf, sizeof golden_hb, &CH_DIST_UP, rc[i].want);
        if (failures != before)
            fprintf(stderr, "  reader counter case %zu\n", i);
    }

    /* Hub heartbeat: no reader invariant; c4 status bits <= 15 (S4.5D adds STORE_OK = 8). */
    struct oc_ctl_msg m = good_hb();
    m.u.hb.role = OC_CTL_ROLE_HUB;
    m.u.hb.c[0] = 0;
    m.u.hb.c[1] = 5;
    m.u.hb.c[2] = 9;
    m.u.hb.c[3] = 9;
    m.u.hb.c[4] = 7;
    size_t n;
    CHECK(oc_ctl_encode(&m, &CH_HUB_UP, buf, sizeof buf, &n) == 0);
    EXPECT(buf, n, &CH_HUB_UP, 0);
    buf[4 + 72] = 11;                  /* S4.5D: STORE_OK with both ACTIVE bits */
    EXPECT(buf, n, &CH_HUB_UP, 0);
    buf[4 + 72] = 16 | 32 | 11;        /* S4.5D: both VALID bits with STORE_OK and both ACTIVE */
    EXPECT(buf, n, &CH_HUB_UP, 0);
    buf[4 + 72] = 64;
    EXPECT(buf, n, &CH_HUB_UP, -EBADMSG);
    buf[4 + 72] = 12;                  /* review: STORE_FAILED and STORE_OK together are contradictory */
    EXPECT(buf, n, &CH_HUB_UP, -EBADMSG);
    buf[4 + 72] = 7;
    buf[4 + 79] = 1;   /* high byte */
    EXPECT(buf, n, &CH_HUB_UP, -EBADMSG);
    buf[4 + 79] = 0;
    EXPECT(buf, n, &CH_HUB_UP, 0);

    /* EVENT: role, code, session 0 */
    EXPECT(buf, mutated(ev, 0, 0, buf), &ev->ch, -EBADMSG);
    EXPECT(buf, mutated(ev, 0, 4, buf), &ev->ch, -EBADMSG);
    EXPECT(buf, mutated(ev, 2, 0, buf), &ev->ch, -EBADMSG);
    EXPECT(buf, mutated(ev, 2, 9, buf), &ev->ch, -EBADMSG);
    EXPECT(buf, mutated(ev, 3, 0x01, buf), &ev->ch, -EBADMSG);   /* code 0x0102 */
    memcpy(buf, golden_ev, sizeof golden_ev);
    memset(buf + 4 + 8, 0, 8);
    EXPECT(buf, sizeof golden_ev, &ev->ch, -EBADMSG);
    /* EVENT flags: only bit 0 (INJECTED) is defined */
    EXPECT(buf, mutated(ev, 1, OC_CTL_EVF_INJECTED, buf), &ev->ch, 0);
    for (unsigned b = 1; b < 8; b++) {
        EXPECT(buf, mutated(ev, 1, (uint8_t)(1u << b), buf), &ev->ch, -EBADMSG);
        EXPECT(buf, mutated(ev, 1, (uint8_t)((1u << b) | 1u), buf), &ev->ch, -EBADMSG);
    }

    /* AUTHORIZE: source, origin (MIXED and NONE are not sample origins), session 0 */
    EXPECT(buf, mutated(au, 0, 0, buf), &au->ch, -EBADMSG);
    EXPECT(buf, mutated(au, 0, 3, buf), &au->ch, -EBADMSG);
    EXPECT(buf, mutated(au, 1, 0, buf), &au->ch, -EBADMSG);
    EXPECT(buf, mutated(au, 1, OC_ORIGIN_MIXED, buf), &au->ch, -EBADMSG);
    EXPECT(buf, mutated(au, 1, OC_ORIGIN_NONE, buf), &au->ch, -EBADMSG);
    memcpy(buf, golden_auth, sizeof golden_auth);
    memset(buf + 4 + 8, 0, 8);
    EXPECT(buf, sizeof golden_auth, &au->ch, -EBADMSG);

    /* AUTHORIZE_ACK: source, result, err consistency */
    EXPECT(buf, mutated(ak, 0, 0, buf), &ak->ch, -EBADMSG);
    EXPECT(buf, mutated(ak, 1, 0, buf), &ak->ch, -EBADMSG);
    EXPECT(buf, mutated(ak, 1, OC_CTL_AUTH_ORIGIN_MISMATCH, buf), &ak->ch, 0);
    EXPECT(buf, mutated(ak, 1, 7, buf), &ak->ch, -EBADMSG);
    EXPECT(buf, mutated(ak, 20, 5, buf), &ak->ch, -EBADMSG);   /* APPLIED with err */
    mutated(ak, 1, OC_CTL_AUTH_ERROR, buf);
    EXPECT(buf, sizeof golden_ack, &ak->ch, -EBADMSG);           /* ERROR without err */
    buf[4 + 20] = 5;
    EXPECT(buf, sizeof golden_ack, &ak->ch, 0);                  /* ERROR with errno 5 */
    put_le(buf + 4 + 20, OC_CTL_MAX_ERRNO + 1, 4);
    EXPECT(buf, sizeof golden_ack, &ak->ch, -EBADMSG);

    /* SHUTDOWN: reason, grace 0 / above max */
    EXPECT(buf, mutated(sh, 0, 0, buf), &sh->ch, -EBADMSG);
    EXPECT(buf, mutated(sh, 0, 5, buf), &sh->ch, -EBADMSG);
    memcpy(buf, golden_shut, sizeof golden_shut);
    memset(buf + 4 + 16, 0, 4);
    EXPECT(buf, sizeof golden_shut, &sh->ch, -EBADMSG);
    put_le(buf + 4 + 16, OC_CTL_MAX_GRACE_MS + 1, 4);
    EXPECT(buf, sizeof golden_shut, &sh->ch, -EBADMSG);
    put_le(buf + 4 + 16, OC_CTL_MAX_GRACE_MS, 4);
    EXPECT(buf, sizeof golden_shut, &sh->ch, 0);
}

/* Event codes: role restrictions (structural, by the payload's role) and
 * argument rules. */
static void test_event_rules(void)
{
    struct {
        uint8_t role;
        uint16_t code;
        uint64_t a0, a1;
        int want;
    } cases[] = {
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_READY, 0, 0, 0},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_READY, 0, 0, 0},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_READY, 1, 0, -EBADMSG},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_READY, 0, 1, -EBADMSG},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_SENSOR_FAIL, OC_ST_NACK, 1, 0},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_SENSOR_FAIL, OC_ST_IO_ERR, 1, 0},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_SENSOR_FAIL, OC_ST_OK, 1, -EBADMSG},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_SENSOR_FAIL, 8, 1, -EBADMSG},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_SENSOR_FAIL, OC_ST_NACK, 0, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SENSOR_FAIL, OC_ST_NACK, 1, -EBADMSG},   /* hub is no reader */
        {OC_CTL_ROLE_DISTANCE, OC_CTL_EV_SENSOR_OK, 3, 0, 0},
        {OC_CTL_ROLE_DISTANCE, OC_CTL_EV_SENSOR_OK, 0, 0, -EBADMSG},
        {OC_CTL_ROLE_DISTANCE, OC_CTL_EV_SENSOR_OK, 3, 1, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_UP, OC_SOURCE_DISTANCE, UINT32_MAX, 0},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_UP, 3, 1, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_UP, OC_SOURCE_LIGHT, (uint64_t)UINT32_MAX + 1, -EBADMSG},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_SOURCE_UP, OC_SOURCE_LIGHT, 1, -EBADMSG},   /* readers can't */
        /* SOURCE_DOWN: arg0 = src | reason << 8 (reason 1..8), arg1 = instance */
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_DOWN, OC_SOURCE_LIGHT | (1u << 8), 0, 0},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_DOWN, OC_SOURCE_DISTANCE | (8u << 8), UINT32_MAX, 0},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_DOWN, OC_SOURCE_LIGHT | (6u << 8), 7, 0},   /* SUPERSEDED */
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_DOWN, OC_SOURCE_LIGHT, 7, -EBADMSG},        /* reason 0 */
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_DOWN, OC_SOURCE_LIGHT | (9u << 8), 7, -EBADMSG},   /* PRE_HELLO */
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_DOWN, OC_SOURCE_LIGHT | (12u << 8), 7, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_DOWN, 3u | (1u << 8), 7, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_DOWN, OC_SOURCE_LIGHT | (1u << 8) | (1u << 16), 7, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_DOWN, OC_SOURCE_LIGHT | (1u << 8) | (1ull << 63), 7, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_DOWN, OC_SOURCE_LIGHT | (1u << 8), (uint64_t)UINT32_MAX + 1, -EBADMSG},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_SOURCE_DOWN, OC_SOURCE_LIGHT | (1u << 8), 7, -EBADMSG},
        /* FIRST_SAMPLE: arg0 = src | status << 8 (status 1..7), arg1 = instance */
        {OC_CTL_ROLE_HUB, OC_CTL_EV_FIRST_SAMPLE, OC_SOURCE_LIGHT | (OC_ST_OK << 8), 0, 0},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_FIRST_SAMPLE, OC_SOURCE_DISTANCE | (OC_ST_IO_ERR << 8), UINT32_MAX, 0},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_FIRST_SAMPLE, OC_SOURCE_LIGHT, 1, -EBADMSG},          /* status 0 */
        {OC_CTL_ROLE_HUB, OC_CTL_EV_FIRST_SAMPLE, OC_SOURCE_LIGHT | (8u << 8), 1, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_FIRST_SAMPLE, 0u | (OC_ST_OK << 8), 1, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_FIRST_SAMPLE, OC_SOURCE_LIGHT | (OC_ST_OK << 8) | (1u << 20), 1, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_FIRST_SAMPLE, OC_SOURCE_LIGHT | (OC_ST_OK << 8), (uint64_t)UINT32_MAX + 1, -EBADMSG},
        {OC_CTL_ROLE_DISTANCE, OC_CTL_EV_FIRST_SAMPLE, OC_SOURCE_DISTANCE | (OC_ST_OK << 8), 1, -EBADMSG},
        /* HELLO_REJECTED: readers; arg0 = reject reason 1..8, arg1 = 0 */
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_HELLO_REJECTED, OC_REJECT_NOT_READY, 0, 0},
        {OC_CTL_ROLE_DISTANCE, OC_CTL_EV_HELLO_REJECTED, OC_REJECT_MALFORMED, 0, 0},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_HELLO_REJECTED, OC_REJECT_STALE_INSTANCE, 0, 0},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_HELLO_REJECTED, 0, 0, -EBADMSG},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_HELLO_REJECTED, 9, 0, -EBADMSG},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_HELLO_REJECTED, OC_REJECT_NOT_READY, 1, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_HELLO_REJECTED, OC_REJECT_NOT_READY, 0, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_STORE_FAIL, 28, 0, 0},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_STORE_FAIL, 0, 0, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_STORE_FAIL, 4096, 0, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_STORE_FAIL, 28, 1, -EBADMSG},
        {OC_CTL_ROLE_DISTANCE, OC_CTL_EV_STORE_FAIL, 28, 0, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_STORE_RECOVER, UINT64_MAX, UINT64_MAX, 0},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_STORE_RECOVER, 1, 1, -EBADMSG},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_FATAL, 4, 5, 0},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_FATAL, 255, 4095, 0},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_FATAL, 256, 0, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_FATAL, 0, 4096, -EBADMSG},
        /* SOURCE_VALID: hub; arg0 = source, arg1 = instance */
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_VALID, OC_SOURCE_LIGHT, 0, 0},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_VALID, OC_SOURCE_DISTANCE, UINT32_MAX, 0},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_VALID, 3, 1, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_VALID, OC_SOURCE_LIGHT | (OC_ST_OK << 8), 1, -EBADMSG},
        {OC_CTL_ROLE_HUB, OC_CTL_EV_SOURCE_VALID, OC_SOURCE_LIGHT, (uint64_t)UINT32_MAX + 1, -EBADMSG},
        {OC_CTL_ROLE_LIGHT, OC_CTL_EV_SOURCE_VALID, OC_SOURCE_LIGHT, 1, -EBADMSG},
        {OC_CTL_ROLE_HUB, 12, 0, 0, -EBADMSG},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        struct oc_ctl_channel ch = {cases[i].role, OC_CTL_TO_SUPERVISOR};
        /* Build bytes directly so the decoder (not the encoder) is under test. */
        uint8_t buf[52];
        memcpy(buf, golden_ev, sizeof buf);
        buf[4] = cases[i].role;
        put_le(buf + 4 + 2, cases[i].code, 2);
        put_le(buf + 4 + 32, cases[i].a0, 8);
        put_le(buf + 4 + 40, cases[i].a1, 8);
        int before = failures;
        EXPECT(buf, sizeof buf, &ch, cases[i].want);
        /* The encoder agrees with the decoder. */
        struct oc_ctl_msg m = good_ev();
        m.u.ev.role = cases[i].role;
        m.u.ev.code = cases[i].code;
        m.u.ev.arg0 = cases[i].a0;
        m.u.ev.arg1 = cases[i].a1;
        uint8_t out[64];
        size_t n;
        int erc = oc_ctl_encode(&m, &ch, out, sizeof out, &n);
        CHECK(cases[i].want == 0 ? erc == 0 : erc == -EINVAL);
        if (failures != before)
            fprintf(stderr, "  event case %zu (role %u code %u)\n", i, cases[i].role, cases[i].code);
    }
}

/* Channel policy: direction, roles allowed for the type, self-declared role. */
static void test_channel_policy(void)
{
    EXPECT(golden_hb, sizeof golden_hb, &CH_LIGHT_DOWN, -EPERM);   /* heartbeat sent TO a child */
    EXPECT(golden_hb, sizeof golden_hb, &CH_HUB_UP, -EPERM);       /* declares light on hub's channel */
    EXPECT(golden_hb, sizeof golden_hb, &CH_DIST_UP, -EPERM);
    EXPECT(golden_ev, sizeof golden_ev, &CH_LIGHT_UP, -EPERM);     /* distance event on light's channel */
    struct oc_ctl_channel ch_light_auth_down = {OC_CTL_ROLE_LIGHT, OC_CTL_TO_CHILD};
    EXPECT(golden_auth, sizeof golden_auth, &ch_light_auth_down, -EPERM);   /* only the hub is authorized */
    EXPECT(golden_auth, sizeof golden_auth, &CH_HUB_UP, -EPERM);            /* wrong direction */
    EXPECT(golden_ack, sizeof golden_ack, &CH_LIGHT_UP, -EPERM);            /* readers never ACK */
    EXPECT(golden_ack, sizeof golden_ack, &CH_HUB_DOWN, -EPERM);
    EXPECT(golden_shut, sizeof golden_shut, &CH_LIGHT_UP, -EPERM);          /* shutdown goes down only */
    EXPECT(golden_shut, sizeof golden_shut, &CH_HUB_DOWN, 0);               /* any role may be shut down */
    /* Structural errors are reported before channel errors. */
    uint8_t buf[OC_CTL_MAX_MSG];
    mutated(&G[0], 1, 9, buf);
    EXPECT(buf, sizeof golden_hb, &CH_LIGHT_DOWN, -EBADMSG);
    /* Invalid channel descriptions. */
    struct oc_ctl_channel bad[] = {{0, OC_CTL_TO_CHILD}, {4, OC_CTL_TO_CHILD}, {1, 0}, {1, 3}};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        EXPECT(golden_shut, sizeof golden_shut, &bad[i], -EINVAL);
    EXPECT(golden_shut, sizeof golden_shut, NULL, -EINVAL);
    struct oc_ctl_msg out;
    CHECK(oc_ctl_decode(NULL, 4, &CH_LIGHT_DOWN, &out) == -EINVAL);
    CHECK(oc_ctl_decode(golden_shut, sizeof golden_shut, &CH_LIGHT_DOWN, NULL) == -EINVAL);
}

static void test_encode_refusals(void)
{
    uint8_t buf[OC_CTL_RECV_CAP], before[OC_CTL_RECV_CAP];
    memset(buf, 0x5A, sizeof buf);
    memcpy(before, buf, sizeof buf);
    size_t n = 1234;
    struct oc_ctl_msg m;

#define REFUSE(mod, ch, want)                                                     \
    do {                                                                          \
        mod;                                                                      \
        int rc_ = oc_ctl_encode(&m, (ch), buf, sizeof buf, &n);                    \
        if (rc_ != (want) || memcmp(buf, before, sizeof buf) != 0 || n != 1234) { \
            fprintf(stderr, "FAIL %s:%d: encode refusal -> %d (want %d)\n",       \
                    __FILE__, __LINE__, rc_, (want));                             \
            failures++;                                                           \
        }                                                                         \
    } while (0)

    REFUSE((m = good_hb(), m.u.hb.role = 0), &CH_LIGHT_UP, -EINVAL);
    REFUSE((m = good_hb(), m.u.hb.state = 7), &CH_LIGHT_UP, -EINVAL);
    REFUSE((m = good_hb(), m.u.hb.session_id = 0), &CH_LIGHT_UP, -EINVAL);
    REFUSE((m = good_hb(), m.u.hb.pid = 0), &CH_LIGHT_UP, -EINVAL);
    REFUSE((m = good_hb(), m.u.hb.pid = OC_CTL_MAX_PID + 1u), &CH_LIGHT_UP, -EINVAL);
    REFUSE((m = good_hb(), m.u.hb.role = OC_CTL_ROLE_HUB, m.u.hb.c[4] = 64), &CH_HUB_UP, -EINVAL);   /* S4.5D: bits 0..5 */
    REFUSE((m = good_hb(), m.u.hb.c[1] = m.u.hb.c[0] + 1), &CH_LIGHT_UP, -EINVAL);
    REFUSE((m = good_hb(), m.u.hb.c[3] = m.u.hb.c[0] + 1), &CH_LIGHT_UP, -EINVAL);
    REFUSE((m = good_ev(), m.u.ev.flags = 2), &CH_DIST_UP, -EINVAL);
    REFUSE((m = good_ev_hub(), m.u.ev.arg0 = OC_SOURCE_LIGHT), &CH_HUB_UP, -EINVAL);
    REFUSE((m = good_hb()), &CH_LIGHT_DOWN, -EPERM);
    REFUSE((m = good_hb()), &CH_HUB_UP, -EPERM);
    REFUSE((m = good_auth(), m.u.auth.origin = OC_ORIGIN_MIXED), &CH_HUB_DOWN, -EINVAL);
    REFUSE((m = good_auth()), &CH_LIGHT_DOWN, -EPERM);
    REFUSE((m = good_ack(), m.u.ack.err = 3), &CH_HUB_UP, -EINVAL);
    REFUSE((m = good_shut(), m.u.shut.grace_ms = 0), &CH_LIGHT_DOWN, -EINVAL);
    REFUSE((m = good_shut()), &CH_LIGHT_UP, -EPERM);
    REFUSE((m = good_shut(), m.type = 0x46), &CH_LIGHT_DOWN, -EINVAL);
    REFUSE((m = good_shut()), (&(struct oc_ctl_channel){9, OC_CTL_TO_CHILD}), -EINVAL);
#undef REFUSE

    /* Capacity: one byte short of each datagram. */
    for (size_t i = 0; i < NG; i++) {
        struct oc_ctl_msg g = G[i].make();
        uint8_t small[OC_CTL_RECV_CAP];
        memset(small, 0x5A, sizeof small);
        size_t nn = 77;
        CHECK(oc_ctl_encode(&g, &G[i].ch, small, G[i].len - 1, &nn) == -EMSGSIZE);
        CHECK(nn == 77 && small[0] == 0x5A);
        CHECK(oc_ctl_encode(&g, &G[i].ch, small, G[i].len, &nn) == 0 && nn == G[i].len);
    }
    struct oc_ctl_msg g = good_shut();
    CHECK(oc_ctl_encode(NULL, &CH_LIGHT_DOWN, buf, sizeof buf, &n) == -EINVAL);
    CHECK(oc_ctl_encode(&g, NULL, buf, sizeof buf, &n) == -EINVAL);
    CHECK(oc_ctl_encode(&g, &CH_LIGHT_DOWN, NULL, sizeof buf, &n) == -EINVAL);
    CHECK(oc_ctl_encode(&g, &CH_LIGHT_DOWN, buf, sizeof buf, NULL) == -EINVAL);
}

/* Canonical encoding: flipping any single bit of a golden datagram either
 * makes decode fail, or yields a message that re-encodes to exactly the
 * flipped bytes (no non-canonical datagram is ever accepted). */
static void test_bit_flips_canonical(void)
{
    size_t accepted = 0, rejected = 0, noncanon = 0;
    for (size_t i = 0; i < NG; i++) {
        for (size_t bit = 0; bit < G[i].len * 8; bit++) {
            uint8_t buf[OC_CTL_MAX_MSG];
            memcpy(buf, G[i].bytes, G[i].len);
            buf[bit / 8] ^= (uint8_t)(1u << (bit % 8));
            struct oc_ctl_msg m;
            int rc = oc_ctl_decode(buf, G[i].len, &G[i].ch, &m);
            if (rc != 0) {
                rejected++;
                continue;
            }
            accepted++;
            uint8_t re[OC_CTL_RECV_CAP];
            size_t n;
            if (oc_ctl_encode(&m, &G[i].ch, re, sizeof re, &n) != 0 || n != G[i].len ||
                memcmp(re, buf, n) != 0)
                noncanon++;
        }
    }
    fprintf(stderr, "  single-bit flips: %zu accepted (all canonical: %s), %zu rejected\n", accepted,
            noncanon == 0 ? "yes" : "NO", rejected);
    CHECK(noncanon == 0);
    CHECK(rejected > 0 && accepted > 0);
}

/* Deterministic fuzz: random datagrams and golden-based mutations. Decode
 * never crashes (ASan/Valgrind runs), never accepts a non-canonical datagram,
 * and leaves the output untouched on error. */
static uint64_t g_rng = 0x9E3779B97F4A7C15ull;
static uint32_t rnd(void)
{
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (uint32_t)(g_rng >> 11);
}

static void test_fuzz(void)
{
    size_t accepted = 0, noncanon = 0, modified = 0;
    const struct oc_ctl_channel chans[] = {CH_LIGHT_UP, CH_LIGHT_DOWN, CH_DIST_UP, CH_HUB_UP, CH_HUB_DOWN};
    for (int it = 0; it < 200000; it++) {
        uint8_t buf[OC_CTL_RECV_CAP];
        size_t len;
        const struct oc_ctl_channel *ch = &chans[rnd() % 5];
        if (it % 2 == 0) {
            len = rnd() % (OC_CTL_RECV_CAP + 1);
            for (size_t k = 0; k < len; k++)
                buf[k] = (uint8_t)rnd();
            if (len > 0 && rnd() % 2)
                buf[0] = OC_CTL_VERSION;
            if (len > 3 && rnd() % 2) {
                buf[1] = (uint8_t)(0x41 + rnd() % 5);
                put_le(buf + 2, len - 4, 2);
            }
        } else {
            const struct golden *g = &G[rnd() % NG];
            memcpy(buf, g->bytes, g->len);
            len = g->len;
            ch = &g->ch;
            int k = 1 + (int)(rnd() % 3);
            while (k-- > 0)
                buf[rnd() % len] = (uint8_t)rnd();
        }
        struct oc_ctl_msg out, before;
        memset(&out, 0xC3, sizeof out);
        memcpy(&before, &out, sizeof out);
        int rc = oc_ctl_decode(buf, len, ch, &out);
        if (rc != 0) {
            if (memcmp(&out, &before, sizeof out) != 0)
                modified++;
            continue;
        }
        accepted++;
        uint8_t re[OC_CTL_RECV_CAP];
        size_t n;
        if (oc_ctl_encode(&out, ch, re, sizeof re, &n) != 0 || n != len || memcmp(re, buf, n) != 0)
            noncanon++;
    }
    fprintf(stderr, "  fuzz: 200000 inputs, %zu accepted, %zu non-canonical, %zu modified-on-error\n",
            accepted, noncanon, modified);
    CHECK(noncanon == 0 && modified == 0);
}

/* The receive rule as a function: a truncated datagram is never decoded, not
 * even a prefix that is itself a valid message; the version policy stays
 * fatal; the decoder never sees a length beyond the buffer. The buffers are
 * heap-allocated at their exact size, so ASan/Valgrind catch any overread. */
static void expect_received(const uint8_t *src, size_t cap, size_t n, int flags,
                            const struct oc_ctl_channel *ch, int want, int line)
{
    uint8_t *b = malloc(cap > 0 ? cap : 1);
    if (b == NULL) {
        fprintf(stderr, "FAIL line %d: malloc\n", line);
        failures++;
        return;
    }
    memcpy(b, src, cap);
    struct oc_ctl_msg out, before;
    memset(&out, 0x3C, sizeof out);
    memcpy(&before, &out, sizeof out);
    int rc = oc_ctl_decode_received(b, cap, n, flags, ch, &out);
    if (rc != want || (rc != 0 && memcmp(&out, &before, sizeof out) != 0)) {
        fprintf(stderr, "FAIL line %d: decode_received cap %zu n %zu flags %#x -> %d, want %d\n", line,
                cap, n, (unsigned)flags, rc, want);
        failures++;
    }
    free(b);
}
#define EXPECT_RX(src, cap, n, flags, ch, want) \
    expect_received((src), (cap), (n), (flags), (ch), (want), __LINE__)

static void test_decode_received(void)
{
    /* Untruncated: exactly oc_ctl_decode on the real length. */
    EXPECT_RX(golden_shut, sizeof golden_shut, sizeof golden_shut, 0, &CH_LIGHT_DOWN, 0);
    EXPECT_RX(golden_hb, sizeof golden_hb, sizeof golden_hb, 0, &CH_LIGHT_UP, 0);
    EXPECT_RX(golden_hb, sizeof golden_hb, sizeof golden_hb - 1, 0, &CH_LIGHT_UP, -EMSGSIZE);
    EXPECT_RX(golden_hb, sizeof golden_hb, 0, 0, &CH_LIGHT_UP, -EMSGSIZE);
    /* The buffer holds a complete, valid SHUTDOWN, but the datagram was longer
     * (n > cap): the prefix must NOT be accepted. */
    EXPECT_RX(golden_shut, sizeof golden_shut, 200, MSG_TRUNC, &CH_LIGHT_DOWN, -EMSGSIZE);
    EXPECT_RX(golden_shut, sizeof golden_shut, 200, 0, &CH_LIGHT_DOWN, -EMSGSIZE);   /* n alone */
    EXPECT_RX(golden_shut, sizeof golden_shut, sizeof golden_shut + 1, 0, &CH_LIGHT_DOWN, -EMSGSIZE);
    /* MSG_TRUNC alone (e.g. a caller that did not pass MSG_TRUNC, so n == cap). */
    EXPECT_RX(golden_shut, sizeof golden_shut, sizeof golden_shut, MSG_TRUNC, &CH_LIGHT_DOWN, -EMSGSIZE);
    /* A bad version stays connection-fatal for truncated datagrams. */
    uint8_t bad[OC_CTL_RECV_CAP];
    memcpy(bad, golden_shut, sizeof golden_shut);
    bad[0] = 0x02;
    EXPECT_RX(bad, sizeof golden_shut, 4096, MSG_TRUNC, &CH_LIGHT_DOWN, -EPROTONOSUPPORT);
    EXPECT_RX(bad, 1, 4096, MSG_TRUNC, &CH_LIGHT_DOWN, -EPROTONOSUPPORT);   /* cap 1: reads buf[0] only */
    EXPECT_RX(golden_shut, 1, 4096, MSG_TRUNC, &CH_LIGHT_DOWN, -EMSGSIZE);
    EXPECT_RX(bad, sizeof golden_shut, sizeof golden_shut, 0, &CH_LIGHT_DOWN, -EPROTONOSUPPORT);
    /* Argument checks. */
    struct oc_ctl_msg m;
    CHECK(oc_ctl_decode_received(NULL, 28, 28, 0, &CH_LIGHT_DOWN, &m) == -EINVAL);
    CHECK(oc_ctl_decode_received(golden_shut, 0, 28, 0, &CH_LIGHT_DOWN, &m) == -EINVAL);
    CHECK(oc_ctl_decode_received(golden_shut, 28, 28, 0, NULL, &m) == -EINVAL);
    CHECK(oc_ctl_decode_received(golden_shut, 28, 28, 0, &CH_LIGHT_DOWN, NULL) == -EINVAL);
}

static void test_identity_check(void)
{
    struct oc_ctl_msg hb = good_hb(), ev = good_ev(), au = good_auth(), ak = good_ack(), sh = good_shut();
    const uint32_t PID = 0x1234;
    CHECK(oc_ctl_identity_check(&hb, SESSION, 0x0A0B0C0D, PID) == OC_CTL_ID_OK);
    CHECK(oc_ctl_identity_check(&hb, SESSION + 1, 0x0A0B0C0D, PID) == OC_CTL_ID_SESSION_MISMATCH);
    CHECK(oc_ctl_identity_check(&hb, SESSION, 0x0A0B0C0C, PID) == OC_CTL_ID_INSTANCE_MISMATCH);
    /* The declared pid must be the spawned child's (heartbeat only). */
    CHECK(oc_ctl_identity_check(&hb, SESSION, 0x0A0B0C0D, PID + 1) == OC_CTL_ID_PID_MISMATCH);
    CHECK(oc_ctl_identity_check(&hb, SESSION, 0x0A0B0C0D, 0) == OC_CTL_ID_PID_MISMATCH);
    CHECK(oc_ctl_identity_check(&ev, SESSION, 9, 0) == OC_CTL_ID_OK);       /* no pid in EVENT */
    CHECK(oc_ctl_identity_check(&ev, SESSION, 10, PID) == OC_CTL_ID_INSTANCE_MISMATCH);
    CHECK(oc_ctl_identity_check(&sh, SESSION, 0x0A0B0C0D, 0) == OC_CTL_ID_OK);
    CHECK(oc_ctl_identity_check(&sh, SESSION, 1, 0) == OC_CTL_ID_INSTANCE_MISMATCH);
    /* AUTHORIZE / ACK: the instance names the reader; only the session counts. */
    CHECK(oc_ctl_identity_check(&au, SESSION, 12345, 99) == OC_CTL_ID_OK);
    CHECK(oc_ctl_identity_check(&au, SESSION ^ 1, 7, 0) == OC_CTL_ID_SESSION_MISMATCH);
    CHECK(oc_ctl_identity_check(&ak, SESSION, 999, 99) == OC_CTL_ID_OK);
    CHECK(oc_ctl_identity_check(&ak, 0, 7, 0) == OC_CTL_ID_SESSION_MISMATCH);
    /* Order: session, then instance, then pid. */
    CHECK(oc_ctl_identity_check(&hb, SESSION + 1, 1, 1) == OC_CTL_ID_SESSION_MISMATCH);
    CHECK(oc_ctl_identity_check(&hb, SESSION, 1, 1) == OC_CTL_ID_INSTANCE_MISMATCH);
    struct oc_ctl_msg bad = good_hb();
    bad.type = 0x46;
    CHECK(oc_ctl_identity_check(&bad, SESSION, 0x0A0B0C0D, PID) == OC_CTL_ID_INVALID);
    CHECK(oc_ctl_identity_check(NULL, SESSION, 0, 0) == OC_CTL_ID_INVALID);
}

/* The kernel behaviour behind the documented receive rule, on a real
 * SOCK_SEQPACKET socketpair (like the one oc_spawn creates). */
static void test_seqpacket_truncation_rule(void)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
        fprintf(stderr, "FAIL socketpair: %s\n", strerror(errno));
        failures++;
        return;
    }
    uint8_t big[200];
    memset(big, 0x11, sizeof big);
    uint8_t buf[OC_CTL_RECV_CAP];
    struct iovec iov = {.iov_base = buf, .iov_len = sizeof buf};
    struct msghdr mh = {.msg_iov = &iov, .msg_iovlen = 1};

    /* With MSG_TRUNC: the real length, and the flag. Decoding the first
     * OC_CTL_RECV_CAP bytes classifies it: a bad version stays fatal at any size. */
    struct oc_ctl_msg m;
    CHECK(send(sv[1], big, sizeof big, MSG_NOSIGNAL) == (ssize_t)sizeof big);
    mh.msg_flags = 0;
    ssize_t n = recvmsg(sv[0], &mh, MSG_DONTWAIT | MSG_TRUNC);
    CHECK(n == (ssize_t)sizeof big && (mh.msg_flags & MSG_TRUNC) != 0);
    CHECK(n > (ssize_t)OC_CTL_RECV_CAP);
    CHECK(oc_ctl_decode_received(buf, sizeof buf, (size_t)n, mh.msg_flags, &CH_LIGHT_UP, &m) ==
          -EPROTONOSUPPORT);   /* first byte 0x11 */
    big[0] = OC_CTL_VERSION;
    CHECK(send(sv[1], big, sizeof big, MSG_NOSIGNAL) == (ssize_t)sizeof big);
    mh.msg_flags = 0;
    n = recvmsg(sv[0], &mh, MSG_DONTWAIT | MSG_TRUNC);
    CHECK(n == (ssize_t)sizeof big && (mh.msg_flags & MSG_TRUNC) != 0);
    CHECK(oc_ctl_decode_received(buf, sizeof buf, (size_t)n, mh.msg_flags, &CH_LIGHT_UP, &m) ==
          -EMSGSIZE);

    /* The oversized datagram was consumed whole: the next one is aligned. */
    CHECK(send(sv[1], golden_hb, sizeof golden_hb, MSG_NOSIGNAL) == (ssize_t)sizeof golden_hb);
    mh.msg_flags = 0;
    n = recvmsg(sv[0], &mh, MSG_DONTWAIT | MSG_TRUNC);
    CHECK(n == (ssize_t)sizeof golden_hb && (mh.msg_flags & MSG_TRUNC) == 0);
    CHECK(n > 0 && oc_ctl_decode(buf, (size_t)n, &CH_LIGHT_UP, &m) == 0);

    /* No ancillary buffer: a descriptor sent with SCM_RIGHTS is not installed
     * in the receiver, MSG_CTRUNC is set, and the datagram itself decodes. */
    int probe = dup(0);
    CHECK(probe >= 0);
    if (probe >= 0)
        close(probe);
    {
        int pass = dup(1);
        union {
            struct cmsghdr h;
            char b[CMSG_SPACE(sizeof(int))];
        } cm;
        memset(&cm, 0, sizeof cm);
        struct iovec siov = {.iov_base = (void *)golden_hb, .iov_len = sizeof golden_hb};
        struct msghdr smh = {.msg_iov = &siov, .msg_iovlen = 1, .msg_control = cm.b,
                             .msg_controllen = sizeof cm.b};
        struct cmsghdr *c = CMSG_FIRSTHDR(&smh);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &pass, sizeof pass);
        CHECK(pass >= 0 && sendmsg(sv[1], &smh, MSG_NOSIGNAL) == (ssize_t)sizeof golden_hb);
        close(pass);
    }
    mh.msg_flags = 0;
    n = recvmsg(sv[0], &mh, MSG_DONTWAIT | MSG_TRUNC);
    CHECK(n == (ssize_t)sizeof golden_hb && (mh.msg_flags & MSG_CTRUNC) != 0);
    CHECK(n > 0 && oc_ctl_decode(buf, (size_t)n, &CH_LIGHT_UP, &m) == 0);
    int probe2 = dup(0);
    CHECK(probe2 == probe);   /* the lowest free descriptor did not move: nothing installed */
    if (probe2 >= 0)
        close(probe2);

    /* Without MSG_TRUNC the return value is capped at the buffer size, so the
     * length alone cannot reveal truncation; msg_flags must be checked too. */
    CHECK(send(sv[1], big, sizeof big, MSG_NOSIGNAL) == (ssize_t)sizeof big);
    mh.msg_flags = 0;
    n = recvmsg(sv[0], &mh, MSG_DONTWAIT);
    CHECK(n == (ssize_t)sizeof buf && (mh.msg_flags & MSG_TRUNC) != 0);

    /* A zero-length datagram reads as 0 with no POLLHUP; EOF reads as 0 WITH it. */
    CHECK(send(sv[1], big, 0, MSG_NOSIGNAL) == 0);
    mh.msg_flags = 0;
    n = recvmsg(sv[0], &mh, MSG_DONTWAIT | MSG_TRUNC);
    struct pollfd p = {.fd = sv[0], .events = POLLIN};
    CHECK(n == 0 && poll(&p, 1, 0) == 0);

    /* POLLHUP alone is not EOF: a zero-length datagram, then a heartbeat, then
     * close. The first read returns 0 with POLLHUP already raised, but SIOCINQ
     * shows the heartbeat still queued; it must be read. */
    CHECK(send(sv[1], big, 0, MSG_NOSIGNAL) == 0);
    CHECK(send(sv[1], golden_hb, sizeof golden_hb, MSG_NOSIGNAL) == (ssize_t)sizeof golden_hb);
    close(sv[1]);
    mh.msg_flags = 0;
    n = recvmsg(sv[0], &mh, MSG_DONTWAIT | MSG_TRUNC);
    p.revents = 0;
    CHECK(n == 0 && poll(&p, 1, 0) == 1 && (p.revents & POLLHUP) != 0);
    int inq = -1;
    CHECK(ioctl(sv[0], SIOCINQ, &inq) == 0 && inq == (int)sizeof golden_hb);   /* not EOF */
    mh.msg_flags = 0;
    n = recvmsg(sv[0], &mh, MSG_DONTWAIT | MSG_TRUNC);
    CHECK(n == (ssize_t)sizeof golden_hb && oc_ctl_decode(buf, (size_t)n, &CH_LIGHT_UP, &m) == 0);
    /* Now real EOF: 0, POLLHUP, and nothing queued. */
    mh.msg_flags = 0;
    n = recvmsg(sv[0], &mh, MSG_DONTWAIT | MSG_TRUNC);
    p.revents = 0;
    CHECK(n == 0 && poll(&p, 1, 0) == 1 && (p.revents & POLLHUP) != 0);
    inq = -1;
    CHECK(ioctl(sv[0], SIOCINQ, &inq) == 0 && inq == 0);
    close(sv[0]);

    /* -ECONNRESET is not EOF either: the child exits with a SHUTDOWN from the
     * supervisor still unread, after sending a final event. The supervisor's
     * first recvmsg fails with ECONNRESET although the event is still queued;
     * reading on delivers it, then the real EOF. */
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0) {
        fprintf(stderr, "FAIL socketpair: %s\n", strerror(errno));
        failures++;
        return;
    }
    CHECK(send(sv[0], golden_shut, sizeof golden_shut, MSG_NOSIGNAL) == (ssize_t)sizeof golden_shut);
    CHECK(send(sv[1], golden_ev, sizeof golden_ev, MSG_NOSIGNAL) == (ssize_t)sizeof golden_ev);
    close(sv[1]);   /* the SHUTDOWN was never read */
    p.fd = sv[0];
    mh.msg_flags = 0;
    errno = 0;
    n = recvmsg(sv[0], &mh, MSG_DONTWAIT | MSG_TRUNC);
    CHECK(n == -1 && errno == ECONNRESET);
    inq = -1;
    CHECK(ioctl(sv[0], SIOCINQ, &inq) == 0 && inq == (int)sizeof golden_ev);
    mh.msg_flags = 0;
    n = recvmsg(sv[0], &mh, MSG_DONTWAIT | MSG_TRUNC);
    CHECK(n == (ssize_t)sizeof golden_ev && oc_ctl_decode(buf, (size_t)n, &CH_DIST_UP, &m) == 0);
    mh.msg_flags = 0;
    n = recvmsg(sv[0], &mh, MSG_DONTWAIT | MSG_TRUNC);
    p.revents = 0;
    CHECK(n == 0 && poll(&p, 1, 0) == 1 && (p.revents & POLLHUP) != 0);
    inq = -1;
    CHECK(ioctl(sv[0], SIOCINQ, &inq) == 0 && inq == 0);
    close(sv[0]);
}

int main(void)
{
    RUN(test_constants);
    RUN(test_golden_encode);
    RUN(test_golden_decode_roundtrip);
    RUN(test_extreme_values_roundtrip);
    RUN(test_truncated_trailing_oversized);
    RUN(test_wrong_payload_length_for_type);
    RUN(test_version_and_unknown_types);
    RUN(test_data_plane_messages_rejected);
    RUN(test_reserved_bytes);
    RUN(test_field_validation);
    RUN(test_event_rules);
    RUN(test_channel_policy);
    RUN(test_encode_refusals);
    RUN(test_bit_flips_canonical);
    RUN(test_fuzz);
    RUN(test_decode_received);
    RUN(test_identity_check);
    RUN(test_seqpacket_truncation_rule);
    if (failures != 0) {
        fprintf(stderr, "test_ctl_msg: %d check(s) failed\n", failures);
        return 1;
    }
    printf("test_ctl_msg: all passed\n");
    return 0;
}

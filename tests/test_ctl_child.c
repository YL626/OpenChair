/* test_ctl_child: the CHILD side of the control channel (S4 slice 4B).
 *
 * This test plays the supervisor: it spawns real `openchair --role ...
 * --supervised` processes with oc_spawn (control socketpair on fd 3) and talks
 * to them with oc_ctl_chan. Every message a child sends is checked against the
 * identity the test gave it (session, instance, spawn pid). All input is
 * SIMULATED; nothing here is hardware evidence.
 *
 * Child stdout goes to a file in the test's temporary directory (critical
 * lines never block); deadlines scale with OC_TEST_TIME_SCALE. */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "oc_ctl_chan.h"
#include "oc_hub.h"
#include "oc_ipc_msg.h"
#include "oc_sample.h"
#include "oc_spawn.h"

#ifndef OPENCHAIR_BIN
#error "OPENCHAIR_BIN must be defined"
#endif

#define SESSION 0x5EC0DE0000000042ull
#define SESSION_HEX "5ec0de0000000042"
#define MAX_EV 512
#define MAX_ACK 32

static int failures;
static unsigned g_scale = 1;
static char g_dir[64], g_cap[64], g_out[128];
static int g_saved_stdout = -1;
static const char *g_input = "sim";      /* S10.1: the LIVE-hub UI scenario sets "live" */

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

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ---- a supervised child, seen from the test's (supervisor's) side ---- */

struct kid {
    const char *name;
    uint8_t role;
    uint32_t inst;
    struct oc_spawn_child sp;
    struct oc_ctl_chan ch;
    bool reaped;
    int status;
    bool eof;
    unsigned n_hb;
    uint32_t next_hb_seq;
    unsigned hb_gaps;
    struct oc_ctl_heartbeat hb;          /* latest */
    unsigned n_ev;
    uint32_t next_ev_seq;
    struct oc_ctl_event ev[MAX_EV];
    unsigned n_ack;
    struct oc_ctl_authorize_ack ack[MAX_ACK];
    unsigned id_fail;                    /* identity mismatches: must stay 0 */
};

static void on_msg(void *ctx, const struct oc_ctl_msg *m)
{
    struct kid *k = ctx;
    if (oc_ctl_identity_check(m, SESSION, k->inst, (uint32_t)k->sp.pid) != OC_CTL_ID_OK &&
        m->type != OC_CTL_AUTHORIZE_ACK) {
        k->id_fail++;
        return;
    }
    switch (m->type) {
    case OC_CTL_HEARTBEAT:
        if (m->u.hb.hb_seq != k->next_hb_seq)
            k->hb_gaps++;
        k->next_hb_seq = m->u.hb.hb_seq + 1;
        k->hb = m->u.hb;
        k->n_hb++;
        break;
    case OC_CTL_EVENT:
        if (m->u.ev.ev_seq != k->next_ev_seq)
            k->id_fail++;                /* ev_seq gaps are not expected in these tests */
        k->next_ev_seq = m->u.ev.ev_seq + 1;
        if (k->n_ev < MAX_EV)
            k->ev[k->n_ev++] = m->u.ev;
        break;
    case OC_CTL_AUTHORIZE_ACK:
        if (k->n_ack < MAX_ACK)
            k->ack[k->n_ack++] = m->u.ack;
        break;
    default:
        k->id_fail++;
    }
}

static bool spawn_kid(struct kid *k, const char *name, const char *role, uint32_t inst,
                      const char *const *extra)
{
    memset(k, 0, sizeof *k);
    k->name = name;
    k->inst = inst;
    k->role = strcmp(role, "hub") == 0 ? OC_CTL_ROLE_HUB
              : strcmp(role, "light") == 0 ? OC_CTL_ROLE_LIGHT : OC_CTL_ROLE_DISTANCE;
    oc_ctl_chan_init(&k->ch);
    char ib[16];
    snprintf(ib, sizeof ib, "%u", inst);
    const char *av[40] = {"openchair", "--role", role, "--input", g_input, "--supervised",
                          "--runtime-dir", g_dir, "--session-id", SESSION_HEX, "--instance", ib,
                          "--heartbeat-ms", "200", "--stat-ms", "0"};
    int n = 16;
    for (int i = 0; extra != NULL && extra[i] != NULL && n < 39; i++)
        av[n++] = extra[i];
    av[n] = NULL;
    struct oc_spawn_result res;
    int rc = oc_spawn_timed(OPENCHAIR_BIN, (char *const *)av, 5000, &k->sp, &res);
    if (rc != 0) {
        fprintf(stderr, "FAIL spawn %s: %d (%s)\n", name, rc, oc_spawn_stage_name(res.stage));
        failures++;
        return false;
    }
    rc = oc_ctl_chan_attach(&k->ch, k->sp.ctl_fd, k->role, true);
    if (rc != 0) {
        fprintf(stderr, "FAIL attach %s: %d\n", name, rc);
        failures++;
        return false;
    }
    k->sp.ctl_fd = -1;                    /* now owned by the channel */
    return true;
}

/* Services every open channel and reaps exited children, for up to ms. */
static void pump(struct kid **ks, int n, int ms)
{
    uint64_t end = mono_ms() + (uint64_t)ms;
    for (;;) {
        struct pollfd p[8];
        int idx[8], np = 0;
        for (int i = 0; i < n; i++) {
            if (ks[i]->ch.open && !ks[i]->eof) {
                p[np] = (struct pollfd){.fd = ks[i]->ch.fd, .events = POLLIN};
                idx[np++] = i;
            }
        }
        uint64_t now = mono_ms();
        int left = now >= end ? 0 : (int)(end - now);
        if (left > 50)
            left = 50;
        (void)poll(p, (nfds_t)np, left);
        for (int j = 0; j < np; j++) {
            if (p[j].revents == 0)
                continue;
            struct kid *k = ks[idx[j]];
            int rc = oc_ctl_chan_service(&k->ch, 16, on_msg, k);
            if (rc == OC_CTL_CHAN_EOF || rc == OC_CTL_CHAN_FATAL || rc < 0)
                k->eof = true;
        }
        for (int i = 0; i < n; i++) {
            struct kid *k = ks[i];
            if (!k->reaped && k->sp.pid > 0 && oc_spawn_wait(k->sp.pid, &k->status, true) == k->sp.pid)
                k->reaped = true;
        }
        if (mono_ms() >= end)
            return;
    }
}

/* Pumps until cond holds or the (scaled) deadline passes; ok gets the result. */
#define WAITV(ok, ks, n, cond, ms)                                    \
    do {                                                              \
        uint64_t end_ = mono_ms() + (uint64_t)(ms) * g_scale;         \
        while (!((ok) = (cond)) && mono_ms() < end_)                  \
            pump((ks), (n), 50);                                      \
    } while (0)

#define CHECK_WAIT(ks, n, cond, ms)                                                  \
    do {                                                                             \
        bool okw_;                                                                   \
        WAITV(okw_, ks, n, cond, ms);                                                \
        if (!okw_) {                                                                 \
            fprintf(stderr, "FAIL %s:%d: wait for %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                              \
        }                                                                            \
    } while (0)

static const struct oc_ctl_event *find_ev(const struct kid *k, uint16_t code, uint64_t a0, uint64_t a1,
                                          bool match_args)
{
    for (unsigned i = 0; i < k->n_ev; i++) {
        const struct oc_ctl_event *e = &k->ev[i];
        if (e->code == code && (!match_args || (e->arg0 == a0 && e->arg1 == a1)))
            return e;
    }
    return NULL;
}

static unsigned count_ev(const struct kid *k, uint16_t code)
{
    unsigned c = 0;
    for (unsigned i = 0; i < k->n_ev; i++)
        c += k->ev[i].code == code;
    return c;
}

static int send_authorize(struct kid *hub, uint8_t source, uint8_t origin, uint32_t inst,
                          uint64_t session, uint32_t seq)
{
    struct oc_ctl_msg m = {.type = OC_CTL_AUTHORIZE};
    m.u.auth = (struct oc_ctl_authorize){.source = source, .origin = origin, .instance = inst,
                                         .session_id = session, .auth_seq = seq};
    return oc_ctl_chan_send(&hub->ch, &m);
}

static const struct oc_ctl_authorize_ack *find_ack(const struct kid *hub, uint32_t seq)
{
    for (unsigned i = 0; i < hub->n_ack; i++)
        if (hub->ack[i].auth_seq == seq)
            return &hub->ack[i];
    return NULL;
}

static int send_shutdown(struct kid *k, uint32_t inst)
{
    struct oc_ctl_msg m = {.type = OC_CTL_SHUTDOWN};
    m.u.shut = (struct oc_ctl_shutdown){.reason = OC_CTL_SHUT_NORMAL, .instance = inst,
                                        .session_id = SESSION, .grace_ms = 2000};
    return oc_ctl_chan_send(&k->ch, &m);
}

/* Closes the control channel (the child must observe EOF and exit) and reaps. */
static bool close_and_reap(struct kid **all, int n, struct kid *k, int ms)
{
    oc_ctl_chan_close(&k->ch);
    k->eof = true;
    bool ok;
    WAITV(ok, all, n, k->reaped, ms);
    return ok;
}

static void kill_all(struct kid **ks, int n)
{
    for (int i = 0; i < n; i++) {
        struct kid *k = ks[i];
        oc_ctl_chan_close(&k->ch);
        if (k->sp.pid > 0 && !k->reaped) {
            kill(k->sp.pid, SIGKILL);
            (void)oc_spawn_wait(k->sp.pid, &k->status, false);
            k->reaped = true;
            fprintf(stderr, "FAIL %s had to be killed\n", k->name);
            failures++;
        }
    }
}

static bool exited(const struct kid *k, int code)
{
    return k->reaped && WIFEXITED(k->status) && WEXITSTATUS(k->status) == code;
}

/* ---- scenarios ---- */

/* A reader with no hub: heartbeats at the configured rate from the first
 * iteration, correct identity and counters, STARTING (never connected); it
 * exits 0 when the control channel closes, even in reconnect backoff. */
static void s_reader_heartbeats_and_eof(void)
{
    struct kid L;
    struct kid *all[] = {&L};
    if (!spawn_kid(&L, "light", "light", 21, NULL))
        return;
    CHECK_WAIT(all, 1, L.n_hb >= 4, 5000);
    CHECK(L.id_fail == 0 && L.hb_gaps == 0);
    CHECK(L.hb.role == OC_CTL_ROLE_LIGHT && L.hb.state == OC_CTL_STATE_STARTING);
    CHECK(L.hb.rss_kib > 0);
    CHECK(L.hb.c[0] > 0 && L.hb.c[1] == 0 && L.hb.c[1] + L.hb.c[2] == L.hb.c[0]);
    uint64_t a0 = L.hb.c[0];
    CHECK_WAIT(all, 1, L.hb.c[0] > a0, 2000);
    CHECK(count_ev(&L, OC_CTL_EV_READY) == 0);     /* never connected: not ready */
    uint64_t t0 = mono_ms();
    CHECK(close_and_reap(all, 1, &L, 3000));
    CHECK(exited(&L, 0));
    fprintf(stderr, "  reader exited %llu ms after control EOF\n", (unsigned long long)(mono_ms() - t0));
    kill_all(all, 1);
}

/* The hub: READY, then every AUTHORIZE outcome with echoed fields. */
static void s_hub_authorize(void)
{
    struct kid H;
    struct kid *all[] = {&H};
    if (!spawn_kid(&H, "hub", "hub", 1, NULL))
        return;
    CHECK_WAIT(all, 1, H.n_hb >= 1 && H.hb.state == OC_CTL_STATE_READY, 5000);
    CHECK_WAIT(all, 1, count_ev(&H, OC_CTL_EV_READY) == 1, 2000);
    CHECK(H.hb.c[0] == 0 && H.hb.c[1] == 0 && H.hb.c[4] == 0);
    const struct {
        uint8_t src, origin;
        uint32_t inst;
        uint64_t session;
        uint8_t want;
    } cases[] = {
        {OC_SOURCE_LIGHT, OC_ORIGIN_SIMULATED, 5, SESSION, OC_CTL_AUTH_APPLIED},
        {OC_SOURCE_LIGHT, OC_ORIGIN_SIMULATED, 5, SESSION, OC_CTL_AUTH_ALREADY},
        {OC_SOURCE_LIGHT, OC_ORIGIN_SIMULATED, 3, SESSION, OC_CTL_AUTH_STALE},
        {OC_SOURCE_DISTANCE, OC_ORIGIN_LIVE, 6, SESSION, OC_CTL_AUTH_ORIGIN_MISMATCH},
        {OC_SOURCE_DISTANCE, OC_ORIGIN_SIMULATED, 6, SESSION ^ 0xFF, OC_CTL_AUTH_SESSION_MISMATCH},
        {OC_SOURCE_DISTANCE, OC_ORIGIN_SIMULATED, 6, SESSION, OC_CTL_AUTH_APPLIED},
        {OC_SOURCE_LIGHT, OC_ORIGIN_SIMULATED, 8, SESSION, OC_CTL_AUTH_APPLIED},   /* newer instance */
    };
    for (uint32_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint32_t seq = 100 + i;
        CHECK(send_authorize(&H, cases[i].src, cases[i].origin, cases[i].inst, cases[i].session, seq) == 0);
        CHECK_WAIT(all, 1, find_ack(&H, seq) != NULL, 2000);
        const struct oc_ctl_authorize_ack *a = find_ack(&H, seq);
        if (a == NULL)
            continue;
        if (a->result != cases[i].want)
            fprintf(stderr, "  case %u: result %u, want %u\n", i, a->result, cases[i].want);
        CHECK(a->result == cases[i].want && a->err == 0);
        CHECK(a->source == cases[i].src && a->instance == cases[i].inst);
        CHECK(a->session_id == cases[i].session);                 /* echoed, even on mismatch */
    }
    CHECK(H.n_ack == sizeof cases / sizeof cases[0]);
    /* SHUTDOWN for another instance is ignored; for ours, the hub stops. */
    unsigned hb0 = H.n_hb;
    CHECK(send_shutdown(&H, 999) == 0);
    CHECK_WAIT(all, 1, H.n_hb >= hb0 + 3, 3000);
    CHECK(!H.reaped);
    CHECK(send_shutdown(&H, 1) == 0);
    CHECK_WAIT(all, 1, H.reaped, 5000);
    CHECK(exited(&H, 0));
    CHECK(H.id_fail == 0);
    kill_all(all, 1);
}

/* Hub plus both readers under test-supervisor authorization: SOURCE_UP,
 * FIRST_SAMPLE and SOURCE_VALID per source with the reader's instance,
 * per-source accepted counts and status bits in the hub heartbeat, STORE_RECOVER
 * from the capture store; a reader closing gives SOURCE_DOWN(BYE). */
static void s_pipeline_events(void)
{
    struct kid H, L, D;
    struct kid *all[] = {&H, &L, &D};
    int n = 1;
    const char *hub_extra[] = {"--capture-dir", g_cap, "--capture-ms", "800", NULL};
    if (!spawn_kid(&H, "hub", "hub", 1, hub_extra))
        return;
    CHECK_WAIT(all, n, H.hb.state == OC_CTL_STATE_READY, 5000);
    CHECK_WAIT(all, n, find_ev(&H, OC_CTL_EV_STORE_RECOVER, 0, 0, false) != NULL, 3000);
    CHECK(send_authorize(&H, OC_SOURCE_LIGHT, OC_ORIGIN_SIMULATED, 5, SESSION, 1) == 0);
    CHECK(send_authorize(&H, OC_SOURCE_DISTANCE, OC_ORIGIN_SIMULATED, 6, SESSION, 2) == 0);
    CHECK_WAIT(all, n, H.n_ack == 2, 3000);
    CHECK(H.ack[0].result == OC_CTL_AUTH_APPLIED && H.ack[1].result == OC_CTL_AUTH_APPLIED);
    if (!spawn_kid(&L, "light", "light", 5, NULL) || !spawn_kid(&D, "distance", "distance", 6, NULL)) {
        kill_all(all, 3);
        return;
    }
    n = 3;
    CHECK_WAIT(all, n, find_ev(&H, OC_CTL_EV_SOURCE_VALID, OC_SOURCE_LIGHT, 5, true) != NULL &&
                           find_ev(&H, OC_CTL_EV_SOURCE_VALID, OC_SOURCE_DISTANCE, 6, true) != NULL,
               5000);
    CHECK(find_ev(&H, OC_CTL_EV_SOURCE_UP, OC_SOURCE_LIGHT, 5, true) != NULL);
    CHECK(find_ev(&H, OC_CTL_EV_SOURCE_UP, OC_SOURCE_DISTANCE, 6, true) != NULL);
    CHECK(find_ev(&H, OC_CTL_EV_FIRST_SAMPLE, OC_SOURCE_LIGHT | (OC_ST_OK << 8), 5, true) != NULL);
    CHECK(find_ev(&H, OC_CTL_EV_FIRST_SAMPLE, OC_SOURCE_DISTANCE | (OC_ST_OK << 8), 6, true) != NULL);
    CHECK(count_ev(&H, OC_CTL_EV_FIRST_SAMPLE) == 2);
    CHECK_WAIT(all, n, (H.hb.c[4] & 3u) == 3u && H.hb.c[0] > 0 && H.hb.c[1] > 0, 3000);
    CHECK_WAIT(all, n, L.hb.state == OC_CTL_STATE_READY && D.hb.state == OC_CTL_STATE_READY, 3000);
    CHECK(count_ev(&L, OC_CTL_EV_READY) == 1 && count_ev(&D, OC_CTL_EV_READY) == 1);
    /* READY can be reported before the first sample is sent: wait for one. */
    CHECK_WAIT(all, n, L.hb.c[1] > 0, 3000);
    CHECK(L.hb.c[1] + L.hb.c[2] == L.hb.c[0]);
    /* Per source: light (20 ms) delivers more than distance (50 ms). */
    uint64_t l0 = H.hb.c[0], d0 = H.hb.c[1];
    CHECK_WAIT(all, n, H.hb.c[0] > l0 + 20 && H.hb.c[1] > d0 + 5, 3000);
    CHECK(H.hb.c[0] > H.hb.c[1]);
    /* The light reader leaves (control EOF): BYE, SOURCE_DOWN, bit cleared. */
    CHECK(close_and_reap(all, n, &L, 3000));
    CHECK(exited(&L, 0));
    CHECK_WAIT(all, n, find_ev(&H, OC_CTL_EV_SOURCE_DOWN, OC_SOURCE_LIGHT | (OC_HUB_CLOSE_BYE << 8), 5, true) != NULL,
               3000);
    CHECK_WAIT(all, n, (H.hb.c[4] & 3u) == 2u, 3000);
    uint64_t l1 = H.hb.c[0];
    CHECK_WAIT(all, n, H.hb.c[1] > d0 + 20, 3000);
    CHECK(H.hb.c[0] == l1);                                     /* light no longer counts */
    CHECK(close_and_reap(all, n, &D, 3000) && exited(&D, 0));
    CHECK(close_and_reap(all, n, &H, 5000) && exited(&H, 0));
    CHECK(H.id_fail == 0 && L.id_fail == 0 && D.id_fail == 0);
    CHECK(H.hb_gaps == 0 && L.hb_gaps == 0 && D.hb_gaps == 0);
    kill_all(all, n);
}

/* A reader started before its authorization reports HELLO_REJECTED
 * (NOT_READY), then connects once AUTHORIZE is applied. */
static void s_reader_before_authorization(void)
{
    struct kid H, L;
    struct kid *all[] = {&H, &L};
    if (!spawn_kid(&H, "hub", "hub", 1, NULL))
        return;
    CHECK_WAIT(all, 1, H.hb.state == OC_CTL_STATE_READY, 5000);
    if (!spawn_kid(&L, "light", "light", 5, NULL)) {
        kill_all(all, 1);
        return;
    }
    CHECK_WAIT(all, 2, find_ev(&L, OC_CTL_EV_HELLO_REJECTED, OC_REJECT_NOT_READY, 0, true) != NULL, 4000);
    CHECK(L.hb.state == OC_CTL_STATE_STARTING);
    CHECK(send_authorize(&H, OC_SOURCE_LIGHT, OC_ORIGIN_SIMULATED, 5, SESSION, 1) == 0);
    CHECK_WAIT(all, 2, find_ev(&H, OC_CTL_EV_SOURCE_UP, OC_SOURCE_LIGHT, 5, true) != NULL, 5000);
    CHECK_WAIT(all, 2, L.hb.state == OC_CTL_STATE_READY, 3000);
    CHECK(close_and_reap(all, 2, &L, 3000) && exited(&L, 0));
    CHECK(close_and_reap(all, 2, &H, 5000) && exited(&H, 0));
    kill_all(all, 2);
}

/* Sensor failures: SENSOR_FAIL / SENSOR_OK from the reader, non-OK counted,
 * and the hub's SOURCE_VALID after a non-OK sample. */
static void s_sensor_events(void)
{
    struct kid H, L;
    struct kid *all[] = {&H, &L};
    if (!spawn_kid(&H, "hub", "hub", 1, NULL))
        return;
    CHECK_WAIT(all, 1, H.hb.state == OC_CTL_STATE_READY, 5000);
    CHECK(send_authorize(&H, OC_SOURCE_LIGHT, OC_ORIGIN_SIMULATED, 7, SESSION, 1) == 0);
    CHECK_WAIT(all, 1, H.n_ack == 1, 3000);
    const char *ex[] = {"--fault-every", "4", NULL};
    if (!spawn_kid(&L, "light", "light", 7, ex)) {
        kill_all(all, 1);
        return;
    }
    CHECK_WAIT(all, 2, find_ev(&L, OC_CTL_EV_SENSOR_FAIL, OC_ST_TIMEOUT, 1, true) != NULL &&
                           find_ev(&L, OC_CTL_EV_SENSOR_OK, 1, 0, true) != NULL, 5000);
    CHECK_WAIT(all, 2, count_ev(&H, OC_CTL_EV_SOURCE_VALID) >= 2, 5000);
    CHECK_WAIT(all, 2, L.hb.c[3] > 0 && L.hb.c[3] <= L.hb.c[0], 3000);
    CHECK(close_and_reap(all, 2, &L, 3000) && exited(&L, 0));
    CHECK(close_and_reap(all, 2, &H, 5000) && exited(&H, 0));
    CHECK(L.id_fail == 0 && H.id_fail == 0);
    kill_all(all, 2);
}

/* Malformed datagrams are survived; a protocol version error is fatal: the
 * child sends FATAL (best effort) and exits 4. */
static void s_bad_input_and_fatal(void)
{
    struct kid L;
    struct kid *all[] = {&L};
    if (!spawn_kid(&L, "light", "light", 3, NULL))
        return;
    CHECK_WAIT(all, 1, L.n_hb >= 1, 5000);
    uint8_t junk[28] = {OC_CTL_VERSION, 0x99, 24, 0};
    CHECK(send(L.ch.fd, junk, sizeof junk, MSG_NOSIGNAL) == (ssize_t)sizeof junk);
    CHECK(send(L.ch.fd, junk, 0, MSG_NOSIGNAL) == 0);
    unsigned hb0 = L.n_hb;
    CHECK_WAIT(all, 1, L.n_hb >= hb0 + 3, 3000);
    CHECK(!L.reaped);
    junk[0] = 0x09;                                           /* wrong version */
    CHECK(send(L.ch.fd, junk, sizeof junk, MSG_NOSIGNAL) == (ssize_t)sizeof junk);
    CHECK_WAIT(all, 1, L.reaped, 5000);
    CHECK(exited(&L, 4));
    pump(all, 1, 100);
    const struct oc_ctl_event *f = find_ev(&L, OC_CTL_EV_FATAL, 0, 0, false);
    CHECK(f != NULL && f->arg0 == 4);
    kill_all(all, 1);
}

/* --supervised without a control socket on fd 3: configuration error. */
static void s_fd3_not_a_control_socket(void)
{
    for (int variant = 0; variant < 2; variant++) {
        pid_t pid = fork();
        if (pid == 0) {
            int nul = open("/dev/null", O_RDONLY);
            if (variant == 0) {
                if (nul != 3)
                    dup2(nul, 3);
            } else {
                close(3);
            }
            char *av[] = {"openchair", "--role", "light", "--input", "sim", "--supervised",
                          "--runtime-dir", g_dir, "--session-id", SESSION_HEX, "--instance", "1",
                          NULL};
            execv(OPENCHAIR_BIN, av);
            _exit(127);
        }
        int st = 0;
        CHECK(pid > 0 && waitpid(pid, &st, 0) == pid);
        CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 3);
    }
}

/* S10.1 (#42): a supervised LIVE hub with the UI on dedicated FIFO endpoints
 * (no readers, no hardware). The UI starts, nothing offers or starts an
 * automatic capture: automatic LIVE diagnosis stays disabled under the
 * supervisor exactly as without it. */
static char g_scrbuf[1 << 16];
static size_t g_scrlen;

static void scr_read(int fd)
{
    for (;;) {
        ssize_t n = read(fd, g_scrbuf + g_scrlen, sizeof g_scrbuf - 1 - g_scrlen);
        if (n <= 0)
            break;
        g_scrlen += (size_t)n;
        if (g_scrlen >= sizeof g_scrbuf - 1)
            break;
    }
    g_scrbuf[g_scrlen] = '\0';
}

static bool file_has(const char *path, const char *a, const char *b)
{
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return false;
    char line[1024];
    bool ok = false;
    while (!ok && fgets(line, sizeof line, f) != NULL)
        ok = strstr(line, a) != NULL && (b == NULL || strstr(line, b) != NULL);
    fclose(f);
    return ok;
}

static void s_hub_ui_live_disabled(void)
{
    char keys[128], screen[128];
    snprintf(keys, sizeof keys, "%s/live-keys", g_cap);
    snprintf(screen, sizeof screen, "%s/live-screen", g_cap);
    CHECK(mkfifo(keys, 0600) == 0 && mkfifo(screen, 0600) == 0);
    int kfd = open(keys, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    int sfd = open(screen, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    CHECK(kfd >= 0 && sfd >= 0);
    struct kid H;
    struct kid *all[] = {&H};
    const char *ex[] = {"--ui", "cli", "--ui-in", keys, "--ui-out", screen, NULL};
    g_input = "live";
    bool ok = spawn_kid(&H, "hub", "hub", 7, ex);
    g_input = "sim";
    if (ok) {
        CHECK_WAIT(all, 1, H.n_hb >= 1 && H.hb.state == OC_CTL_STATE_READY, 5000);
        CHECK_WAIT(all, 1, (scr_read(sfd), strstr(g_scrbuf, "> Diagnose") != NULL), 5000);
        CHECK(strstr(g_scrbuf, "[LIVE]") != NULL);
        CHECK(write(kfd, "u", 1) == 1);                   /* Controller */
        CHECK_WAIT(all, 1, (scr_read(sfd), strstr(g_scrbuf, "> Controller") != NULL), 5000);
        CHECK(write(kfd, "e", 1) == 1);
        CHECK_WAIT(all, 1, (scr_read(sfd), strstr(g_scrbuf, "> PROPOSED") != NULL), 5000);
        CHECK(strstr(g_scrbuf, "[TEST]") == NULL);        /* no SYNTHETIC entry for LIVE input */
        g_scrlen = 0;
        CHECK(write(kfd, "b", 1) == 1);
        CHECK_WAIT(all, 1, (scr_read(sfd), strstr(g_scrbuf, "> Diagnose") != NULL), 5000);
        CHECK(write(kfd, "e", 1) == 1);                   /* Diagnose */
        CHECK_WAIT(all, 1, (scr_read(sfd), strstr(g_scrbuf, "unavailable") != NULL), 5000);
        CHECK(send_shutdown(&H, 7) == 0);
        CHECK_WAIT(all, 1, H.reaped, 5000);
        CHECK(exited(&H, 0));
        fflush(stdout);
        CHECK(file_has(g_out, "UI_START mode=cli", "stale=0"));
        CHECK(file_has(g_out, "EVENT ev=UI_BIND", "bound=0"));
        CHECK(!file_has(g_out, "EVENT ev=UI_BIND", "bound=1"));
        CHECK(!file_has(g_out, "ev=FUSION_BEGIN", NULL));
    }
    kill_all(all, 1);
    close(kfd);
    close(sfd);
}

static int rm_cb(const char *p, const struct stat *sb, int f, struct FTW *ftw)
{
    (void)sb;
    (void)f;
    (void)ftw;
    return remove(p);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    const char *sc = getenv("OC_TEST_TIME_SCALE");
    if (sc != NULL && atoi(sc) > 0)
        g_scale = (unsigned)atoi(sc);
    snprintf(g_dir, sizeof g_dir, "/tmp/oc-ctlchild-XXXXXX");
    snprintf(g_cap, sizeof g_cap, "/tmp/oc-ctlcap-XXXXXX");
    if (mkdtemp(g_dir) == NULL || mkdtemp(g_cap) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    /* Children write their report lines to a file, so nothing ever blocks. */
    snprintf(g_out, sizeof g_out, "%s/children.out", g_cap);
    int of = open(g_out, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    g_saved_stdout = dup(1);
    if (of < 0 || g_saved_stdout < 0 || dup2(of, 1) != 1) {
        perror("stdout redirect");
        return 1;
    }
    close(of);
    alarm(240 * g_scale);
    RUN(s_reader_heartbeats_and_eof);
    RUN(s_hub_authorize);
    RUN(s_pipeline_events);
    RUN(s_reader_before_authorization);
    RUN(s_sensor_events);
    RUN(s_bad_input_and_fatal);
    RUN(s_fd3_not_a_control_socket);
    RUN(s_hub_ui_live_disabled);
    dup2(g_saved_stdout, 1);
    if (failures != 0) {
        fprintf(stderr, "test_ctl_child: %d check(s) failed; child output kept in %s\n", failures, g_out);
        nftw(g_dir, rm_cb, 8, FTW_DEPTH | FTW_PHYS);
        return 1;
    }
    nftw(g_dir, rm_cb, 8, FTW_DEPTH | FTW_PHYS);
    nftw(g_cap, rm_cb, 8, FTW_DEPTH | FTW_PHYS);
    printf("test_ctl_child: all passed [SIMULATED]\n");
    return 0;
}

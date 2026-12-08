/* ctl_fake_child: a misbehaving child for supervisor failure-path tests
 * (S4 slice 4C). The supervisor execs it (--test-child-exe) with the normal
 * child argv. OC_FAKE_MODE selects one misbehaviour for one role; every other
 * role is the REAL openchair (execv of OC_FAKE_REAL with the same argv, fd 3
 * inherited), so the rest of the system is genuine. SIMULATED only.
 *
 * Modes:
 *   hub_no_ack        hub heartbeats READY but never answers AUTHORIZE
 *   hub_bad_seq_ack   hub answers APPLIED with a different auth_seq
 *   hub_reject        hub answers STALE
 *   hub_wrong_session hub heartbeats carry another session (never ready)
 *   hub_wrong_pid     hub heartbeats carry another pid (never ready)
 *   hub_noise         hub sends malformed/oversized/zero-length datagrams, a
 *                     stale-instance event and an unsolicited ACK, then execs
 *                     the real hub (startup must still succeed)
 *   light_exit        the light reader exits 1 at once
 *   hub_exit_late     hub heartbeats READY and ACKs correctly (so both readers
 *                     are spawned) but has no socket, then exits 5 after 1 s
 *   hub_stubborn      like hub_no_ack, but ignores control EOF and SIGTERM:
 *                     teardown must fall back to SIGKILL
 *   light_detach      a proxy runs the REAL light reader behind its own
 *                     socketpair and relays control traffic (heartbeat pid
 *                     rewritten to the proxy's, the pid the supervisor
 *                     spawned); after OC_FAKE_DETACH_MS (default 3000) it
 *                     closes the supervisor's channel and stays alive
 *   light_silent      (S4.5B) the light reader stays alive and never sends a
 *                     heartbeat (startup grace must expire)
 *   light_starting    (S4.5B) the light reader heartbeats STARTING forever
 *                     with a correct identity (ready timeout must expire)
 *   hub_proxy_noack   (S4.5B) a proxy relays the REAL hub but drops every
 *                     AUTHORIZE with auth_seq >= 3, i.e. every one after the
 *                     two startup authorizations (replacements never get an ACK)
 *   hub_proxy_stale   (S4.5B) a proxy relays the REAL hub; when the first
 *                     replacement AUTHORIZE for light (auth_seq >= 3) arrives it
 *                     first replays the hub's saved SOURCE_UP, FIRST_SAMPLE and
 *                     SOURCE_VALID events for the OLD light instance
 *   hub_exit          (S4.5C) the hub exits 1 at once
 *   hub_silent        (S4.5C) the hub stays alive and never heartbeats
 *   hub_detach        (S4.5C) as light_detach, for the hub (a proxy around
 *                     the REAL hub closes the supervisor's channel after
 *                     OC_FAKE_DETACH_MS and stays alive)
 *   hub_proxy_holdauth (S4.5C) a proxy relays the REAL hub but holds every
 *                     AUTHORIZE with auth_seq >= 3 for OC_FAKE_HOLD_MS
 *                     (default 1500) before forwarding it, so readers knock at
 *                     an unauthorized hub first and late ACKs can be staged
 *   hub_proxy_drop    (S4.5D) a proxy relays the REAL hub but drops every
 *                     EVENT whose code is listed in OC_FAKE_DROP_EVENTS
 *                     ("5,9,11"); events are NOT renumbered, so the supervisor
 *                     sees the ev_seq gap exactly as for a real loss
 *                     With OC_FAKE_HOLD_ACK_MS, AUTHORIZE_ACKs with auth_seq
 *                     >= 3 are also held that long before reaching the
 *                     supervisor (the hub has applied them already).
 *   hub_proxy_stale_after_down (S4.5D) like hub_proxy_stale, but the old light
 *                     instance's saved events are replayed OC_FAKE_REPLAY_DELAY_MS
 *                     (default 300) after the hub's SOURCE_DOWN for light (after
 *                     the crash and its reap, before any replacement is
 *                     authorized)
 *   light_proxy_drop  (S4.5D) a proxy relays the REAL light reader and drops
 *                     its EVENTs listed in OC_FAKE_DROP_EVENTS (e.g. "2",
 *                     SENSOR_FAIL)
 *   light_flood       (S4.5D) a proxy relays the REAL light reader; after
 *                     OC_FAKE_FLOOD_AFTER_MS (default 2000) every heartbeat is
 *                     also re-sent OC_FAKE_FLOOD_COPIES (default 400) times
 *                     (valid but stale duplicates: a flood, not garbage)
 *   light_garbage     (S4.5D) a proxy relays the REAL light reader; after
 *                     OC_FAKE_GARBAGE_AFTER_MS (default 2000) it also sends a
 *                     malformed datagram every OC_FAKE_GARBAGE_MS (default 20)
 *   light_deaf        (S4.6) a proxy relays the REAL light reader's messages to
 *                     the supervisor but never reads fd 3, so it cannot see
 *                     control EOF: only a parent-death signal stops it when
 *                     the supervisor dies
 * OC_FAKE_CLEAR_HUB_BITS=<mask> (S4.5D) with a hub proxy: clears those c4 status
 * bits in every hub heartbeat (e.g. 16: the hub never reports a fresh valid
 * LIGHT sample); with OC_FAKE_CLEAR_AFTER_MS only after that delay.
 * OC_FAKE_DROP_STOPPING_HB=1 (Stage 2A) with a hub proxy: drops the hub's
 * STOPPING-state heartbeats (its final evidence at shutdown never arrives).
 * OC_FAKE_ZERO_READER_ATTEMPTED=1 (Stage 2B) with a light proxy: reports
 * attempted=0 (and sent, dropped, non_ok = 0, as the encoder requires) in
 * every light heartbeat, i.e. a READY reader that shows no classified sample
 * (no evidence of current hardware health).
 * OC_FAKE_LIGHT_DROP="2,3" (S4.5D) additionally routes the light reader
 * through a dropping proxy (as light_proxy_drop) whatever OC_FAKE_MODE is, so a
 * hub proxy and a light proxy can be combined.
 * OC_FAKE_APPEND="role:arg arg;role:arg" appends arguments when the REAL
 * openchair is exec'ed for that role (e.g. "light:--drop-conn-on-sigusr1").
 * Proxies rewrite the heartbeat pid to their own (the pid the supervisor
 * spawned) and renumber hub events so injected ones are in sequence.
 *
 * OC_FAKE_FROM_INSTANCE / OC_FAKE_TO_INSTANCE (default: every instance) limit
 * the misbehaviour to a range of --instance values; any other instance is the
 * real openchair. S4.5B uses this to make only replacements misbehave. */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "oc_ctl_chan.h"

static const char *arg_after(int argc, char **argv, const char *k)
{
    for (int i = 0; i + 1 < argc; i++)
        if (strcmp(argv[i], k) == 0)
            return argv[i + 1];
    return NULL;
}

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static const char *arg_after(int argc, char **argv, const char *k);

static void exec_real(char **argv)
{
    const char *real = getenv("OC_FAKE_REAL");
    if (real == NULL) {
        fputs("ctl_fake_child: OC_FAKE_REAL not set\n", stderr);
        _exit(126);
    }
    int argc = 0;
    while (argv[argc] != NULL)
        argc++;
    static char buf[1024];
    static char *av[96];
    const char *app = getenv("OC_FAKE_APPEND"), *role = arg_after(argc, argv, "--role");
    if (app != NULL && role != NULL && argc < 64) {
        int n = 0;
        for (; n < argc; n++)
            av[n] = argv[n];
        snprintf(buf, sizeof buf, "%s", app);
        for (char *ent = strtok(buf, ";"); ent != NULL; ent = strtok(NULL, ";")) {
            char *colon = strchr(ent, ':');
            if (colon == NULL)
                continue;
            *colon = '\0';
            if (strcmp(ent, role) != 0)
                continue;
            for (char *save = NULL, *a = strtok_r(colon + 1, " ", &save); a != NULL && n < 94;
                 a = strtok_r(NULL, " ", &save))
                av[n++] = a;
        }
        av[n] = NULL;
        argv = av;
    }
    execv(real, argv);
    perror("ctl_fake_child: execv");
    _exit(127);
}

static void send_raw(int fd, const void *b, size_t n)
{
    (void)send(fd, b, n, MSG_NOSIGNAL);
}

/* Relay between the supervisor (fd 3) and a real child of `role`.
 * light_detach: closes the supervisor's channel after OC_FAKE_DETACH_MS.
 * hub_proxy_noack / hub_proxy_stale: see the header. */
static int relay(char **argv, uint8_t role, const char *mode)
{
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sv) != 0)
        return 3;
    pid_t k = fork();
    if (k == 0) {
        if (dup2(sv[1], 3) != 3)     /* dup2 clears CLOEXEC on fd 3 */
            _exit(126);
        (void)prctl(PR_SET_PDEATHSIG, SIGKILL);   /* a SIGKILLed proxy takes its real child along */
        exec_real(argv);
    }
    close(sv[1]);
    const size_t ml = strlen(mode);
    const bool detach = ml > 7 && strcmp(mode + ml - 7, "_detach") == 0;
    const bool hold = strcmp(mode, "hub_proxy_holdauth") == 0;
    const bool drop = strcmp(mode, "hub_proxy_drop") == 0 || strcmp(mode, "light_proxy_drop") == 0;
    const bool after_down = strcmp(mode, "hub_proxy_stale_after_down") == 0;
    const char *ham = getenv("OC_FAKE_HOLD_ACK_MS");
    const char *rdm = getenv("OC_FAKE_REPLAY_DELAY_MS");
    const uint64_t replay_delay_ns = (uint64_t)(rdm != NULL ? strtoull(rdm, NULL, 10) : 300u) * 1000000ull;
    uint64_t replay_at = 0;
    const uint64_t hold_ack_ns = ham != NULL ? strtoull(ham, NULL, 10) * 1000000ull : 0;
    struct {
        uint8_t b[OC_CTL_RECV_CAP];
        size_t n;
        uint64_t due;
    } held_up[16];
    unsigned nheld_up = 0;
    const bool flood = strcmp(mode, "light_flood") == 0;
    const bool garbage = strcmp(mode, "light_garbage") == 0;
    const bool deaf = strcmp(mode, "light_deaf") == 0;
    const char *dl = role == OC_CTL_ROLE_LIGHT && getenv("OC_FAKE_LIGHT_DROP") != NULL ? getenv("OC_FAKE_LIGHT_DROP")
                                                                                     : getenv("OC_FAKE_DROP_EVENTS");
    const char *fa = getenv("OC_FAKE_FLOOD_AFTER_MS"), *fc = getenv("OC_FAKE_FLOOD_COPIES");
    const char *ga = getenv("OC_FAKE_GARBAGE_AFTER_MS"), *gm = getenv("OC_FAKE_GARBAGE_MS");
    const uint64_t t_start = mono_ns();
    const uint64_t flood_at = t_start + (uint64_t)(fa != NULL ? strtoull(fa, NULL, 10) : 2000u) * 1000000ull;
    const unsigned copies = fc != NULL ? (unsigned)strtoul(fc, NULL, 10) : 400u;
    const uint64_t garbage_at = t_start + (uint64_t)(ga != NULL ? strtoull(ga, NULL, 10) : 2000u) * 1000000ull;
    const uint64_t garbage_ns = (uint64_t)(gm != NULL ? strtoull(gm, NULL, 10) : 20u) * 1000000ull;
    uint64_t next_garbage = garbage_at;
    const char *hm = getenv("OC_FAKE_HOLD_MS");
    const uint64_t hold_ns = (uint64_t)(hm != NULL ? strtoull(hm, NULL, 10) : 1500u) * 1000000ull;
    struct {
        uint8_t b[OC_CTL_RECV_CAP];
        size_t n;
        uint64_t due;
    } held[16];
    unsigned nheld = 0;
    const bool noack = strcmp(mode, "hub_proxy_noack") == 0;
    const bool stale = strcmp(mode, "hub_proxy_stale") == 0 || strcmp(mode, "hub_proxy_stale_after_down") == 0;
    const char *d = getenv("OC_FAKE_DETACH_MS");
    uint64_t detach_at = mono_ns() + (uint64_t)(d != NULL ? atoi(d) : 3000) * 1000000ull;
    const struct oc_ctl_channel up = {role, OC_CTL_TO_SUPERVISOR};
    const struct oc_ctl_channel down = {role, OC_CTL_TO_CHILD};
    uint32_t ev_seq = 0;
    struct oc_ctl_msg saved[3];
    bool have[3] = {false, false, false}, replayed = false;
    for (;;) {
        if (detach && mono_ns() >= detach_at)
            break;
        for (unsigned i = 0; i < nheld_up;) {   /* release held ACKs that are due, in order */
            if (mono_ns() < held_up[i].due)
                break;
            send_raw(3, held_up[i].b, held_up[i].n);
            memmove(&held_up[i], &held_up[i + 1], (nheld_up - i - 1) * sizeof held_up[0]);
            nheld_up--;
        }
        for (unsigned i = 0; i < nheld;) {   /* release held AUTHORIZEs that are due, in order */
            if (mono_ns() < held[i].due)
                break;
            send_raw(sv[0], held[i].b, held[i].n);
            memmove(&held[i], &held[i + 1], (nheld - i - 1) * sizeof held[0]);
            nheld--;
        }
        if (garbage && mono_ns() >= next_garbage) {
            uint8_t junk[28] = {OC_CTL_VERSION, 0x99, 24, 0};   /* unknown message type */
            send_raw(3, junk, sizeof junk);
            next_garbage = mono_ns() + garbage_ns;
        }
        struct pollfd p[2] = {{.fd = deaf ? -1 : 3, .events = POLLIN}, {.fd = sv[0], .events = POLLIN}};
        (void)poll(p, 2, garbage ? 5 : 50);
        uint8_t b[OC_CTL_RECV_CAP];
        if (p[1].revents != 0) {
            ssize_t n = recv(sv[0], b, sizeof b, MSG_DONTWAIT);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                int st = 0;              /* the real child is gone: so are we */
                (void)waitpid(k, &st, 0);
                return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
            }
            struct oc_ctl_msg m = {0};
            if (n > 0 && oc_ctl_decode(b, (size_t)n, &up, &m) == 0) {
                if (m.type == OC_CTL_HEARTBEAT)
                    m.u.hb.pid = (uint32_t)getpid();
                if (m.type == OC_CTL_HEARTBEAT && role == OC_CTL_ROLE_HUB && getenv("OC_FAKE_CLEAR_HUB_BITS") != NULL &&
                    mono_ns() >= t_start + (getenv("OC_FAKE_CLEAR_AFTER_MS") != NULL
                                                ? strtoull(getenv("OC_FAKE_CLEAR_AFTER_MS"), NULL, 10) * 1000000ull
                                                : 0))
                    m.u.hb.c[4] &= ~(uint64_t)strtoull(getenv("OC_FAKE_CLEAR_HUB_BITS"), NULL, 10);
                if (m.type == OC_CTL_HEARTBEAT && role == OC_CTL_ROLE_LIGHT &&
                    getenv("OC_FAKE_ZERO_READER_ATTEMPTED") != NULL)
                    m.u.hb.c[0] = m.u.hb.c[1] = m.u.hb.c[2] = m.u.hb.c[3] = 0;   /* consistent: nothing */
                if (m.type == OC_CTL_HEARTBEAT && role == OC_CTL_ROLE_HUB &&
                    m.u.hb.state == OC_CTL_STATE_STOPPING && getenv("OC_FAKE_DROP_STOPPING_HB") != NULL)
                    continue;            /* the final evidence is lost */
                if (drop && m.type == OC_CTL_EVENT && dl != NULL) {
                    char code[16];
                    snprintf(code, sizeof code, ",%u,", (unsigned)m.u.ev.code);
                    char list[128];
                    snprintf(list, sizeof list, ",%s,", dl);
                    if (strstr(list, code) != NULL)
                        continue;        /* dropped; ev_seq left as is (a visible gap) */
                }
                if (m.type == OC_CTL_EVENT && !detach && !drop) {
                    m.u.ev.ev_seq = ev_seq++;
                    unsigned src = (unsigned)(m.u.ev.code == OC_CTL_EV_FIRST_SAMPLE ? (m.u.ev.arg0 & 0xFFu)
                                                                                   : m.u.ev.arg0);
                    int slot = m.u.ev.code == OC_CTL_EV_SOURCE_UP      ? 0
                               : m.u.ev.code == OC_CTL_EV_FIRST_SAMPLE ? 1
                               : m.u.ev.code == OC_CTL_EV_SOURCE_VALID ? 2
                                                                       : -1;
                    if (stale && !replayed && src == 1 && slot >= 0 && !have[slot]) {
                        saved[slot] = m;
                        have[slot] = true;
                    }
                }
                size_t len = 0;
                if (oc_ctl_encode(&m, &up, b, sizeof b, &len) == 0)
                    n = (ssize_t)len;
                if (hold_ack_ns != 0 && m.type == OC_CTL_AUTHORIZE_ACK && m.u.ack.auth_seq >= 3 && nheld_up < 16) {
                    memcpy(held_up[nheld_up].b, b, (size_t)n);
                    held_up[nheld_up].n = (size_t)n;
                    held_up[nheld_up].due = mono_ns() + hold_ack_ns;
                    nheld_up++;
                    continue;            /* the hub applied it; the supervisor learns later */
                }
            }
            if (n > 0)
                send_raw(3, b, (size_t)n);
            if (after_down && !replayed && replay_at == 0 && m.type == OC_CTL_EVENT &&
                m.u.ev.code == OC_CTL_EV_SOURCE_DOWN && (m.u.ev.arg0 & 0xFFu) == 1)
                replay_at = mono_ns() + replay_delay_ns;   /* after the supervisor has reaped the reader */
            if (flood && n > 1 && b[1] == OC_CTL_HEARTBEAT && mono_ns() >= flood_at)
                for (unsigned i = 0; i < copies; i++)
                    send_raw(3, b, (size_t)n);   /* stale duplicates (same hb_seq) */
        }
        if (after_down && !replayed && replay_at != 0 && mono_ns() >= replay_at) {
            replayed = true;             /* old-instance events after the crash, before re-authorization */
            for (int i = 0; i < 3; i++) {
                if (!have[i])
                    continue;
                struct oc_ctl_msg e = saved[i];
                e.u.ev.ev_seq = ev_seq++;
                e.u.ev.mono_ns = mono_ns();
                uint8_t eb[OC_CTL_RECV_CAP];
                size_t len = 0;
                if (oc_ctl_encode(&e, &up, eb, sizeof eb, &len) == 0)
                    send_raw(3, eb, len);
            }
        }
        if (p[0].revents != 0) {
            ssize_t n = recv(3, b, sizeof b, MSG_DONTWAIT);
            if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
                close(sv[0]);            /* supervisor closed: the real child sees EOF */
                (void)waitpid(k, NULL, 0);
                return 0;
            }
            struct oc_ctl_msg m;
            if (n > 0 && oc_ctl_decode(b, (size_t)n, &down, &m) == 0 && m.type == OC_CTL_AUTHORIZE &&
                m.u.auth.auth_seq >= 3) {
                if (noack)
                    continue;            /* dropped: no ACK will ever come */
                if (hold && nheld < 16) {
                    memcpy(held[nheld].b, b, (size_t)n);
                    held[nheld].n = (size_t)n;
                    held[nheld].due = mono_ns() + hold_ns;
                    nheld++;
                    continue;            /* forwarded later */
                }
                if (stale && !after_down && !replayed && m.u.auth.source == 1) {
                    replayed = true;     /* old-instance events AFTER the new AUTHORIZE */
                    for (int i = 0; i < 3; i++) {
                        if (!have[i])
                            continue;
                        struct oc_ctl_msg e = saved[i];
                        e.u.ev.ev_seq = ev_seq++;
                        e.u.ev.mono_ns = mono_ns();
                        uint8_t eb[OC_CTL_RECV_CAP];
                        size_t len = 0;
                        if (oc_ctl_encode(&e, &up, eb, sizeof eb, &len) == 0)
                            send_raw(3, eb, len);
                    }
                }
            }
            if (n > 0)
                send_raw(sv[0], b, (size_t)n);
        }
    }
    close(3);                        /* the supervisor sees control EOF from a LIVE process */
    close(sv[0]);                    /* the real reader sees EOF and exits */
    (void)waitpid(k, NULL, 0);
    for (;;)
        pause();                     /* stays alive until SIGKILL */
}

/* light_starting: heartbeats STARTING with a correct identity until control EOF. */
static int light_starting(int argc, char **argv)
{
    uint64_t session = strtoull(arg_after(argc, argv, "--session-id"), NULL, 16);
    uint32_t inst = (uint32_t)strtoul(arg_after(argc, argv, "--instance"), NULL, 10);
    const char *hbs = arg_after(argc, argv, "--heartbeat-ms");
    uint64_t period = (uint64_t)(hbs != NULL ? atoi(hbs) : 1000) * 1000000ull;
    struct oc_ctl_chan ch;
    oc_ctl_chan_init(&ch);
    if (oc_ctl_chan_attach(&ch, 3, OC_CTL_ROLE_LIGHT, false) != 0)
        return 3;
    uint32_t hb_seq = 0;
    uint64_t next = mono_ns();
    for (;;) {
        uint64_t now = mono_ns();
        if (now >= next) {
            struct oc_ctl_msg m = {.type = OC_CTL_HEARTBEAT};
            m.u.hb = (struct oc_ctl_heartbeat){.role = OC_CTL_ROLE_LIGHT, .state = OC_CTL_STATE_STARTING,
                                               .instance = inst, .session_id = session, .hb_seq = hb_seq++,
                                               .pid = (uint32_t)getpid(), .mono_ns = now, .rss_kib = 1};
            (void)oc_ctl_chan_send(&ch, &m);
            next = now + period;
        }
        struct pollfd p = {.fd = ch.fd, .events = POLLIN};
        (void)poll(&p, 1, 50);
        struct oc_ctl_msg in;
        int rc;
        while ((rc = oc_ctl_chan_recv(&ch, &in)) != -EAGAIN)
            if (rc == -EPIPE || rc == -ENOTCONN || rc == -EPROTONOSUPPORT)
                return 0;
    }
}

static bool instance_selected(int argc, char **argv)
{
    const char *i = arg_after(argc, argv, "--instance");
    const char *lo = getenv("OC_FAKE_FROM_INSTANCE"), *hi = getenv("OC_FAKE_TO_INSTANCE");
    unsigned long v = i != NULL ? strtoul(i, NULL, 10) : 0;
    return (lo == NULL || v >= strtoul(lo, NULL, 10)) && (hi == NULL || v <= strtoul(hi, NULL, 10));
}

int main(int argc, char **argv)
{
    const char *mode = getenv("OC_FAKE_MODE");
    const char *role = arg_after(argc, argv, "--role");
    if (mode == NULL || role == NULL || !instance_selected(argc, argv))
        exec_real(argv);
    if (getenv("OC_FAKE_LIGHT_DROP") != NULL && strcmp(role, "light") == 0)
        return relay(argv, OC_CTL_ROLE_LIGHT, "light_proxy_drop");
    if (strcmp(mode, "light_detach") == 0) {
        if (strcmp(role, "light") == 0)
            return relay(argv, OC_CTL_ROLE_LIGHT, mode);
        exec_real(argv);
    }
    if (strcmp(mode, "light_flood") == 0 || strcmp(mode, "light_garbage") == 0 ||
        strcmp(mode, "light_proxy_drop") == 0 || strcmp(mode, "light_deaf") == 0) {
        if (strcmp(role, "light") == 0)
            return relay(argv, OC_CTL_ROLE_LIGHT, mode);
        exec_real(argv);
    }
    if (strcmp(mode, "hub_proxy_noack") == 0 || strcmp(mode, "hub_proxy_stale") == 0 ||
        strcmp(mode, "hub_proxy_holdauth") == 0 || strcmp(mode, "hub_detach") == 0 ||
        strcmp(mode, "hub_proxy_drop") == 0 || strcmp(mode, "hub_proxy_stale_after_down") == 0) {
        if (strcmp(role, "hub") == 0)
            return relay(argv, OC_CTL_ROLE_HUB, mode);
        exec_real(argv);
    }
    if (strcmp(mode, "light_silent") == 0) {
        if (strcmp(role, "light") != 0)
            exec_real(argv);
        for (;;)
            pause();                     /* alive, silent, until SIGKILL */
    }
    if (strcmp(mode, "light_starting") == 0) {
        if (strcmp(role, "light") == 0)
            return light_starting(argc, argv);
        exec_real(argv);
    }
    if (strcmp(mode, "light_exit") == 0) {
        if (strcmp(role, "light") == 0)
            return 1;
        exec_real(argv);
    }
    if (strncmp(mode, "hub_", 4) != 0 || strcmp(role, "hub") != 0)
        exec_real(argv);
    if (strcmp(mode, "hub_exit") == 0)
        return 1;
    if (strcmp(mode, "hub_silent") == 0)
        for (;;)
            pause();                     /* alive, silent, until SIGKILL */

    uint64_t session = strtoull(arg_after(argc, argv, "--session-id"), NULL, 16);
    uint32_t inst = (uint32_t)strtoul(arg_after(argc, argv, "--instance"), NULL, 10);
    const char *hbs = arg_after(argc, argv, "--heartbeat-ms");
    uint64_t period = (uint64_t)(hbs != NULL ? atoi(hbs) : 1000) * 1000000ull;

    if (strcmp(mode, "hub_noise") == 0) {
        uint8_t junk[200] = {OC_CTL_VERSION, 0x99, 24, 0};
        send_raw(3, junk, 28);                 /* unknown type */
        send_raw(3, junk, 0);                  /* zero-length */
        junk[1] = OC_CTL_HEARTBEAT;
        send_raw(3, junk, sizeof junk);        /* oversized */
        struct oc_ctl_chan ch;
        oc_ctl_chan_init(&ch);
        if (oc_ctl_chan_attach(&ch, 3, OC_CTL_ROLE_HUB, false) == 0) {
            struct oc_ctl_msg m = {.type = OC_CTL_EVENT};
            m.u.ev = (struct oc_ctl_event){.role = OC_CTL_ROLE_HUB, .code = OC_CTL_EV_SOURCE_UP,
                                           .instance = inst, .session_id = session, .ev_seq = 0,
                                           .mono_ns = mono_ns(), .arg0 = 1, .arg1 = 999};
            (void)oc_ctl_chan_send(&ch, &m);   /* stale instance */
            struct oc_ctl_msg a = {.type = OC_CTL_AUTHORIZE_ACK};
            a.u.ack = (struct oc_ctl_authorize_ack){.source = 1, .result = OC_CTL_AUTH_APPLIED,
                                                    .instance = 1, .session_id = session,
                                                    .auth_seq = 777};
            (void)oc_ctl_chan_send(&ch, &a);   /* unsolicited */
        }
        /* fd 3 must survive exec: undo the CLOEXEC that attach set. */
        (void)fcntl(3, F_SETFD, 0);
        exec_real(argv);
    }

    const bool stubborn = strcmp(mode, "hub_stubborn") == 0;
    if (stubborn)
        signal(SIGTERM, SIG_IGN);
    struct oc_ctl_chan ch;
    oc_ctl_chan_init(&ch);
    if (oc_ctl_chan_attach(&ch, 3, OC_CTL_ROLE_HUB, false) != 0)
        return 3;
    uint32_t hb_seq = 0;
    uint64_t next = mono_ns(), start = next;
    for (;;) {
        uint64_t now = mono_ns();
        if (strcmp(mode, "hub_exit_late") == 0 && now - start > 1000000000ull)
            return 5;
        if (now >= next) {
            struct oc_ctl_msg m = {.type = OC_CTL_HEARTBEAT};
            m.u.hb = (struct oc_ctl_heartbeat){
                .role = OC_CTL_ROLE_HUB, .state = OC_CTL_STATE_READY, .instance = inst,
                .session_id = strcmp(mode, "hub_wrong_session") == 0 ? session ^ 1 : session,
                .hb_seq = hb_seq++,
                .pid = (uint32_t)getpid() + (strcmp(mode, "hub_wrong_pid") == 0 ? 1u : 0u),
                .mono_ns = now, .rss_kib = 1};
            (void)oc_ctl_chan_send(&ch, &m);
            next = now + period;
        }
        struct pollfd p = {.fd = ch.fd, .events = POLLIN};
        (void)poll(&p, 1, 50);
        struct oc_ctl_msg in;
        int rc;
        while ((rc = oc_ctl_chan_recv(&ch, &in)) != -EAGAIN) {
            if (rc == -EPIPE || rc == -ENOTCONN || rc == -EPROTONOSUPPORT) {
                if (!stubborn)
                    return 0;                   /* control EOF: exit like a real child */
                oc_ctl_chan_close(&ch);
                for (;;)
                    pause();                    /* stays until SIGKILL */
            }
            if (rc == 0 && in.type == OC_CTL_SHUTDOWN && !stubborn)
                return 0;                       /* S4.6: SHUTDOWN, like a real child */
            if (rc != 0 || in.type != OC_CTL_AUTHORIZE)
                continue;
            if (strcmp(mode, "hub_no_ack") == 0 || stubborn)
                continue;
            struct oc_ctl_msg a = {.type = OC_CTL_AUTHORIZE_ACK};
            a.u.ack = (struct oc_ctl_authorize_ack){
                .source = in.u.auth.source, .instance = in.u.auth.instance,
                .session_id = in.u.auth.session_id,
                .auth_seq = in.u.auth.auth_seq + (strcmp(mode, "hub_bad_seq_ack") == 0 ? 1000u : 0u),
                .result = strcmp(mode, "hub_reject") == 0 ? OC_CTL_AUTH_STALE : OC_CTL_AUTH_APPLIED};
            (void)oc_ctl_chan_send(&ch, &a);
        }
    }
}

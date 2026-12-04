#define _GNU_SOURCE

#include "oc_role_ctl.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MS_NS 1000000ull

void oc_role_ctl_init(struct oc_role_ctl *c)
{
    *c = (struct oc_role_ctl){.statm_fd = -1};
    oc_ctl_chan_init(&c->ch);
}

static uint8_t ctl_role(enum oc_role_kind k)
{
    return k == OC_ROLE_HUB ? OC_CTL_ROLE_HUB : k == OC_ROLE_LIGHT ? OC_CTL_ROLE_LIGHT
                                                                    : OC_CTL_ROLE_DISTANCE;
}

int oc_role_ctl_open(struct oc_role_ctl *c, const struct oc_role_opts *o, uint64_t now_ns)
{
    oc_role_ctl_init(c);
    if (!o->supervised)
        return 0;
    if (fcntl(OC_ROLE_CTL_FD, F_GETFD) < 0)
        return -EBADF;
    c->role = ctl_role(o->role);
    int rc = oc_ctl_chan_attach(&c->ch, OC_ROLE_CTL_FD, c->role, false);
    if (rc != 0)
        return rc;
    c->statm_fd = open("/proc/self/statm", O_RDONLY | O_CLOEXEC);   /* -1: RSS reported as 0 */
    long pg = sysconf(_SC_PAGESIZE);
    c->page_kib = pg > 0 ? pg / 1024 : 4;
    c->enabled = true;
    c->session_id = o->session_id;
    c->instance = o->instance;
    c->pid = (uint32_t)getpid();
    c->period_ns = (uint64_t)(o->heartbeat_ms != 0 ? o->heartbeat_ms : OC_ROLE_CTL_HB_DEFAULT_MS) * MS_NS;
    c->next_hb_ns = now_ns;              /* first heartbeat on the first loop iteration */
    return 0;
}

int oc_role_ctl_fd(const struct oc_role_ctl *c)
{
    if (!c->enabled || !c->ch.open || c->ch.eof || c->ch.fatal)
        return -1;
    return c->ch.fd;
}

uint64_t oc_role_ctl_next_ns(const struct oc_role_ctl *c)
{
    return c->enabled && c->ch.open ? c->next_hb_ns : UINT64_MAX;
}

/* Resident set in KiB from /proc/self/statm (second field, pages); 0 if unknown. */
static uint32_t rss_kib(const struct oc_role_ctl *c)
{
    if (c->statm_fd < 0)
        return 0;
    char buf[128];
    ssize_t n = pread(c->statm_fd, buf, sizeof buf - 1, 0);
    if (n <= 0)
        return 0;
    buf[n] = '\0';
    char *p = buf, *end = NULL;
    (void)strtoull(p, &end, 10);         /* total program size */
    if (end == p)
        return 0;
    p = end;
    unsigned long long res = strtoull(p, &end, 10);
    if (end == p)
        return 0;
    unsigned long long kib = res * (unsigned long long)c->page_kib;
    return kib > UINT32_MAX ? UINT32_MAX : (uint32_t)kib;
}

void oc_role_ctl_heartbeat_now(struct oc_role_ctl *c, uint64_t now_ns, uint8_t state,
                               const uint64_t c5[5])
{
    if (!c->enabled || !c->ch.open)
        return;
    struct oc_ctl_msg m = {.type = OC_CTL_HEARTBEAT};
    m.u.hb = (struct oc_ctl_heartbeat){.role = c->role, .state = state, .instance = c->instance,
                                       .session_id = c->session_id, .hb_seq = c->hb_seq++,
                                       .pid = c->pid, .mono_ns = now_ns, .rss_kib = rss_kib(c)};
    for (unsigned k = 0; k < OC_CTL_HB_COUNTERS; k++)
        m.u.hb.c[k] = c5[k];
    int rc = oc_ctl_chan_send(&c->ch, &m);
    if (rc == 0)
        c->st.hb_sent++;
    else if (rc == -EAGAIN)
        c->st.hb_dropped++;               /* hb_seq consumed: the supervisor sees the gap */
    else
        c->st.hb_failed++;
}

void oc_role_ctl_tick(struct oc_role_ctl *c, uint64_t now_ns, uint8_t state, const uint64_t c5[5])
{
    if (!c->enabled || !c->ch.open || now_ns < c->next_hb_ns)
        return;
    oc_role_ctl_heartbeat_now(c, now_ns, state, c5);
    /* Next slot after now: a late loop skips periods instead of bursting. */
    uint64_t late = now_ns - c->next_hb_ns;
    c->next_hb_ns += (late / c->period_ns + 1) * c->period_ns;
}

int oc_role_ctl_event(struct oc_role_ctl *c, uint64_t now_ns, uint16_t code, uint8_t flags,
                      uint64_t arg0, uint64_t arg1)
{
    if (!c->enabled || !c->ch.open)
        return 0;
    struct oc_ctl_msg m = {.type = OC_CTL_EVENT};
    m.u.ev = (struct oc_ctl_event){.role = c->role, .flags = flags, .code = code,
                                   .instance = c->instance, .session_id = c->session_id,
                                   .ev_seq = c->ev_seq++, .mono_ns = now_ns, .arg0 = arg0,
                                   .arg1 = arg1};
    int rc = oc_ctl_chan_send(&c->ch, &m);
    if (rc == 0)
        c->st.ev_sent++;
    else if (rc == -EAGAIN)
        c->st.ev_dropped++;               /* ev_seq consumed: visible as a gap */
    else
        c->st.ev_failed++;                /* includes an encoder refusal (a caller bug) */
    return rc;
}

int oc_role_ctl_send(struct oc_role_ctl *c, const struct oc_ctl_msg *m)
{
    if (!c->enabled)
        return -ENOTCONN;
    return oc_ctl_chan_send(&c->ch, m);
}

struct svc_ctx {
    struct oc_role_ctl *c;
    oc_role_ctl_msg_fn fn;
    void *ctx;
};

static void on_msg(void *p, const struct oc_ctl_msg *m)
{
    struct svc_ctx *s = p;
    struct oc_role_ctl *c = s->c;
    /* AUTHORIZE names the reader's instance, so only the session is ours to
     * check here; SHUTDOWN must also carry our instance. */
    if (oc_ctl_identity_check(m, c->session_id, c->instance, 0) != OC_CTL_ID_OK &&
        !(m->type == OC_CTL_AUTHORIZE)) {
        c->st.rx_ignored++;
        return;
    }
    if (m->type == OC_CTL_SHUTDOWN) {
        if (c->stop == OC_ROLE_CTL_RUN)
            c->stop = OC_ROLE_CTL_STOP_SHUTDOWN;
        return;
    }
    if (m->type == OC_CTL_AUTHORIZE) {
        /* The session is checked by the hub's handler, which must answer a
         * mismatch with SESSION_MISMATCH rather than stay silent. */
        c->st.rx_authorize++;
        if (s->fn != NULL)
            s->fn(s->ctx, m);
        else
            c->st.rx_ignored++;
        return;
    }
    c->st.rx_ignored++;
}

enum oc_role_ctl_stop oc_role_ctl_service(struct oc_role_ctl *c, oc_role_ctl_msg_fn fn, void *ctx)
{
    if (!c->enabled || c->stop != OC_ROLE_CTL_RUN)
        return c->stop;
    struct svc_ctx s = {.c = c, .fn = fn, .ctx = ctx};
    int rc = oc_ctl_chan_service(&c->ch, OC_ROLE_CTL_BUDGET, on_msg, &s);
    if (c->stop != OC_ROLE_CTL_RUN)
        return c->stop;                   /* SHUTDOWN seen during this batch */
    if (rc == OC_CTL_CHAN_EOF)
        c->stop = OC_ROLE_CTL_STOP_EOF;
    else if (rc == OC_CTL_CHAN_FATAL || rc < 0)
        c->stop = OC_ROLE_CTL_STOP_FATAL;
    return c->stop;
}

void oc_role_ctl_close(struct oc_role_ctl *c)
{
    oc_ctl_chan_close(&c->ch);
    if (c->statm_fd >= 0) {
        (void)close(c->statm_fd);
        c->statm_fd = -1;
    }
    c->enabled = false;
}

const char *oc_role_ctl_stop_name(enum oc_role_ctl_stop s)
{
    switch (s) {
    case OC_ROLE_CTL_RUN: return "RUN";
    case OC_ROLE_CTL_STOP_EOF: return "CONTROL_EOF";
    case OC_ROLE_CTL_STOP_SHUTDOWN: return "SHUTDOWN";
    case OC_ROLE_CTL_STOP_FATAL: return "CONTROL_FATAL";
    }
    return "?";
}

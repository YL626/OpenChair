/* oc_gpio_btn: GPIO uAPI v2 button levels (include/oc_gpio_btn.h). */

#define _GNU_SOURCE

#include "oc_gpio_btn.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define LINE_MAX_OFFSET 1023u

static int set_err(const char **err, const char *why)
{
    if (err != nullptr)
        *err = why;
    return -EINVAL;
}

/* Copies the next ':'-separated field of *p into buf. */
static bool next_field(const char **p, char *buf, size_t cap)
{
    const char *s = *p;
    if (s == nullptr)
        return false;
    const char *e = strchr(s, ':');
    const size_t n = e != nullptr ? (size_t)(e - s) : strlen(s);
    if (n == 0 || n >= cap)
        return false;
    memcpy(buf, s, n);
    buf[n] = '\0';
    *p = e != nullptr ? e + 1 : nullptr;
    return true;
}

static int btn_by_name(const char *s, size_t n)
{
    static const struct { const char *name; uint8_t b; } K[] = {
        {"UP", OC_BTN_UP}, {"DOWN", OC_BTN_DOWN}, {"ENTER", OC_BTN_ENTER}, {"BACK", OC_BTN_BACK}};
    for (size_t i = 0; i < sizeof K / sizeof K[0]; i++)
        if (strlen(K[i].name) == n && memcmp(K[i].name, s, n) == 0)
            return K[i].b;
    return -1;
}

static int parse_map(char *map, struct oc_gpio_btn_cfg *out, const char **err)
{
    char *save = nullptr;
    for (char *tok = strtok_r(map, ",", &save); tok != nullptr; tok = strtok_r(nullptr, ",", &save)) {
        char *eq = strchr(tok, '=');
        if (eq == nullptr)
            return set_err(err, "button entries must be NAME=OFFSET");
        const int b = btn_by_name(tok, (size_t)(eq - tok));
        if (b < 0)
            return set_err(err, "unknown button (UP, DOWN, ENTER, BACK)");
        if ((out->present_mask & OC_BTN_BIT(b)) != 0)
            return set_err(err, "button listed twice");
        const char *num = eq + 1;
        if (*num < '0' || *num > '9')
            return set_err(err, "line offset must be a decimal number");
        char *end = nullptr;
        errno = 0;
        const unsigned long v = strtoul(num, &end, 10);
        if (errno != 0 || end == num || *end != '\0' || v > LINE_MAX_OFFSET)
            return set_err(err, "line offset must be 0..1023");
        for (uint8_t o = 0; o < OC_BTN_COUNT; o++)
            if ((out->present_mask & OC_BTN_BIT(o)) != 0 && out->line[o] == v)
                return set_err(err, "two buttons on one line offset");
        out->line[b] = (uint32_t)v;
        out->present_mask |= (uint8_t)OC_BTN_BIT(b);
    }
    if ((out->present_mask & OC_INPUT_MASK_3) != OC_INPUT_MASK_3)
        return set_err(err, "UP, DOWN and ENTER are required");
    return 0;
}

int oc_gpio_btn_parse(const char *spec, struct oc_gpio_btn_cfg *out, const char **err)
{
    if (spec == nullptr || out == nullptr)
        return set_err(err, "missing configuration");
    memset(out, 0, sizeof *out);
    const char *p = spec;
    char map[128], pol[16], bias[16];
    if (!next_field(&p, out->chip, sizeof out->chip) || out->chip[0] != '/')
        return set_err(err, "chip must be an absolute path (e.g. /dev/gpiochip0)");
    if (!next_field(&p, map, sizeof map))
        return set_err(err, "missing button map");
    if (!next_field(&p, pol, sizeof pol))
        return set_err(err, "missing polarity (active-low or active-high)");
    if (!next_field(&p, bias, sizeof bias) || p != nullptr)
        return set_err(err, "missing or extra bias field (pull-up, pull-down, bias-off, as-is)");
    const int rc = parse_map(map, out, err);
    if (rc != 0)
        return rc;
    if (strcmp(pol, "active-low") == 0)
        out->active_low = true;
    else if (strcmp(pol, "active-high") != 0)
        return set_err(err, "polarity must be active-low or active-high");
    if (strcmp(bias, "pull-up") == 0)
        out->bias = OC_GPIO_BIAS_PULL_UP;
    else if (strcmp(bias, "pull-down") == 0)
        out->bias = OC_GPIO_BIAS_PULL_DOWN;
    else if (strcmp(bias, "bias-off") == 0)
        out->bias = OC_GPIO_BIAS_DISABLE;
    else if (strcmp(bias, "as-is") == 0)
        out->bias = OC_GPIO_BIAS_AS_IS;
    else
        return set_err(err, "bias must be pull-up, pull-down, bias-off or as-is");
    return 0;
}

int oc_gpio_btn_describe(const struct oc_gpio_btn_cfg *c, char *buf, size_t cap)
{
    if (c == nullptr || buf == nullptr || cap == 0)
        return -EINVAL;
    static const char *const BIAS[] = {"as-is", "bias-off", "pull-up", "pull-down"};
    char back[24] = "";
    if ((c->present_mask & OC_BTN_BIT(OC_BTN_BACK)) != 0)
        snprintf(back, sizeof back, ",BACK=%u", c->line[OC_BTN_BACK]);
    const int n = snprintf(buf, cap, "%s:UP=%u,DOWN=%u,ENTER=%u%s:%s:%s", c->chip, c->line[OC_BTN_UP],
                           c->line[OC_BTN_DOWN], c->line[OC_BTN_ENTER], back,
                           c->active_low ? "active-low" : "active-high", BIAS[c->bias < 4 ? c->bias : 0]);
    return n < 0 || (size_t)n >= cap ? -ENAMETOOLONG : 0;
}

static ssize_t sys_read(void *ctx, int fd, void *buf, size_t len)
{
    (void)ctx;
    return read(fd, buf, len);
}

static int sys_values(void *ctx, int fd, struct gpio_v2_line_values *v)
{
    (void)ctx;
    return ioctl(fd, GPIO_V2_LINE_GET_VALUES_IOCTL, v);
}

static const struct oc_gpio_btn_sys REAL = {.ctx = nullptr, .read = sys_read, .get_values = sys_values};

static void index_lines(struct oc_gpio_btn *g)
{
    static const uint8_t ORDER[] = {OC_BTN_UP, OC_BTN_DOWN, OC_BTN_ENTER, OC_BTN_BACK};
    g->nlines = 0;
    for (size_t i = 0; i < sizeof ORDER; i++)
        if ((g->cfg.present_mask & OC_BTN_BIT(ORDER[i])) != 0)
            g->btn_of[g->nlines++] = ORDER[i];
}

static bool cfg_ok(const struct oc_gpio_btn_cfg *c)
{
    return c != nullptr && c->chip[0] == '/' && (c->present_mask & OC_INPUT_MASK_3) == OC_INPUT_MASK_3 &&
           (c->present_mask & ~OC_INPUT_MASK_4) == 0 && c->bias <= OC_GPIO_BIAS_PULL_DOWN;
}

int oc_gpio_btn_adopt(struct oc_gpio_btn *g, const struct oc_gpio_btn_cfg *cfg, int fd,
                      const struct oc_gpio_btn_sys *sys)
{
    if (g == nullptr || !cfg_ok(cfg) || fd < 0)
        return -EINVAL;
    memset(g, 0, sizeof *g);
    g->cfg = *cfg;
    g->fd = fd;
    g->sys = sys != nullptr ? sys : &REAL;
    index_lines(g);
    return 0;
}

int oc_gpio_btn_open(struct oc_gpio_btn *g, const struct oc_gpio_btn_cfg *cfg)
{
    if (g == nullptr || !cfg_ok(cfg))
        return -EINVAL;
    struct oc_gpio_btn tmp;
    (void)oc_gpio_btn_adopt(&tmp, cfg, 0, nullptr);   /* index only; fd replaced below */
    struct gpio_v2_line_request req;
    memset(&req, 0, sizeof req);
    req.num_lines = tmp.nlines;
    for (uint8_t i = 0; i < tmp.nlines; i++)
        req.offsets[i] = cfg->line[tmp.btn_of[i]];
    uint64_t fl = GPIO_V2_LINE_FLAG_INPUT | GPIO_V2_LINE_FLAG_EDGE_RISING | GPIO_V2_LINE_FLAG_EDGE_FALLING;
    if (cfg->active_low)
        fl |= GPIO_V2_LINE_FLAG_ACTIVE_LOW;
    switch (cfg->bias) {
    case OC_GPIO_BIAS_PULL_UP: fl |= GPIO_V2_LINE_FLAG_BIAS_PULL_UP; break;
    case OC_GPIO_BIAS_PULL_DOWN: fl |= GPIO_V2_LINE_FLAG_BIAS_PULL_DOWN; break;
    case OC_GPIO_BIAS_DISABLE: fl |= GPIO_V2_LINE_FLAG_BIAS_DISABLED; break;
    default: break;
    }
    req.config.flags = fl;             /* event clock: CLOCK_MONOTONIC (the default) */
    snprintf(req.consumer, sizeof req.consumer, "%s", OC_GPIO_BTN_CONSUMER);
    const int cfd = open(cfg->chip, O_RDWR | O_CLOEXEC | O_NOCTTY);   /* as libgpiod; group gpio rw */
    if (cfd < 0)
        return -errno;
    const int irc = ioctl(cfd, GPIO_V2_GET_LINE_IOCTL, &req);
    const int ierr = errno;
    (void)close(cfd);                  /* the request descriptor holds the lines */
    if (irc != 0)
        return -ierr;
    const int fd = req.fd;
    int rc = 0;
    const int fdfl = fcntl(fd, F_GETFD);
    const int stfl = fdfl < 0 ? -1 : fcntl(fd, F_GETFL);
    if (fdfl < 0 || stfl < 0)
        rc = -errno;
    else if ((fdfl & FD_CLOEXEC) == 0 && fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC) != 0)
        rc = -errno;
    else if ((stfl & O_NONBLOCK) == 0 && fcntl(fd, F_SETFL, stfl | O_NONBLOCK) != 0)
        rc = -errno;
    if (rc != 0) {
        (void)close(fd);
        return rc;
    }
    tmp.fd = fd;
    *g = tmp;
    return 0;
}

int oc_gpio_btn_fd(const struct oc_gpio_btn *g)
{
    return g != nullptr ? g->fd : -1;
}

static int btn_for_offset(const struct oc_gpio_btn *g, uint32_t off)
{
    for (uint8_t i = 0; i < g->nlines; i++)
        if (g->cfg.line[g->btn_of[i]] == off)
            return g->btn_of[i];
    return -1;
}

static int read_events(struct oc_gpio_btn *g, struct oc_input *in, uint64_t now)
{
    struct gpio_v2_line_event ev[OC_GPIO_BTN_EV_MAX];
    ssize_t n;
    do {
        n = g->sys->read(g->sys->ctx, g->fd, ev, sizeof ev);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : -errno;
    if (n == 0 || (size_t)n % sizeof ev[0] != 0)
        return -EIO;                   /* the uAPI returns whole events only */
    const size_t k = (size_t)n / sizeof ev[0];
    for (size_t i = 0; i < k; i++) {
        g->events++;
        if (g->kernel_seqno_last != 0 && ev[i].seqno != g->kernel_seqno_last + 1u)
            g->kernel_seq_gaps++;
        g->kernel_seqno_last = ev[i].seqno;
        const int b = btn_for_offset(g, ev[i].offset);
        if (b < 0 || (ev[i].id != GPIO_V2_LINE_EVENT_RISING_EDGE && ev[i].id != GPIO_V2_LINE_EVENT_FALLING_EDGE)) {
            g->ev_unknown++;
            continue;
        }
        uint64_t t = ev[i].timestamp_ns;
        if (in->have_time && t < in->last_ns) {
            t = in->last_ns;
            g->ev_clamped++;
        }
        if (t > now) {
            t = now;
            g->ev_clamped++;
        }
        const int rc = oc_input_level(in, (uint8_t)b, ev[i].id == GPIO_V2_LINE_EVENT_RISING_EDGE, t);
        if (rc != 0)
            return rc;
    }
    return 0;
}

int oc_gpio_btn_service(struct oc_gpio_btn *g, struct oc_input *in, uint64_t now_ns)
{
    if (g == nullptr || in == nullptr || g->fd < 0 || g->sys == nullptr)
        return -EINVAL;
    if (in->failed)
        return in->last_err;
    if (in->have_time && now_ns < in->last_ns)
        return 0;                      /* stale caller time: nothing fed (oc_input would reject it) */
    int rc = read_events(g, in, now_ns);
    if (rc != 0)
        return rc;
    struct gpio_v2_line_values v = {.bits = 0, .mask = (1ull << g->nlines) - 1u};
    int irc;
    do {
        irc = g->sys->get_values(g->sys->ctx, g->fd, &v);
    } while (irc != 0 && errno == EINTR);
    if (irc != 0)
        return -errno;
    g->polls++;
    for (uint8_t i = 0; i < g->nlines; i++) {
        rc = oc_input_level(in, g->btn_of[i], ((v.bits >> i) & 1u) != 0, now_ns);
        if (rc != 0)
            return rc;
    }
    return 0;
}

void oc_gpio_btn_close(struct oc_gpio_btn *g)
{
    if (g == nullptr)
        return;
    if (g->fd > 0 || (g->fd == 0 && g->sys != nullptr))
        (void)close(g->fd);
    g->fd = -1;
}

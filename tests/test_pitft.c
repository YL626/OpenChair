/* Tests for the Stage 2C physical UI adapters (#36): oc_fbdev (framebuffer
 * layout validation, glyph rendering, stride/offset bounds, dirty rows, write
 * failures) against a memfd standing in for /dev/fb1, oc_gpio_btn (spec
 * parsing, event/level feeding into the real oc_input debounce, error paths)
 * against a fake syscall seam, and oc_hub_ui in PITFT/PITFT3 mode with both.
 * HOST-ONLY: nothing here is PiTFT, GPIO or hardware evidence. */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "oc_dsess.h"
#include "oc_fbdev.h"
#include "oc_gpio_btn.h"
#include "oc_hub_ui.h"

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

#define MS 1000000ull

/* ---------- framebuffer helpers ---------- */

/* The PiTFT as reported on the Pi (virtual 320x240, 16 bpp, stride 640);
 * channel layout RGB565 here is the TEST's assumption, not a Pi fact. */
static void pitft_info(struct fb_var_screeninfo *v, struct fb_fix_screeninfo *f)
{
    memset(v, 0, sizeof *v);
    memset(f, 0, sizeof *f);
    v->xres = v->xres_virtual = 320;
    v->yres = v->yres_virtual = 240;
    v->bits_per_pixel = 16;
    v->red = (struct fb_bitfield){11, 5, 0};
    v->green = (struct fb_bitfield){5, 6, 0};
    v->blue = (struct fb_bitfield){0, 5, 0};
    f->type = FB_TYPE_PACKED_PIXELS;
    f->visual = FB_VISUAL_TRUECOLOR;
    f->line_length = 640;
    f->smem_len = 153600;
    memcpy(f->id, "ili9341drmfb", 12);
}

static int memfd_of(size_t len, uint8_t fill)
{
    const int fd = memfd_create("fb", MFD_CLOEXEC);
    CHECK(fd >= 0);
    uint8_t *buf = malloc(len);
    CHECK(buf != nullptr);
    memset(buf, fill, len);
    CHECK(pwrite(fd, buf, len, 0) == (ssize_t)len);
    free(buf);
    return fd;
}

static uint16_t px_at(int fd, const struct oc_fb_layout *l, uint32_t x, uint32_t y)
{
    uint16_t v = 0;
    CHECK(pread(fd, &v, 2, (off_t)(l->origin + (uint64_t)y * l->line_length + x * 2u)) == 2);
    return v;
}

static void test_layout_validation(void)
{
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    struct oc_fb_layout l;
    pitft_info(&v, &f);
    CHECK(oc_fb_layout_from(&v, &f, &l) == 0);
    CHECK(l.xres == 320 && l.yres == 240 && l.line_length == 640 && l.origin == 0 && l.bpp == 16);
    CHECK(l.r.off == 11 && l.r.len == 5 && l.g.off == 5 && l.g.len == 6 && l.b.off == 0 && l.b.len == 5);
    CHECK(strcmp(l.id, "ili9341drmfb") == 0);
    CHECK(oc_fb_pack(&l, 255, 0, 0) == 0xF800 && oc_fb_pack(&l, 0, 255, 0) == 0x07E0 &&
          oc_fb_pack(&l, 0, 0, 255) == 0x001F && oc_fb_pack(&l, 255, 255, 255) == 0xFFFF);
    char d[200];
    CHECK(oc_fb_layout_describe(&l, d, sizeof d) == 0 && strstr(d, "r=11/5 g=5/6 b=0/5") != nullptr);
    CHECK(oc_fb_layout_describe(&l, d, 8) == -ENAMETOOLONG);

    /* BGR565: colours follow the reported offsets, not a hard-coded RGB565. */
    v.red.offset = 0;
    v.blue.offset = 11;
    CHECK(oc_fb_layout_from(&v, &f, &l) == 0 && oc_fb_pack(&l, 255, 0, 0) == 0x001F);
    pitft_info(&v, &f);

    struct fb_var_screeninfo v2 = v;
    struct fb_fix_screeninfo f2 = f;
    v2.bits_per_pixel = 32;
    CHECK(oc_fb_layout_from(&v2, &f2, &l) == -ENOTSUP);
    v2 = v;
    v2.green.offset = 4;               /* overlaps red */
    v2.green.length = 8;
    CHECK(oc_fb_layout_from(&v2, &f2, &l) == -ENOTSUP);
    v2 = v;
    v2.red.offset = 12;                /* 12 + 5 > 16 */
    CHECK(oc_fb_layout_from(&v2, &f2, &l) == -ENOTSUP);
    v2 = v;
    v2.grayscale = 1;
    CHECK(oc_fb_layout_from(&v2, &f2, &l) == -ENOTSUP);
    v2 = v;
    v2.red.msb_right = 1;
    CHECK(oc_fb_layout_from(&v2, &f2, &l) == -ENOTSUP);
    f2.visual = FB_VISUAL_PSEUDOCOLOR;
    CHECK(oc_fb_layout_from(&v, &f2, &l) == -ENOTSUP);
    f2 = f;
    f2.type = FB_TYPE_PLANES;
    CHECK(oc_fb_layout_from(&v, &f2, &l) == -ENOTSUP);
    f2 = f;
    f2.line_length = 638;              /* shorter than 320 px * 2 */
    CHECK(oc_fb_layout_from(&v, &f2, &l) == -ERANGE);
    f2 = f;
    f2.smem_len = 153599;
    CHECK(oc_fb_layout_from(&v, &f2, &l) == -ERANGE);
    f2.smem_len = 0;
    CHECK(oc_fb_layout_from(&v, &f2, &l) == -ERANGE);
    v2 = v;
    v2.xoffset = 1;                    /* visible area leaves the virtual one */
    CHECK(oc_fb_layout_from(&v2, &f, &l) == -ERANGE);
    v2 = v;
    v2.xres = 0;
    CHECK(oc_fb_layout_from(&v2, &f, &l) == -ERANGE);
    /* Panned: yres_virtual 480 at yoffset 240 needs smem for 480 lines. */
    v2 = v;
    v2.yres_virtual = 480;
    v2.yoffset = 240;
    CHECK(oc_fb_layout_from(&v2, &f, &l) == -ERANGE);
    f2 = f;
    f2.smem_len = 640u * 480u;
    CHECK(oc_fb_layout_from(&v2, &f2, &l) == 0 && l.origin == 640u * 240u);
    CHECK(oc_fb_layout_from(nullptr, &f, &l) == -EINVAL);
}

static void test_render_and_dirty_rows(void)
{
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    struct oc_fb_layout l;
    pitft_info(&v, &f);
    CHECK(oc_fb_layout_from(&v, &f, &l) == 0);
    const int fd = memfd_of(f.smem_len, 0x55);
    struct oc_fbdev fb;
    CHECK(oc_fbdev_init_fd(&fb, fd, false, &l, 20, 10) == 0);
    CHECK(fb.cell_w == 16 && fb.cell_h == 24 && fb.sx == 2 && fb.pad_x == 0 && fb.pad_y == 4);
    /* init cleared the whole visible area to black */
    CHECK(px_at(fd, &l, 0, 0) == 0 && px_at(fd, &l, 319, 239) == 0 && px_at(fd, &l, 160, 120) == 0);

    struct oc_disp d;
    const struct oc_disp_backend be = {.ctx = &fb, .flush = oc_fbdev_flush};
    CHECK(oc_disp_init(&d, 20, 10, &be) == 0);
    CHECK(oc_disp_text(&d, 0, 0, OC_DISP_NORMAL, "A") == 1);
    CHECK(oc_disp_line(&d, 2, OC_DISP_INVERSE, ">x") >= 0);
    CHECK(oc_disp_flush(&d) == 0);
    const uint64_t first = fb.rows_drawn;
    CHECK(first == 10);                /* all rows dirty after init */
    /* 'A' row 0 = 0x0C: glyph pixels 2,3 on -> cell x 4..7 at y 4..5 white. */
    CHECK(px_at(fd, &l, 4, 4) == 0xFFFF && px_at(fd, &l, 7, 5) == 0xFFFF);
    CHECK(px_at(fd, &l, 0, 4) == 0x0000 && px_at(fd, &l, 8, 4) == 0x0000);
    CHECK(px_at(fd, &l, 4, 0) == 0x0000); /* padding line above the glyph */
    /* Inverse row 2: background white, also in the padded cell area. */
    CHECK(px_at(fd, &l, 300, 48) == 0xFFFF && px_at(fd, &l, 300, 71) == 0xFFFF);

    /* Only the changed row is rewritten: corrupt rows 0 and 5, change row 5. */
    const uint16_t junk = 0x1234;
    CHECK(pwrite(fd, &junk, 2, 0) == 2);
    CHECK(pwrite(fd, &junk, 2, (off_t)(5u * 24u * 640u)) == 2);
    CHECK(oc_disp_text(&d, 5, 0, OC_DISP_NORMAL, "B") == 1);
    CHECK(oc_disp_flush(&d) == 0);
    CHECK(fb.rows_drawn == first + 1);
    CHECK(px_at(fd, &l, 0, 0) == junk);          /* row 0 untouched */
    CHECK(px_at(fd, &l, 0, 120) == 0x0000);      /* row 5 redrawn */
    CHECK(oc_disp_flush(&d) == 0 && fb.rows_drawn == first + 1);   /* nothing dirty: no work */

    /* Non-printable bytes render as '?' (oc_disp already maps them). */
    oc_fbdev_close(&fb);
    CHECK(fcntl(fd, F_GETFD) >= 0);    /* borrowed descriptor stays open */
    oc_fbdev_close(&fb);               /* idempotent */
    close(fd);
}

/* Padded stride and panning: pixels land at origin + y*line_length + 2x and
 * neither the padding nor the off-screen area is written. */
static void test_stride_and_offset_bounds(void)
{
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    struct oc_fb_layout l;
    pitft_info(&v, &f);
    v.xres_virtual = 352;
    v.xoffset = 16;
    v.yres_virtual = 260;
    v.yoffset = 10;
    f.line_length = 704 + 64;          /* 352 px plus 64 bytes of padding */
    f.smem_len = f.line_length * 260u;
    CHECK(oc_fb_layout_from(&v, &f, &l) == 0);
    CHECK(l.origin == 10u * f.line_length + 32u);
    const int fd = memfd_of(f.smem_len, 0xAA);
    struct oc_fbdev fb;
    CHECK(oc_fbdev_init_fd(&fb, fd, false, &l, 20, 10) == 0);
    struct oc_disp d;
    const struct oc_disp_backend be = {.ctx = &fb, .flush = oc_fbdev_flush};
    CHECK(oc_disp_init(&d, 20, 10, &be) == 0);
    CHECK(oc_disp_line(&d, 9, OC_DISP_INVERSE, "end") >= 0);
    CHECK(oc_disp_flush(&d) == 0);
    uint8_t *m = malloc(f.smem_len);
    CHECK(m != nullptr && pread(fd, m, f.smem_len, 0) == (ssize_t)f.smem_len);
    size_t outside_changed = 0, inside_unwritten = 0;
    for (uint32_t y = 0; y < 260; y++)
        for (uint32_t b = 0; b < f.line_length; b++) {
            const bool in = y >= 10 && y < 250 && b >= 32 && b < 32 + 640;
            const uint8_t c = m[(size_t)y * f.line_length + b];
            if (!in && c != 0xAA)
                outside_changed++;
            if (in && c == 0xAA)
                inside_unwritten++;
        }
    CHECK(outside_changed == 0);
    CHECK(inside_unwritten == 0);
    CHECK(fb.writes > 240);            /* non-contiguous: one write per pixel line */
    free(m);
    oc_fbdev_close(&fb);
    close(fd);
}

static void test_fb_failures(void)
{
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    struct oc_fb_layout l;
    pitft_info(&v, &f);
    CHECK(oc_fb_layout_from(&v, &f, &l) == 0);
    struct oc_fbdev fb;
    memset(&fb, 0, sizeof fb);
    /* Grid needing cells smaller than one glyph. */
    const int fd = memfd_of(f.smem_len, 0);
    CHECK(oc_fbdev_init_fd(&fb, fd, false, &l, 40, 31) == -EINVAL);   /* rows > OC_DISP_MAX_ROWS */
    struct oc_fb_layout tiny = l;
    tiny.xres = 100;
    CHECK(oc_fbdev_init_fd(&fb, fd, false, &tiny, 20, 10) == -ERANGE);
    CHECK(oc_fbdev_init_fd(&fb, -1, false, &l, 20, 10) == -EINVAL);
    close(fd);
    /* A descriptor that cannot be written: init's clear fails with EBADF. */
    char path[] = "/tmp/oc_fb_roXXXXXX";
    const int wfd = mkstemp(path);
    CHECK(wfd >= 0);
    close(wfd);
    const int rfd = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(rfd >= 0);
    CHECK(oc_fbdev_init_fd(&fb, rfd, false, &l, 20, 10) == -EBADF);
    CHECK(fb.band == nullptr && !fb.active);
    close(rfd);
    /* A write failing after init: latched by oc_disp, backend never called again. */
    const int fd2 = memfd_of(f.smem_len, 0);
    CHECK(oc_fbdev_init_fd(&fb, fd2, false, &l, 20, 10) == 0);
    struct oc_disp d;
    const struct oc_disp_backend be = {.ctx = &fb, .flush = oc_fbdev_flush};
    CHECK(oc_disp_init(&d, 20, 10, &be) == 0);
    const int saved = fb.fd;
    fb.fd = -1;                         /* invalid descriptor: EBADF */
    CHECK(oc_disp_flush(&d) == -EBADF && d.failed);
    fb.fd = saved;
    CHECK(oc_disp_flush(&d) == -EBADF);
    oc_fbdev_close(&fb);
    close(fd2);
    /* Opening something that is not a framebuffer. */
    CHECK(oc_fbdev_open(&fb, "/nonexistent/fb9", 20, 10) == -ENOENT);
    CHECK(oc_fbdev_open(&fb, path, 20, 10) == -ENODEV);       /* regular file */
    CHECK(oc_fbdev_open(&fb, "/dev/null", 20, 10) == -ENOTTY); /* char device, no fb ioctls */
    unlink(path);
}

/* ---------- fake GPIO seam ---------- */

struct fake_gpio {
    struct gpio_v2_line_event ev[64];
    size_t n_ev, rd;
    uint64_t bits;                      /* logical values, request order */
    int read_errno, values_errno;       /* forced failures (0 = none) */
    ssize_t short_read;                 /* >0: return this many bytes once */
    unsigned reads, value_calls;
};

static ssize_t fg_read(void *ctx, int fd, void *buf, size_t len)
{
    (void)fd;
    struct fake_gpio *g = ctx;
    g->reads++;
    if (g->read_errno != 0) {
        errno = g->read_errno;
        return -1;
    }
    if (g->short_read > 0) {
        const ssize_t n = g->short_read;
        g->short_read = 0;
        return n;
    }
    if (g->rd == g->n_ev) {
        errno = EAGAIN;
        return -1;
    }
    size_t k = 0;
    while (g->rd < g->n_ev && (k + 1) * sizeof g->ev[0] <= len)
        memcpy((uint8_t *)buf + k++ * sizeof g->ev[0], &g->ev[g->rd++], sizeof g->ev[0]);
    return (ssize_t)(k * sizeof g->ev[0]);
}

static int fg_values(void *ctx, int fd, struct gpio_v2_line_values *v)
{
    (void)fd;
    struct fake_gpio *g = ctx;
    g->value_calls++;
    if (g->values_errno != 0) {
        errno = g->values_errno;
        return -1;
    }
    v->bits = g->bits & v->mask;
    return 0;
}

static uint32_t g_seq;

static void push_ev(struct fake_gpio *g, uint32_t offset, bool rising, uint64_t t)
{
    struct gpio_v2_line_event *e = &g->ev[g->n_ev++];
    memset(e, 0, sizeof *e);
    e->timestamp_ns = t;
    e->id = rising ? GPIO_V2_LINE_EVENT_RISING_EDGE : GPIO_V2_LINE_EVENT_FALLING_EDGE;
    e->offset = offset;
    e->seqno = ++g_seq;
    e->line_seqno = 1;
}

/* Request order is UP, DOWN, ENTER, BACK -> bits 0..3. */
#define B_UP 1u
#define B_DOWN 2u
#define B_ENTER 4u

static const char SPEC3[] = "/dev/gpiochip0:UP=17,DOWN=22,ENTER=23:active-low:pull-up";
static const char SPEC4[] = "/dev/gpiochip0:UP=17,DOWN=22,ENTER=23,BACK=27:active-low:pull-up";

static void test_gpio_parse(void)
{
    struct oc_gpio_btn_cfg c;
    const char *why = nullptr;
    CHECK(oc_gpio_btn_parse(SPEC3, &c, &why) == 0);
    CHECK(strcmp(c.chip, "/dev/gpiochip0") == 0 && c.present_mask == OC_INPUT_MASK_3 && c.active_low &&
          c.bias == OC_GPIO_BIAS_PULL_UP && c.line[OC_BTN_UP] == 17 && c.line[OC_BTN_DOWN] == 22 &&
          c.line[OC_BTN_ENTER] == 23);
    char d[160];
    CHECK(oc_gpio_btn_describe(&c, d, sizeof d) == 0 && strcmp(d, SPEC3) == 0);
    CHECK(oc_gpio_btn_parse(SPEC4, &c, &why) == 0 && c.present_mask == OC_INPUT_MASK_4 && c.line[OC_BTN_BACK] == 27);
    CHECK(oc_gpio_btn_describe(&c, d, sizeof d) == 0 && strcmp(d, SPEC4) == 0);
    /* Order of entries is free; values come from the names. */
    CHECK(oc_gpio_btn_parse("/dev/gpiochip1:ENTER=1,UP=0,DOWN=2:active-high:as-is", &c, &why) == 0 &&
          !c.active_low && c.bias == OC_GPIO_BIAS_AS_IS && c.line[OC_BTN_ENTER] == 1);
    CHECK(oc_gpio_btn_parse("/dev/gpiochip0:UP=1,DOWN=2,ENTER=3:active-low:bias-off", &c, &why) == 0 &&
          c.bias == OC_GPIO_BIAS_DISABLE);
    CHECK(oc_gpio_btn_parse("/dev/gpiochip0:UP=1,DOWN=2,ENTER=3:active-low:pull-down", &c, &why) == 0 &&
          c.bias == OC_GPIO_BIAS_PULL_DOWN);
    static const char *const BAD[] = {
        "dev/gpiochip0:UP=17,DOWN=22,ENTER=23:active-low:pull-up",         /* relative */
        "/dev/gpiochip0:UP=17,DOWN=22:active-low:pull-up",                 /* no ENTER */
        "/dev/gpiochip0:UP=17,DOWN=22,ENTER=17:active-low:pull-up",        /* shared offset */
        "/dev/gpiochip0:UP=17,UP=18,DOWN=22,ENTER=23:active-low:pull-up",  /* repeated button */
        "/dev/gpiochip0:UP=17,DOWN=22,ENTER=23,SELECT=4:active-low:pull-up",
        "/dev/gpiochip0:UP=17,DOWN=22,ENTER=x:active-low:pull-up",
        "/dev/gpiochip0:UP=17,DOWN=22,ENTER=-1:active-low:pull-up",
        "/dev/gpiochip0:UP=17,DOWN=22,ENTER=1024:active-low:pull-up",
        "/dev/gpiochip0:UP=17,DOWN=22,ENTER=23 :active-low:pull-up",
        "/dev/gpiochip0:UP=17,DOWN=22,ENTER=23:low:pull-up",
        "/dev/gpiochip0:UP=17,DOWN=22,ENTER=23:active-low:up",
        "/dev/gpiochip0:UP=17,DOWN=22,ENTER=23:active-low",
        "/dev/gpiochip0:UP=17,DOWN=22,ENTER=23:active-low:pull-up:extra",
        "/dev/gpiochip0::active-low:pull-up",
        "",
    };
    for (size_t i = 0; i < sizeof BAD / sizeof BAD[0]; i++) {
        why = nullptr;
        const int rc = oc_gpio_btn_parse(BAD[i], &c, &why);
        CHECK(rc == -EINVAL && why != nullptr);
        if (rc != -EINVAL)
            fprintf(stderr, "  accepted: %s\n", BAD[i]);
    }
    CHECK(oc_gpio_btn_parse(nullptr, &c, nullptr) == -EINVAL);
}

struct grig {
    struct fake_gpio fg;
    struct oc_gpio_btn_sys sys;
    struct oc_gpio_btn g;
    struct oc_input in;
};

static void grig_open(struct grig *r, const char *spec)
{
    memset(r, 0, sizeof *r);
    r->sys = (struct oc_gpio_btn_sys){.ctx = &r->fg, .read = fg_read, .get_values = fg_values};
    struct oc_gpio_btn_cfg c;
    CHECK(oc_gpio_btn_parse(spec, &c, nullptr) == 0);
    int p[2];
    CHECK(pipe2(p, O_CLOEXEC) == 0);
    close(p[1]);
    CHECK(oc_gpio_btn_adopt(&r->g, &c, p[0], &r->sys) == 0);
    struct oc_input_cfg ic;
    oc_input_cfg_default(&ic, c.present_mask);   /* the physical 30 ms default */
    CHECK(oc_input_init(&r->in, &ic) == 0);
}

static unsigned drain(struct oc_input *in, uint8_t *last)
{
    unsigned n = 0;
    uint8_t b;
    while (oc_input_next(in, &b)) {
        n++;
        if (last != nullptr)
            *last = b;
    }
    return n;
}

static void test_gpio_press_bounce_hold(void)
{
    struct grig r;
    grig_open(&r, SPEC3);
    uint64_t t = 1000 * MS;
    /* All released at start: settles released, no event. */
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    CHECK(oc_input_settle_deadline(&r.in) == t + OC_INPUT_DEBOUNCE_DEFAULT_NS);
    t += 40 * MS;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0 && drain(&r.in, nullptr) == 0);
    CHECK(oc_input_settle_deadline(&r.in) == UINT64_MAX);
    /* DOWN pressed with bounce: edges at +0, +2 (release), +4 (press). */
    push_ev(&r.fg, 22, true, t + 0 * MS);
    push_ev(&r.fg, 22, false, t + 2 * MS);
    push_ev(&r.fg, 22, true, t + 4 * MS);
    r.fg.bits = B_DOWN;
    t += 5 * MS;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    CHECK(r.g.events == 3 && r.in.st.bounces >= 1);
    CHECK(drain(&r.in, nullptr) == 0);                 /* not settled yet */
    CHECK(oc_input_settle_deadline(&r.in) == t - 1 * MS + OC_INPUT_DEBOUNCE_DEFAULT_NS);
    t += 20 * MS;                                      /* 21 ms after the last edge */
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0 && drain(&r.in, nullptr) == 0);
    t += 10 * MS;                                      /* 31 ms */
    uint8_t b = 0xFF;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0 && drain(&r.in, &b) == 1 && b == OC_BTN_DOWN);
    /* Held for 5 s: no repeat. */
    for (int i = 0; i < 20; i++) {
        t += 250 * MS;
        CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    }
    CHECK(drain(&r.in, nullptr) == 0);
    /* Release and press ENTER and UP together: both events, button order. */
    r.fg.bits = 0;
    t += 50 * MS;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    t += 50 * MS;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0 && drain(&r.in, nullptr) == 0);
    r.fg.bits = B_UP | B_ENTER;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    t += 31 * MS;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    uint8_t q[4];
    unsigned k = 0;
    while (k < 4 && oc_input_next(&r.in, &q[k]))
        k++;
    CHECK(k == 2 && q[0] == OC_BTN_UP && q[1] == OC_BTN_ENTER);
    /* A press shorter than the debounce never surfaces. */
    r.fg.bits = 0;
    t += 40 * MS;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    t += 40 * MS;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    push_ev(&r.fg, 23, true, t + 1 * MS);
    push_ev(&r.fg, 23, false, t + 10 * MS);
    t += 50 * MS;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0 && drain(&r.in, nullptr) == 0);
    oc_gpio_btn_close(&r.g);
    CHECK(r.g.fd == -1);
    oc_gpio_btn_close(&r.g);           /* idempotent */
}

static void test_gpio_held_at_start(void)
{
    struct grig r;
    grig_open(&r, SPEC3);
    r.fg.bits = B_ENTER;               /* ENTER held when the UI starts (e.g. hub restart) */
    uint64_t t = 5000 * MS;
    for (int i = 0; i < 10; i++, t += 20 * MS)
        CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    CHECK(drain(&r.in, nullptr) == 0 && r.in.st.held_at_start == 1);
    r.fg.bits = 0;                     /* release, then a real press counts */
    for (int i = 0; i < 3; i++, t += 20 * MS)
        CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    r.fg.bits = B_ENTER;
    for (int i = 0; i < 3; i++, t += 20 * MS)
        CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    uint8_t b = 0xFF;
    CHECK(drain(&r.in, &b) == 1 && b == OC_BTN_ENTER);
    oc_gpio_btn_close(&r.g);
}

static void test_gpio_timestamps_and_errors(void)
{
    struct grig r;
    grig_open(&r, SPEC3);
    uint64_t t = 2000 * MS;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    /* An event older than the last accepted time and one from the future are clamped. */
    push_ev(&r.fg, 17, true, t - 500 * MS);
    push_ev(&r.fg, 17, false, t + 900 * MS);
    push_ev(&r.fg, 99, true, t);       /* not one of ours */
    t += 1 * MS;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0);
    CHECK(r.g.ev_clamped == 2 && r.g.ev_unknown == 1 && r.in.st.time_regressions == 0);
    /* A caller time earlier than the input's last time feeds nothing. */
    const unsigned vc = r.fg.value_calls;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t - 1) == 0 && r.fg.value_calls == vc);
    /* Kernel sequence gap counted (edges lost in the kernel buffer). */
    g_seq += 5;
    push_ev(&r.fg, 17, false, t);
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == 0 && r.g.kernel_seq_gaps == 1);
    /* Partial event: -EIO. */
    r.fg.short_read = 7;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == -EIO);
    /* read error, values error */
    r.fg.read_errno = ENODEV;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == -ENODEV);
    r.fg.read_errno = 0;
    r.fg.values_errno = EIO;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == -EIO);
    r.fg.values_errno = 0;
    /* After a fault the latched error is returned and nothing is read. */
    oc_input_fault(&r.in, -EIO);
    const unsigned rd = r.fg.reads;
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == -EIO && r.fg.reads == rd);
    CHECK(oc_gpio_btn_service(nullptr, &r.in, t) == -EINVAL);
    oc_gpio_btn_close(&r.g);
    CHECK(oc_gpio_btn_service(&r.g, &r.in, t) == -EINVAL);   /* closed */

    /* Real open paths without hardware. */
    struct oc_gpio_btn g;
    struct oc_gpio_btn_cfg c;
    CHECK(oc_gpio_btn_parse("/nonexistent/gpiochip9:UP=1,DOWN=2,ENTER=3:active-low:pull-up", &c, nullptr) == 0);
    CHECK(oc_gpio_btn_open(&g, &c) == -ENOENT);
    CHECK(oc_gpio_btn_parse("/dev/null:UP=1,DOWN=2,ENTER=3:active-low:pull-up", &c, nullptr) == 0);
    CHECK(oc_gpio_btn_open(&g, &c) == -ENOTTY);
    struct oc_gpio_btn z;
    memset(&z, 0, sizeof z);
    oc_gpio_btn_close(&z);             /* zero-initialised: safe, closes nothing */
    CHECK(fcntl(0, F_GETFD) >= 0);     /* fd 0 (stdin) was not closed */
}

/* ---------- oc_hub_ui in PITFT mode ---------- */

struct fake_ops {
    struct oc_dsess ds;
    bool ds_on;
    unsigned binds, begins, cancels, reports;
    uint64_t seq;
};

static int f_bind(void *ctx, const struct oc_ctrl_def *def)
{
    struct fake_ops *f = ctx;
    f->binds++;
    struct oc_dsess_cfg dc;
    memset(&dc, 0, sizeof dc);
    dc.def = def;
    oc_fusion_cfg_default(&dc.fusion);
    oc_diag_cfg_default(&dc.diag);
    dc.input_origin = OC_ORIGIN_SIMULATED;
    dc.session_id = 0x99u;
    dc.hub_instance = 1;
    const int rc = oc_dsess_init(&f->ds, &dc);
    f->ds_on = rc == 0;
    return rc;
}

static int f_begin(void *ctx, uint64_t now, uint32_t *att)
{
    struct fake_ops *f = ctx;
    f->begins++;
    const int rc = oc_dsess_begin(&f->ds, now);
    *att = oc_fusion_result(oc_dsess_fusion(&f->ds))->attempt;
    return rc;
}

static int f_cancel(void *ctx, uint64_t now)
{
    struct fake_ops *f = ctx;
    f->cancels++;
    return oc_dsess_cancel(&f->ds, now);
}

static uint32_t f_attempt(void *ctx)
{
    struct fake_ops *f = ctx;
    return f->ds_on ? oc_fusion_result(oc_dsess_fusion(&f->ds))->attempt : 0;
}

static bool f_report(void *ctx, const struct oc_diag_result *r, uint64_t *seq)
{
    (void)r;
    struct fake_ops *f = ctx;
    f->reports++;
    *seq = ++f->seq;
    return true;
}

struct urig {
    struct fake_ops ops;
    struct grig gr;
    struct oc_fbdev fb;
    struct oc_fb_layout l;
    int fbfd;
    struct oc_hub_ui u;
    struct oc_app_view v;
    uint64_t t;
};

static struct urig U;

static int urig_open(uint8_t mode, const char *spec)
{
    memset(&U, 0, sizeof U);
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    pitft_info(&v, &f);
    CHECK(oc_fb_layout_from(&v, &f, &U.l) == 0);
    U.fbfd = memfd_of(f.smem_len, 0x77);
    CHECK(oc_fbdev_init_fd(&U.fb, U.fbfd, false, &U.l, 20, 10) == 0);
    grig_open(&U.gr, spec);
    size_t nd = 0;
    const struct oc_ctrl_def *reg = oc_ctrl_registry(&nd);
    const struct oc_hub_ui_cfg uc = {
        .mode = mode, .origin = OC_ORIGIN_SIMULATED, .session_id = 0x99u, .in_fd = -1, .screen_fd = -1,
        .fb = &U.fb, .gpio = &U.gr.g, .defs = reg, .n_defs = nd,
        .ops = {.ctx = &U.ops, .bind = f_bind, .begin = f_begin, .cancel = f_cancel, .attempt = f_attempt,
                .report = f_report}};
    memset(&U.v, 0, sizeof U.v);
    U.t = 10000 * MS;
    return oc_hub_ui_init(&U.u, &uc);
}

static void urig_close(void)
{
    oc_hub_ui_close(&U.u);
    oc_gpio_btn_close(&U.gr.g);
    oc_fbdev_close(&U.fb);
    close(U.fbfd);
}

static int svc(uint64_t dt)
{
    U.t += dt;
    return oc_hub_ui_service(&U.u, U.t, &U.v, false);
}

/* Row index of the '>' selection marker, or -1. */
static int marker_row(void)
{
    for (uint8_t r = 0; r < U.u.d.rows; r++)
        if (U.u.d.ch[r][0] == '>')
            return r;
    return -1;
}

static void press(uint64_t bit)
{
    U.gr.fg.bits = bit;
    CHECK(svc(1 * MS) == 0);
    CHECK(svc(31 * MS) == 0);
    U.gr.fg.bits = 0;
    CHECK(svc(1 * MS) == 0);
    CHECK(svc(31 * MS) == 0);
}

static void test_hub_ui_pitft_navigation(void)
{
    CHECK(urig_open(OC_HUB_UI_PITFT3, SPEC3) == 0);
    CHECK(oc_hub_ui_in_fd(&U.u) == U.gr.g.fd);
    CHECK(svc(0) == 0);
    CHECK(svc(40 * MS) == 0);          /* released levels settle */
    CHECK(U.u.st.frames >= 1 && U.fb.rows_drawn >= 10);
    CHECK(px_at(U.fbfd, &U.l, 0, 0) != 0x7777);   /* the screen was drawn over the old contents */
    const int r0 = marker_row();
    CHECK(r0 >= 0);
    press(B_DOWN);
    const int r1 = marker_row();
    CHECK(r1 >= 0 && r1 != r0);
    press(B_UP);
    CHECK(marker_row() == r0);
    /* The settle deadline drives the next pass: a pending press wakes in <= 30 ms. */
    U.gr.fg.bits = B_DOWN;
    CHECK(svc(1 * MS) == 0);
    CHECK(oc_hub_ui_next_ns(&U.u, U.t) == U.t + OC_INPUT_DEBOUNCE_DEFAULT_NS);
    U.gr.fg.bits = 0;
    CHECK(svc(1 * MS) == 0);
    CHECK(oc_hub_ui_next_ns(&U.u, U.t) == U.t + OC_HUB_UI_REFRESH_NS);   /* blip reverted: nothing pending */
    CHECK(svc(100 * MS) == 0);
    CHECK(marker_row() == r0);         /* a 1 ms blip is no press */
    urig_close();
}

static void test_hub_ui_pitft_init_checks(void)
{
    /* BACK must be configured iff the 4-button mode. */
    CHECK(urig_open(OC_HUB_UI_PITFT, SPEC3) == -EINVAL);
    urig_close();
    CHECK(urig_open(OC_HUB_UI_PITFT3, SPEC4) == -EINVAL);
    urig_close();
    CHECK(urig_open(OC_HUB_UI_PITFT, SPEC4) == 0);
    CHECK(oc_input_has_back(&U.u.in) && U.u.in.cfg.debounce_ns == OC_INPUT_DEBOUNCE_DEFAULT_NS);
    urig_close();
}

static void test_hub_ui_pitft_failures(void)
{
    /* GPIO failure: input failure, headless, no longer polled; sensing is the caller's. */
    CHECK(urig_open(OC_HUB_UI_PITFT3, SPEC3) == 0);
    CHECK(svc(0) == 0 && svc(40 * MS) == 0);
    U.gr.fg.values_errno = EIO;
    const int rc = svc(10 * MS);
    CHECK(rc == -EIO);
    CHECK(oc_app_headless(&U.u.app) && U.u.st.in_err == -EIO && U.u.st.out_err == 0);
    CHECK(oc_hub_ui_in_fd(&U.u) == -1);
    CHECK(svc(10 * MS) == 0);          /* reported once */
    urig_close();
    /* Display failure: the framebuffer write fails. */
    CHECK(urig_open(OC_HUB_UI_PITFT3, SPEC3) == 0);
    CHECK(svc(0) == 0 && svc(40 * MS) == 0);
    char path[] = "/tmp/oc_fb_ro2XXXXXX";
    const int wfd = mkstemp(path);
    CHECK(wfd >= 0);
    close(wfd);
    const int rfd = open(path, O_RDONLY | O_CLOEXEC);
    const int good = U.fb.fd;
    U.fb.fd = rfd;
    U.gr.fg.bits = B_DOWN;             /* a press changes the screen -> redraw -> EBADF */
    int frc = 0;
    for (int i = 0; i < 4 && frc == 0; i++)
        frc = svc(20 * MS);
    CHECK(frc == -EBADF);
    CHECK(svc(20 * MS) == 0);          /* reported once */
    CHECK(oc_app_headless(&U.u.app) && U.u.st.out_err == -EBADF);
    U.fb.fd = good;
    close(rfd);
    unlink(path);
    urig_close();
}

int main(void)
{
    RUN(test_layout_validation);
    RUN(test_render_and_dirty_rows);
    RUN(test_stride_and_offset_bounds);
    RUN(test_fb_failures);
    RUN(test_gpio_parse);
    RUN(test_gpio_press_bounce_hold);
    RUN(test_gpio_held_at_start);
    RUN(test_gpio_timestamps_and_errors);
    RUN(test_hub_ui_pitft_init_checks);
    RUN(test_hub_ui_pitft_navigation);
    RUN(test_hub_ui_pitft_failures);
    if (failures != 0) {
        fprintf(stderr, "test_pitft: %d FAILED (host-only)\n", failures);
        return 1;
    }
    fprintf(stderr, "test_pitft: all passed (host-only; no PiTFT/GPIO hardware)\n");
    return 0;
}

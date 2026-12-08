/* pitft_probe: Stage 2C bring-up for the PiTFT display and buttons (#36).
 *
 *   pitft_probe info  FBDEV
 *       Prints the framebuffer ioctl metadata (FBIOGET_VSCREENINFO /
 *       FBIOGET_FSCREENINFO) and oc_fb_layout_from's verdict. Draws nothing.
 *   pitft_probe draw  FBDEV [SECONDS]
 *       Draws a test screen through the REAL oc_disp + oc_fbdev path (all four
 *       attributes, a ruler, colour bars) and keeps it SECONDS (default 15).
 *   pitft_probe buttons GPIOSPEC [SECONDS]
 *       Requests the lines through the REAL oc_gpio_btn adapter and prints
 *       every debounced logical press from oc_input (30 ms default debounce),
 *       plus raw edge/bounce counters, for SECONDS (default 30).
 *
 * Output is plain text for the evidence directory; the program never decides
 * the wiring: it only reports what the configured mapping produces. Build:
 * make probe-pitft. Not part of the application. */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "oc_disp.h"
#include "oc_fbdev.h"
#include "oc_gpio_btn.h"
#include "oc_input.h"

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int cmd_info(const char *dev)
{
    const int fd = open(dev, O_RDONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) {
        printf("FBINFO dev=%s open_errno=%d (%s)\n", dev, errno, strerror(errno));
        return 1;
    }
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    if (ioctl(fd, FBIOGET_VSCREENINFO, &v) != 0 || ioctl(fd, FBIOGET_FSCREENINFO, &f) != 0) {
        printf("FBINFO dev=%s ioctl_errno=%d (%s)\n", dev, errno, strerror(errno));
        close(fd);
        return 1;
    }
    close(fd);
    printf("FBINFO dev=%s id=%.16s\n", dev, f.id);
    printf("FBVAR xres=%u yres=%u xres_virtual=%u yres_virtual=%u xoffset=%u yoffset=%u bits_per_pixel=%u "
           "grayscale=%u nonstd=%u\n",
           v.xres, v.yres, v.xres_virtual, v.yres_virtual, v.xoffset, v.yoffset, v.bits_per_pixel, v.grayscale,
           v.nonstd);
    printf("FBVAR red=%u/%u/%u green=%u/%u/%u blue=%u/%u/%u transp=%u/%u/%u (offset/length/msb_right)\n",
           v.red.offset, v.red.length, v.red.msb_right, v.green.offset, v.green.length, v.green.msb_right,
           v.blue.offset, v.blue.length, v.blue.msb_right, v.transp.offset, v.transp.length, v.transp.msb_right);
    printf("FBVAR height_mm=%u width_mm=%u rotate=%u activate=%u\n", v.height, v.width, v.rotate, v.activate);
    printf("FBFIX smem_len=%u line_length=%u type=%u visual=%u xpanstep=%u ypanstep=%u accel=%u\n", f.smem_len,
           f.line_length, f.type, f.visual, f.xpanstep, f.ypanstep, f.accel);
    struct oc_fb_layout l;
    const int rc = oc_fb_layout_from(&v, &f, &l);
    if (rc != 0) {
        printf("FBLAYOUT rc=%d (%s): OpenChair would refuse this framebuffer\n", rc, strerror(-rc));
        return 2;
    }
    char d[200];
    (void)oc_fb_layout_describe(&l, d, sizeof d);
    printf("FBLAYOUT rc=0 %s origin=%" PRIu64 " pixel_bytes=%u\n", d, l.origin, l.xres * l.yres * 2u);
    printf("FBLAYOUT rgb565=%s\n", l.r.off == 11 && l.r.len == 5 && l.g.off == 5 && l.g.len == 6 && l.b.off == 0 &&
                                         l.b.len == 5
                                     ? "yes (as reported by the driver)"
                                     : "no (OpenChair uses the reported fields)");
    return 0;
}

static int cmd_draw(const char *dev, unsigned secs)
{
    struct oc_fbdev fb;
    memset(&fb, 0, sizeof fb);
    fb.fd = -1;
    int rc = oc_fbdev_open(&fb, dev, OC_DISP_DEFAULT_COLS, OC_DISP_DEFAULT_ROWS);
    if (rc != 0) {
        printf("DRAW open rc=%d (%s)\n", rc, strerror(-rc));
        return 1;
    }
    struct oc_disp d;
    const struct oc_disp_backend be = {.ctx = &fb, .flush = oc_fbdev_flush};
    rc = oc_disp_init(&d, OC_DISP_DEFAULT_COLS, OC_DISP_DEFAULT_ROWS, &be);
    if (rc == 0) {
        (void)oc_disp_line(&d, 0, OC_DISP_TITLE, "OpenChair PiTFT");
        (void)oc_disp_line(&d, 1, OC_DISP_NORMAL, "12345678901234567890");
        (void)oc_disp_line(&d, 2, OC_DISP_INVERSE, "> inverse (select)");
        (void)oc_disp_line(&d, 3, OC_DISP_ALERT, "[FAIL] alert row");
        (void)oc_disp_line(&d, 4, OC_DISP_NORMAL, "ABCDEFGHIJKLMNOPQRST");
        (void)oc_disp_line(&d, 5, OC_DISP_NORMAL, "abcdefghijklmnopqrst");
        (void)oc_disp_line(&d, 6, OC_DISP_NORMAL, "0123456789 !?[]<>:=-");
        (void)oc_disp_line(&d, 7, OC_DISP_NORMAL, "Top-left is row 0.");
        (void)oc_disp_line(&d, 8, OC_DISP_NORMAL, "Check: not mirrored");
        (void)oc_disp_line(&d, 9, OC_DISP_INVERSE, "row 9 (bottom)     |");
        rc = oc_disp_flush(&d);
    }
    printf("DRAW dev=%s rc=%d rows_drawn=%" PRIu64 " writes=%" PRIu64 " cell=%ux%u scale=%u activate_rc=%d "
           "unblank_rc=%d\n", dev, rc, fb.rows_drawn, fb.writes, fb.cell_w, fb.cell_h, fb.sx, fb.activate_rc,
           fb.unblank_rc);
    fflush(stdout);
    if (rc == 0)
        sleep(secs);
    oc_fbdev_close(&fb);
    return rc == 0 ? 0 : 1;
}

static int cmd_buttons(const char *spec, unsigned secs)
{
    struct oc_gpio_btn_cfg c;
    const char *why = nullptr;
    if (oc_gpio_btn_parse(spec, &c, &why) != 0) {
        printf("BUTTONS bad spec: %s\n", why);
        return 1;
    }
    struct oc_gpio_btn g;
    int rc = oc_gpio_btn_open(&g, &c);
    if (rc != 0) {
        printf("BUTTONS open rc=%d (%s)\n", rc, strerror(-rc));
        return 1;
    }
    struct oc_input in;
    struct oc_input_cfg ic;
    oc_input_cfg_default(&ic, c.present_mask);
    (void)oc_input_init(&in, &ic);
    char d[160];
    (void)oc_gpio_btn_describe(&c, d, sizeof d);
    printf("BUTTONS spec=%s debounce_ms=%" PRIu64 " seconds=%u (press each button; hold one; release)\n", d,
           ic.debounce_ns / 1000000u, secs);
    fflush(stdout);
    const uint64_t t0 = mono_ns(), end = t0 + (uint64_t)secs * 1000000000ull;
    rc = 0;
    while (rc == 0) {
        const uint64_t now = mono_ns();
        if (now >= end)
            break;
        rc = oc_gpio_btn_service(&g, &in, now);
        uint8_t b;
        while (rc == 0 && oc_input_next(&in, &b))
            printf("PRESS t_ms=%" PRIu64 " button=%s\n", (now - t0) / 1000000u, oc_btn_name(b));
        fflush(stdout);
        uint64_t dl = oc_input_settle_deadline(&in);
        uint64_t wait_ms = 250;
        if (dl != UINT64_MAX)
            wait_ms = dl > now ? (dl - now) / 1000000u + 1u : 0u;
        struct pollfd p = {.fd = oc_gpio_btn_fd(&g), .events = POLLIN};
        (void)poll(&p, 1, (int)wait_ms);
    }
    printf("BUTTONS_END rc=%d events=%" PRIu64 " polls=%" PRIu64 " presses=%" PRIu64 " bounces=%" PRIu64
           " held_at_start=%" PRIu64 " clamped=%" PRIu64 " kernel_seq_gaps=%" PRIu64 "\n",
           rc, g.events, g.polls, in.st.events, in.st.bounces, in.st.held_at_start, g.ev_clamped, g.kernel_seq_gaps);
    oc_gpio_btn_close(&g);
    return rc == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (argc >= 3 && strcmp(argv[1], "info") == 0)
        return cmd_info(argv[2]);
    if (argc >= 3 && strcmp(argv[1], "draw") == 0)
        return cmd_draw(argv[2], argc >= 4 ? (unsigned)strtoul(argv[3], nullptr, 10) : 15u);
    if (argc >= 3 && strcmp(argv[1], "buttons") == 0)
        return cmd_buttons(argv[2], argc >= 4 ? (unsigned)strtoul(argv[3], nullptr, 10) : 30u);
    fputs("usage: pitft_probe info FBDEV | draw FBDEV [SECONDS] | buttons GPIOSPEC [SECONDS]\n", stderr);
    return 2;
}

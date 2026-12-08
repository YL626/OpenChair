#ifndef OC_FBDEV_H
#define OC_FBDEV_H

/* oc_fbdev: Linux framebuffer backend for oc_disp (Stage 2C, #36).
 *
 * Draws the oc_disp character grid onto a Linux fbdev device (the PiTFT 2.2"
 * appears as /dev/fb1, "ili9341drmfb"). It is only an oc_disp_backend: the
 * screen model, dirty-row tracking and failure latching stay in oc_disp.
 *
 * Layout: nothing about the panel is assumed. oc_fb_layout_from() validates
 * the FBIOGET_VSCREENINFO / FBIOGET_FSCREENINFO answers and accepts only
 * packed-pixel TRUECOLOR at 16 bits per pixel whose red/green/blue bitfields
 * fit in 16 bits without overlapping (RGB565, BGR565, ...); colours are built
 * from the reported offsets and lengths, so RGB565 is not hard-coded.
 * Anything else is -ENOTSUP. The visible area (xres x yres at xoffset,
 * yoffset) must lie inside the virtual area, inside line_length, and inside
 * smem_len; otherwise -ERANGE. Pixels are written in CPU byte order (fbdev
 * native order on the little-endian Pi).
 *
 * Glyphs: an embedded 8x8 bitmap font for printable ASCII (font8x8_basic,
 * public domain, Daniel Hepper, after the IBM PC BIOS font). Each grid cell is
 * xres/cols by yres/rows pixels; the glyph is scaled by whole factors and
 * centred in the cell. The default 20x10 grid gives 16x24 px cells (glyph
 * scaled 2x2). Attributes: NORMAL white on black, INVERSE black on white,
 * TITLE white on blue, ALERT white on red; callers never rely on colour alone
 * (oc_disp.h).
 *
 * Output: pwrite() on the device descriptor (no mmap: no SIGBUS window, no
 * mapping lifetime, and a regular file can stand in for the device in host
 * tests). The DRM fbdev emulation flushes written pages to the panel itself.
 * A dirty row costs one pwrite when rows are contiguous in memory
 * (line_length == xres * 2 and xoffset == 0), else one per pixel line. A
 * framebuffer write is a memory copy, not device I/O wait, so it is bounded.
 * A failed or short write returns a negative errno; oc_disp then latches the
 * failure and the hub runs headless (UI_FAIL), sensing continues.
 *
 * Ownership: oc_fbdev_open opens the device (O_WRONLY | O_CLOEXEC | O_NOCTTY)
 * and owns the descriptor and a heap row buffer; oc_fbdev_close releases both
 * and is idempotent. oc_fbdev_init_fd borrows a caller's descriptor (tests).
 * Single-threaded; owned by the hub loop. */

#include <linux/fb.h>
#include <stddef.h>
#include <stdint.h>

#include "oc_disp.h"

#define OC_FB_MAX_XRES 1024u
#define OC_FB_MAX_YRES 1024u
#define OC_FB_GLYPH 8u

struct oc_fb_field {
    uint8_t off, len;
};

struct oc_fb_layout {
    uint32_t xres, yres;           /* visible */
    uint32_t xres_virtual, yres_virtual;
    uint32_t xoffset, yoffset;
    uint32_t line_length;          /* bytes per row */
    uint32_t bpp;                  /* always 16 when valid */
    uint64_t smem_len;
    uint64_t origin;               /* byte offset of visible pixel (0,0) */
    struct oc_fb_field r, g, b;
    char id[17];                   /* fix.id, NUL-terminated */
};

/* 0, -EINVAL (NULL), -ENOTSUP (pixel format), -ERANGE (geometry/bounds). */
int oc_fb_layout_from(const struct fb_var_screeninfo *v, const struct fb_fix_screeninfo *f,
                      struct oc_fb_layout *out);

/* One line describing the layout for the run log (no newline). */
int oc_fb_layout_describe(const struct oc_fb_layout *l, char *buf, size_t cap);

/* Packs an 8-bit-per-channel colour into the layout's 16-bit pixel. */
uint16_t oc_fb_pack(const struct oc_fb_layout *l, uint8_t r, uint8_t g, uint8_t b);

struct oc_fbdev {
    int fd;
    bool own_fd;
    bool active;
    struct oc_fb_layout L;
    uint32_t cell_w, cell_h;       /* pixels per grid cell */
    uint32_t sx, sy;               /* glyph scale */
    uint32_t pad_x, pad_y;         /* glyph offset inside the cell */
    uint16_t fg[OC_DISP_ATTR_COUNT], bg[OC_DISP_ATTR_COUNT];
    uint8_t *band;                 /* cell_h lines of xres pixels; owned */
    size_t band_len;
    uint64_t rows_drawn, writes;
    int last_err;
    /* Stage 2C (Pi finding 2026-12-07: SPI connector "disabled" after boot, white
     * panel although writes succeeded): oc_fbdev_open re-applies the current mode
     * (FBIOPUT_VSCREENINFO, FB_ACTIVATE_NOW | FB_ACTIVATE_FORCE -> set_par, which
     * makes the DRM fbdev emulation commit the mode) and unblanks (FBIOBLANK).
     * Results are recorded (0 or -errno; 1 = not attempted) and are not fatal. */
    int activate_rc, unblank_rc;
};

/* Opens and validates path, then oc_fbdev_init_fd with ownership. Returns 0
 * or a negative errno: open/ioctl errno, -ENODEV (not a character device),
 * or the layout/init errors. On error nothing is left open. */
int oc_fbdev_open(struct oc_fbdev *fb, const char *path, uint8_t cols, uint8_t rows);

/* Uses fd (borrowed unless own) with a validated layout for a cols x rows
 * grid: -EINVAL (NULL, bad fd, grid outside 1..OC_DISP_MAX_*), -ERANGE (cells
 * smaller than one glyph), -ENOMEM. Clears the visible area to black.
 * On error an owned fd is NOT closed (oc_fbdev_open does that). */
int oc_fbdev_init_fd(struct oc_fbdev *fb, int fd, bool own, const struct oc_fb_layout *l, uint8_t cols,
                     uint8_t rows);

/* oc_disp_backend flush (ctx = struct oc_fbdev *). */
int oc_fbdev_flush(void *ctx, const struct oc_disp *d, uint32_t rows);

/* Fills the visible area with black. 0 or a negative errno. */
int oc_fbdev_clear(struct oc_fbdev *fb);

/* Frees the band and closes an owned descriptor. Idempotent. */
void oc_fbdev_close(struct oc_fbdev *fb);

#endif

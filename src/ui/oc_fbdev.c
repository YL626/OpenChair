/* oc_fbdev: Linux framebuffer backend for oc_disp (include/oc_fbdev.h). */

#define _GNU_SOURCE

#include "oc_fbdev.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

/* font8x8_basic: U+0020..U+007E, 8 bytes per glyph, one byte per pixel row,
 * bit 0 = leftmost pixel. Public domain (Daniel Hepper, font8x8, after the
 * IBM PC BIOS font); see docs/third_party.md. */
static const uint8_t FONT[95][8] = {
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /*   */
    {0x18, 0x3C, 0x3C, 0x18, 0x18, 0x00, 0x18, 0x00}, /* ! */
    {0x36, 0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* " */
    {0x36, 0x36, 0x7F, 0x36, 0x7F, 0x36, 0x36, 0x00}, /* # */
    {0x0C, 0x3E, 0x03, 0x1E, 0x30, 0x1F, 0x0C, 0x00}, /* $ */
    {0x00, 0x63, 0x33, 0x18, 0x0C, 0x66, 0x63, 0x00}, /* % */
    {0x1C, 0x36, 0x1C, 0x6E, 0x3B, 0x33, 0x6E, 0x00}, /* & */
    {0x06, 0x06, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00}, /* ' */
    {0x18, 0x0C, 0x06, 0x06, 0x06, 0x0C, 0x18, 0x00}, /* ( */
    {0x06, 0x0C, 0x18, 0x18, 0x18, 0x0C, 0x06, 0x00}, /* ) */
    {0x00, 0x66, 0x3C, 0xFF, 0x3C, 0x66, 0x00, 0x00}, /* * */
    {0x00, 0x0C, 0x0C, 0x3F, 0x0C, 0x0C, 0x00, 0x00}, /* + */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C, 0x06}, /* , */
    {0x00, 0x00, 0x00, 0x3F, 0x00, 0x00, 0x00, 0x00}, /* - */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C, 0x00}, /* . */
    {0x60, 0x30, 0x18, 0x0C, 0x06, 0x03, 0x01, 0x00}, /* / */
    {0x3E, 0x63, 0x73, 0x7B, 0x6F, 0x67, 0x3E, 0x00}, /* 0 */
    {0x0C, 0x0E, 0x0C, 0x0C, 0x0C, 0x0C, 0x3F, 0x00}, /* 1 */
    {0x1E, 0x33, 0x30, 0x1C, 0x06, 0x33, 0x3F, 0x00}, /* 2 */
    {0x1E, 0x33, 0x30, 0x1C, 0x30, 0x33, 0x1E, 0x00}, /* 3 */
    {0x38, 0x3C, 0x36, 0x33, 0x7F, 0x30, 0x78, 0x00}, /* 4 */
    {0x3F, 0x03, 0x1F, 0x30, 0x30, 0x33, 0x1E, 0x00}, /* 5 */
    {0x1C, 0x06, 0x03, 0x1F, 0x33, 0x33, 0x1E, 0x00}, /* 6 */
    {0x3F, 0x33, 0x30, 0x18, 0x0C, 0x0C, 0x0C, 0x00}, /* 7 */
    {0x1E, 0x33, 0x33, 0x1E, 0x33, 0x33, 0x1E, 0x00}, /* 8 */
    {0x1E, 0x33, 0x33, 0x3E, 0x30, 0x18, 0x0E, 0x00}, /* 9 */
    {0x00, 0x0C, 0x0C, 0x00, 0x00, 0x0C, 0x0C, 0x00}, /* : */
    {0x00, 0x0C, 0x0C, 0x00, 0x00, 0x0C, 0x0C, 0x06}, /* ; */
    {0x18, 0x0C, 0x06, 0x03, 0x06, 0x0C, 0x18, 0x00}, /* < */
    {0x00, 0x00, 0x3F, 0x00, 0x00, 0x3F, 0x00, 0x00}, /* = */
    {0x06, 0x0C, 0x18, 0x30, 0x18, 0x0C, 0x06, 0x00}, /* > */
    {0x1E, 0x33, 0x30, 0x18, 0x0C, 0x00, 0x0C, 0x00}, /* ? */
    {0x3E, 0x63, 0x7B, 0x7B, 0x7B, 0x03, 0x1E, 0x00}, /* @ */
    {0x0C, 0x1E, 0x33, 0x33, 0x3F, 0x33, 0x33, 0x00}, /* A */
    {0x3F, 0x66, 0x66, 0x3E, 0x66, 0x66, 0x3F, 0x00}, /* B */
    {0x3C, 0x66, 0x03, 0x03, 0x03, 0x66, 0x3C, 0x00}, /* C */
    {0x1F, 0x36, 0x66, 0x66, 0x66, 0x36, 0x1F, 0x00}, /* D */
    {0x7F, 0x46, 0x16, 0x1E, 0x16, 0x46, 0x7F, 0x00}, /* E */
    {0x7F, 0x46, 0x16, 0x1E, 0x16, 0x06, 0x0F, 0x00}, /* F */
    {0x3C, 0x66, 0x03, 0x03, 0x73, 0x66, 0x7C, 0x00}, /* G */
    {0x33, 0x33, 0x33, 0x3F, 0x33, 0x33, 0x33, 0x00}, /* H */
    {0x1E, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x1E, 0x00}, /* I */
    {0x78, 0x30, 0x30, 0x30, 0x33, 0x33, 0x1E, 0x00}, /* J */
    {0x67, 0x66, 0x36, 0x1E, 0x36, 0x66, 0x67, 0x00}, /* K */
    {0x0F, 0x06, 0x06, 0x06, 0x46, 0x66, 0x7F, 0x00}, /* L */
    {0x63, 0x77, 0x7F, 0x7F, 0x6B, 0x63, 0x63, 0x00}, /* M */
    {0x63, 0x67, 0x6F, 0x7B, 0x73, 0x63, 0x63, 0x00}, /* N */
    {0x1C, 0x36, 0x63, 0x63, 0x63, 0x36, 0x1C, 0x00}, /* O */
    {0x3F, 0x66, 0x66, 0x3E, 0x06, 0x06, 0x0F, 0x00}, /* P */
    {0x1E, 0x33, 0x33, 0x33, 0x3B, 0x1E, 0x38, 0x00}, /* Q */
    {0x3F, 0x66, 0x66, 0x3E, 0x36, 0x66, 0x67, 0x00}, /* R */
    {0x1E, 0x33, 0x07, 0x0E, 0x38, 0x33, 0x1E, 0x00}, /* S */
    {0x3F, 0x2D, 0x0C, 0x0C, 0x0C, 0x0C, 0x1E, 0x00}, /* T */
    {0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x3F, 0x00}, /* U */
    {0x33, 0x33, 0x33, 0x33, 0x33, 0x1E, 0x0C, 0x00}, /* V */
    {0x63, 0x63, 0x63, 0x6B, 0x7F, 0x77, 0x63, 0x00}, /* W */
    {0x63, 0x63, 0x36, 0x1C, 0x1C, 0x36, 0x63, 0x00}, /* X */
    {0x33, 0x33, 0x33, 0x1E, 0x0C, 0x0C, 0x1E, 0x00}, /* Y */
    {0x7F, 0x63, 0x31, 0x18, 0x4C, 0x66, 0x7F, 0x00}, /* Z */
    {0x1E, 0x06, 0x06, 0x06, 0x06, 0x06, 0x1E, 0x00}, /* [ */
    {0x03, 0x06, 0x0C, 0x18, 0x30, 0x60, 0x40, 0x00}, /* \ */
    {0x1E, 0x18, 0x18, 0x18, 0x18, 0x18, 0x1E, 0x00}, /* ] */
    {0x08, 0x1C, 0x36, 0x63, 0x00, 0x00, 0x00, 0x00}, /* ^ */
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF}, /* _ */
    {0x0C, 0x0C, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00}, /* ` */
    {0x00, 0x00, 0x1E, 0x30, 0x3E, 0x33, 0x6E, 0x00}, /* a */
    {0x07, 0x06, 0x06, 0x3E, 0x66, 0x66, 0x3B, 0x00}, /* b */
    {0x00, 0x00, 0x1E, 0x33, 0x03, 0x33, 0x1E, 0x00}, /* c */
    {0x38, 0x30, 0x30, 0x3E, 0x33, 0x33, 0x6E, 0x00}, /* d */
    {0x00, 0x00, 0x1E, 0x33, 0x3F, 0x03, 0x1E, 0x00}, /* e */
    {0x1C, 0x36, 0x06, 0x0F, 0x06, 0x06, 0x0F, 0x00}, /* f */
    {0x00, 0x00, 0x6E, 0x33, 0x33, 0x3E, 0x30, 0x1F}, /* g */
    {0x07, 0x06, 0x36, 0x6E, 0x66, 0x66, 0x67, 0x00}, /* h */
    {0x0C, 0x00, 0x0E, 0x0C, 0x0C, 0x0C, 0x1E, 0x00}, /* i */
    {0x30, 0x00, 0x30, 0x30, 0x30, 0x33, 0x33, 0x1E}, /* j */
    {0x07, 0x06, 0x66, 0x36, 0x1E, 0x36, 0x67, 0x00}, /* k */
    {0x0E, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x1E, 0x00}, /* l */
    {0x00, 0x00, 0x33, 0x7F, 0x7F, 0x6B, 0x63, 0x00}, /* m */
    {0x00, 0x00, 0x1F, 0x33, 0x33, 0x33, 0x33, 0x00}, /* n */
    {0x00, 0x00, 0x1E, 0x33, 0x33, 0x33, 0x1E, 0x00}, /* o */
    {0x00, 0x00, 0x3B, 0x66, 0x66, 0x3E, 0x06, 0x0F}, /* p */
    {0x00, 0x00, 0x6E, 0x33, 0x33, 0x3E, 0x30, 0x78}, /* q */
    {0x00, 0x00, 0x3B, 0x6E, 0x66, 0x06, 0x0F, 0x00}, /* r */
    {0x00, 0x00, 0x3E, 0x03, 0x1E, 0x30, 0x1F, 0x00}, /* s */
    {0x08, 0x0C, 0x3E, 0x0C, 0x0C, 0x2C, 0x18, 0x00}, /* t */
    {0x00, 0x00, 0x33, 0x33, 0x33, 0x33, 0x6E, 0x00}, /* u */
    {0x00, 0x00, 0x33, 0x33, 0x33, 0x1E, 0x0C, 0x00}, /* v */
    {0x00, 0x00, 0x63, 0x6B, 0x7F, 0x7F, 0x36, 0x00}, /* w */
    {0x00, 0x00, 0x63, 0x36, 0x1C, 0x36, 0x63, 0x00}, /* x */
    {0x00, 0x00, 0x33, 0x33, 0x33, 0x3E, 0x30, 0x1F}, /* y */
    {0x00, 0x00, 0x3F, 0x19, 0x0C, 0x26, 0x3F, 0x00}, /* z */
    {0x38, 0x0C, 0x0C, 0x07, 0x0C, 0x0C, 0x38, 0x00}, /* { */
    {0x18, 0x18, 0x18, 0x00, 0x18, 0x18, 0x18, 0x00}, /* | */
    {0x07, 0x0C, 0x0C, 0x38, 0x0C, 0x0C, 0x07, 0x00}, /* } */
    {0x6E, 0x3B, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}, /* ~ */
};

static bool field_ok(const struct fb_bitfield *f)
{
    return f->length >= 1 && f->length <= 8 && f->offset + f->length <= 16 && f->msb_right == 0;
}

static uint32_t field_mask(const struct fb_bitfield *f)
{
    return ((1u << f->length) - 1u) << f->offset;
}

int oc_fb_layout_from(const struct fb_var_screeninfo *v, const struct fb_fix_screeninfo *f,
                      struct oc_fb_layout *out)
{
    if (v == nullptr || f == nullptr || out == nullptr)
        return -EINVAL;
    if (f->type != FB_TYPE_PACKED_PIXELS || f->visual != FB_VISUAL_TRUECOLOR || v->bits_per_pixel != 16 ||
        v->grayscale != 0 || v->nonstd != 0)
        return -ENOTSUP;
    if (!field_ok(&v->red) || !field_ok(&v->green) || !field_ok(&v->blue))
        return -ENOTSUP;
    const uint32_t mr = field_mask(&v->red), mg = field_mask(&v->green), mb = field_mask(&v->blue);
    if ((mr & mg) != 0 || (mr & mb) != 0 || (mg & mb) != 0)
        return -ENOTSUP;
    if (v->xres == 0 || v->yres == 0 || v->xres > OC_FB_MAX_XRES || v->yres > OC_FB_MAX_YRES)
        return -ERANGE;
    const uint64_t xend = (uint64_t)v->xoffset + v->xres, yend = (uint64_t)v->yoffset + v->yres;
    if (xend > v->xres_virtual || yend > v->yres_virtual)
        return -ERANGE;
    if ((uint64_t)f->line_length < xend * 2u)
        return -ERANGE;
    /* Last byte touched: end of the last visible pixel of the last visible row. */
    const uint64_t last = (yend - 1u) * f->line_length + xend * 2u;
    if (f->smem_len == 0 || last > f->smem_len)
        return -ERANGE;
    memset(out, 0, sizeof *out);
    out->xres = v->xres;
    out->yres = v->yres;
    out->xres_virtual = v->xres_virtual;
    out->yres_virtual = v->yres_virtual;
    out->xoffset = v->xoffset;
    out->yoffset = v->yoffset;
    out->line_length = f->line_length;
    out->bpp = 16;
    out->smem_len = f->smem_len;
    out->origin = (uint64_t)v->yoffset * f->line_length + (uint64_t)v->xoffset * 2u;
    out->r = (struct oc_fb_field){(uint8_t)v->red.offset, (uint8_t)v->red.length};
    out->g = (struct oc_fb_field){(uint8_t)v->green.offset, (uint8_t)v->green.length};
    out->b = (struct oc_fb_field){(uint8_t)v->blue.offset, (uint8_t)v->blue.length};
    size_t n = 0;
    while (n < sizeof f->id && n < sizeof out->id - 1u && f->id[n] != '\0') {
        const char c = f->id[n];
        out->id[n] = c > ' ' && c < 127 ? c : '?';
        n++;
    }
    out->id[n] = '\0';
    return 0;
}

int oc_fb_layout_describe(const struct oc_fb_layout *l, char *buf, size_t cap)
{
    if (l == nullptr || buf == nullptr || cap == 0)
        return -EINVAL;
    const int n = snprintf(buf, cap,
                           "fb_id=%s xres=%u yres=%u vxres=%u vyres=%u xoff=%u yoff=%u bpp=%u line=%u "
                           "smem=%llu r=%u/%u g=%u/%u b=%u/%u",
                           l->id[0] != '\0' ? l->id : "-", l->xres, l->yres, l->xres_virtual, l->yres_virtual,
                           l->xoffset, l->yoffset, l->bpp, l->line_length, (unsigned long long)l->smem_len,
                           l->r.off, l->r.len, l->g.off, l->g.len, l->b.off, l->b.len);
    return n < 0 || (size_t)n >= cap ? -ENAMETOOLONG : 0;
}

uint16_t oc_fb_pack(const struct oc_fb_layout *l, uint8_t r, uint8_t g, uint8_t b)
{
    if (l == nullptr)
        return 0;
    const uint32_t v = ((uint32_t)(r >> (8u - l->r.len)) << l->r.off) |
                       ((uint32_t)(g >> (8u - l->g.len)) << l->g.off) |
                       ((uint32_t)(b >> (8u - l->b.len)) << l->b.off);
    return (uint16_t)v;
}

/* Writes len bytes at off; EINTR retried, short writes continued. */
static int write_all(struct oc_fbdev *fb, const uint8_t *p, size_t len, uint64_t off)
{
    while (len > 0) {
        const ssize_t n = pwrite(fb->fd, p, len, (off_t)off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (n == 0)
            return -EIO;
        p += n;
        len -= (size_t)n;
        off += (uint64_t)n;
        fb->writes++;
    }
    return 0;
}

/* Writes the band (nlines pixel lines, xres pixels each) at visible line y0. */
static int put_band(struct oc_fbdev *fb, uint32_t y0, uint32_t nlines)
{
    const uint32_t row_bytes = fb->L.xres * 2u;
    const uint64_t base = fb->L.origin + (uint64_t)y0 * fb->L.line_length;
    if (fb->L.line_length == row_bytes)   /* contiguous (xoffset is then 0): one write */
        return write_all(fb, fb->band, (size_t)row_bytes * nlines, base);
    for (uint32_t y = 0; y < nlines; y++) {
        const int rc = write_all(fb, fb->band + (size_t)y * row_bytes, row_bytes,
                                 base + (uint64_t)y * fb->L.line_length);
        if (rc != 0)
            return rc;
    }
    return 0;
}

static void band_fill(struct oc_fbdev *fb, uint16_t px, uint32_t nlines)
{
    const size_t n = (size_t)fb->L.xres * nlines;
    for (size_t i = 0; i < n; i++)
        memcpy(fb->band + i * 2u, &px, 2);
}

int oc_fbdev_clear(struct oc_fbdev *fb)
{
    if (fb == nullptr || !fb->active)
        return -EINVAL;
    band_fill(fb, fb->bg[OC_DISP_NORMAL], fb->cell_h);
    for (uint32_t y = 0; y < fb->L.yres; y += fb->cell_h) {
        const uint32_t n = fb->L.yres - y < fb->cell_h ? fb->L.yres - y : fb->cell_h;
        const int rc = put_band(fb, y, n);
        if (rc != 0) {
            fb->last_err = rc;
            return rc;
        }
    }
    return 0;
}

int oc_fbdev_init_fd(struct oc_fbdev *fb, int fd, bool own, const struct oc_fb_layout *l, uint8_t cols,
                     uint8_t rows)
{
    if (fb == nullptr || l == nullptr || fd < 0 || cols == 0 || rows == 0 || cols > OC_DISP_MAX_COLS ||
        rows > OC_DISP_MAX_ROWS || l->bpp != 16 || l->xres == 0 || l->yres == 0 ||
        l->xres > OC_FB_MAX_XRES || l->yres > OC_FB_MAX_YRES)
        return -EINVAL;
    const uint32_t cw = l->xres / cols, ch = l->yres / rows;
    if (cw < OC_FB_GLYPH || ch < OC_FB_GLYPH)
        return -ERANGE;
    memset(fb, 0, sizeof *fb);
    fb->fd = fd;
    fb->own_fd = own;
    fb->L = *l;
    fb->cell_w = cw;
    fb->cell_h = ch;
    const uint32_t s = cw / OC_FB_GLYPH < ch / OC_FB_GLYPH ? cw / OC_FB_GLYPH : ch / OC_FB_GLYPH;
    fb->sx = fb->sy = s;               /* square pixels: same factor both ways */
    fb->pad_x = (cw - OC_FB_GLYPH * s) / 2u;
    fb->pad_y = (ch - OC_FB_GLYPH * s) / 2u;
    fb->band_len = (size_t)l->xres * ch * 2u;
    fb->band = malloc(fb->band_len);
    if (fb->band == nullptr) {
        fb->fd = -1;
        return -ENOMEM;
    }
    const uint16_t white = oc_fb_pack(l, 255, 255, 255), black = oc_fb_pack(l, 0, 0, 0);
    fb->fg[OC_DISP_NORMAL] = white;
    fb->bg[OC_DISP_NORMAL] = black;
    fb->fg[OC_DISP_INVERSE] = black;
    fb->bg[OC_DISP_INVERSE] = white;
    fb->fg[OC_DISP_TITLE] = white;
    fb->bg[OC_DISP_TITLE] = oc_fb_pack(l, 0, 0, 160);
    fb->fg[OC_DISP_ALERT] = white;
    fb->bg[OC_DISP_ALERT] = oc_fb_pack(l, 192, 0, 0);
    fb->active = true;
    const int rc = oc_fbdev_clear(fb);
    if (rc != 0) {
        free(fb->band);
        fb->band = nullptr;
        fb->active = false;
        fb->fd = -1;
        return rc;
    }
    return 0;
}

int oc_fbdev_open(struct oc_fbdev *fb, const char *path, uint8_t cols, uint8_t rows)
{
    if (fb == nullptr || path == nullptr)
        return -EINVAL;
    const int fd = open(path, O_WRONLY | O_CLOEXEC | O_NOCTTY);
    if (fd < 0)
        return -errno;
    struct stat st;
    struct fb_var_screeninfo v;
    struct fb_fix_screeninfo f;
    int rc = 0;
    if (fstat(fd, &st) != 0)
        rc = -errno;
    else if (!S_ISCHR(st.st_mode))
        rc = -ENODEV;
    else if (ioctl(fd, FBIOGET_VSCREENINFO, &v) != 0 || ioctl(fd, FBIOGET_FSCREENINFO, &f) != 0)
        rc = -errno;
    int act_rc = 1, unb_rc = 1;
    if (rc == 0) {
        struct fb_var_screeninfo a = v;   /* same mode; FORCE makes the driver run set_par */
        a.activate = FB_ACTIVATE_NOW | FB_ACTIVATE_FORCE;
        act_rc = ioctl(fd, FBIOPUT_VSCREENINFO, &a) == 0 ? 0 : -errno;
        unb_rc = ioctl(fd, FBIOBLANK, FB_BLANK_UNBLANK) == 0 ? 0 : -errno;
        /* re-read: the driver owns the final geometry */
        if (ioctl(fd, FBIOGET_VSCREENINFO, &v) != 0 || ioctl(fd, FBIOGET_FSCREENINFO, &f) != 0)
            rc = -errno;
    }
    struct oc_fb_layout l;
    if (rc == 0)
        rc = oc_fb_layout_from(&v, &f, &l);
    if (rc == 0)
        rc = oc_fbdev_init_fd(fb, fd, true, &l, cols, rows);
    if (rc != 0) {
        close(fd);
        return rc;
    }
    fb->activate_rc = act_rc;
    fb->unblank_rc = unb_rc;
    return 0;
}

/* Renders grid row r of d into the band. */
static void render_row(struct oc_fbdev *fb, const struct oc_disp *d, unsigned r)
{
    band_fill(fb, fb->bg[OC_DISP_NORMAL], fb->cell_h);   /* margins right of the grid */
    const uint32_t xres = fb->L.xres;
    for (unsigned c = 0; c < d->cols; c++) {
        const uint8_t a = d->attr[r][c] < OC_DISP_ATTR_COUNT ? d->attr[r][c] : OC_DISP_NORMAL;
        const unsigned char chr = (unsigned char)d->ch[r][c];
        const uint8_t *g = FONT[chr >= 0x20 && chr <= 0x7E ? chr - 0x20u : '?' - 0x20u];
        const uint16_t fg = fb->fg[a], bg = fb->bg[a];
        const uint32_t x0 = c * fb->cell_w;
        for (uint32_t y = 0; y < fb->cell_h; y++) {
            uint8_t bits = 0;
            const bool in_y = y >= fb->pad_y && y < fb->pad_y + OC_FB_GLYPH * fb->sy;
            if (in_y)
                bits = g[(y - fb->pad_y) / fb->sy];
            uint8_t *line = fb->band + ((size_t)y * xres + x0) * 2u;
            for (uint32_t x = 0; x < fb->cell_w; x++) {
                bool on = false;
                if (in_y && x >= fb->pad_x && x < fb->pad_x + OC_FB_GLYPH * fb->sx)
                    on = (bits >> ((x - fb->pad_x) / fb->sx)) & 1u;
                const uint16_t px = on ? fg : bg;
                memcpy(line + (size_t)x * 2u, &px, 2);
            }
        }
    }
}

int oc_fbdev_flush(void *ctx, const struct oc_disp *d, uint32_t rows)
{
    struct oc_fbdev *fb = ctx;
    if (fb == nullptr || d == nullptr || !fb->active)
        return -EINVAL;
    if ((uint32_t)d->cols * fb->cell_w > fb->L.xres || (uint32_t)d->rows * fb->cell_h > fb->L.yres)
        return -ERANGE;                /* grid changed under the backend */
    for (unsigned r = 0; r < d->rows; r++) {
        if ((rows & (1u << r)) == 0)
            continue;
        render_row(fb, d, r);
        const int rc = put_band(fb, r * fb->cell_h, fb->cell_h);
        if (rc != 0) {
            fb->last_err = rc;
            return rc;
        }
        fb->rows_drawn++;
    }
    return 0;
}

void oc_fbdev_close(struct oc_fbdev *fb)
{
    if (fb == nullptr)
        return;
    free(fb->band);
    fb->band = nullptr;
    if (fb->own_fd && fb->fd >= 0)
        (void)close(fb->fd);
    fb->fd = -1;
    fb->own_fd = false;
    fb->active = false;
}

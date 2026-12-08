/* oc_disp: bounded character-cell screen model (include/oc_disp.h). */

#include "oc_disp.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static uint32_t all_rows(const struct oc_disp *d)
{
    return (d->rows >= 32u) ? UINT32_MAX : (1u << d->rows) - 1u;
}

static char sanitize(char c)
{
    const unsigned char u = (unsigned char)c;
    return (u >= 0x20u && u <= 0x7Eu) ? c : '?';
}

/* One cell; marks the row dirty only on a real change. Caller bounds-checks. */
static void put(struct oc_disp *d, unsigned r, unsigned c, char ch, uint8_t attr)
{
    if (d->ch[r][c] != ch || d->attr[r][c] != attr) {
        d->ch[r][c] = ch;
        d->attr[r][c] = attr;
        d->dirty |= 1u << r;
    }
}

int oc_disp_init(struct oc_disp *d, uint8_t cols, uint8_t rows, const struct oc_disp_backend *be)
{
    if (d == nullptr || be == nullptr || be->flush == nullptr || cols == 0 ||
        cols > OC_DISP_MAX_COLS || rows == 0 || rows > OC_DISP_MAX_ROWS)
        return -EINVAL;
    memset(d, 0, sizeof *d);
    d->cols = cols;
    d->rows = rows;
    d->be = *be;
    memset(d->ch, ' ', sizeof d->ch);
    d->dirty = all_rows(d);    /* physical contents unknown: paint everything once */
    return 0;
}

void oc_disp_clear(struct oc_disp *d)
{
    if (d == nullptr)
        return;
    for (unsigned r = 0; r < d->rows; r++)
        for (unsigned c = 0; c < d->cols; c++)
            put(d, r, c, ' ', OC_DISP_NORMAL);
}

int oc_disp_text(struct oc_disp *d, uint8_t row, uint8_t col, uint8_t attr, const char *s)
{
    if (d == nullptr || s == nullptr || attr >= OC_DISP_ATTR_COUNT)
        return -EINVAL;
    if (row >= d->rows)
        return 0;
    int n = 0;
    for (unsigned c = col; c < d->cols && s[n] != '\0'; c++, n++)
        put(d, row, c, sanitize(s[n]), attr);
    return n;
}

int oc_disp_line(struct oc_disp *d, uint8_t row, uint8_t attr, const char *s)
{
    int n = oc_disp_text(d, row, 0, attr, s);
    if (n < 0 || row >= d->rows)
        return n;
    for (unsigned c = (unsigned)n; c < d->cols; c++)
        put(d, row, c, ' ', attr);
    return n;
}

int oc_disp_wrap(struct oc_disp *d, uint8_t row0, uint8_t nrows, const char *msg, bool *truncated)
{
    if (d == nullptr || msg == nullptr)
        return -EINVAL;
    unsigned end = (unsigned)row0 + nrows;
    if (end > d->rows)
        end = d->rows;
    const unsigned w = d->cols;
    unsigned r = row0, used = 0;
    const char *p = msg;
    while (r < end && *p != '\0') {
        char line[OC_DISP_MAX_COLS + 1];
        unsigned len = 0;
        /* Fill one row with whole words; split a word only if it alone exceeds the row. */
        for (;;) {
            while (*p == ' ')
                p++;
            if (*p == '\0' || *p == '\n')
                break;
            unsigned wl = 0;
            while (p[wl] != '\0' && p[wl] != ' ' && p[wl] != '\n')
                wl++;
            const unsigned need = (len == 0 ? 0u : 1u) + wl;
            if (len + need <= w) {
                if (len != 0)
                    line[len++] = ' ';
                memcpy(line + len, p, wl);
                len += wl;
                p += wl;
            } else if (len == 0) {
                memcpy(line, p, w);    /* oversized word: hard split */
                len = w;
                p += w;
                break;
            } else {
                break;
            }
        }
        if (*p == '\n')
            p++;
        line[len] = '\0';
        (void)oc_disp_line(d, (uint8_t)r, OC_DISP_NORMAL, line);
        r++;
        used++;
        /* skip spaces so trailing blanks do not count as unrendered text */
        while (*p == ' ')
            p++;
    }
    const bool trunc = *p != '\0';
    for (unsigned k = r; k < end; k++)
        (void)oc_disp_line(d, (uint8_t)k, OC_DISP_NORMAL, "");
    if (trunc && end > row0)
        put(d, end - 1, w - 1, '>', OC_DISP_NORMAL);
    if (truncated != nullptr)
        *truncated = trunc;
    return (int)used;
}

int oc_disp_row_text(const struct oc_disp *d, uint8_t row, char *buf, size_t cap)
{
    if (d == nullptr || buf == nullptr || row >= d->rows || cap < (size_t)d->cols + 1)
        return -EINVAL;
    memcpy(buf, d->ch[row], d->cols);
    buf[d->cols] = '\0';
    return 0;
}

int oc_disp_flush(struct oc_disp *d)
{
    if (d == nullptr)
        return -EINVAL;
    if (d->failed)
        return d->last_err;
    if (d->dirty == 0)
        return 0;
    const int rc = d->be.flush(d->be.ctx, d, d->dirty);
    if (rc != 0) {
        d->failed = true;
        d->last_err = rc < 0 ? rc : -EIO;
        return d->last_err;
    }
    d->dirty = 0;
    d->flushes++;
    return 0;
}

int oc_disp_text_flush(void *ctx, const struct oc_disp *d, uint32_t rows)
{
    static const char MAP[OC_DISP_ATTR_COUNT] = {'.', 'I', 'T', 'A'};
    FILE *f = ctx;
    if (f == nullptr || d == nullptr)
        return -EINVAL;
    for (unsigned r = 0; r < d->rows; r++) {
        if ((rows & (1u << r)) == 0)
            continue;
        bool plain = true;
        for (unsigned c = 0; c < d->cols; c++)
            plain = plain && d->attr[r][c] == OC_DISP_NORMAL;
        if (fprintf(f, "%02u|%.*s|", r, (int)d->cols, d->ch[r]) < 0)
            return -EIO;
        if (!plain) {
            char m[OC_DISP_MAX_COLS + 1];
            for (unsigned c = 0; c < d->cols; c++)
                m[c] = d->attr[r][c] < OC_DISP_ATTR_COUNT ? MAP[d->attr[r][c]] : '?';
            m[d->cols] = '\0';
            if (fprintf(f, " %s", m) < 0)
                return -EIO;
        }
        if (fputc('\n', f) == EOF)
            return -EIO;
    }
    if (fflush(f) == EOF || ferror(f))
        return -EIO;
    return 0;
}

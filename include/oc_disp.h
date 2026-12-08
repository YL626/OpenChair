#ifndef OC_DISP_H
#define OC_DISP_H

/* oc_disp: a bounded character-cell screen model for the 320x240 PiTFT (S8, #36).
 *
 * The UI writes text cells with attributes; only a backend turns cells into
 * pixels. The model is fixed-size (no allocation) and change-driven: a write
 * marks a row dirty only if a cell actually changes, and oc_disp_flush calls
 * the backend for dirty rows only, so redrawing an unchanged screen costs
 * nothing and nothing redraws continuously.
 *
 * Grid size is chosen at init within OC_DISP_MAX_*. The default 20x10
 * (16x24 px cells) is PROVISIONAL: the cell size and font are decided with the
 * hardware backend [MEASURE readability on the real screen].
 *
 * Text is printable ASCII; any other byte is shown as '?'. Writes are clipped
 * to the grid, never wrapped implicitly.
 *
 * Failure: the first backend error latches `failed`. Afterwards the backend is
 * never called again and flush returns the latched error, so the caller can
 * report UI_FAIL once and run headless (DESIGN.md failure table). Cell writes
 * still update the model (harmless, bounded). Recovery = a new oc_disp_init.
 *
 * Selection and status must not rely on colour alone: callers pair
 * OC_DISP_INVERSE with a text marker ('>') and status tags ("[FAIL]").
 *
 * Concurrency: single-threaded; owned by the hub loop. */

#include <stddef.h>
#include <stdint.h>

#define OC_DISP_MAX_COLS 40u   /* 8 px cells on 320 px */
#define OC_DISP_MAX_ROWS 15u   /* 16 px cells on 240 px; dirty mask fits 32 bits */
#define OC_DISP_DEFAULT_COLS 20u   /* PROVISIONAL */
#define OC_DISP_DEFAULT_ROWS 10u   /* PROVISIONAL */

enum oc_disp_attr : uint8_t {
    OC_DISP_NORMAL = 0,
    OC_DISP_INVERSE = 1,   /* selection (always with a '>' marker) */
    OC_DISP_TITLE = 2,
    OC_DISP_ALERT = 3,     /* always with a text tag */
    OC_DISP_ATTR_COUNT
};

struct oc_disp;

/* Backend contract: draw rows whose bit is set in `rows` from d's cells.
 * Returns 0 or a negative errno. Must not retain `d`. The hardware backend is
 * deferred until the PiTFT is installed. */
struct oc_disp_backend {
    void *ctx;
    int (*flush)(void *ctx, const struct oc_disp *d, uint32_t rows);
};

struct oc_disp {
    uint8_t cols, rows;
    char ch[OC_DISP_MAX_ROWS][OC_DISP_MAX_COLS];
    uint8_t attr[OC_DISP_MAX_ROWS][OC_DISP_MAX_COLS];
    uint32_t dirty;            /* bit r = row r changed since the last good flush */
    struct oc_disp_backend be;
    bool failed;
    int last_err;              /* negative errno latched on failure, else 0 */
    uint64_t flushes;          /* backend calls that succeeded */
};

/* 0, or -EINVAL for NULL, a backend without flush, or a size outside
 * 1..OC_DISP_MAX_*. The screen starts blank with every row dirty (the
 * physical contents are unknown). */
int oc_disp_init(struct oc_disp *d, uint8_t cols, uint8_t rows, const struct oc_disp_backend *be);

void oc_disp_clear(struct oc_disp *d);

/* Writes s at (row, col), clipped at the row end. Returns cells written
 * (0 if the position is outside the grid), or -EINVAL for NULL or a bad attr. */
int oc_disp_text(struct oc_disp *d, uint8_t row, uint8_t col, uint8_t attr, const char *s);

/* Writes s from column 0 and pads the rest of the row with spaces in attr
 * (a full-width highlight bar). Same returns as oc_disp_text. */
int oc_disp_line(struct oc_disp *d, uint8_t row, uint8_t attr, const char *s);

/* Greedy word wrap of msg into rows row0..row0+nrows-1 (normal attr); '\n'
 * forces a break, a word longer than the row is split, unused rows in the
 * region are cleared. If msg does not fit, the last cell of the region shows
 * '>' and *truncated (if non-NULL) is set. Returns rows used or -EINVAL. */
int oc_disp_wrap(struct oc_disp *d, uint8_t row0, uint8_t nrows, const char *msg, bool *truncated);

/* Copies row r's text (cols chars + NUL) into buf; -EINVAL if it does not fit. */
int oc_disp_row_text(const struct oc_disp *d, uint8_t row, char *buf, size_t cap);

/* 0 when nothing is dirty (backend not called) or after a good flush; the
 * latched negative errno after any failure. A backend that returns a positive
 * value is treated as -EIO. */
int oc_disp_flush(struct oc_disp *d);

/* Host-only text backend (ctx = FILE *): prints each dirty row as
 * "NN|text|" plus an attribute map when a row has non-normal cells
 * ('.' normal, 'I' inverse, 'T' title, 'A' alert). For tests, demos and the
 * CLI only: stdio may block, so the hub's latency-sensitive loop must never
 * use it. A stdio error returns -EIO. */
int oc_disp_text_flush(void *ctx, const struct oc_disp *d, uint32_t rows);

#endif

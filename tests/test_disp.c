/* Tests for oc_disp (S8, include/oc_disp.h): bounds, text handling, change-
 * driven flushing and failure latching, against a memory backend. Host-only;
 * nothing here is PiTFT or hardware evidence. */

#define _POSIX_C_SOURCE 200809L   /* fmemopen */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_disp.h"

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

/* Memory backend: counts calls, records the last row mask, fails on demand. */
struct mem_be {
    unsigned calls;
    uint32_t last_rows;
    unsigned fail_at;   /* 1-based call number that fails; 0 = never */
    int fail_rc;
};

static int mem_flush(void *ctx, const struct oc_disp *d, uint32_t rows)
{
    (void)d;
    struct mem_be *m = ctx;
    m->calls++;
    m->last_rows = rows;
    if (m->fail_at != 0 && m->calls >= m->fail_at)
        return m->fail_rc;
    return 0;
}

static void setup(struct oc_disp *d, struct mem_be *m, uint8_t cols, uint8_t rows)
{
    memset(m, 0, sizeof *m);
    struct oc_disp_backend be = {.ctx = m, .flush = mem_flush};
    int rc = oc_disp_init(d, cols, rows, &be);
    CHECK(rc == 0);
}

static void row_is(const struct oc_disp *d, uint8_t r, const char *want)
{
    char buf[OC_DISP_MAX_COLS + 1];
    CHECK(oc_disp_row_text(d, r, buf, sizeof buf) == 0);
    if (strcmp(buf, want) != 0) {
        fprintf(stderr, "  row %u: got \"%s\" want \"%s\"\n", r, buf, want);
        failures++;
    }
}

static void test_init_bounds(void)
{
    struct oc_disp d;
    struct mem_be m = {0};
    struct oc_disp_backend be = {.ctx = &m, .flush = mem_flush};
    struct oc_disp_backend nofn = {.ctx = &m, .flush = nullptr};
    CHECK(oc_disp_init(nullptr, 20, 10, &be) == -EINVAL);
    CHECK(oc_disp_init(&d, 20, 10, nullptr) == -EINVAL);
    CHECK(oc_disp_init(&d, 20, 10, &nofn) == -EINVAL);
    CHECK(oc_disp_init(&d, 0, 10, &be) == -EINVAL);
    CHECK(oc_disp_init(&d, 20, 0, &be) == -EINVAL);
    CHECK(oc_disp_init(&d, OC_DISP_MAX_COLS + 1, 10, &be) == -EINVAL);
    CHECK(oc_disp_init(&d, 20, OC_DISP_MAX_ROWS + 1, &be) == -EINVAL);
    CHECK(oc_disp_init(&d, OC_DISP_MAX_COLS, OC_DISP_MAX_ROWS, &be) == 0);
    CHECK(d.dirty == (1u << OC_DISP_MAX_ROWS) - 1u);
    /* configurable: the provisional default and a non-default size both work */
    CHECK(oc_disp_init(&d, OC_DISP_DEFAULT_COLS, OC_DISP_DEFAULT_ROWS, &be) == 0);
    CHECK(d.cols == 20 && d.rows == 10);
    row_is(&d, 0, "                    ");
    CHECK(oc_disp_init(&d, 26, 8, &be) == 0);
    CHECK(d.cols == 26 && d.rows == 8 && d.dirty == 0xFFu);
}

static void test_text_clip(void)
{
    struct oc_disp d;
    struct mem_be m;
    setup(&d, &m, 10, 4);
    CHECK(oc_disp_text(&d, 0, 0, OC_DISP_NORMAL, "Hello") == 5);
    row_is(&d, 0, "Hello     ");
    CHECK(oc_disp_text(&d, 1, 7, OC_DISP_NORMAL, "ABCDEF") == 3);   /* clipped */
    row_is(&d, 1, "       ABC");
    CHECK(oc_disp_text(&d, 1, 9, OC_DISP_ALERT, "Z") == 1);         /* last cell */
    row_is(&d, 1, "       ABZ");
    CHECK(d.attr[1][9] == OC_DISP_ALERT && d.attr[1][8] == OC_DISP_NORMAL);
    CHECK(oc_disp_text(&d, 1, 10, OC_DISP_NORMAL, "X") == 0);       /* past the end */
    CHECK(oc_disp_text(&d, 4, 0, OC_DISP_NORMAL, "X") == 0);        /* past the last row */
    CHECK(oc_disp_text(&d, 255, 255, OC_DISP_NORMAL, "X") == 0);
    CHECK(oc_disp_text(&d, 0, 0, OC_DISP_ATTR_COUNT, "X") == -EINVAL);
    CHECK(oc_disp_text(&d, 0, 0, OC_DISP_NORMAL, nullptr) == -EINVAL);
    CHECK(oc_disp_text(&d, 0, 0, OC_DISP_NORMAL, "") == 0);
    row_is(&d, 0, "Hello     ");
    /* non-printables and non-ASCII bytes are shown as '?' */
    CHECK(oc_disp_text(&d, 2, 0, OC_DISP_NORMAL, "a\tb\x7f\xc3\xa9") == 6);
    row_is(&d, 2, "a?b???    ");
    char small[4];
    CHECK(oc_disp_row_text(&d, 0, small, sizeof small) == -EINVAL);
    CHECK(oc_disp_row_text(&d, 4, small, sizeof small) == -EINVAL);
}

static void test_line_and_clear(void)
{
    struct oc_disp d;
    struct mem_be m;
    setup(&d, &m, 8, 3);
    CHECK(oc_disp_text(&d, 1, 0, OC_DISP_NORMAL, "XXXXXXXX") == 8);
    CHECK(oc_disp_line(&d, 1, OC_DISP_INVERSE, "> Go") == 4);
    row_is(&d, 1, "> Go    ");
    for (unsigned c = 0; c < 8; c++)
        CHECK(d.attr[1][c] == OC_DISP_INVERSE);   /* full-width bar */
    CHECK(oc_disp_line(&d, 2, OC_DISP_NORMAL, "too long for row") == 8);
    row_is(&d, 2, "too long");
    CHECK(oc_disp_line(&d, 3, OC_DISP_NORMAL, "x") == 0);
    oc_disp_clear(&d);
    row_is(&d, 1, "        ");
    CHECK(d.attr[1][0] == OC_DISP_NORMAL);
}

static void test_wrap(void)
{
    struct oc_disp d;
    struct mem_be m;
    setup(&d, &m, 10, 6);
    bool tr = true;
    CHECK(oc_disp_wrap(&d, 1, 3, "Hold the reader steady", &tr) == 3);
    CHECK(!tr);
    row_is(&d, 1, "Hold the  ");
    row_is(&d, 2, "reader    ");
    row_is(&d, 3, "steady    ");
    /* forced break, long word split, unused region rows cleared */
    CHECK(oc_disp_text(&d, 4, 0, OC_DISP_NORMAL, "junkjunkju") == 10);
    CHECK(oc_disp_wrap(&d, 2, 3, "a\nABCDEFGHIJKL", &tr) == 3);
    CHECK(!tr);
    row_is(&d, 2, "a         ");
    row_is(&d, 3, "ABCDEFGHIJ");
    row_is(&d, 4, "KL        ");
    CHECK(oc_disp_wrap(&d, 2, 3, "ok", &tr) == 1);
    row_is(&d, 2, "ok        ");
    row_is(&d, 3, "          ");
    row_is(&d, 4, "          ");
    /* overflow: marked with '>' in the region's last cell */
    CHECK(oc_disp_wrap(&d, 0, 2, "one two three four five six", &tr) == 2);
    CHECK(tr);
    row_is(&d, 0, "one two   ");
    row_is(&d, 1, "three fou>");
    /* region clipped to the grid */
    CHECK(oc_disp_wrap(&d, 5, 4, "alpha beta gamma", &tr) == 1);
    CHECK(tr);
    row_is(&d, 5, "alpha bet>");
    CHECK(oc_disp_wrap(&d, 6, 1, "x", &tr) == 0);
    CHECK(oc_disp_wrap(&d, 0, 1, nullptr, &tr) == -EINVAL);
    CHECK(oc_disp_wrap(&d, 0, 1, "fine", nullptr) == 1);
}

static void test_change_driven_flush(void)
{
    struct oc_disp d;
    struct mem_be m;
    setup(&d, &m, 10, 4);
    CHECK(oc_disp_flush(&d) == 0);           /* initial full paint */
    CHECK(m.calls == 1 && m.last_rows == 0xFu && d.dirty == 0);
    CHECK(oc_disp_flush(&d) == 0);           /* clean: backend not called */
    CHECK(m.calls == 1);
    CHECK(oc_disp_text(&d, 2, 0, OC_DISP_NORMAL, "Hi") == 2);
    CHECK(d.dirty == 1u << 2);
    CHECK(oc_disp_flush(&d) == 0);
    CHECK(m.calls == 2 && m.last_rows == 1u << 2);
    /* rewriting identical content changes nothing */
    CHECK(oc_disp_text(&d, 2, 0, OC_DISP_NORMAL, "Hi") == 2);
    CHECK(oc_disp_line(&d, 3, OC_DISP_NORMAL, "") == 0);
    oc_disp_clear(&d);
    CHECK(d.dirty == 1u << 2);               /* only the row that held "Hi" */
    CHECK(oc_disp_flush(&d) == 0);
    CHECK(m.calls == 3 && m.last_rows == 1u << 2);
    /* an attribute-only change is a change */
    CHECK(oc_disp_text(&d, 1, 0, OC_DISP_INVERSE, " ") == 1);
    CHECK(d.dirty == 1u << 1);
    CHECK(d.flushes == 3);
}

static void test_failure_latch(void)
{
    struct oc_disp d;
    struct mem_be m;
    setup(&d, &m, 10, 4);
    m.fail_at = 2;
    m.fail_rc = -EIO;
    CHECK(oc_disp_flush(&d) == 0);
    CHECK(oc_disp_text(&d, 0, 0, OC_DISP_NORMAL, "x") == 1);
    CHECK(oc_disp_flush(&d) == -EIO);
    CHECK(d.failed && d.last_err == -EIO && m.calls == 2);
    CHECK(oc_disp_text(&d, 1, 0, OC_DISP_NORMAL, "y") == 1);   /* model still usable */
    CHECK(oc_disp_flush(&d) == -EIO);
    CHECK(oc_disp_flush(&d) == -EIO);
    CHECK(m.calls == 2);                                       /* backend never called again */
    /* a positive backend return is a failure, not success */
    setup(&d, &m, 10, 4);
    m.fail_at = 1;
    m.fail_rc = 7;
    CHECK(oc_disp_flush(&d) == -EIO);
    CHECK(d.failed && d.flushes == 0);
    /* re-init is the recovery path */
    m.fail_at = 0;
    struct oc_disp_backend be = {.ctx = &m, .flush = mem_flush};
    CHECK(oc_disp_init(&d, 10, 4, &be) == 0);
    CHECK(!d.failed && oc_disp_flush(&d) == 0);
}

static void test_text_backend(void)
{
    struct oc_disp d;
    char out[512] = {0};
    FILE *f = fmemopen(out, sizeof out, "w");
    CHECK(f != nullptr);
    if (f == nullptr)
        return;
    struct oc_disp_backend be = {.ctx = f, .flush = oc_disp_text_flush};
    CHECK(oc_disp_init(&d, 8, 3, &be) == 0);
    CHECK(oc_disp_line(&d, 0, OC_DISP_TITLE, "MENU") == 4);
    CHECK(oc_disp_line(&d, 1, OC_DISP_INVERSE, "> Start") == 7);
    CHECK(oc_disp_text(&d, 2, 0, OC_DISP_NORMAL, "  Manual") == 8);
    CHECK(oc_disp_flush(&d) == 0);
    CHECK(fclose(f) == 0);
    const char *want = "00|MENU    | TTTTTTTT\n"
                       "01|> Start | IIIIIIII\n"
                       "02|  Manual|\n";
    if (strcmp(out, want) != 0) {
        fprintf(stderr, "  text backend got:\n%s", out);
        failures++;
    }
    /* a stdio error is a display failure */
    char ro[8] = "x";
    FILE *bad = fmemopen(ro, sizeof ro, "r");
    CHECK(bad != nullptr);
    if (bad == nullptr)
        return;
    struct oc_disp_backend bbe = {.ctx = bad, .flush = oc_disp_text_flush};
    CHECK(oc_disp_init(&d, 8, 3, &bbe) == 0);
    CHECK(oc_disp_flush(&d) == -EIO);
    CHECK(d.failed);
    CHECK(fclose(bad) == 0);
}

int main(void)
{
    RUN(test_init_bounds);
    RUN(test_text_clip);
    RUN(test_line_and_clear);
    RUN(test_wrap);
    RUN(test_change_driven_flush);
    RUN(test_failure_latch);
    RUN(test_text_backend);
    if (failures != 0) {
        fprintf(stderr, "test_disp: %d failure(s) [host-only, memory backend]\n", failures);
        return 1;
    }
    fprintf(stderr, "test_disp: all passed [host-only, memory backend]\n");
    return 0;
}

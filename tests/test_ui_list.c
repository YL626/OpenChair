/* Tests for oc_ui_list (S8, include/oc_ui_list.h): wraparound, scrolling,
 * three-button Back item, four-button BACK, rendering, and a list built from
 * the shipped controller registry's code table (count taken from the
 * registry, not hardcoded). Host-only; no hardware. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_ctrl.h"
#include "oc_disp.h"
#include "oc_input.h"
#include "oc_ui_list.h"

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

static int nop_flush(void *ctx, const struct oc_disp *d, uint32_t rows)
{
    (void)ctx;
    (void)d;
    (void)rows;
    return 0;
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

static const char *const ITEMS[] = {"Alpha", "Beta", "Gamma", "Delta", "Epsilon"};

static const char *item_label(void *ctx, uint16_t i)
{
    (void)ctx;
    return i < sizeof ITEMS / sizeof ITEMS[0] ? ITEMS[i] : nullptr;
}

static void test_init(void)
{
    struct oc_ui_list l;
    CHECK(oc_ui_list_init(nullptr, 3, false, 4) == -EINVAL);
    CHECK(oc_ui_list_init(&l, 3, false, 0) == -EINVAL);
    CHECK(oc_ui_list_init(&l, 0, false, 4) == -EINVAL);
    CHECK(oc_ui_list_init(&l, UINT16_MAX, true, 4) == -EINVAL);
    CHECK(oc_ui_list_init(&l, 0, true, 4) == 0);          /* only "< Back" */
    uint16_t sel = 99;
    CHECK(oc_ui_list_key(&l, OC_BTN_ENTER, &sel) == OC_UI_BACK);
    CHECK(oc_ui_list_key(&l, OC_BTN_DOWN, &sel) == OC_UI_NONE && l.cursor == 0);
    CHECK(sel == 99);
}

static void test_wrap_four_button(void)
{
    struct oc_ui_list l;
    uint16_t sel = 0;
    CHECK(oc_ui_list_init(&l, 3, false, 4) == 0);
    CHECK(oc_ui_list_key(&l, OC_BTN_UP, &sel) == OC_UI_NONE && l.cursor == 2);   /* wrap up */
    CHECK(oc_ui_list_key(&l, OC_BTN_DOWN, &sel) == OC_UI_NONE && l.cursor == 0); /* wrap down */
    CHECK(oc_ui_list_key(&l, OC_BTN_DOWN, &sel) == OC_UI_NONE && l.cursor == 1);
    CHECK(oc_ui_list_key(&l, OC_BTN_ENTER, &sel) == OC_UI_SELECT && sel == 1);
    CHECK(oc_ui_list_key(&l, OC_BTN_BACK, &sel) == OC_UI_BACK);
    CHECK(oc_ui_list_key(&l, OC_BTN_COUNT, &sel) == OC_UI_NONE);
    CHECK(oc_ui_list_key(nullptr, OC_BTN_ENTER, &sel) == OC_UI_NONE);
    CHECK(oc_ui_list_key(&l, OC_BTN_ENTER, nullptr) == OC_UI_NONE);   /* no output slot: no action */
    CHECK(l.cursor == 1);
}

static void test_back_item_three_button(void)
{
    struct oc_ui_list l;
    uint16_t sel = 77;
    CHECK(oc_ui_list_init(&l, 3, true, 4) == 0);
    CHECK(oc_ui_list_key(&l, OC_BTN_UP, &sel) == OC_UI_NONE && l.cursor == 3);   /* Back item */
    CHECK(oc_ui_list_key(&l, OC_BTN_ENTER, &sel) == OC_UI_BACK);
    CHECK(sel == 77);                                                            /* not a selection */
    CHECK(oc_ui_list_key(&l, OC_BTN_DOWN, &sel) == OC_UI_NONE && l.cursor == 0);
    CHECK(oc_ui_list_key(&l, OC_BTN_ENTER, &sel) == OC_UI_SELECT && sel == 0);
    /* every caller item is reachable and the Back item is last */
    unsigned seen = 0;
    for (unsigned i = 0; i < 4; i++) {
        uint16_t s = UINT16_MAX;
        enum oc_ui_act a = oc_ui_list_key(&l, OC_BTN_ENTER, &s);
        if (a == OC_UI_SELECT)
            seen |= 1u << s;
        else
            CHECK(a == OC_UI_BACK && i == 3);
        (void)oc_ui_list_key(&l, OC_BTN_DOWN, &s);
    }
    CHECK(seen == 0x7u);
}

static void test_scroll_render(void)
{
    struct oc_disp d;
    struct oc_disp_backend be = {.ctx = nullptr, .flush = nop_flush};
    CHECK(oc_disp_init(&d, 12, 6, &be) == 0);
    struct oc_ui_list l;
    uint16_t sel;
    CHECK(oc_ui_list_init(&l, 5, true, 3) == 0);   /* 6 entries, 3 visible */
    CHECK(oc_ui_list_render(&l, &d, 1, item_label, nullptr) == 0);
    row_is(&d, 1, "> Alpha     ");
    row_is(&d, 2, "  Beta      ");
    row_is(&d, 3, "  Gamma    v");
    CHECK(d.attr[1][0] == OC_DISP_INVERSE && d.attr[1][11] == OC_DISP_INVERSE);
    CHECK(d.attr[2][0] == OC_DISP_NORMAL);
    for (int i = 0; i < 3; i++)
        (void)oc_ui_list_key(&l, OC_BTN_DOWN, &sel);
    CHECK(l.cursor == 3 && l.top == 1);
    CHECK(oc_ui_list_render(&l, &d, 1, item_label, nullptr) == 0);
    row_is(&d, 1, "  Beta     ^");
    row_is(&d, 2, "  Gamma     ");
    row_is(&d, 3, "> Delta    v");
    (void)oc_ui_list_key(&l, OC_BTN_DOWN, &sel);
    (void)oc_ui_list_key(&l, OC_BTN_DOWN, &sel);   /* Back item, last */
    CHECK(l.cursor == 5 && l.top == 3);
    CHECK(oc_ui_list_render(&l, &d, 1, item_label, nullptr) == 0);
    row_is(&d, 1, "  Delta    ^");
    row_is(&d, 2, "  Epsilon   ");
    row_is(&d, 3, "> < Back    ");
    (void)oc_ui_list_key(&l, OC_BTN_DOWN, &sel);   /* wrap to the top */
    CHECK(l.cursor == 0 && l.top == 0);
    (void)oc_ui_list_key(&l, OC_BTN_UP, &sel);     /* wrap to the bottom */
    CHECK(l.cursor == 5 && l.top == 3);
    /* short list: unused rows cleared; NULL label shown as '?' */
    CHECK(oc_ui_list_init(&l, 2, false, 3) == 0);
    CHECK(oc_disp_text(&d, 3, 0, OC_DISP_NORMAL, "stale") == 5);
    CHECK(oc_ui_list_render(&l, &d, 1, item_label, nullptr) == 0);
    row_is(&d, 3, "            ");
    CHECK(oc_ui_list_init(&l, 7, false, 3) == 0);
    for (int i = 0; i < 6; i++)
        (void)oc_ui_list_key(&l, OC_BTN_DOWN, &sel);
    CHECK(oc_ui_list_render(&l, &d, 1, item_label, nullptr) == 0);
    row_is(&d, 3, "> ?         ");
    CHECK(oc_ui_list_render(&l, &d, 1, nullptr, nullptr) == -EINVAL);
    CHECK(oc_ui_list_render(nullptr, &d, 1, item_label, nullptr) == -EINVAL);
}

/* A manual-lookup style list generated from the shipped registry: the item
 * count comes from the definition, labels from its code table. */
static const char *code_label(void *ctx, uint16_t i)
{
    static char buf[OC_DISP_MAX_COLS + 1];
    const struct oc_ctrl_def *def = ctx;
    if (i >= def->n_codes)
        return nullptr;
    snprintf(buf, sizeof buf, "[%s] %s", def->codes[i].code_id, def->codes[i].text);
    return buf;
}

static void test_registry_list(void)
{
    const struct oc_ctrl_def *def = oc_ctrl_find(OC_CTRL_ID_SHARK, 1);
    CHECK(def != nullptr);
    if (def == nullptr)
        return;
    CHECK(def->n_codes > 0 && def->n_codes < UINT16_MAX);
    struct oc_disp d;
    struct oc_disp_backend be = {.ctx = nullptr, .flush = nop_flush};
    CHECK(oc_disp_init(&d, OC_DISP_DEFAULT_COLS, OC_DISP_DEFAULT_ROWS, &be) == 0);
    struct oc_ui_list l;
    CHECK(oc_ui_list_init(&l, (uint16_t)def->n_codes, true, 8) == 0);
    uint16_t sel = UINT16_MAX;
    /* UP from the top wraps to Back, UP again reaches the last documented code */
    (void)oc_ui_list_key(&l, OC_BTN_UP, &sel);
    (void)oc_ui_list_key(&l, OC_BTN_UP, &sel);
    CHECK(oc_ui_list_key(&l, OC_BTN_ENTER, &sel) == OC_UI_SELECT);
    CHECK(sel == def->n_codes - 1);
    CHECK(oc_ui_list_render(&l, &d, 1, code_label, (void *)def) == 0);
    char want[OC_DISP_MAX_COLS + 1], row[OC_DISP_MAX_COLS + 1];
    snprintf(want, sizeof want, "> [%s] %s", def->codes[sel].code_id, def->codes[sel].text);
    CHECK(oc_disp_row_text(&d, 1 + (uint8_t)(l.cursor - l.top), row, sizeof row) == 0);
    CHECK(strncmp(row, want, strlen(want) < d.cols ? strlen(want) : d.cols) == 0);
    /* the label is documented text only; doc status stays visible to callers */
    CHECK(def->doc_status == OC_CTRL_DOC_PROPOSED || def->doc_status == OC_CTRL_DOC_DOCUMENTED);
}

int main(void)
{
    RUN(test_init);
    RUN(test_wrap_four_button);
    RUN(test_back_item_three_button);
    RUN(test_scroll_render);
    RUN(test_registry_list);
    if (failures != 0) {
        fprintf(stderr, "test_ui_list: %d failure(s) [host-only]\n", failures);
        return 1;
    }
    fprintf(stderr, "test_ui_list: all passed [host-only]\n");
    return 0;
}

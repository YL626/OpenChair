/* oc_ui_list: list cursor, wraparound and rendering (include/oc_ui_list.h). */

#include "oc_ui_list.h"

#include <errno.h>
#include <stdio.h>

#include "oc_input.h"

static uint16_t total(const struct oc_ui_list *l)
{
    return (uint16_t)(l->n_items + (l->back_item ? 1u : 0u));
}

int oc_ui_list_init(struct oc_ui_list *l, uint16_t n_items, bool back_item, uint8_t visible)
{
    const uint32_t t = (uint32_t)n_items + (back_item ? 1u : 0u);
    if (l == nullptr || visible == 0 || t == 0 || t > UINT16_MAX)
        return -EINVAL;
    *l = (struct oc_ui_list){.n_items = n_items, .back_item = back_item, .visible = visible};
    return 0;
}

/* Keeps the cursor inside [top, top + visible). */
static void follow(struct oc_ui_list *l)
{
    if (l->cursor < l->top)
        l->top = l->cursor;
    else if (l->cursor >= l->top + l->visible)
        l->top = (uint16_t)(l->cursor - l->visible + 1u);
}

enum oc_ui_act oc_ui_list_key(struct oc_ui_list *l, uint8_t btn, uint16_t *selected)
{
    if (l == nullptr || selected == nullptr)
        return OC_UI_NONE;
    const uint16_t t = total(l);
    switch (btn) {
    case OC_BTN_UP:
        l->cursor = (uint16_t)(l->cursor == 0 ? t - 1u : l->cursor - 1u);
        follow(l);
        return OC_UI_NONE;
    case OC_BTN_DOWN:
        l->cursor = (uint16_t)(l->cursor + 1u >= t ? 0u : l->cursor + 1u);
        follow(l);
        return OC_UI_NONE;
    case OC_BTN_ENTER:
        if (l->cursor >= l->n_items)
            return OC_UI_BACK;        /* the Back item */
        *selected = l->cursor;
        return OC_UI_SELECT;
    case OC_BTN_BACK:
        return OC_UI_BACK;
    default:
        return OC_UI_NONE;
    }
}

int oc_ui_list_render(const struct oc_ui_list *l, struct oc_disp *d, uint8_t row0,
                      oc_ui_label_fn label, void *ctx)
{
    if (l == nullptr || d == nullptr || label == nullptr)
        return -EINVAL;
    const uint16_t t = total(l);
    for (unsigned k = 0; k < l->visible; k++) {
        const unsigned row = row0 + k;
        if (row >= d->rows)
            break;
        const unsigned i = l->top + k;
        if (i >= t) {
            (void)oc_disp_line(d, (uint8_t)row, OC_DISP_NORMAL, "");
            continue;
        }
        const char *s = i < l->n_items ? label(ctx, (uint16_t)i) : OC_UI_BACK_LABEL;
        const bool cur = i == l->cursor;
        char buf[OC_DISP_MAX_COLS + 1];
        (void)snprintf(buf, sizeof buf, "%s%s", cur ? "> " : "  ", s != nullptr ? s : "?");
        const uint8_t attr = cur ? OC_DISP_INVERSE : OC_DISP_NORMAL;
        (void)oc_disp_line(d, (uint8_t)row, attr, buf);
        const bool above = k == 0 && l->top > 0;
        const bool below = k + 1u == l->visible && i + 1u < t;
        if ((above || below) && d->cols > 2)
            (void)oc_disp_text(d, (uint8_t)row, (uint8_t)(d->cols - 1u), attr, above ? "^" : "v");
    }
    return 0;
}

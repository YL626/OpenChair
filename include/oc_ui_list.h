#ifndef OC_UI_LIST_H
#define OC_UI_LIST_H

/* oc_ui_list: cursor, wraparound and scrolling for one selectable list on the
 * character display (S8, #36). It knows nothing about menus or controllers:
 * the caller gives an item count and a label callback (e.g. a controller's
 * code table from the registry), so no entry is hardcoded here.
 *
 * Three-button operation: with back_item set, a final "< Back" entry is
 * appended; ENTER on it returns OC_UI_BACK. A BACK button (four-button
 * operation) returns OC_UI_BACK from any position. Both may be used together.
 *
 * Keys: UP/DOWN move with wraparound; ENTER selects; BACK goes back. The
 * window scrolls to keep the cursor visible. Bounded: O(visible) render. */

#include <stdint.h>

#include "oc_disp.h"

enum oc_ui_act : uint8_t { OC_UI_NONE = 0, OC_UI_SELECT, OC_UI_BACK };

#define OC_UI_BACK_LABEL "< Back"

struct oc_ui_list {
    uint16_t n_items;   /* caller items, excluding the Back item */
    bool back_item;
    uint16_t cursor;    /* 0..total-1; == n_items means the Back item */
    uint16_t top;       /* first visible entry */
    uint8_t visible;    /* rows the list occupies */
};

/* 0, or -EINVAL for NULL, visible == 0, or n_items + back_item == 0 or > UINT16_MAX. */
int oc_ui_list_init(struct oc_ui_list *l, uint16_t n_items, bool back_item, uint8_t visible);

/* Applies one logical button (enum oc_btn). On OC_UI_SELECT *selected is the
 * item index (< n_items). */
enum oc_ui_act oc_ui_list_key(struct oc_ui_list *l, uint8_t btn, uint16_t *selected);

/* Item label for index i (< n_items); NULL is shown as "?". */
typedef const char *(*oc_ui_label_fn)(void *ctx, uint16_t i);

/* Draws the visible window at rows row0.. : the cursor row as "> label" in
 * OC_DISP_INVERSE across the full row, others as "  label"; unused rows are
 * cleared. '^' / 'v' in the last column mark more entries above / below.
 * -EINVAL for NULL arguments, else 0. */
int oc_ui_list_render(const struct oc_ui_list *l, struct oc_disp *d, uint8_t row0,
                      oc_ui_label_fn label, void *ctx);

#endif

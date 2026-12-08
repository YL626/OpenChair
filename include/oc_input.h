#ifndef OC_INPUT_H
#define OC_INPUT_H

/* oc_input: debounced logical button events (S8, #36).
 *
 * The caller feeds raw levels (pressed / released) with monotonic timestamps
 * from whatever source exists: a scripted simulation on the host, later a
 * GPIO backend (deferred until the PiTFT buttons and their GPIO lines,
 * polarity and bounce are verified on the hardware). Nothing here touches
 * GPIO or assumes electrical characteristics.
 *
 * Debounce: a level counts only after it has been stable for debounce_ns;
 * every change before that restarts the timer. A level is settled lazily, at
 * the next oc_input_level/oc_input_tick call whose time is past the deadline,
 * so the caller must tick (e.g. each hub loop pass) for a press to surface.
 * Buttons settling in the same call are queued in button order.
 *
 * One event per press: an event is queued only on a settled released->pressed
 * transition. Holding produces nothing more (no auto-repeat: lists are short
 * and wrap, and repeat on a handheld risks overshooting or double confirms).
 * The next event needs a settled release first.
 *
 * Unknown start: every button starts UNKNOWN. A button already held at init
 * (or at a hub restart) settles to pressed WITHOUT an event; it must be
 * released before it can produce one. A held ENTER can therefore never
 * confirm by itself.
 *
 * Time regression: a timestamp earlier than the last accepted one is rejected
 * (-ERANGE, counted) and changes nothing.
 *
 * Queue: OC_INPUT_QCAP events, FIFO. On overflow the NEW event is dropped and
 * counted (older presses keep their order; nothing is invented).
 *
 * Failure: oc_input_fault latches failed, DISCARDS queued events (a press
 * queued before a fault is not delivered afterwards) and rejects further
 * input. Recovery = a new oc_input_init, which restarts every button as
 * UNKNOWN.
 *
 * Buttons: UP, DOWN and ENTER are required; BACK is optional
 * (present_mask). Without BACK, menus provide a selectable Back item
 * (oc_ui_list). A level for an absent button is rejected with -ENODEV.
 *
 * Concurrency: single-threaded; owned by the hub loop. Bounded: O(buttons)
 * per call, fixed memory. */

#include <stdint.h>

enum oc_btn : uint8_t { OC_BTN_UP = 0, OC_BTN_DOWN, OC_BTN_BACK, OC_BTN_ENTER, OC_BTN_COUNT };

#define OC_BTN_BIT(b) (1u << (b))
#define OC_INPUT_MASK_3 (OC_BTN_BIT(OC_BTN_UP) | OC_BTN_BIT(OC_BTN_DOWN) | OC_BTN_BIT(OC_BTN_ENTER))
#define OC_INPUT_MASK_4 (OC_INPUT_MASK_3 | OC_BTN_BIT(OC_BTN_BACK))

#define OC_INPUT_QCAP 8u
#define OC_INPUT_DEBOUNCE_DEFAULT_NS 30000000ull   /* 30 ms [MEASURE] on the real switches */
#define OC_INPUT_DEBOUNCE_MAX_NS 1000000000ull

struct oc_input_cfg {
    uint64_t debounce_ns;   /* 1..OC_INPUT_DEBOUNCE_MAX_NS */
    uint8_t present_mask;   /* must include OC_INPUT_MASK_3; BACK optional */
};

enum oc_btn_level : uint8_t { OC_BTN_LVL_UNKNOWN = 0, OC_BTN_LVL_RELEASED, OC_BTN_LVL_PRESSED };

struct oc_input_btn {
    uint8_t stable;         /* enum oc_btn_level */
    uint8_t cand;           /* last raw level seen (UNKNOWN until the first) */
    uint64_t cand_since;
};

struct oc_input_stats {
    uint64_t events;            /* queued */
    uint64_t dropped;           /* lost to overflow or discarded by a fault */
    uint64_t bounces;           /* raw changes that reverted before settling */
    uint64_t held_at_start;     /* first settled level was pressed (no event) */
    uint64_t time_regressions;  /* rejected timestamps */
};

struct oc_input {
    struct oc_input_cfg cfg;
    struct oc_input_btn b[OC_BTN_COUNT];
    uint8_t q[OC_INPUT_QCAP];
    uint8_t q_head, q_len;
    bool have_time;
    uint64_t last_ns;
    bool failed;
    int last_err;
    struct oc_input_stats st;
};

void oc_input_cfg_default(struct oc_input_cfg *c, uint8_t present_mask);

/* 0, or -EINVAL for NULL or a bad config. */
int oc_input_init(struct oc_input *in, const struct oc_input_cfg *cfg);

/* Raw level of one button at now_ns. 0, -EINVAL (NULL, btn out of range),
 * -ENODEV (button not present), -ERANGE (time regression), or the latched
 * error after a fault. */
int oc_input_level(struct oc_input *in, uint8_t btn, bool pressed, uint64_t now_ns);

/* A discrete logical press from a source that has no switch bounce (S9.2:
 * the CLI keys). Queued like a settled press: same queue, overflow counting
 * and fault rules; no level state is touched. 0, -EINVAL (NULL, btn out of
 * range), -ENODEV (button not present), or the latched error after a fault. */
int oc_input_inject(struct oc_input *in, uint8_t btn);

/* Settles pending levels at now_ns without a new raw level. Same returns. */
int oc_input_tick(struct oc_input *in, uint64_t now_ns);

/* Nonblocking pop: true and *btn set if an event was queued. Never true after
 * a fault. */
bool oc_input_next(struct oc_input *in, uint8_t *btn);

bool oc_input_has_back(const struct oc_input *in);

/* Stage 2C: earliest time at which a pending raw level would settle (the
 * caller must tick then for the press to surface), or UINT64_MAX when nothing
 * is pending or after a fault. Read-only. */
uint64_t oc_input_settle_deadline(const struct oc_input *in);

/* Latches failure (err is a negative errno; anything else becomes -EIO) and
 * discards queued events. */
void oc_input_fault(struct oc_input *in, int err);

const char *oc_btn_name(uint8_t btn);   /* "?" if unknown */

#endif

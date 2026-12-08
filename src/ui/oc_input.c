/* oc_input: debounced logical button events (include/oc_input.h). */

#include "oc_input.h"

#include <errno.h>
#include <string.h>

void oc_input_cfg_default(struct oc_input_cfg *c, uint8_t present_mask)
{
    if (c == nullptr)
        return;
    c->debounce_ns = OC_INPUT_DEBOUNCE_DEFAULT_NS;
    c->present_mask = present_mask;
}

int oc_input_init(struct oc_input *in, const struct oc_input_cfg *cfg)
{
    if (in == nullptr || cfg == nullptr || cfg->debounce_ns == 0 ||
        cfg->debounce_ns > OC_INPUT_DEBOUNCE_MAX_NS ||
        (cfg->present_mask & OC_INPUT_MASK_3) != OC_INPUT_MASK_3 ||
        (cfg->present_mask & ~OC_INPUT_MASK_4) != 0)
        return -EINVAL;
    memset(in, 0, sizeof *in);   /* every button UNKNOWN, queue empty */
    in->cfg = *cfg;
    return 0;
}

static void enqueue(struct oc_input *in, uint8_t btn)
{
    if (in->q_len == OC_INPUT_QCAP) {
        in->st.dropped++;          /* drop the newest; older presses keep their order */
        return;
    }
    in->q[(in->q_head + in->q_len) % OC_INPUT_QCAP] = btn;
    in->q_len++;
    in->st.events++;
}

/* Settles every candidate that has been stable for debounce_ns at now. Buttons
 * settling in the same call queue in button order. */
static void settle(struct oc_input *in, uint64_t now)
{
    for (uint8_t i = 0; i < OC_BTN_COUNT; i++) {
        struct oc_input_btn *b = &in->b[i];
        if (b->cand == OC_BTN_LVL_UNKNOWN || b->cand == b->stable ||
            now - b->cand_since < in->cfg.debounce_ns)
            continue;
        const uint8_t prev = b->stable;
        b->stable = b->cand;
        if (b->stable != OC_BTN_LVL_PRESSED)
            continue;
        if (prev == OC_BTN_LVL_RELEASED)
            enqueue(in, i);
        else
            in->st.held_at_start++;   /* first settled level is pressed: never an event */
    }
}

/* Validates the call and its time; settles up to now. */
static int advance(struct oc_input *in, uint64_t now)
{
    if (in == nullptr)
        return -EINVAL;
    if (in->failed)
        return in->last_err;
    if (in->have_time && now < in->last_ns) {
        in->st.time_regressions++;
        return -ERANGE;
    }
    in->have_time = true;
    in->last_ns = now;
    settle(in, now);
    return 0;
}

int oc_input_level(struct oc_input *in, uint8_t btn, bool pressed, uint64_t now_ns)
{
    if (in == nullptr || btn >= OC_BTN_COUNT)
        return -EINVAL;
    if (in->failed)
        return in->last_err;
    if ((in->cfg.present_mask & OC_BTN_BIT(btn)) == 0)
        return -ENODEV;
    const int rc = advance(in, now_ns);
    if (rc != 0)
        return rc;
    struct oc_input_btn *b = &in->b[btn];
    const uint8_t lvl = pressed ? OC_BTN_LVL_PRESSED : OC_BTN_LVL_RELEASED;
    if (lvl != b->cand) {
        if (b->cand != OC_BTN_LVL_UNKNOWN && b->cand != b->stable)
            in->st.bounces++;          /* an unsettled change reverted or flipped */
        b->cand = lvl;
        b->cand_since = now_ns;
    }
    return 0;
}

int oc_input_inject(struct oc_input *in, uint8_t btn)
{
    if (in == nullptr || btn >= OC_BTN_COUNT)
        return -EINVAL;
    if (in->failed)
        return in->last_err;
    if ((in->cfg.present_mask & OC_BTN_BIT(btn)) == 0)
        return -ENODEV;
    enqueue(in, btn);
    return 0;
}

int oc_input_tick(struct oc_input *in, uint64_t now_ns)
{
    return advance(in, now_ns);
}

bool oc_input_next(struct oc_input *in, uint8_t *btn)
{
    if (in == nullptr || btn == nullptr || in->failed || in->q_len == 0)
        return false;
    *btn = in->q[in->q_head];
    in->q_head = (uint8_t)((in->q_head + 1u) % OC_INPUT_QCAP);
    in->q_len--;
    return true;
}

bool oc_input_has_back(const struct oc_input *in)
{
    return in != nullptr && (in->cfg.present_mask & OC_BTN_BIT(OC_BTN_BACK)) != 0;
}

uint64_t oc_input_settle_deadline(const struct oc_input *in)
{
    if (in == nullptr || in->failed)
        return UINT64_MAX;
    uint64_t dl = UINT64_MAX;
    for (uint8_t i = 0; i < OC_BTN_COUNT; i++) {
        const struct oc_input_btn *b = &in->b[i];
        if (b->cand == OC_BTN_LVL_UNKNOWN || b->cand == b->stable)
            continue;
        const uint64_t t = b->cand_since > UINT64_MAX - in->cfg.debounce_ns ? UINT64_MAX
                                                                             : b->cand_since + in->cfg.debounce_ns;
        if (t < dl)
            dl = t;
    }
    return dl;
}

void oc_input_fault(struct oc_input *in, int err)
{
    if (in == nullptr)
        return;
    in->failed = true;
    in->last_err = err < 0 ? err : -EIO;
    in->st.dropped += in->q_len;       /* a press queued before the fault is never delivered */
    in->q_len = 0;
    in->q_head = 0;
}

const char *oc_btn_name(uint8_t btn)
{
    static const char *const N[OC_BTN_COUNT] = {"UP", "DOWN", "BACK", "ENTER"};
    return btn < OC_BTN_COUNT ? N[btn] : "?";
}

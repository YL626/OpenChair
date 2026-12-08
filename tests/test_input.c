/* Tests for oc_input (S8, include/oc_input.h): debounce, held buttons, unknown
 * start, time regressions, overflow, faults, three/four-button masks. All raw
 * levels are scripted with caller timestamps (SIMULATED); nothing here
 * characterises the real PiTFT switches. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_input.h"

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

#define MS 1000000ull
#define DB (30 * MS)

static void mk(struct oc_input *in, uint8_t mask)
{
    struct oc_input_cfg c;
    oc_input_cfg_default(&c, mask);
    CHECK(c.debounce_ns == DB);
    CHECK(oc_input_init(in, &c) == 0);
}

/* Settled release at t (so the button is armed). */
static void arm(struct oc_input *in, uint8_t b, uint64_t t)
{
    CHECK(oc_input_level(in, b, false, t) == 0);
    CHECK(oc_input_tick(in, t + DB) == 0);
}

static unsigned drain(struct oc_input *in, uint8_t *out, unsigned cap)
{
    unsigned n = 0;
    uint8_t b;
    while (oc_input_next(in, &b))
        if (n < cap)
            out[n++] = b;
    return n;
}

static void test_cfg(void)
{
    struct oc_input in;
    struct oc_input_cfg c;
    oc_input_cfg_default(&c, OC_INPUT_MASK_4);
    CHECK(oc_input_init(nullptr, &c) == -EINVAL);
    CHECK(oc_input_init(&in, nullptr) == -EINVAL);
    c.debounce_ns = 0;
    CHECK(oc_input_init(&in, &c) == -EINVAL);
    c.debounce_ns = OC_INPUT_DEBOUNCE_MAX_NS + 1;
    CHECK(oc_input_init(&in, &c) == -EINVAL);
    oc_input_cfg_default(&c, OC_BTN_BIT(OC_BTN_UP) | OC_BTN_BIT(OC_BTN_ENTER));   /* DOWN missing */
    CHECK(oc_input_init(&in, &c) == -EINVAL);
    oc_input_cfg_default(&c, OC_INPUT_MASK_4 | 0x80u);                           /* unknown bit */
    CHECK(oc_input_init(&in, &c) == -EINVAL);
    mk(&in, OC_INPUT_MASK_3);
    CHECK(!oc_input_has_back(&in));
    mk(&in, OC_INPUT_MASK_4);
    CHECK(oc_input_has_back(&in));
    CHECK(oc_input_level(&in, OC_BTN_COUNT, true, 0) == -EINVAL);
    CHECK(oc_input_tick(nullptr, 0) == -EINVAL);
    CHECK(strcmp(oc_btn_name(OC_BTN_ENTER), "ENTER") == 0);
    CHECK(strcmp(oc_btn_name(OC_BTN_COUNT), "?") == 0);
}

static void test_clean_press(void)
{
    struct oc_input in;
    uint8_t ev[8];
    mk(&in, OC_INPUT_MASK_4);
    arm(&in, OC_BTN_DOWN, 0);
    CHECK(oc_input_level(&in, OC_BTN_DOWN, true, 100 * MS) == 0);
    CHECK(oc_input_tick(&in, 100 * MS + DB - 1) == 0);
    CHECK(drain(&in, ev, 8) == 0);                       /* not yet settled */
    CHECK(oc_input_tick(&in, 100 * MS + DB) == 0);
    CHECK(drain(&in, ev, 8) == 1 && ev[0] == OC_BTN_DOWN);
    CHECK(oc_input_level(&in, OC_BTN_DOWN, false, 200 * MS) == 0);
    CHECK(oc_input_tick(&in, 300 * MS) == 0);
    CHECK(drain(&in, ev, 8) == 0);                       /* release: no event */
    CHECK(in.st.events == 1);
}

static void test_bounce(void)
{
    struct oc_input in;
    uint8_t ev[8];
    mk(&in, OC_INPUT_MASK_4);
    arm(&in, OC_BTN_ENTER, 0);
    /* press with chatter inside the debounce window: one event */
    const uint64_t t0 = 100 * MS;
    const bool lv[] = {true, false, true, false, true, false, true};
    for (unsigned i = 0; i < sizeof lv / sizeof lv[0]; i++)
        CHECK(oc_input_level(&in, OC_BTN_ENTER, lv[i], t0 + i * 2 * MS) == 0);
    CHECK(oc_input_tick(&in, t0 + 12 * MS + DB - 1) == 0);
    CHECK(drain(&in, ev, 8) == 0);
    CHECK(oc_input_tick(&in, t0 + 12 * MS + DB) == 0);
    CHECK(drain(&in, ev, 8) == 1 && ev[0] == OC_BTN_ENTER);
    CHECK(in.st.bounces >= 3);
    /* release with chatter: no event, and the press is not re-fired */
    const uint64_t t1 = 300 * MS;
    const bool rv[] = {false, true, false, true, false};
    for (unsigned i = 0; i < sizeof rv / sizeof rv[0]; i++)
        CHECK(oc_input_level(&in, OC_BTN_ENTER, rv[i], t1 + i * 3 * MS) == 0);
    CHECK(oc_input_tick(&in, t1 + 500 * MS) == 0);
    CHECK(drain(&in, ev, 8) == 0);
    /* a glitch shorter than debounce while released: nothing */
    CHECK(oc_input_level(&in, OC_BTN_ENTER, true, 1000 * MS) == 0);
    CHECK(oc_input_level(&in, OC_BTN_ENTER, false, 1000 * MS + DB - 1) == 0);
    CHECK(oc_input_tick(&in, 2000 * MS) == 0);
    CHECK(drain(&in, ev, 8) == 0);
    CHECK(in.st.events == 1);
}

static void test_hold(void)
{
    struct oc_input in;
    uint8_t ev[8];
    mk(&in, OC_INPUT_MASK_4);
    arm(&in, OC_BTN_ENTER, 0);
    CHECK(oc_input_level(&in, OC_BTN_ENTER, true, 100 * MS) == 0);
    /* 10 s hold, re-reported pressed and ticked repeatedly: one event, no repeat */
    for (uint64_t t = 110 * MS; t <= 10100 * MS; t += 50 * MS) {
        CHECK(oc_input_level(&in, OC_BTN_ENTER, true, t) == 0);
        CHECK(oc_input_tick(&in, t + 1) == 0);
    }
    CHECK(drain(&in, ev, 8) == 1 && ev[0] == OC_BTN_ENTER);
    /* release then a second, distinct press: a second event */
    CHECK(oc_input_level(&in, OC_BTN_ENTER, false, 11000 * MS) == 0);
    CHECK(oc_input_level(&in, OC_BTN_ENTER, true, 11000 * MS + DB) == 0);   /* release settles here */
    CHECK(oc_input_tick(&in, 11000 * MS + 2 * DB) == 0);
    CHECK(drain(&in, ev, 8) == 1 && ev[0] == OC_BTN_ENTER);
}

static void test_held_at_start(void)
{
    struct oc_input in;
    uint8_t ev[8];
    mk(&in, OC_INPUT_MASK_4);
    /* ENTER already held when the input starts (or the hub restarts) */
    CHECK(oc_input_level(&in, OC_BTN_ENTER, true, 5 * MS) == 0);
    CHECK(oc_input_tick(&in, 5000 * MS) == 0);
    CHECK(drain(&in, ev, 8) == 0);
    CHECK(in.st.held_at_start == 1);
    /* only after a settled release does a new press count */
    CHECK(oc_input_level(&in, OC_BTN_ENTER, false, 6000 * MS) == 0);
    CHECK(oc_input_tick(&in, 6000 * MS + DB) == 0);
    CHECK(drain(&in, ev, 8) == 0);
    CHECK(oc_input_level(&in, OC_BTN_ENTER, true, 7000 * MS) == 0);
    CHECK(oc_input_tick(&in, 7000 * MS + DB) == 0);
    CHECK(drain(&in, ev, 8) == 1 && ev[0] == OC_BTN_ENTER);
    /* a press that starts before any release was seen, with no tick in between:
     * first settled level is pressed -> still no event */
    mk(&in, OC_INPUT_MASK_4);
    CHECK(oc_input_level(&in, OC_BTN_UP, false, 0) == 0);
    CHECK(oc_input_level(&in, OC_BTN_UP, true, DB - 1) == 0);   /* release never settled */
    CHECK(oc_input_tick(&in, 1000 * MS) == 0);
    CHECK(drain(&in, ev, 8) == 0);
}

static void test_time_regression(void)
{
    struct oc_input in;
    uint8_t ev[8];
    mk(&in, OC_INPUT_MASK_4);
    arm(&in, OC_BTN_ENTER, 1000 * MS);
    CHECK(oc_input_level(&in, OC_BTN_ENTER, true, 2000 * MS) == 0);
    /* a stale timestamp must not settle anything or change state */
    CHECK(oc_input_level(&in, OC_BTN_ENTER, false, 1500 * MS) == -ERANGE);
    CHECK(oc_input_tick(&in, 0) == -ERANGE);
    CHECK(in.st.time_regressions == 2);
    CHECK(drain(&in, ev, 8) == 0);
    /* an absurd early time cannot make "now - since" wrap into a settle */
    CHECK(oc_input_tick(&in, 2000 * MS + DB - 1) == 0);
    CHECK(drain(&in, ev, 8) == 0);
    CHECK(oc_input_tick(&in, 2000 * MS + DB) == 0);
    CHECK(drain(&in, ev, 8) == 1);
    /* equal timestamps are fine */
    CHECK(oc_input_tick(&in, 2000 * MS + DB) == 0);
}

static void test_overflow(void)
{
    struct oc_input in;
    uint8_t ev[16];
    mk(&in, OC_INPUT_MASK_4);
    arm(&in, OC_BTN_DOWN, 0);
    arm(&in, OC_BTN_ENTER, DB);
    uint64_t t = 1000 * MS;
    for (unsigned i = 0; i < OC_INPUT_QCAP; i++) {         /* fill with DOWN */
        CHECK(oc_input_level(&in, OC_BTN_DOWN, true, t) == 0);
        CHECK(oc_input_level(&in, OC_BTN_DOWN, false, t + DB) == 0);
        t += 2 * DB;
    }
    CHECK(oc_input_tick(&in, t) == 0);
    /* an ENTER arriving with the queue full is dropped, never delivered late */
    CHECK(oc_input_level(&in, OC_BTN_ENTER, true, t) == 0);
    CHECK(oc_input_tick(&in, t + DB) == 0);
    CHECK(in.st.dropped == 1 && in.st.events == OC_INPUT_QCAP);
    unsigned n = drain(&in, ev, 16);
    CHECK(n == OC_INPUT_QCAP);
    for (unsigned i = 0; i < n; i++)
        CHECK(ev[i] == OC_BTN_DOWN);
    /* the ENTER is still held: no event until it is released and pressed again */
    CHECK(oc_input_tick(&in, t + 5000 * MS) == 0);
    CHECK(drain(&in, ev, 16) == 0);
}

static void test_fault(void)
{
    struct oc_input in;
    uint8_t ev[8], b;
    mk(&in, OC_INPUT_MASK_4);
    arm(&in, OC_BTN_ENTER, 0);
    CHECK(oc_input_level(&in, OC_BTN_ENTER, true, 100 * MS) == 0);
    CHECK(oc_input_tick(&in, 100 * MS + DB) == 0);       /* ENTER queued ... */
    oc_input_fault(&in, -EIO);                           /* ... then the source fails */
    CHECK(!oc_input_next(&in, &b));                      /* queued ENTER is not delivered */
    CHECK(in.st.dropped == 1);
    CHECK(oc_input_level(&in, OC_BTN_ENTER, false, 200 * MS) == -EIO);
    CHECK(oc_input_tick(&in, 300 * MS) == -EIO);
    CHECK(!oc_input_next(&in, &b));
    /* a non-negative fault code becomes -EIO */
    mk(&in, OC_INPUT_MASK_4);
    oc_input_fault(&in, 5);
    CHECK(in.failed && in.last_err == -EIO);
    /* recovery by re-init: a button still held does not fire */
    mk(&in, OC_INPUT_MASK_4);
    CHECK(oc_input_level(&in, OC_BTN_ENTER, true, 400 * MS) == 0);
    CHECK(oc_input_tick(&in, 1000 * MS) == 0);
    CHECK(drain(&in, ev, 8) == 0);
}

static void test_three_button(void)
{
    struct oc_input in;
    uint8_t ev[8];
    mk(&in, OC_INPUT_MASK_3);
    CHECK(oc_input_level(&in, OC_BTN_BACK, true, 0) == -ENODEV);
    for (uint8_t b = OC_BTN_UP; b < OC_BTN_COUNT; b++)
        if (b != OC_BTN_BACK)
            CHECK(oc_input_level(&in, b, false, 0) == 0);
    CHECK(oc_input_tick(&in, DB) == 0);
    /* rapid distinct presses on different buttons, interleaved */
    CHECK(oc_input_level(&in, OC_BTN_UP, true, 100 * MS) == 0);
    CHECK(oc_input_level(&in, OC_BTN_DOWN, true, 110 * MS) == 0);
    CHECK(oc_input_level(&in, OC_BTN_UP, false, 140 * MS) == 0);    /* UP settles pressed first */
    CHECK(oc_input_level(&in, OC_BTN_ENTER, true, 180 * MS) == 0);  /* DOWN settles at 140 */
    CHECK(oc_input_level(&in, OC_BTN_UP, true, 180 * MS) == 0);     /* UP release settles at 170 */
    CHECK(oc_input_tick(&in, 300 * MS) == 0);
    CHECK(drain(&in, ev, 8) == 4);
    CHECK(ev[0] == OC_BTN_UP && ev[1] == OC_BTN_DOWN);
    CHECK((ev[2] == OC_BTN_UP && ev[3] == OC_BTN_ENTER) || (ev[2] == OC_BTN_ENTER && ev[3] == OC_BTN_UP));
}

/* The same script always produces the same events and counters. */
static void run_script(struct oc_input *in, uint8_t *ev, unsigned *n)
{
    mk(in, OC_INPUT_MASK_4);
    uint64_t t = 0;
    uint32_t x = 12345u;
    for (unsigned i = 0; i < 2000; i++) {
        x = x * 1103515245u + 12345u;
        t += (x >> 16) % (8 * MS);
        (void)oc_input_level(in, (uint8_t)((x >> 8) % OC_BTN_COUNT), ((x >> 4) & 1u) != 0, t);
        uint8_t b;
        while (oc_input_next(in, &b))
            if (*n < 512)
                ev[(*n)++] = b;
    }
}

static void test_deterministic(void)
{
    static struct oc_input a, b;
    static uint8_t ea[512], eb[512];
    unsigned na = 0, nb = 0;
    run_script(&a, ea, &na);
    run_script(&b, eb, &nb);
    CHECK(na == nb && memcmp(ea, eb, na) == 0);
    CHECK(memcmp(&a.st, &b.st, sizeof a.st) == 0);
    CHECK(a.st.events == na);
}

static void test_inject(void)
{
    struct oc_input in;
    uint8_t ev[16];
    mk(&in, OC_INPUT_MASK_3);
    CHECK(oc_input_inject(&in, OC_BTN_BACK) == -ENODEV);          /* absent in three-button mode */
    CHECK(oc_input_inject(&in, OC_BTN_COUNT) == -EINVAL);
    CHECK(oc_input_inject(nullptr, OC_BTN_UP) == -EINVAL);
    CHECK(oc_input_inject(&in, OC_BTN_UP) == 0 && oc_input_inject(&in, OC_BTN_ENTER) == 0);
    CHECK(drain(&in, ev, 16) == 2 && ev[0] == OC_BTN_UP && ev[1] == OC_BTN_ENTER);
    for (unsigned i = 0; i < OC_INPUT_QCAP + 3; i++)
        CHECK(oc_input_inject(&in, OC_BTN_DOWN) == 0);
    CHECK(in.st.dropped == 3 && drain(&in, ev, 16) == OC_INPUT_QCAP);   /* same overflow rule */
    CHECK(oc_input_inject(&in, OC_BTN_ENTER) == 0);
    oc_input_fault(&in, -EIO);
    CHECK(oc_input_inject(&in, OC_BTN_ENTER) == -EIO && drain(&in, ev, 16) == 0);
}

int main(void)
{
    RUN(test_cfg);
    RUN(test_clean_press);
    RUN(test_bounce);
    RUN(test_hold);
    RUN(test_held_at_start);
    RUN(test_time_regression);
    RUN(test_overflow);
    RUN(test_fault);
    RUN(test_three_button);
    RUN(test_deterministic);
    RUN(test_inject);
    if (failures != 0) {
        fprintf(stderr, "test_input: %d failure(s) [SIMULATED levels]\n", failures);
        return 1;
    }
    fprintf(stderr, "test_input: all passed [SIMULATED levels]\n");
    return 0;
}

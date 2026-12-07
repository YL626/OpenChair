/* optic_synth: deterministic SYNTHETIC optical sample generator for the S5
 * optical-analysis tests. Nothing here is a sensor measurement, a real LED
 * recording or a wheelchair controller pattern; the timings used by the tests
 * are arbitrary test values, not controller documentation.
 *
 * The LED is modelled as a list of illuminated intervals [on, off) in ns
 * relative to t0. Sample k is taken at t0 + k*period + jitter_k and its value
 * is: ambient(t) + (LED lit at t ? amp : 0) + noise_k (+ spike), clamped to
 * the int16 range minus one so that the generator never fakes ADC clipping.
 * The PRNG is a fixed 32-bit LCG, so a cfg always yields identical samples.
 * Tests mutate the rendered array (drop, duplicate, status, timestamps). */
#ifndef OPTIC_SYNTH_H
#define OPTIC_SYNTH_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "oc_sample.h"

#define SYN_MS 1000000ull
#define SYN_MAX_LED 256u

struct syn_led {
    uint64_t on_ns[SYN_MAX_LED], off_ns[SYN_MAX_LED];
    size_t n;
};

struct syn_cfg {
    uint64_t t0_ns;          /* absolute time of sample 0 (nonzero) */
    uint64_t period_ns;
    uint64_t jitter_ns;      /* uniform +/- jitter, must be < period/2 */
    uint32_t seq0;
    uint8_t origin;
    int32_t dark;            /* ambient level at t0 */
    int32_t amp;             /* LED contribution while lit */
    int32_t noise;           /* uniform +/- noise */
    int32_t ramp_per_s;      /* ambient slope, counts per second */
    uint64_t step_at_ns;     /* ambient step time (relative), 0 = none */
    int32_t step_amp;
    uint32_t spike_every;    /* every Nth sample gets +spike_amp, 0 = none */
    int32_t spike_amp;
    uint32_t seed;
};

static inline uint32_t syn_rand(uint32_t *s)
{
    *s = *s * 1664525u + 1013904223u;
    return *s >> 8;
}

/* Uniform integer in [-a, a]. */
static inline int32_t syn_sym(uint32_t *s, int32_t a)
{
    if (a <= 0)
        return 0;
    return (int32_t)(syn_rand(s) % (uint32_t)(2 * a + 1)) - a;
}

static inline void syn_led_clear(struct syn_led *l)
{
    l->n = 0;
}

static inline bool syn_led_add(struct syn_led *l, uint64_t on_ns, uint64_t off_ns)
{
    if (l->n >= SYN_MAX_LED || off_ns <= on_ns)
        return false;
    l->on_ns[l->n] = on_ns;
    l->off_ns[l->n] = off_ns;
    l->n++;
    return true;
}

/* count flashes: on for on_ns, then dark for off_ns, starting at start_ns.
 * Returns the time after the last dark interval. */
static inline uint64_t syn_led_train(struct syn_led *l, uint64_t start_ns,
                                     uint64_t on_ns, uint64_t off_ns,
                                     unsigned count)
{
    uint64_t t = start_ns;
    for (unsigned i = 0; i < count; i++) {
        (void)syn_led_add(l, t, t + on_ns);
        t += on_ns + off_ns;
    }
    return t;
}

static inline bool syn_lit(const struct syn_led *l, uint64_t rel_ns)
{
    for (size_t i = 0; i < l->n; i++)
        if (rel_ns >= l->on_ns[i] && rel_ns < l->off_ns[i])
            return true;
    return false;
}

/* Repeats a count-coded flash pattern ncycles times starting at start_ns,
 * which may be negative (phase offset): intervals ending at or before 0 are
 * dropped and one straddling 0 is clipped. Each cycle is followed by
 * cycle_gap. Returns the time after the last cycle gap. */
static inline int64_t syn_led_pattern(struct syn_led *l, int64_t start_ns,
                                      const uint8_t *groups, size_t ng,
                                      uint64_t on, uint64_t gap,
                                      uint64_t group_gap, uint64_t cycle_gap,
                                      unsigned ncycles)
{
    int64_t t = start_ns;
    for (unsigned c = 0; c < ncycles; c++) {
        for (size_t g = 0; g < ng; g++) {
            for (unsigned f = 0; f < groups[g]; f++) {
                int64_t a = t, b = t + (int64_t)on;
                if (b > 0)
                    (void)syn_led_add(l, (uint64_t)(a < 0 ? 0 : a), (uint64_t)b);
                t = b;
                if (f + 1u < groups[g])
                    t += (int64_t)gap;
            }
            if (g + 1 < ng)
                t += (int64_t)group_gap;
        }
        t += (int64_t)cycle_gap;
    }
    return t;
}

/* Renders samples covering [0, total_ns). Returns the count (<= cap). */
static inline size_t syn_render(const struct syn_cfg *c, const struct syn_led *l,
                                uint64_t total_ns, struct oc_sample *out,
                                size_t cap)
{
    uint32_t rng = c->seed;
    size_t n = 0;
    for (uint64_t k = 0; n < cap; k++) {
        uint64_t nominal = k * c->period_ns;
        if (nominal >= total_ns)
            break;
        int64_t j = syn_sym(&rng, (int32_t)c->jitter_ns);
        uint64_t rel = (uint64_t)((int64_t)nominal + j);
        if ((int64_t)nominal + j < 0)
            rel = 0;
        int64_t v = c->dark;
        v += (int64_t)c->ramp_per_s * (int64_t)rel / 1000000000;
        if (c->step_at_ns != 0 && rel >= c->step_at_ns)
            v += c->step_amp;
        if (syn_lit(l, rel))
            v += c->amp;
        v += syn_sym(&rng, c->noise);
        if (c->spike_every != 0 && k % c->spike_every == c->spike_every - 1)
            v += c->spike_amp;
        if (v > INT16_MAX - 1)
            v = INT16_MAX - 1;
        if (v < INT16_MIN + 1)
            v = INT16_MIN + 1;
        out[n] = (struct oc_sample){
            .t_mono_ns = c->t0_ns + rel,
            .seq = c->seq0 + (uint32_t)k,
            .source = OC_SOURCE_LIGHT,
            .origin = c->origin,
            .status = OC_ST_OK,
            .value = (int32_t)v,
            .aux = 0x4383u,
        };
        n++;
    }
    return n;
}

/* Default clean test signal: 20 ms period, dark 2000, amp 3000, no noise. */
static inline struct syn_cfg syn_cfg_clean(void)
{
    return (struct syn_cfg){
        .t0_ns = 1000000000ull,
        .period_ns = 20 * SYN_MS,
        .origin = OC_ORIGIN_SIMULATED,
        .dark = 2000,
        .amp = 3000,
        .seed = 12345u,
    };
}

#endif

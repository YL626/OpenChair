#ifndef OC_PULSE_H
#define OC_PULSE_H

/* oc_pulse: optical signal conditioning and pulse detection (S5.1, issue #33).
 *
 * STATUS: [REVIEW]. Host-tested with deterministic SYNTHETIC samples only.
 * Nothing here has been run on, tuned on or verified against real ALS-PT19 /
 * ADS1115 data or a real wheelchair LED. Every default marked [MEASURE] needs
 * hardware evidence (issue #11); [REVIEW] marks a policy choice.
 *
 * ---- What it does ----
 * Consumes LIGHT oc_samples one at a time, in arrival order, and reports
 * timestamped rising edges and complete illuminated pulses. It decides
 * nothing about flash groups, cycles or diagnostic meaning (S5.2 / later).
 *
 * Pure and deterministic: no I/O, no clock reads, no sleeping, no threads,
 * no allocation, no globals. Integer arithmetic only (Q8 fixed point), so the
 * same input always yields the same output. Single-threaded; the caller owns
 * the struct and must not share it across threads without its own locking.
 *
 * ---- Signal model and polarity ----
 * The Adafruit ALS-PT19 breakout's OUT voltage rises with light (phototransistor
 * emitter into a load resistor), read single-ended on ADS1115 A0. A LARGER code
 * therefore means BRIGHTER. This polarity follows the breakout's documented
 * circuit and is [MEASURE] until a light_probe capture confirms it. There is no
 * inversion option: if hardware shows the opposite, this module must change.
 *
 * ---- Pipeline per sample ----
 *  1. Input checks (-EINVAL, state untouched): NULL, oc_sample_validate()
 *     failure, source != LIGHT, key origin not LIVE/SIMULATED/REPLAYED, or
 *     key->origin != sample->origin.
 *  2. Stream identity: the key (session_id, instance, origin) is compared with
 *     the current one. A different key -> RESET: all stream state is cleared
 *     (statistics are cumulative and kept) and the sample starts a new stream. Instance identity is
 *     not in oc_sample; the caller supplies it from HELLO / the hub.
 *  3. Continuity. A BREAK is raised, BEFORE the sample is used, when:
 *       status SATURATED (ADC clip)          -> OC_PULSE_BRK_ADC_CLIP
 *       other non-OK status                  -> OC_PULSE_BRK_NON_OK
 *       OK and value >= optical_sat_counts   -> OC_PULSE_BRK_OPTICAL_SAT
 *       seq != previous seq + 1 (mod 2^32)   -> OC_PULSE_BRK_SEQ
 *       t_mono_ns <= previous                -> OC_PULSE_BRK_TS_ORDER
 *       t_mono_ns - previous > max_dt_ns     -> OC_PULSE_BRK_TS_GAP
 *     Timestamps: the light reader takes t_mono_ns AFTER the ADS1115 read
 *     returns, so a sample describes roughly the 8 ms conversion BEFORE its
 *     timestamp (PR #52 review). The lag is constant and cancels in
 *     durations; edge bounds do not include it or the timing jitter.
 *     The first three discard the sample; the last three keep it as the first
 *     sample of a new continuous segment (the break lies before it). "Previous"
 *     is the last sample of this stream of any status, so a run of non-OK
 *     samples is one break per sample, never a silent gap. The seq wrap
 *     UINT32_MAX -> 0 is normal.
 *     On a BREAK: the median filter is emptied, a pulse in progress is
 *     ABORTED (never closed with an invented falling edge), the level becomes
 *     UNKNOWN, and the envelope estimate is kept (resynchronisation, not a
 *     reset). A missing interval is never treated as dark or as lit.
 *  4. Median-of-3 filter (cfg.median3, [REVIEW]) over contiguous samples. Its
 *     output carries the middle sample's timestamp, so a clean step is
 *     reported at the correct sample (one sample of latency). It removes
 *     single-sample spikes AND single-sample pulses. With median3 off every
 *     usable sample is an output. Preliminary LIVE evidence (Kacper, PR #52
 *     review; REPLAYED Pi capture, no LED; IMPLEMENTATION_NOTES 36.6):
 *     VL6180X ranging adds one-sample excess light counts near a close
 *     target; replay with median3 off gave 72 one-sample false PULSEs, with
 *     it on 0. Keep it on; overlap of a long range with 2-3 light samples is
 *     an open hardware obligation (36.7).
 *  5. Warmup: the first warmup_samples outputs of a stream (not restarted by a
 *     BREAK) set lo = min, hi = max and noise = the mean absolute difference
 *     between successive contiguous outputs (insensitive to slow drift, only
 *     mildly raised by the few edges of a flash). No edges. Then NO_CONTRAST.
 *  6. Envelope (all on filtered output x; "jump" = x - previous contiguous
 *     output; jthr = max(min_contrast, snr_min * noise)):
 *     NO_CONTRAST (gate closed):
 *       jump >= jthr          -> an EXCURSION (flash-like onset) starts:
 *                                hi fast attack, then the gate is evaluated.
 *       inside an excursion   -> hi attack only; it ends when x falls back to
 *                                <= base + jthr/2, or after max_high_ns.
 *       otherwise             -> lo and noise follow x (slow ambient drift is
 *                                tracked; a ramp never opens the gate because
 *                                it has no jump), hi decays toward lo.
 *     ACTIVE (gate open):
 *       hi:   x > hi -> fast attack; HIGH and x < hi -> follow (hi_shift);
 *             not HIGH -> slow decay toward lo (decay_shift).
 *       lo, noise: follow x (lo_shift) only while not HIGH and x < ON.
 *     Contrast gate (opens only at an excursion onset, closes at any output):
 *       hi - lo >= min_contrast  AND  hi - lo >= snr_min * noise.
 *     noise is the mean |x - lo| estimate (Q8 exponential average).
 *  7. Hysteresis thresholds (ACTIVE only):
 *       on  = lo + (hi - lo) * on_pct  / 100
 *       off = lo + (hi - lo) * off_pct / 100
 *     LOW -> HIGH when x >= on; HIGH -> LOW when x <= off; from UNKNOWN only a
 *     classification (no edge). When the gate opens, the previous contiguous
 *     output (the one before the jump) is classified with the new thresholds,
 *     so the first flash after a long dark interval yields an observed RISE.
 *
 * ---- Edges and pulses ----
 * An edge is reported only between two consecutive outputs of one continuous
 * segment (no BREAK, RESET, warmup or contrast loss between them):
 *   RISE   previous output LOW, this one HIGH. t_rise = this output's time,
 *          t_rise_prev = the previous output's time.
 *   PULSE  previous output HIGH, this one LOW, AND the matching RISE was
 *          observed in the same segment. t_fall / t_fall_prev likewise.
 * Without outliers the transition lies in (t_prev, t]. A single outlier next
 * to an edge can move the median output by one sample in either direction,
 * so each edge also carries conservative bounds (t_early, t_late] spanning the
 * filter windows of both outputs (see struct oc_pulse_edge). Duration bounds
 * of both kinds are provided; later stages must refuse a timing class that is
 * ambiguous within the conservative uncertainty. A HIGH entered without an observed rise ends
 * without a PULSE (FALL_UNPAIRED). A HIGH lasting longer than max_high_ns is
 * STUCK_HIGH: the pulse is aborted and warmup restarts (re-learn the levels).
 *
 * ---- Known limitations (not detectable by this module) ----
 * - Ambient light changes are NOT reliably distinguishable from LED flashes.
 *   A brief ambient increase with LED-like timing and contrast is reported as
 *   a pulse. A persistent step becomes STUCK_HIGH; a step down while HIGH
 *   ends the "pulse" early. Shrouding and S5.2 timing/agreement rules reduce,
 *   but do not remove, this risk.
 * - Undersampling cannot always be detected. A flash or dark interval shorter
 *   than about one sample period (two with median3) can vanish entirely; the
 *   result then looks like a valid but different signal (missed flash, merged
 *   pulses, aliasing against the sample clock). Per-pulse sample counts are
 *   reported so S5.2 can reject pulses/intervals near the resolution limit,
 *   but a flash that left no sample cannot be counted or rejected here.
 * - Edge times are quantised to sample times, not interpolated.
 * - Ambient changes faster than about min_contrast per lo time constant
 *   (lo_shift outputs) can leave lo behind; a flash then may not be classified
 *   from a LOW level and is reported as FALL_UNPAIRED, not as a pulse. A step
 *   of at least jthr looks exactly like a flash onset. After a large ambient
 *   drop, hi stays high for up to ~2^decay_shift outputs and a weaker flash
 *   may stay below the ON threshold until it decays.
 * - Optical saturation is a fixed raw-code threshold; a sensor that saturates
 *   below it, or a PGA other than the default, needs a different threshold.
 *
 * Errors: 0 or a negative errno. */

#include <stdbool.h>
#include <stdint.h>

#include "oc_sample.h"

/* Stream identity. instance and session_id come from HELLO / the supervisor;
 * origin must equal every sample's origin. */
struct oc_optic_key {
    uint64_t session_id;
    uint32_t instance;
    uint8_t origin;            /* enum oc_origin: LIVE, SIMULATED, REPLAYED */
};

struct oc_pulse_cfg {
    uint64_t nominal_period_ns; /* expected sample period; 20 ms = current light
                                 * reader default [MEASURE]. Reference for
                                 * resolution checks; not enforced per sample */
    uint64_t max_dt_ns;         /* larger interval -> BREAK TS_GAP; 60 ms [REVIEW] */
    uint64_t max_high_ns;       /* longer HIGH -> STUCK_HIGH; 5 s [REVIEW] */
    uint32_t warmup_samples;    /* filtered outputs; 25 (0.5 s at 20 ms) [MEASURE] */
    int32_t min_contrast;       /* counts; 200 (25 mV at +/-4.096 V) [MEASURE] */
    int32_t optical_sat_counts; /* raw code; 24000 (3.0 V at +/-4.096 V) [MEASURE] */
    uint8_t snr_min;            /* contrast / noise; 6 [REVIEW] */
    uint8_t on_pct, off_pct;    /* thresholds in % of contrast; 60 / 40 [REVIEW] */
    uint8_t fast_shift;         /* hi attack; 1 [REVIEW] */
    uint8_t hi_shift;           /* hi follow while HIGH; 4 [REVIEW] */
    uint8_t lo_shift;           /* lo and noise; 5 (~32 samples) [REVIEW] */
    uint8_t decay_shift;        /* hi decay while not HIGH; 9 (~512 samples) [REVIEW] */
    bool median3;               /* true [REVIEW] */
};

enum oc_pulse_state {
    OC_PULSE_WARMUP = 1,
    OC_PULSE_NO_CONTRAST,
    OC_PULSE_ACTIVE            /* gate open; see level */
};

enum oc_pulse_level {
    OC_LVL_UNKNOWN = 0,
    OC_LVL_LOW,
    OC_LVL_HIGH
};

enum oc_pulse_break {
    OC_PULSE_BRK_NONE = 0,
    OC_PULSE_BRK_NON_OK,
    OC_PULSE_BRK_ADC_CLIP,
    OC_PULSE_BRK_OPTICAL_SAT,
    OC_PULSE_BRK_SEQ,
    OC_PULSE_BRK_TS_ORDER,
    OC_PULSE_BRK_TS_GAP,
    OC_PULSE_BRK_COUNT
};

/* oc_pulse_out.events bits. Several may be set by one sample. */
enum {
    OC_PEV_RESET = 1u << 0,        /* stream identity changed; state cleared */
    OC_PEV_BREAK = 1u << 1,        /* continuity lost; see brk */
    OC_PEV_READY = 1u << 2,        /* warmup finished */
    OC_PEV_CONTRAST_OK = 1u << 3,  /* gate opened */
    OC_PEV_CONTRAST_LOST = 1u << 4,
    OC_PEV_RISE = 1u << 5,         /* observed rising edge; see rise */
    OC_PEV_PULSE = 1u << 6,        /* complete observed pulse; see pulse */
    OC_PEV_FALL_UNPAIRED = 1u << 7,/* HIGH -> LOW without an observed rise */
    OC_PEV_ABORTED = 1u << 8,      /* an observed-rise pulse was discarded */
    OC_PEV_STUCK_HIGH = 1u << 9
};

/* Edge timing. Nominal: the transition lies in (t_prev_ns, t_ns] if no
 * filter window around the edge contains an outlier. Conservative: it lies in
 * (t_early_ns, t_late_ns] if every 3-sample median window holds at most one
 * outlier (with median3 off both pairs are equal). Later stages must use the
 * conservative pair when deciding a timing class near a boundary. */
struct oc_pulse_edge {
    uint64_t t_ns;        /* first output on the new side */
    uint64_t t_prev_ns;   /* last output on the old side */
    uint64_t t_early_ns;  /* oldest raw sample in the old-side output's window */
    uint64_t t_late_ns;   /* newest raw sample in the new-side output's window */
};

struct oc_pulse_info {
    struct oc_pulse_edge rise, fall;
    uint32_t n_high;      /* outputs classified HIGH, rise..fall_prev inclusive */
    int32_t peak;         /* max filtered value while HIGH */
};

/* Duration bounds of a complete pulse. Nominal (outlier-free) bounds: */
static inline uint64_t oc_pulse_dur_min_ns(const struct oc_pulse_info *p)
{
    return p->fall.t_prev_ns - p->rise.t_ns;
}
static inline uint64_t oc_pulse_dur_max_ns(const struct oc_pulse_info *p)
{
    return p->fall.t_ns - p->rise.t_prev_ns;
}
/* Conservative bounds (at most one outlier per median window); the lower
 * bound is clamped at 0. */
static inline uint64_t oc_pulse_dur_lo_ns(const struct oc_pulse_info *p)
{
    return p->fall.t_early_ns > p->rise.t_late_ns
               ? p->fall.t_early_ns - p->rise.t_late_ns : 0;
}
static inline uint64_t oc_pulse_dur_hi_ns(const struct oc_pulse_info *p)
{
    return p->fall.t_late_ns - p->rise.t_early_ns;
}

struct oc_pulse_out {
    uint32_t events;      /* OC_PEV_* */
    uint8_t brk;          /* enum oc_pulse_break when OC_PEV_BREAK */
    bool has_output;      /* the filter produced an output for this sample */
    uint64_t t_ns;        /* that output's timestamp (middle sample) */
    uint64_t t_w0_ns;     /* oldest raw sample time in that output's window */
    uint64_t t_w2_ns;     /* newest raw sample time in that output's window
                           * (w0 == t == w2 without median3) */
    int32_t value;        /* that output's filtered value */
    uint8_t state;        /* enum oc_pulse_state after this sample */
    uint8_t level;        /* enum oc_pulse_level after this sample */
    int32_t lo, hi;       /* envelope after this sample, counts (diagnostic) */
    struct oc_pulse_edge rise;   /* valid with OC_PEV_RISE */
    struct oc_pulse_info pulse;  /* valid with OC_PEV_PULSE */
};

struct oc_pulse_stats {
    uint64_t samples, outputs, resets, pulses, rises, unpaired, aborted, stuck;
    uint64_t breaks[OC_PULSE_BRK_COUNT];   /* index enum oc_pulse_break */
};

/* Internal state; fields are not part of the API. */
struct oc_pulse {
    struct oc_pulse_cfg cfg;
    struct oc_optic_key key;
    bool have_key;
    bool have_last;          /* last sample of this stream seen */
    uint32_t last_seq;
    uint64_t last_t;
    uint8_t nfilt;           /* contiguous samples in the median ring (<= 3) */
    uint64_t ft[3];
    int32_t fv[3];
    bool have_prev;          /* previous output contiguous with the next one */
    uint64_t prev_t;
    uint64_t prev_w0;        /* oldest raw time in the previous output's window */
    int32_t prev_x;
    uint8_t state, level;
    uint32_t warm_n;
    int32_t warm_min, warm_max;
    int64_t warm_sumdiff;    /* sum |x - prev| over contiguous warmup outputs */
    uint32_t warm_ndiff;
    int64_t lo_q, hi_q, noise_q;   /* Q8 */
    bool exc;                /* NO_CONTRAST: inside a flash-like excursion */
    int32_t exc_base;        /* output value just before the excursion */
    uint64_t exc_since;
    bool rise_seen;          /* current HIGH began with an observed RISE */
    uint64_t high_since;     /* time the current HIGH began (observed or not) */
    struct oc_pulse_edge rise;
    uint32_t n_high;
    int32_t peak;
    uint8_t last_brk;        /* break reason of the last sample (quality view) */
    int32_t last_x;          /* last filtered output (quality view) */
    struct oc_pulse_stats st;
};

/* Fills the [MEASURE]/[REVIEW] defaults documented above. */
void oc_pulse_cfg_default(struct oc_pulse_cfg *c);

/* 0 or -EINVAL. Rules: nominal_period_ns > 0; max_dt_ns > nominal_period_ns;
 * max_high_ns > max_dt_ns; warmup_samples in [3, 100000]; min_contrast > 0;
 * optical_sat_counts in [1, INT16_MAX]; snr_min >= 1;
 * 0 < off_pct < on_pct < 100; 1 <= fast_shift <= hi_shift <= 16;
 * 1 <= lo_shift <= 16; hi_shift <= decay_shift <= 16. */
int oc_pulse_cfg_check(const struct oc_pulse_cfg *c);

/* Copies cfg (NULL -> defaults). -EINVAL on NULL p or an invalid cfg; p is
 * then left unchanged. */
int oc_pulse_init(struct oc_pulse *p, const struct oc_pulse_cfg *cfg);

/* Processes one sample. On 0, *out describes it (zeroed first). On -EINVAL
 * (see input checks) neither *p nor *out is modified. */
int oc_pulse_push(struct oc_pulse *p, const struct oc_optic_key *key,
                  const struct oc_sample *s, struct oc_pulse_out *out);

const struct oc_pulse_stats *oc_pulse_stats(const struct oc_pulse *p);

/* ---- Signal-quality snapshot (issue #51) ----
 * A read-only view of values this module already computes, for later
 * fusion/UI lighting and signal-quality warnings. No extra algorithm runs.
 * These are MEASUREMENTS of the conditioned optical signal, not a diagnosis
 * of their cause: low contrast may mean a dim or absent LED, poor aim, a
 * missing shroud or strong ambient light; optical saturation may mean a
 * bright LED, ambient light or a gain problem. Mapping a flag to "too much
 * ambient light" needs measured evidence and is not done here.
 * All counts are raw ADC codes (see polarity above); thresholds are the
 * [MEASURE]/[REVIEW] cfg values. Before warmup completes, lo/hi/contrast/noise
 * are 0 and OC_PQ_WARMUP is set (after a STUCK_HIGH re-warmup they keep the
 * previous estimates while OC_PQ_WARMUP is set). While the gate is closed,
 * envelope_hi only rises at a flash-like excursion and otherwise decays, so
 * contrast then describes the last such excursion, not the ambient level. */
enum {
    OC_PQ_WARMUP = 1u << 0,        /* levels not yet learned for this stream */
    OC_PQ_CONTRAST_LOW = 1u << 1,  /* hi - lo < min_contrast */
    OC_PQ_SNR_LOW = 1u << 2,       /* hi - lo < snr_min * noise */
    OC_PQ_SATURATED = 1u << 3,     /* last sample was ADC clip or optical sat */
    OC_PQ_DISCONTINUOUS = 1u << 4, /* last sample raised any BREAK */
    OC_PQ_NO_STREAM = 1u << 5      /* no sample since init / reset */
};

struct oc_pulse_quality {
    uint32_t flags;          /* OC_PQ_* */
    uint8_t state, level;    /* enum oc_pulse_state / oc_pulse_level */
    uint8_t last_brk;        /* break reason of the last sample, or NONE */
    uint8_t origin;          /* stream origin (0 with OC_PQ_NO_STREAM) */
    uint64_t last_t_ns;      /* timestamp of the last sample seen */
    int32_t baseline;        /* lo: dark-level estimate */
    int32_t envelope_hi;     /* hi: illuminated-level estimate */
    int32_t contrast;        /* hi - lo */
    int32_t noise;           /* mean |x - lo| estimate in the dark */
    int32_t last_value;      /* last filtered output */
};

/* 0, or -EINVAL for NULL arguments. Allowed at any time; does not modify p. */
int oc_pulse_quality(const struct oc_pulse *p, struct oc_pulse_quality *q);

#endif

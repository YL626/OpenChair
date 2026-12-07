#ifndef OC_FLASH_H
#define OC_FLASH_H

/* oc_flash: flash-pattern recognition over oc_pulse output (S5.2, #33).
 *
 * STATUS: [REVIEW]. Host-tested with deterministic SYNTHETIC samples only.
 * Not run on, tuned on or verified against a real wheelchair controller LED.
 * It yields a CANDIDATE PATTERN (flash counts per group) or an explicit
 * rejection. It assigns no meaning: no controller, fault code or diagnosis
 * (controller lookup is #35; fusion with positioning is #34).
 *
 * Pure and deterministic like oc_pulse: no I/O, no clock reads, no sleeping,
 * no threads, no allocation. Time enters only through sample timestamps and
 * the caller's `now` arguments. Fixed-size state; memory is a compile-time
 * constant (sizeof(struct oc_flash)).
 *
 * ---- Supported pattern class [REVIEW, provisional] ----
 * COUNT-CODED FLASH GROUPS only: a cycle is 1..max_groups groups; a group is
 * 1..max_flashes flashes; the pattern is the vector of flash counts. Flashes
 * in a group are separated by a short dark gap, groups by a longer group gap,
 * cycles by a still longer cycle gap; the cycle repeats. Every flash must have
 * a duration inside one [on_min, on_max] band. Patterns that encode
 * information in flash LENGTH (long/short), colour or brightness are NOT
 * supported, and they CANNOT ALWAYS BE IDENTIFIED from sampled intensity
 * alone: they are rejected only when their distinguishing feature puts a
 * flash outside the band or a gap between classes. Long and short flashes
 * that both fit [on_min, on_max], colour changes at equal intensity, or
 * features shorter than the sampling resolution are counted as ordinary
 * flashes and yield a count pattern. Applying this module therefore requires
 * documentation confirming that the controller is count-coded, and a profile
 * from that documentation. The class itself awaits verified controller
 * documentation; no timing profile is built in.
 *
 * ---- Timing profile (caller-supplied, no defaults) ----
 *   on_min..on_max                 illuminated flash duration
 *   gap_min..gap_max               dark between flashes of a group
 *   group_gap_min..group_gap_max   dark between groups of a cycle
 *   cycle_gap_min..cycle_gap_max   dark between cycles
 * The bands must be ordered and disjoint (gap_max < group_gap_min,
 * group_gap_max < cycle_gap_min); the space between bands is an explicit
 * ambiguity zone.
 *
 * ---- Classification with uncertainty ----
 * Every duration is an interval built from oc_pulse's CONSERVATIVE edge
 * bounds (struct oc_pulse_edge): flash [dur_lo, dur_hi]; dark gap
 * [rise.t_early - fall.t_late, rise.t_late - fall.t_early]. A duration is put
 * in a class only if its WHOLE interval lies inside that class's band.
 * An interval that straddles a band edge, lies between bands, or is outside
 * every band is an anomaly; nothing is rounded into the nearest class.
 *
 * ---- Sampling resolution ----
 * cfg check: on_min and gap_min must each be >= min_samples * the pulse
 * cfg's nominal_period_ns. Runtime: every flash must contain >= min_samples
 * HIGH outputs and every dark gap >= min_samples LOW outputs, otherwise an
 * UNDERSAMPLED anomaly. This catches intervals near the resolution limit.
 * It CANNOT catch a flash or gap too short to leave any sample: such an
 * event vanishes, and if it vanishes in every cycle (phase lock between the
 * flash timing and the sample clock) the cycles agree on a WRONG count.
 * This aliasing limitation is pinned by a test and documented; it is why
 * real profiles need on_min/gap_min well above the sampling period.
 *
 * ---- Attempt lifecycle ----
 * oc_flash_begin() starts an attempt at caller time t_start_ns. Samples
 * timestamped before t_start_ns (also when delivered after begin) feed
 * oc_pulse only, preserving detector continuity and learned levels; they
 * never bind, reject or contribute a pulse, dark interval or boundary.
 * Darkness counts only from a fall observed in a sample at or after
 * t_start_ns, so dark that began before the attempt is never reused.
 * The first sample at or after t_start_ns BINDS the attempt to its key (session_id,
 * instance, origin); an oc_pulse RESET on that binding sample (a different
 * stream than before the attempt) is expected and ignored. Afterwards:
 *   a sample with a different key            -> REJECTED IDENTITY_CHANGED
 *   any oc_pulse BREAK                       -> REJECTED DISCONTINUITY
 * so an attempt never spans missing samples or two streams. Once the
 * verdict is CANDIDATE or REJECTED it is FROZEN: later pushes and ticks
 * leave the result unchanged (samples still feed oc_pulse so its continuity
 * and quality view stay current) until the next oc_flash_begin().
 *
 * Event precedence per sample (oc_pulse_out.events):
 *   0. a sample at or after t_start + capture_max_ns           -> timeout
 *      (it lies outside the capture window and is not evaluated)
 *   1. identity change (checked on the key, before oc_pulse)  -> reject
 *   2. BREAK                                                  -> reject
 *   3. STUCK_HIGH, CONTRAST_LOST, ABORTED                     -> anomaly
 *      (FALL_UNPAIRED is an anomaly inside a cycle)
 *   4. PULSE, only if none of 1-3 occurred on the same sample
 *   5. dark accounting, only on an output that is ACTIVE and LOW and only if
 *      none of 1-3 occurred.
 * A RESET, BREAK or invalidity can therefore never produce an accepted pulse
 * or darkness.
 *
 * ---- Recognition state machine ----
 *   SEEK     no observed cycle boundary yet. Pulses here belong to an
 *            unverified (possibly partial) cycle and are not counted.
 *   SYNCED   a boundary was observed: >= cycle_gap_min of continuously
 *            observed dark (see below). Waiting for the first flash.
 *   IN_CYCLE counting flashes/groups; each gap classified as above.
 * A boundary (and a cycle's end) is established only from continuously
 * observed valid dark: consecutive oc_pulse outputs that are ACTIVE and LOW,
 * counted from the latest possible end of the previous flash (fall.t_late)
 * to the window start of the latest LOW output, with >= min_samples outputs.
 * Dark seen while the contrast gate is closed does not count, and neither
 * missing samples (they reject the attempt) nor tick time ever establish
 * darkness. The FIRST cycle is therefore never complete unless a boundary was
 * observed before it, so an attempt usually needs about agree_cycles + 1
 * cycles.
 *   SEEK --boundary--> SYNCED --flash--> IN_CYCLE --boundary--> cycle
 *   complete --> compare --> SYNCED | CANDIDATE | REJECTED.
 * Any anomaly discards the cycle in progress and the current run of agreeing
 * cycles and returns to SEEK (a new boundary is required).
 *
 * Agreement: the first complete cycle of the attempt is the reference.
 * Every later complete cycle must equal it: agree_cycles CONSECUTIVE equal
 * cycles (default 2 [REVIEW]) -> CANDIDATE; any complete cycle that differs
 * from the reference (consecutive or not) -> REJECTED CONFLICT (final; no
 * majority or latest-wins). Two cycles are consecutive only if the dark
 * between them lies wholly inside [cycle_gap_min, cycle_gap_max]; a longer or
 * uncertain gap restarts the run (anomaly OVERLONG_CYCLE_GAP).
 *
 * Cycle-gap semantics. A cycle gap BETWEEN two cycles is closed by the
 * next rise and has a bounded interval; only such gaps are checked against
 * cycle_gap_max for agreement (consecutiveness) and recorded in
 * result.cycle_gap. The TERMINATING gap after a cycle (including the cycle
 * that completes a CANDIDATE) is open: it establishes the boundary once its
 * lower bound reaches cycle_gap_min, but its maximum cannot be known until
 * a later rise, which may never come within the attempt. A cycle is
 * therefore complete on the minimum alone; whether the LED then continued
 * or stopped is not part of the decision.
 *
 * Timeout: once a sample timestamp or a tick `now` reaches t_start +
 * capture_max_ns with no verdict -> REJECTED with the most specific reason:
 *   TIMEOUT_NO_SIGNAL     no complete flash was seen
 *   TIMEOUT_NO_BOUNDARY   flashes, but never an observed cycle boundary
 *   TIMEOUT_INCOMPLETE    boundary seen, no complete cycle
 *   TIMEOUT_NO_AGREEMENT  complete cycle(s), not enough consecutive agreement
 * last_anomaly and the anomaly counters say what went wrong.
 *
 * ---- Provenance and quality ----
 * The result carries the bound key (session_id, instance, origin). All
 * samples of an attempt share it, so a candidate's origin is that of every
 * contributing sample (LIVE, SIMULATED or REPLAYED). The oc_pulse quality
 * view (#51) is copied into the result when the verdict is reached and stays
 * available live through oc_flash_quality(). The snapshot describes the
 * LAST SAMPLE SEEN, not the sensor at the verdict: after a tick-driven
 * timeout it may be arbitrarily old and can look healthy although the
 * sensor has since stopped. quality_age_ns (t_verdict - last sample time,
 * UINT64_MAX if none) makes that explicit; consumers must check freshness
 * themselves and must not read the snapshot as current sensor health.
 *
 * Errors: 0 or a negative errno. */

#include <stdbool.h>
#include <stdint.h>

#include "oc_pulse.h"

#define OC_FLASH_MAX_GROUPS 8u
#define OC_FLASH_MAX_FLASHES 16u
#define OC_FLASH_MAX_AGREE 8u
#define OC_FLASH_CAPTURE_MAX_NS 120000000000ull          /* hard cap 120 s */
#define OC_FLASH_DEFAULT_CAPTURE_NS 60000000000ull       /* [REVIEW] */
#define OC_FLASH_DEFAULT_AGREE 2u                        /* [REVIEW] */
#define OC_FLASH_DEFAULT_MIN_SAMPLES 3u                  /* [REVIEW] */

/* Caller-supplied controller timing profile. No defaults exist. */
struct oc_flash_profile {
    uint64_t on_min_ns, on_max_ns;
    uint64_t gap_min_ns, gap_max_ns;
    uint64_t group_gap_min_ns, group_gap_max_ns;
    uint64_t cycle_gap_min_ns, cycle_gap_max_ns;
    uint8_t max_groups;    /* 1..OC_FLASH_MAX_GROUPS */
    uint8_t max_flashes;   /* per group, 1..OC_FLASH_MAX_FLASHES */
};

struct oc_flash_cfg {
    struct oc_pulse_cfg pulse;
    struct oc_flash_profile prof;
    uint64_t capture_max_ns;   /* 1 ns..OC_FLASH_CAPTURE_MAX_NS */
    uint8_t agree_cycles;      /* 2..OC_FLASH_MAX_AGREE */
    uint8_t min_samples;       /* per flash and per dark gap, >= 2 */
};

enum oc_flash_verdict {
    OC_FLASH_PENDING = 1,
    OC_FLASH_CANDIDATE,
    OC_FLASH_REJECTED
};

enum oc_flash_reason {
    OC_FR_NONE = 0,
    OC_FR_DISCONTINUITY,        /* oc_pulse BREAK; see result.brk */
    OC_FR_IDENTITY_CHANGED,     /* session, instance or origin changed */
    OC_FR_CONFLICT,             /* complete cycles disagree */
    OC_FR_TIMEOUT_NO_SIGNAL,
    OC_FR_TIMEOUT_NO_BOUNDARY,
    OC_FR_TIMEOUT_INCOMPLETE,
    OC_FR_TIMEOUT_NO_AGREEMENT
};

enum oc_flash_anomaly {
    OC_FA_NONE = 0,
    OC_FA_PULSE_RANGE,          /* flash interval wholly outside [on_min, on_max] */
    OC_FA_PULSE_AMBIGUOUS,      /* flash interval straddles a band edge */
    OC_FA_GAP_AMBIGUOUS,        /* dark interval not wholly inside one gap band */
    OC_FA_UNDERSAMPLED_ON,      /* < min_samples HIGH outputs */
    OC_FA_UNDERSAMPLED_DARK,    /* < min_samples LOW outputs */
    OC_FA_TOO_MANY_FLASHES,
    OC_FA_TOO_MANY_GROUPS,
    OC_FA_UNPAIRED,             /* fall without observed rise inside a cycle */
    OC_FA_STUCK_HIGH,
    OC_FA_CONTRAST_LOST,
    OC_FA_ABORTED,
    OC_FA_DARK_UNOBSERVED,      /* a gap without continuous observed dark */
    OC_FA_OVERLONG_CYCLE_GAP,   /* cycles not consecutive (gap > cycle_gap_max or uncertain) */
    OC_FA_COUNT
};

enum oc_flash_phase {
    OC_FP_SEEK = 1,
    OC_FP_SYNCED,
    OC_FP_IN_CYCLE
};

struct oc_flash_pattern {
    uint8_t n_groups;
    uint8_t groups[OC_FLASH_MAX_GROUPS];   /* flash count per group */
};

struct oc_flash_range {   /* observed conservative interval envelope */
    uint64_t lo, hi;      /* lo == UINT64_MAX: nothing observed */
};

struct oc_flash_result {
    uint8_t verdict;                  /* enum oc_flash_verdict */
    uint8_t reason;                   /* enum oc_flash_reason */
    uint8_t brk;                      /* enum oc_pulse_break for DISCONTINUITY */
    uint8_t last_anomaly;             /* enum oc_flash_anomaly */
    bool key_bound;
    struct oc_optic_key key;          /* bound stream identity and origin */
    struct oc_flash_pattern pattern;  /* CANDIDATE: agreed; otherwise reference */
    struct oc_flash_pattern conflict; /* CONFLICT: the disagreeing cycle */
    uint8_t cycles_agreed;            /* consecutive equal cycles at the verdict */
    uint32_t cycles_complete;
    uint32_t pulses_seen;             /* complete pulses since begin */
    uint32_t anomalies[OC_FA_COUNT];
    uint64_t t_start_ns, t_verdict_ns;
    uint64_t t_first_cycle_ns;        /* first rise of the agreeing run (CANDIDATE) */
    /* Timing evidence over counted flashes/gaps (conservative intervals). */
    struct oc_flash_range on, gap, group_gap, cycle_gap;
    struct oc_pulse_quality quality;  /* #51 snapshot at the verdict */
    uint64_t quality_age_ns;          /* t_verdict - quality.last_t_ns;
                                       * UINT64_MAX if no sample was ever seen */
};

/* Internal state; fields are not part of the API. */
struct oc_flash {
    struct oc_flash_cfg cfg;
    struct oc_pulse pulse;
    struct oc_flash_result res;
    uint8_t phase;
    /* darkness since the last flash */
    bool dark_valid;
    uint64_t dark_from;        /* latest possible start (fall.t_late) */
    uint64_t dark_from_early;  /* earliest possible start (fall.t_early) */
    uint32_t dark_n;           /* LOW outputs counted */
    /* cycle in progress */
    struct oc_flash_pattern cur;
    uint64_t cur_first_rise;
    bool have_ref;
    struct oc_flash_pattern ref;
    uint8_t run;               /* consecutive cycles equal to ref */
    uint64_t run_first_rise;
    bool synced_ever;          /* a boundary was observed in this attempt */
    bool boundary_after_cycle; /* the current boundary ended a complete cycle */
    bool cur_consecutive;      /* cur follows the previous cycle within band */
};

/* Pulse defaults, agree 2, min_samples 3, capture 60 s; profile all zero
 * (invalid until the caller fills it). */
void oc_flash_cfg_default(struct oc_flash_cfg *c);

/* 0 or -EINVAL: pulse cfg valid; profile bands non-zero, ordered and
 * disjoint as documented; on_max < pulse.max_high_ns; on_min and gap_min >=
 * min_samples * pulse.nominal_period_ns; group/flash limits in range;
 * agree_cycles in [2, OC_FLASH_MAX_AGREE]; min_samples >= 2;
 * capture_max_ns in [1, OC_FLASH_CAPTURE_MAX_NS]. */
int oc_flash_cfg_check(const struct oc_flash_cfg *c);

/* Validates cfg, initializes the pulse detector and begins an attempt at
 * t_start_ns. -EINVAL on NULL or invalid cfg (f unchanged). */
int oc_flash_init(struct oc_flash *f, const struct oc_flash_cfg *cfg,
                  uint64_t t_start_ns);

/* Begins a new attempt; keeps cfg and the pulse detector's stream state
 * (continuity and learned levels). -EINVAL on NULL. */
int oc_flash_begin(struct oc_flash *f, uint64_t t_start_ns);

/* Feeds one sample. -EINVAL (nothing changes) for the oc_pulse input checks;
 * otherwise 0, also when the attempt is (or becomes) terminal. */
int oc_flash_push(struct oc_flash *f, const struct oc_optic_key *key,
                  const struct oc_sample *s);

/* Applies the timeout at caller time now_ns. Never establishes darkness.
 * -EINVAL on NULL. */
int oc_flash_tick(struct oc_flash *f, uint64_t now_ns);

const struct oc_flash_result *oc_flash_result(const struct oc_flash *f);
uint8_t oc_flash_phase(const struct oc_flash *f);   /* 0 on NULL */

/* Live #51 signal-quality view of the underlying pulse detector. */
int oc_flash_quality(const struct oc_flash *f, struct oc_pulse_quality *q);

#endif

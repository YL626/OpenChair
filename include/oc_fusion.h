#ifndef OC_FUSION_H
#define OC_FUSION_H

/* oc_fusion: position-gated diagnostic capture (S6.1, issue #34).
 *
 * STATUS: [REVIEW]. Host-tested with deterministic SYNTHETIC samples only.
 * Nothing here has run on the Pi, on a real VL6180X placement or against a
 * real controller LED. Every threshold is a placeholder [MEASURE].
 *
 * Combines the two sensors so that a valid optical pattern alone is never
 * enough: oc_flash (S5) recognises a candidate count pattern from the LIGHT
 * stream, oc_position (#32, Kacper) judges placement from the DISTANCE
 * stream, and this module decides whether the distance evidence covers the
 * whole contributing optical interval. The result is a POSITION-VALIDATED
 * CANDIDATE PATTERN or an explicit rejection. It assigns no meaning: no
 * controller, code or diagnosis (that is S7, #35).
 *
 * Pure and deterministic: no I/O, no clock reads, no sleeping, no threads, no
 * allocation, fixed-size state. Time enters only through sample timestamps
 * (generation time, the reader's CLOCK_MONOTONIC) and the caller's `now_ns`
 * (processing time, the same clock). `now_ns` must never decrease between
 * calls. Inputs are the hub's own types (oc_hub_sample_info, oc_hub_event);
 * oc_hub itself is not called.
 *
 * ---- Per-sample checks (every state) ----
 * Applied in this order; a sample failing one is not pushed to the analyser:
 *   1. future timestamp (t > now)                       -> TIMESTAMP_INVALID
 *   2. stale backlog (now - t > max_arrival_age_ns)     -> STALE_BACKLOG
 *   3. identity (session, instance, generation, origin) differs from the
 *      source's current one                             -> IDENTITY_CHANGED
 * DISTANCE only, then:
 *   4. hub gap > 0, hub ts_backwards, or t < previous distance t
 *                                                       -> DISTANCE_DISCONTINUITY
 *   5. status OK with value outside 0..OC_FUSION_DIST_MM_MAX
 *                                                       -> DISTANCE_OUT_OF_DOMAIN
 *      (the VL6180X range result is one byte; this guard keeps out-of-domain
 *      values out of oc_position in EVERY state, without changing it)
 * Check 5 also runs on a sample that fails check 3 or 4 (a new identity or a
 * discontinuity, which otherwise restart the window WITH that sample): an
 * out-of-domain value is then counted in out_of_domain and not pushed, and
 * the window restarts at the next in-domain sample. The rejection reason of
 * an active capture keeps the order above (IDENTITY_CHANGED, then
 * DISTANCE_DISCONTINUITY, then DISTANCE_OUT_OF_DOMAIN). Samples refused by
 * checks 1-2 are not domain-checked. oc_position keeps its own -EDOM check
 * as a defence; fusion never relies on it.
 * Outside an active capture a failed DISTANCE check, an identity change, a
 * SOURCE_DOWN and a new instance reset the position window, so a window
 * never mixes identities or spans a discontinuity. During CAPTURING or
 * CLOSING any of them rejects the attempt with the reason shown. A rejected
 * LIGHT sample is not pushed either; oc_pulse then sees the seq gap at the
 * next sample and breaks, which is the intended effect.
 *
 * ---- Attempt state machine ----
 *   IDLE --begin--> ARMING --ready--> CAPTURING --candidate--> CLOSING
 *   CAPTURING/CLOSING --covered--> ACCEPTED
 *   any active state --> REJECTED (reason) | CANCELLED (cancel)
 * Terminal results (ACCEPTED, REJECTED, CANCELLED) are frozen until the next
 * oc_fusion_begin(). Samples keep feeding both analysers in every state, so
 * live readiness (oc_fusion_status) stays current while a frozen result is
 * displayed.
 *
 * ARMING. begin(now) sets t_request = now and empties the position window.
 * Distance samples timestamped before t_request (also when delivered later)
 * are discarded and counted, so a window that validates the attempt holds
 * only samples generated after the request. The attempt starts when, at a
 * call's `now`, all of these hold:
 *   - both sources are up (SOURCE_UP seen, no later SOURCE_DOWN);
 *   - both current identities share one session and have origin
 *     required_origin;
 *   - oc_position_eval(now) is STABLE (window_n samples, newest within
 *     pos.max_age_ns);
 *   - the newest LIGHT sample is OK, below the optical saturation threshold,
 *     and no older than optic_max_silence_ns. Optical contrast need NOT be
 *     established yet (a dim LED is oc_flash's problem, and its timeout says
 *     so).
 * Otherwise arm_timeout_ns after t_request -> REJECTED ARM_TIMEOUT.
 *
 * CAPTURING. At the transition (call time `now`):
 *   anchor   = the newest distance sample (it made the window STABLE; its
 *              t >= t_request by the rule above);
 *   t_optic  = max(now, newest processed LIGHT t + 1), and
 *              oc_flash_begin(t_optic).
 * Light samples processed before the transition never count, and late light
 * samples with t < t_optic only feed the pulse detector (oc_flash rule).
 * Every distance sample during CAPTURING and CLOSING must pass the checks
 * above and then:
 *   - spacing from the previous covering sample (first: the anchor)
 *     <= dist_max_gap_ns                                -> DISTANCE_COVERAGE_GAP
 *   - oc_position_eval(now) == STABLE                   -> POSITION (detail =
 *                                                          position state)
 *   - max - min of all covering values since the anchor
 *     <= capture_max_drift_mm                           -> POSITION_DRIFT
 *     (oc_position sees only its sliding window; a slow drift can pass every
 *     window and still move the sensor off the LED over a long capture)
 * An oc_flash REJECTED verdict -> REJECTED OPTICAL (detail = flash reason).
 * An oc_flash CANDIDATE at t_v (= its verdict time, a sample timestamp):
 *   if a covering distance sample with t >= t_v was already accepted
 *   (distance ahead of light) -> ACCEPTED at once; else -> CLOSING.
 *
 * CLOSING. The candidate waits for distance coverage to reach t_v. A covering
 * sample with t >= t_v -> ACCEPTED. Late distance samples with t < t_v are
 * still checked and can reject. The deadline is the distance-silence rule.
 *
 * Deadlines (checked at the start of EVERY call, sample and event included,
 * so they apply before any acceptance, not only in oc_fusion_tick):
 *   ARMING      now - t_request > arm_timeout_ns         -> ARM_TIMEOUT
 *   CAPTURING   now - newest LIGHT t > optic_max_silence_ns
 *                                                        -> OPTICAL_SILENT
 *               oc_flash_tick(now) times out             -> OPTICAL
 *   CAPTURING,  now - last covering distance t >
 *   CLOSING        dist_max_gap_ns + max_arrival_age_ns  -> DISTANCE_SILENT
 *     (after that no sample that could close the gap can still arrive: it
 *     would be later than dist_max_gap or a stale backlog)
 * All time arithmetic is subtraction after an ordering check; configured
 * durations are capped at OC_FUSION_MAX_DURATION_NS so sums cannot overflow.
 *
 * Events. SOURCE_DOWN of either source during CAPTURING or CLOSING -> LIGHT_LOST
 * or DISTANCE_LOST; SOURCE_UP during them -> the same reason (a restart can
 * never continue an attempt). Outside an attempt they update availability and
 * a distance DOWN/new instance resets the window.
 *
 * ---- What coverage means (limits) ----
 * Coverage is SAMPLED evidence: consecutive distance samples, contiguous in
 * seq, each STABLE and in range, no further apart than dist_max_gap_ns, from
 * an anchor at or before the optical start through a sample at or after the
 * optical verdict. It does NOT prove the sensor stayed in place between two
 * samples; movement shorter than the spacing can go unseen. dist_max_gap_ns
 * and the distance sampling period bound that blind interval [MEASURE].
 *
 * Reliance on the hub (verified in src/oc_hub.c for S6.1; see
 * docs/IMPLEMENTATION_NOTES.md section 14): per source, samples are
 * delivered in receive order, duplicates and regressions are never
 * delivered, a skipped seq is reported in `gap`, and every end of an ACTIVE
 * connection emits SOURCE_DOWN. The known end-of-stream losses DP-1/DP-2
 * drop only samples queued behind the LAST delivered one of a connection;
 * acceptance uses only delivered samples up to the closing one, so with these
 * properties such losses can cause a missed acceptance, not a false one. If
 * any of these hub properties changes, this argument must be re-checked.
 *
 * ---- Provenance ----
 * A capture starts only if both streams have origin required_origin, so an
 * ACCEPTED result's origin equals it. SIMULATED or REPLAYED results are
 * labelled as such and must never be shown as a LIVE wheelchair reading.
 *
 * Errors: 0 or a negative errno. -EINVAL (state unchanged) for NULL, an
 * invalid configuration, a sample that fails oc_sample_validate or whose
 * source/origin disagree with its info, an unknown source, or a `now` earlier
 * than the previous call's. */

#include <stdbool.h>
#include <stdint.h>

#include "oc_flash.h"
#include "oc_hub.h"
#include "oc_position.h"

#define OC_FUSION_DIST_MM_MAX 255                       /* VL6180X 8-bit range result */
#define OC_FUSION_MAX_DURATION_NS 600000000000ull       /* 10 min cap on any cfg duration */

enum oc_fusion_state : uint8_t {
    OC_FUS_IDLE = 1,
    OC_FUS_ARMING,
    OC_FUS_CAPTURING,
    OC_FUS_CLOSING,
    OC_FUS_ACCEPTED,
    OC_FUS_REJECTED,
    OC_FUS_CANCELLED
};

enum oc_fusion_reason : uint8_t {
    OC_FUR_NONE = 0,
    OC_FUR_CANCELLED,
    OC_FUR_ARM_TIMEOUT,
    OC_FUR_LIGHT_LOST,
    OC_FUR_DISTANCE_LOST,
    OC_FUR_POSITION,               /* detail: enum oc_position_state */
    OC_FUR_POSITION_DRIFT,
    OC_FUR_DISTANCE_DISCONTINUITY,
    OC_FUR_DISTANCE_OUT_OF_DOMAIN,
    OC_FUR_DISTANCE_COVERAGE_GAP,
    OC_FUR_DISTANCE_SILENT,
    OC_FUR_OPTICAL_SILENT,
    OC_FUR_OPTICAL,                /* detail: enum oc_flash_reason */
    OC_FUR_IDENTITY_CHANGED,       /* detail: source */
    OC_FUR_TIMESTAMP_INVALID,      /* detail: source */
    OC_FUR_STALE_BACKLOG,          /* detail: source */
    OC_FUR_COUNT
};

/* Not-ready bits of oc_fusion_status (zero = ready to start a capture). */
enum {
    OC_FNR_LIGHT_DOWN = 1u << 0,
    OC_FNR_DISTANCE_DOWN = 1u << 1,
    OC_FNR_LIGHT_STALE = 1u << 2,       /* no LIGHT sample within optic_max_silence */
    OC_FNR_LIGHT_INVALID = 1u << 3,     /* newest LIGHT sample non-OK, saturated or rejected */
    OC_FNR_POSITION = 1u << 4,          /* position verdict not STABLE */
    OC_FNR_PROVENANCE = 1u << 5,        /* a known origin differs from required_origin */
    OC_FNR_SESSION_MISMATCH = 1u << 6
};

struct oc_fusion_cfg {
    struct oc_flash_cfg flash;     /* caller-supplied timing profile; no defaults */
    struct oc_position_cfg pos;    /* #32 placeholders [MEASURE] */
    uint64_t arm_timeout_ns;       /* 10 s [REVIEW] */
    uint64_t max_arrival_age_ns;   /* now - t above this: stale backlog; 300 ms [MEASURE] */
    uint64_t dist_max_gap_ns;      /* covering-sample spacing; 400 ms [MEASURE]
                                    * (more than two 150 ms LIVE periods) */
    uint64_t optic_max_silence_ns; /* 200 ms [MEASURE] (10 x 20 ms light period) */
    int32_t capture_max_drift_mm;  /* 8 mm [MEASURE] */
    uint8_t required_origin;       /* default LIVE; SIMULATED/REPLAYED only for tests */
};

struct oc_fusion_key {
    bool valid;
    uint64_t session_id;
    uint32_t instance;
    uint32_t generation;
    uint8_t origin;
};

struct oc_fusion_result {
    uint8_t state;                 /* enum oc_fusion_state */
    uint8_t reason;                /* enum oc_fusion_reason */
    uint8_t detail;                /* see enum oc_fusion_reason */
    uint8_t origin;                /* both streams' origin when they agree, else MIXED;
                                    * NONE before a capture started */
    uint32_t attempt;              /* 1 for the first begin() */
    uint64_t t_request_ns;         /* begin() now */
    uint64_t t_capture_ns;         /* t_optic (0 if never CAPTURING) */
    uint64_t t_anchor_ns;          /* first covering distance sample */
    uint64_t t_candidate_ns;       /* oc_flash verdict time t_v (0 if none) */
    uint64_t t_close_ns;           /* covering sample that closed (ACCEPTED) */
    uint64_t t_decided_ns;         /* call `now` of the terminal transition */
    struct oc_fusion_key light, distance;   /* bound identities */
    uint32_t dist_covering;        /* covering samples incl. anchor */
    uint64_t dist_max_spacing_ns;  /* largest covering spacing */
    int32_t dist_min_mm, dist_max_mm;
    struct oc_position_verdict position;    /* last verdict evaluated in the attempt */
    struct oc_flash_result flash;  /* copy at the terminal transition */
};

struct oc_fusion_status {
    uint8_t state;                 /* current enum oc_fusion_state */
    uint32_t not_ready;            /* OC_FNR_* bits; 0 = ready */
    struct oc_position_verdict position;   /* live, at now */
    struct oc_pulse_quality optic;          /* live #51 view (measurements, not causes) */
    uint64_t optic_age_ns;         /* now - optic.last_t_ns; UINT64_MAX if none */
};

struct oc_fusion_stats {
    uint64_t light_samples, distance_samples;     /* accepted by on_sample */
    uint64_t pre_request_discarded;               /* distance t < t_request in ARMING */
    uint64_t future_ts, stale_backlog, out_of_domain, discontinuities, identity_changes;
    uint64_t window_resets;
    uint64_t attempts, accepted, cancelled;
    uint64_t rejected[OC_FUR_COUNT];
};

/* Internal state; fields are not part of the API. */
struct oc_fusion_src {
    bool up;
    struct oc_fusion_key key;
    bool have_last;
    uint64_t last_t;
    bool last_valid;               /* LIGHT: newest sample usable for readiness */
};

struct oc_fusion {
    struct oc_fusion_cfg cfg;
    struct oc_flash flash;
    struct oc_position pos;
    struct oc_fusion_src light, dist;
    uint8_t state;
    bool have_now;
    uint64_t last_now;
    uint64_t cov_last_t;           /* newest covering distance sample */
    int32_t dist_last_mm;          /* value of the newest pushed distance sample */
    struct oc_fusion_result res;
    struct oc_fusion_stats stats;
};

/* Flash defaults with an all-zero (invalid) profile, position defaults, the
 * durations above, required_origin LIVE. */
void oc_fusion_cfg_default(struct oc_fusion_cfg *c);

/* 0 or -EINVAL: oc_flash_cfg_check passes; pos valid (min_mm <= max_mm within
 * 0..OC_FUSION_DIST_MM_MAX, spread >= 0, window_n in range, max_age > 0);
 * every duration in 1..OC_FUSION_MAX_DURATION_NS; drift >= 0; required_origin
 * LIVE, SIMULATED or REPLAYED. */
int oc_fusion_cfg_check(const struct oc_fusion_cfg *c);

/* State IDLE, both sources down. -EINVAL (f unchanged) on NULL or bad cfg. */
int oc_fusion_init(struct oc_fusion *f, const struct oc_fusion_cfg *cfg);

/* IDLE or terminal -> ARMING. -EBUSY while ARMING, CAPTURING or CLOSING. */
int oc_fusion_begin(struct oc_fusion *f, uint64_t now_ns);

/* ARMING, CAPTURING or CLOSING -> CANCELLED. -EALREADY otherwise. */
int oc_fusion_cancel(struct oc_fusion *f, uint64_t now_ns);

int oc_fusion_on_sample(struct oc_fusion *f, const struct oc_hub_sample_info *i,
                        uint64_t now_ns);
int oc_fusion_on_event(struct oc_fusion *f, const struct oc_hub_event *e,
                       uint64_t now_ns);
int oc_fusion_tick(struct oc_fusion *f, uint64_t now_ns);

/* Current (or frozen terminal) result; NULL on NULL. */
const struct oc_fusion_result *oc_fusion_result(const struct oc_fusion *f);
const struct oc_fusion_stats *oc_fusion_stats(const struct oc_fusion *f);

/* Live readiness and quality at now_ns, independent of a frozen result.
 * Does not change f. -EINVAL on NULL. */
int oc_fusion_status(const struct oc_fusion *f, uint64_t now_ns,
                     struct oc_fusion_status *out);

const char *oc_fusion_state_name(uint8_t state);    /* "?" if unknown */
const char *oc_fusion_reason_name(uint8_t reason);  /* "?" if unknown */

#endif

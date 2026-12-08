#ifndef OC_DSESS_H
#define OC_DSESS_H

/* oc_dsess: in-hub diagnostic capture lifecycle (S7.2, #35).
 *
 * The single place that turns a controller definition into a capture and a
 * capture into a diagnostic result. It OWNS the oc_fusion, built with the
 * definition's own timing profile, so the profile used to capture and the
 * table used for lookup are the same (id, table_rev) by construction; each
 * attempt additionally records the profile digest at begin, and
 * oc_diag_from_fusion re-checks it.
 *
 * Allowed sessions (oc_dsess_init, else -EPERM):
 *   - the definition must pass oc_ctrl_check and have a capture profile
 *     (timing not NONE);
 *   - a SYNTHETIC definition only with SIMULATED input;
 *   - LIVE input only with a DOCUMENTED definition whose timing is VALIDATED
 *     AND validated device calibration. No registry entry qualifies today,
 *     so LIVE automatic diagnosis stays disabled.
 *
 * Lifecycle: begin (IDLE or after a result) -> fusion attempt N; the hub
 * feeds samples/events/ticks to oc_dsess_fusion(); poll returns the result
 * exactly once per terminal attempt; cancel ends the attempt (a CANCELLED
 * result follows). Repeated attempts are allowed. Manual entry bypasses the
 * sensors entirely and is labelled MANUAL. Pure: no I/O, clock or allocation. */

#include <stdbool.h>
#include <stdint.h>

#include "oc_diag.h"
#include "oc_fusion.h"

struct oc_dsess_cfg {
    const struct oc_ctrl_def *def;
    struct oc_fusion_cfg fusion;     /* flash.prof and required_origin are set by init */
    struct oc_diag_cfg diag;         /* diag.pulse must equal fusion.flash.pulse (init sets it) */
    uint8_t input_origin;            /* the hub's input mode: LIVE / SIMULATED / REPLAYED */
    bool calibration_validated;      /* device thresholds validated on hardware; false today */
    uint64_t session_id;
    uint32_t hub_instance;
};

struct oc_dsess {
    struct oc_dsess_cfg cfg;
    struct oc_fusion fus;
    struct oc_diag_capture_ctx ctx;  /* of the current attempt */
    uint32_t bound_attempt;          /* fusion attempt the ctx belongs to; 0 = none */
    bool reported;                   /* result of bound_attempt already returned */
};

/* 0, -EINVAL (NULL / invalid definition or configuration), -EPERM (session
 * not allowed, see above). s untouched on error. */
int oc_dsess_init(struct oc_dsess *s, const struct oc_dsess_cfg *cfg);

struct oc_fusion *oc_dsess_fusion(struct oc_dsess *s);

/* Starts an attempt and binds it to the definition. -EBUSY while one is active. */
int oc_dsess_begin(struct oc_dsess *s, uint64_t now_ns);

/* -EALREADY if no attempt is active. */
int oc_dsess_cancel(struct oc_dsess *s, uint64_t now_ns);

/* 1 and *out when the bound attempt has become terminal and was not yet
 * reported; 0 otherwise; -EINVAL for NULL. */
int oc_dsess_poll(struct oc_dsess *s, struct oc_diag_result *out);

/* Manual entry against the session's definition (no sensor data).
 * Convenience only: manual lookup does NOT depend on a capture session.
 * oc_diag_manual(def, code_id, now, out) works on any valid definition with
 * no session at all, including definitions a session refuses (e.g. SHARK,
 * which has no capture profile). The UI (S9) must use oc_diag_manual
 * directly so manual entry stays available when automatic capture is not. */
int oc_dsess_manual(struct oc_dsess *s, const char *code_id, uint64_t now_ns,
                    struct oc_diag_result *out);

#endif

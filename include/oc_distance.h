#ifndef OC_DISTANCE_H
#define OC_DISTANCE_H

/* oc_distance: adapts VL6180X ranges to the shared oc_sample contract
 * (source DISTANCE). Raw millimetres only; no placement or stability
 * decisions (those belong to the hub's analysis).
 *
 * One call to oc_distance_sample is one sample attempt and always consumes
 * one seq (0, 1, 2, ... wrapping at 2^32), whether it succeeds or fails.
 * t_mono_ns is CLOCK_MONOTONIC read AFTER the attempt returned. origin is
 * copied from the bus at init, which is the only trusted source.
 *
 * Status mapping (same errno table as oc_light, so the hub reads both
 * sensors' failures the same way):
 *   range valid (error code 0)            -> OC_ST_OK, value = mm (0..255)
 *   device-flagged range error (1..15)    -> OC_ST_RANGE_ERR
 *   -ENXIO, -EREMOTEIO (NACK)             -> OC_ST_NACK
 *   -ETIMEDOUT (not ready / no result)    -> OC_ST_TIMEOUT
 *   any other failure, incl. -EPROTO      -> OC_ST_IO_ERR
 * Every non-OK sample has value 0. aux is the raw RESULT__RANGE_STATUS byte
 * when the device produced one (error code in bits 7:4), otherwise 0. The
 * original negative errno is returned through io_errno.
 *
 * Recovery: the device is set up (oc_vl6180x_setup) on the first attempt,
 * and again on the attempt after
 *   - any failed attempt (bus error, timeout, failed setup), so a sensor
 *     that was unplugged and re-plugged is brought back without a restart;
 *   - a range carrying a system error code (1-5): the chip reported a fault
 *     of its own;
 *   - a silent reset: every attempt on a set-up device first reads
 *     SYSTEM__FRESH_OUT_OF_RESET (one extra bus read). A brownout, or an
 *     unplug and replug between two attempts, resets the chip without any
 *     failed transfer; without this check it would keep ranging without
 *     ST's mandatory settings.
 * Setup is part of the sample attempt it runs in (and of its timestamp).
 *
 * Stats: counters for logs and heartbeats (oc_distance_get_stats); they
 * never wrap silently in practice (u32 at <= 20 attempts/s is > 6 years).
 *
 * Ownership: struct oc_distance owns no resources (see oc_vl6180x.h). */

#include <stdint.h>

#include "oc_sample.h"
#include "oc_vl6180x.h"

struct oc_distance_stats {
    uint32_t attempts;          /* sample attempts (== samples produced + clock failures) */
    uint32_t setups;            /* setup runs, successful or not */
    uint32_t setup_failures;
    uint32_t silent_resets;     /* fresh-out-of-reset seen on a set-up device */
    uint32_t system_errors;     /* ranges with error code 1-5 */
    uint32_t io_failures;       /* attempts that ended in a bus error or timeout */
    uint32_t range_errors[16];  /* completed ranges by error code (index 0 = valid) */
};

struct oc_distance {
    struct oc_vl6180x dev;
    uint32_t seq;      /* seq of the next sample */
    uint8_t origin;    /* copied from the bus at init */
    bool set_up;       /* false until a setup succeeds, and after any failure,
                          system error or detected reset */
    struct oc_distance_stats stats;
};

/* -EINVAL for NULL/invalid arguments (see oc_vl6180x_init). No hardware access. */
int oc_distance_init(struct oc_distance *dist, const struct oc_i2c_bus *bus,
                     const struct oc_clock *clk, const struct oc_vl6180x_cfg *cfg);

/* Errno-to-status table above for a failed attempt (err < 0). */
uint8_t oc_distance_status_for_errno(int err);

/* Performs one attempt and fills *out. Returns 0 even when the attempt failed
 * (the failure is in out->status); *io_errno (may be NULL) gets the original
 * negative errno, or 0. Returns a negative errno and leaves *out untouched
 * only if the clock itself failed, because a sample without a timestamp must
 * not be fabricated; seq is still consumed. */
int oc_distance_sample(struct oc_distance *dist, struct oc_sample *out, int *io_errno);

/* Copies the counters. -EINVAL for NULL. */
int oc_distance_get_stats(const struct oc_distance *dist, struct oc_distance_stats *out);

/* ---- Hardware health of one distance sample -------------------------------
 *
 * Separates "the VL6180X or its bus is faulty" from "the device works, but the
 * scene gave no usable range" (nothing in front of it, too far, too close, too
 * much ambient light). The status alone cannot tell them apart: both arrive
 * as non-OK samples. Decided in the PR #50 review (R2, IMPLEMENTATION_NOTES
 * section 9o): normal absence of a target is not a hardware failure.
 *
 *   status      code (aux bits 7:4)                     health
 *   OK          0                                       MEASURED
 *   RANGE_ERR   6-8, 11-15 (scene: ECE_FAIL,            NO_RANGE
 *               NO_CONVERGE, RANGE_IGNORE, SNR,
 *               RAW_UFLOW/OFLOW, RANGE_UFLOW/OFLOW)
 *   RANGE_ERR   1-5 (chip system errors)                FAULT
 *   RANGE_ERR   9, 10 (unused in the datasheet, so the  FAULT
 *               chip is outside its specification)
 *   NACK, TIMEOUT, IO_ERR                               FAULT
 * Bits 3:0 of aux (ready flags) are ignored.
 *
 * Per sample: no memory and no debounce (Kacper, 2026-12-06). One NACK is one
 * FAULT sample. oc_distance_sample already sets the device up again on the
 * next attempt, so a transient glitch shows as FAULT followed by MEASURED or
 * NO_RANGE. A consecutive-fault rule, if the soak ever shows a need for one,
 * belongs to the consumer.
 *
 * Health is not readiness. NO_RANGE is a working sensor that cannot validate
 * placement; whether a capture may proceed is oc_position's and fusion's
 * decision, and the hub's DISTANCE_VALID bit keeps its "fresh OK measurement"
 * meaning.
 *
 * Evidence: with nothing in front of it, the real VL6180X reported NO_CONVERGE
 * (code 7) on every attempt (evidence/m3/pi-2026-12-03, docs/vl6180x.md
 * section 3). The FAULT rows have been exercised only against the simulated
 * device (tests/fake_vl6180x.h), never on hardware.
 *
 * Pure: no I/O, no state. Safe to call on samples received over IPC or read
 * back from storage, because it uses only fields that cross the wire. */
enum oc_distance_health : uint8_t {
    OC_DIST_HEALTH_MEASURED = 1,   /* device works and gave a range */
    OC_DIST_HEALTH_NO_RANGE = 2,   /* device works; the scene gave no usable range */
    OC_DIST_HEALTH_FAULT = 3,      /* device or bus fault */
};

/* Classifies *s into *out (enum oc_distance_health) and returns 0.
 * Returns -EINVAL and leaves *out untouched when s or out is NULL, or when *s
 * is not a sample oc_distance_sample can produce: oc_sample_validate fails,
 * source is not DISTANCE, status is not OK/RANGE_ERR/NACK/TIMEOUT/IO_ERR,
 * aux > 0xFF, an OK sample's code is not 0, a RANGE_ERR's code is 0, or a
 * NACK/TIMEOUT/IO_ERR has a nonzero aux. A caller must never treat -EINVAL
 * as healthy. An OK sample's value is not checked here (oc_position checks
 * its domain). */
int oc_distance_health(const struct oc_sample *s, uint8_t *out);

/* "MEASURED", "NO_RANGE", "FAULT", or "?" for any other value. */
const char *oc_distance_health_name(uint8_t health);

#endif

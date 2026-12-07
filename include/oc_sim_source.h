#ifndef OC_SIM_SOURCE_H
#define OC_SIM_SOURCE_H

/* oc_sim_source: deterministic SYNTHETIC readings for the S3C simulated
 * reader processes. Pure function of (source, seq, fault_every): no clock, no
 * I/O, no randomness, no hardware. Nothing produced here is a measurement of
 * anything; every sample built from it carries origin SIMULATED.
 *
 *   LIGHT     a triangle wave of positive counts (about 1000..7400)
 *   DISTANCE  about 40 mm with a small deterministic wobble (38..42)
 *   fault_every = N > 0: attempt seq with (seq % N) == N - 1 is reported as
 *             OC_ST_TIMEOUT with value 0 (a failed attempt still consumes its
 *             seq, as for a real reader). N == 0 disables faults.
 *
 * Returns 0, or -EINVAL for an unknown source (out is left unchanged). The
 * result satisfies oc_sample_validate once combined with a timestamp, seq,
 * source and origin by the caller. */
#include <stdint.h>

struct oc_sim_reading {
    uint8_t status;     /* enum oc_sample_status: OK or TIMEOUT (generators: see below) */
    int32_t value;      /* 0 unless status is OK */
    uint32_t aux;       /* 0 in simulation, except a no-target range-status byte */
};

int oc_sim_reading(uint8_t source, uint32_t seq, uint32_t fault_every,
                   struct oc_sim_reading *out);

/* ---- S6.2 test generators (SYNTHETIC; SIMULATED readers only) ----
 *
 * oc_sim_flash_reading: a LIGHT reading at rel_ns after the reader's first
 * sample, following one fixed count-coded TEST pattern: each cycle is
 * OC_SIM_FLASH_CYCLE_GAP_NS of dark, then group 1 (2 flashes), a group gap,
 * group 2 (3 flashes); flashes last OC_SIM_FLASH_ON_NS and are separated by
 * OC_SIM_FLASH_GAP_NS. Dark is OC_SIM_FLASH_DARK counts, lit adds
 * OC_SIM_FLASH_AMP. The timing is the arbitrary S5 test timing; it is NOT a
 * wheelchair controller pattern and the counts [2,3] mean nothing.
 *
 * oc_sim_moving_reading: a DISTANCE reading that jumps between 40 and 60 mm
 * on alternate seqs, used after --sim-move-after-ms to simulate movement.
 *
 * Both return 0 (status OK), or -EINVAL for NULL. */
#define OC_SIM_FLASH_ON_NS 200000000ull
#define OC_SIM_FLASH_GAP_NS 300000000ull
#define OC_SIM_FLASH_GROUP_GAP_NS 1200000000ull
#define OC_SIM_FLASH_CYCLE_GAP_NS 3000000000ull
#define OC_SIM_FLASH_DARK 2000
#define OC_SIM_FLASH_AMP 3000

int oc_sim_flash_reading(uint64_t rel_ns, struct oc_sim_reading *out);
int oc_sim_moving_reading(uint32_t seq, struct oc_sim_reading *out);

/* ---- Stage 2B test generator (SYNTHETIC; SIMULATED readers only) ----
 *
 * oc_sim_invalid_reading: the reading of a WORKING sensor that gives no usable
 * measurement, used after --sim-invalid-after-ms to test hardware health
 * against measurement validity:
 *   DISTANCE  RANGE_ERR with range-status byte OC_SIM_NO_TARGET_AUX (code 7,
 *             NO_CONVERGE: what the real VL6180X reported with nothing in
 *             front of it, docs/vl6180x.md section 3); oc_distance_health
 *             calls it NO_RANGE
 *   LIGHT     SATURATED (digital clipping); oc_light_health calls it SATURATED
 * value is 0. Returns 0, or -EINVAL for NULL or an unknown source. */
#define OC_SIM_NO_TARGET_AUX 0x71u   /* bits 7:4 = 7 (NO_CONVERGE), bit 0 = device ready */

int oc_sim_invalid_reading(uint8_t source, struct oc_sim_reading *out);

#endif

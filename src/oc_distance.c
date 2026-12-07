#include "oc_distance.h"

#include <errno.h>

int oc_distance_init(struct oc_distance *dist, const struct oc_i2c_bus *bus,
                     const struct oc_clock *clk, const struct oc_vl6180x_cfg *cfg)
{
    if (dist == nullptr)
        return -EINVAL;
    struct oc_vl6180x dev;
    int rc = oc_vl6180x_init(&dev, bus, clk, cfg);
    if (rc != 0)
        return rc;
    *dist = (struct oc_distance){.dev = dev, .seq = 0, .origin = bus->origin,
                                 .set_up = false, .stats = {}};
    return 0;
}

uint8_t oc_distance_status_for_errno(int err)
{
    switch (err) {
    case -ENXIO:
    case -EREMOTEIO:
        return OC_ST_NACK;
    case -ETIMEDOUT:
        return OC_ST_TIMEOUT;
    default:
        return OC_ST_IO_ERR;
    }
}

/* Brings the device to a state where a range can be trusted: runs setup if
 * it is needed, or if the chip reset since the last one. */
static int ensure_set_up(struct oc_distance *dist)
{
    if (dist->set_up) {
        bool fresh = false;
        int rc = oc_vl6180x_fresh_out_of_reset(&dist->dev, &fresh);
        if (rc != 0)
            return rc;
        if (!fresh)
            return 0;
        dist->stats.silent_resets++;
        dist->set_up = false;
    }
    dist->stats.setups++;
    int rc = oc_vl6180x_setup(&dist->dev);
    if (rc != 0) {
        dist->stats.setup_failures++;
        return rc;
    }
    dist->set_up = true;
    return 0;
}

int oc_distance_sample(struct oc_distance *dist, struct oc_sample *out, int *io_errno)
{
    if (dist == nullptr || out == nullptr)
        return -EINVAL;

    const uint32_t seq = dist->seq++;   /* one per attempt, success or not */
    dist->stats.attempts++;
    int err = ensure_set_up(dist);
    uint8_t mm = 0, range_status = 0;
    if (err == 0)
        err = oc_vl6180x_range(&dist->dev, &mm, &range_status);
    uint8_t code = 0;
    if (err != 0) {
        dist->set_up = false;   /* after any failure, set the device up again */
        dist->stats.io_failures++;
    } else {
        code = oc_vl6180x_range_error(range_status);
        dist->stats.range_errors[code]++;
        if (oc_vl6180x_range_error_is_system(code)) {
            dist->stats.system_errors++;
            dist->set_up = false;   /* the chip reported its own fault */
        }
    }

    uint64_t t;
    int crc = dist->dev.clk.now_ns(dist->dev.clk.ctx, &t);   /* after the attempt */
    if (io_errno != nullptr)
        *io_errno = err;   /* keep the attempt's errno even if the clock failed */
    if (crc != 0)
        return crc;

    uint8_t status = OC_ST_OK;
    int32_t value = mm;
    if (err != 0) {
        status = oc_distance_status_for_errno(err);
        value = 0;
    } else if (code != OC_VL6180X_ERR_NONE) {
        status = OC_ST_RANGE_ERR;
        value = 0;
    }

    *out = (struct oc_sample){
        .t_mono_ns = t,
        .seq = seq,
        .source = OC_SOURCE_DISTANCE,
        .origin = dist->origin,
        .status = status,
        .value = value,
        .aux = err == 0 ? range_status : 0,
    };
    return 0;
}

int oc_distance_get_stats(const struct oc_distance *dist, struct oc_distance_stats *out)
{
    if (dist == nullptr || out == nullptr)
        return -EINVAL;
    *out = dist->stats;
    return 0;
}

/* Range error codes produced by the scene, not by a chip fault: the device
 * ranged correctly and found nothing usable (docs/vl6180x.md, range error
 * codes). Everything else that is nonzero (1-5 system errors, 9 and 10 unused
 * in the datasheet) is a fault. */
static bool range_error_is_scene(uint8_t code)
{
    switch (code) {
    case OC_VL6180X_ERR_ECE_FAIL:
    case OC_VL6180X_ERR_NO_CONVERGE:
    case OC_VL6180X_ERR_RANGE_IGNORE:
    case OC_VL6180X_ERR_SNR:
    case OC_VL6180X_ERR_RAW_UFLOW:
    case OC_VL6180X_ERR_RAW_OFLOW:
    case OC_VL6180X_ERR_RANGE_UFLOW:
    case OC_VL6180X_ERR_RANGE_OFLOW:
        return true;
    default:
        return false;
    }
}

int oc_distance_health(const struct oc_sample *s, uint8_t *out)
{
    if (s == nullptr || out == nullptr || oc_sample_validate(s) != 0 ||
        s->source != OC_SOURCE_DISTANCE || s->aux > 0xFFu)
        return -EINVAL;
    const uint8_t code = oc_vl6180x_range_error((uint8_t)s->aux);
    uint8_t health;
    switch (s->status) {
    case OC_ST_OK:
        if (code != OC_VL6180X_ERR_NONE)
            return -EINVAL;   /* the adapter sends OK only for a valid range */
        health = OC_DIST_HEALTH_MEASURED;
        break;
    case OC_ST_RANGE_ERR:
        if (code == OC_VL6180X_ERR_NONE)
            return -EINVAL;   /* the adapter sends RANGE_ERR only with a code */
        health = range_error_is_scene(code) ? OC_DIST_HEALTH_NO_RANGE : OC_DIST_HEALTH_FAULT;
        break;
    case OC_ST_NACK:
    case OC_ST_TIMEOUT:
    case OC_ST_IO_ERR:
        if (s->aux != 0)
            return -EINVAL;   /* a failed attempt has no range-status byte */
        health = OC_DIST_HEALTH_FAULT;
        break;
    default:
        return -EINVAL;       /* SATURATED, STALE: not distance statuses */
    }
    *out = health;
    return 0;
}

const char *oc_distance_health_name(uint8_t health)
{
    switch (health) {
    case OC_DIST_HEALTH_MEASURED:
        return "MEASURED";
    case OC_DIST_HEALTH_NO_RANGE:
        return "NO_RANGE";
    case OC_DIST_HEALTH_FAULT:
        return "FAULT";
    default:
        return "?";
    }
}

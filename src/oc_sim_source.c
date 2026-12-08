#include "oc_sim_source.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>

#include "oc_sample.h"

int oc_sim_reading(uint8_t source, uint32_t seq, uint32_t fault_every,
                   struct oc_sim_reading *out)
{
    if (out == nullptr || (source != OC_SOURCE_LIGHT && source != OC_SOURCE_DISTANCE))
        return -EINVAL;

    struct oc_sim_reading r = {.status = OC_ST_OK, .value = 0, .aux = 0};
    if (fault_every > 0 && seq % fault_every == fault_every - 1) {
        r.status = OC_ST_TIMEOUT;               /* failed attempt: value stays 0 */
        *out = r;
        return 0;
    }
    if (source == OC_SOURCE_LIGHT) {
        uint32_t phase = seq % 200u;            /* triangle: 0..100..0 */
        uint32_t tri = phase < 100u ? phase : 200u - phase;
        r.value = (int32_t)(1000u + tri * 64u);
    } else {
        static const int8_t wobble[5] = {0, 2, -1, 1, -2};
        r.value = 40 + wobble[seq % 5u];
    }
    *out = r;
    return 0;
}

/* Lit intervals of one cycle, relative to the cycle start (after its dark lead). */
static bool flash_lit(uint64_t rel_ns)
{
    static const uint8_t groups[] = {2, 3};
    const uint64_t on = OC_SIM_FLASH_ON_NS, gap = OC_SIM_FLASH_GAP_NS;
    uint64_t len = OC_SIM_FLASH_CYCLE_GAP_NS;          /* dark lead */
    for (size_t g = 0; g < sizeof groups; g++) {
        len += groups[g] * on + (groups[g] - 1u) * gap;
        if (g + 1 < sizeof groups)
            len += OC_SIM_FLASH_GROUP_GAP_NS;
    }
    uint64_t t = rel_ns % len;
    if (t < OC_SIM_FLASH_CYCLE_GAP_NS)
        return false;
    t -= OC_SIM_FLASH_CYCLE_GAP_NS;
    for (size_t g = 0; g < sizeof groups; g++) {
        for (unsigned f = 0; f < groups[g]; f++) {
            if (t < on)
                return true;
            t -= on;
            if (f + 1u < groups[g]) {
                if (t < gap)
                    return false;
                t -= gap;
            }
        }
        if (g + 1 < sizeof groups) {
            if (t < OC_SIM_FLASH_GROUP_GAP_NS)
                return false;
            t -= OC_SIM_FLASH_GROUP_GAP_NS;
        }
    }
    return false;
}

int oc_sim_flash_reading(uint64_t rel_ns, struct oc_sim_reading *out)
{
    if (out == nullptr)
        return -EINVAL;
    *out = (struct oc_sim_reading){
        .status = OC_ST_OK,
        .value = OC_SIM_FLASH_DARK + (flash_lit(rel_ns) ? OC_SIM_FLASH_AMP : 0),
    };
    return 0;
}

int oc_sim_moving_reading(uint32_t seq, struct oc_sim_reading *out)
{
    if (out == nullptr)
        return -EINVAL;
    *out = (struct oc_sim_reading){.status = OC_ST_OK, .value = seq % 2u ? 60 : 40};
    return 0;
}

int oc_sim_invalid_reading(uint8_t source, struct oc_sim_reading *out)
{
    if (out == nullptr)
        return -EINVAL;
    if (source == OC_SOURCE_DISTANCE)
        *out = (struct oc_sim_reading){.status = OC_ST_RANGE_ERR, .value = 0, .aux = OC_SIM_NO_TARGET_AUX};
    else if (source == OC_SOURCE_LIGHT)
        *out = (struct oc_sim_reading){.status = OC_ST_SATURATED, .value = 0, .aux = 0};
    else
        return -EINVAL;
    return 0;
}

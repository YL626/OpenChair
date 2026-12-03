/* oc_app wording (include/oc_app.h): short, plain, and limited to what the
 * measurements show. Optical problems suggest repositioning or shielding the
 * LED; nothing says "move closer" (it could contradict distance guidance) and
 * nothing names ambient light as the cause of low contrast or saturation. */

#include "oc_app.h"

#include "oc_store.h"

const char *oc_app_guidance_text(const struct oc_app_view *v, bool *ok)
{
    bool good = false;
    const char *s;
    if (v == nullptr) {
        s = "Status unknown.";
    } else if (!v->have_fusion) {
        if (!v->light_up)
            s = "Light sensor offline.";
        else if (!v->distance_up)
            s = "Distance sensor offline.";
        else
            s = "Automatic reading not available.";
    } else {
        const uint32_t nr = v->fs.not_ready;
        const uint32_t pq = v->fs.optic.flags;
        if (nr & OC_FNR_LIGHT_DOWN)
            s = "Light sensor offline. Automatic reading unavailable.";
        else if (nr & OC_FNR_DISTANCE_DOWN)
            s = "Distance sensor offline. Automatic reading unavailable.";
        else if (nr & (OC_FNR_PROVENANCE | OC_FNR_SESSION_MISMATCH))
            s = "Sensor input mismatch. Please wait.";
        else if (nr & OC_FNR_POSITION) {
            switch (v->fs.position.state) {
            case OC_POS_NO_TARGET:
                s = "Place the reader over the LED.";
                break;
            case OC_POS_OUT_OF_RANGE:
                s = "Out of range. Reposition the reader over the LED.";
                break;
            case OC_POS_SETTLING:
            case OC_POS_MOVING:
                s = "Hold the reader steady.";
                break;
            default:
                s = "Distance reading unavailable.";
                break;
            }
        } else if (nr & OC_FNR_LIGHT_STALE)
            s = "Light readings delayed. Please wait.";
        else if (pq & OC_PQ_NO_STREAM)
            s = "No light signal yet.";
        else if (pq & OC_PQ_SATURATED)
            s = "Light signal saturated. Reposition or shield the LED.";
        else if (pq & OC_PQ_DISCONTINUOUS)
            s = "Light signal interrupted. Hold steady.";
        else if (pq & OC_PQ_WARMUP)
            s = "Measuring light levels. Hold steady.";
        else if (pq & OC_PQ_CONTRAST_LOW)
            s = "Weak flash contrast. Reposition or shield the LED.";
        else if (pq & OC_PQ_SNR_LOW)
            s = "Noisy light signal. Shield the LED, hold steady.";
        else if (nr & OC_FNR_LIGHT_INVALID)
            s = "Light reading invalid. Reposition the reader.";
        else if (nr != 0)
            s = "Not ready.";
        else {
            s = "Ready. Hold steady over the LED.";
            good = true;
        }
    }
    if (ok != nullptr)
        *ok = good;
    return s;
}

const char *oc_app_origin_tag(uint8_t origin)
{
    switch (origin) {
    case OC_ORIGIN_LIVE:
        return "LIVE";
    case OC_ORIGIN_SIMULATED:
        return "SIM";
    case OC_ORIGIN_REPLAYED:
        return "REPLAY";
    case OC_ORIGIN_MIXED:
        return "MIXED";
    case OC_ORIGIN_NONE:
        return "MAN";
    default:
        return "?";
    }
}

const char *oc_app_outcome_text(uint8_t outcome)
{
    switch (outcome) {
    case OC_DIAG_DIAGNOSED:
        return "Documented code read.";
    case OC_DIAG_TEST_MATCH:
        return "[TEST] Pattern matched.\nNot a diagnosis.";
    case OC_DIAG_UNVALIDATED_MATCH:
        return "Pattern seen. Not validated:\nnot a diagnosis.";
    case OC_DIAG_UNKNOWN_PATTERN:
        return "Pattern not recognised.";
    case OC_DIAG_RETRY:
        return "No reliable reading.";
    case OC_DIAG_SENSOR_FAILURE:
        return "Sensor failure.";
    case OC_DIAG_CANCELLED:
        return "Cancelled.";
    case OC_DIAG_PROFILE_MISMATCH:
        return "Controller changed. Retry.";
    case OC_DIAG_MANUAL_DOCUMENTED:
        return "Documented code.";
    case OC_DIAG_MANUAL_UNKNOWN:
        return "Code not in table.";
    case OC_DIAG_MANUAL_UNVERIFIED:
        return "Table not approved:\nno meaning shown.";
    default:
        return "Unknown outcome.";
    }
}

const char *oc_app_result_guide_text(uint8_t g)
{
    switch (g) {
    case OC_GUIDE_HOLD_STEADY:
        return "Hold steady over the LED and retry.";
    case OC_GUIDE_OPTICAL_UNRELIABLE:
        return "Signal unreliable. Reposition or shield the LED.";
    case OC_GUIDE_SENSOR_FAILURE:
        return "Automatic reading unavailable. Use manual lookup.";
    case OC_GUIDE_RETRY:
        return "Try again.";
    case OC_GUIDE_RETRY_OR_MANUAL:
        return "Retry or use manual lookup.";
    default:
        return "";
    }
}

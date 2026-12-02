/* oc_diag_fmt: diagnostic result payload codec (S7.2, #35). Layout and
 * provenance rules: include/oc_diag_fmt.h. */
#include "oc_diag_fmt.h"

#include <errno.h>
#include <string.h>

#define FLAG_CAL 0x01u
#define FLAG_PAT 0x02u

/* ---- little-endian helpers ---- */

static void put16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void put64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static uint16_t get16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t get32(const uint8_t *p)
{
    uint32_t v = 0;
    for (int i = 3; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

static uint64_t get64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--)
        v = (v << 8) | p[i];
    return v;
}

/* ---- validation shared by encode and decode ---- */

static bool in(uint8_t v, uint8_t lo, uint8_t hi)
{
    return v >= lo && v <= hi;
}

static bool key_ok(const struct oc_fusion_key *k)
{
    return k->origin <= OC_ORIGIN_NONE;
}

static bool result_ok(const struct oc_diag_result *r)
{
    if (!in(r->method, OC_DIAG_AUTO, OC_DIAG_MANUAL) ||
        !in(r->outcome, OC_DIAG_DIAGNOSED, OC_DIAG_OUTCOME_COUNT - 1) ||
        !in(r->guidance, OC_GUIDE_NONE, OC_GUIDE_COUNT - 1) ||
        !in(r->origin, OC_ORIGIN_LIVE, OC_ORIGIN_NONE) ||
        !in(r->doc_status, OC_CTRL_DOC_SYNTHETIC, OC_CTRL_DOC_DOCUMENTED) ||
        !in(r->timing_status, OC_CTRL_TIMING_NONE, OC_CTRL_TIMING_VALIDATED) ||
        r->ctrl_id == 0 || r->table_rev == 0 || r->code_index < -1 || r->fusion_state > OC_FUS_CANCELLED)
        return false;
    /* method and outcome families must agree */
    const bool manual_outcome = r->outcome >= OC_DIAG_MANUAL_DOCUMENTED;
    if ((r->method == OC_DIAG_MANUAL) != manual_outcome)
        return false;
    if (r->method == OC_DIAG_MANUAL && (r->origin != OC_ORIGIN_NONE || r->fusion_state != 0))
        return false;
    if (r->method == OC_DIAG_AUTO && (r->origin == OC_ORIGIN_NONE || r->fusion_state == 0))
        return false;
    if (r->have_pattern) {
        if (!in(r->pattern.n_groups, 1, OC_FLASH_MAX_GROUPS))
            return false;
        for (unsigned g = 0; g < OC_FLASH_MAX_GROUPS; g++) {
            const uint8_t c = r->pattern.groups[g];
            if (g < r->pattern.n_groups ? !in(c, 1, OC_FLASH_MAX_FLASHES) : c != 0)
                return false;
        }
    } else if (r->pattern.n_groups != 0 || r->code_index != -1) {
        return false;   /* a code without a pattern cannot be checked later */
    }
    return key_ok(&r->light) && key_ok(&r->distance);
}

int oc_diag_prov(const struct oc_diag_result *r, struct oc_prov *out)
{
    if (r == nullptr || out == nullptr)
        return -EINVAL;
    if (r->method == OC_DIAG_AUTO)
        *out = (struct oc_prov){.kind = OC_KIND_DERIVED, .origin = r->origin,
                                .emitter = OC_EMIT_HUB_DIAG, .instance = r->hub_instance,
                                .session_id = r->session_id};
    else if (r->method == OC_DIAG_MANUAL)
        *out = (struct oc_prov){.kind = OC_KIND_SYSTEM, .origin = OC_ORIGIN_NONE,
                                .emitter = OC_EMIT_MANUAL_ENTRY, .instance = r->hub_instance,
                                .session_id = r->session_id};
    else
        return -EINVAL;
    return 0;
}

static void put_key(uint8_t *p, const struct oc_fusion_key *k)
{
    put64(p, k->session_id);
    put32(p + 8, k->instance);
    put32(p + 12, k->generation);
    p[16] = k->origin;
    p[17] = k->valid ? 1 : 0;
    put16(p + 18, 0);
}

static bool get_key(const uint8_t *p, struct oc_fusion_key *k)
{
    if (p[17] > 1 || get16(p + 18) != 0 || p[16] > OC_ORIGIN_NONE)
        return false;
    *k = (struct oc_fusion_key){.valid = p[17] == 1, .session_id = get64(p),
                                .instance = get32(p + 8), .generation = get32(p + 12),
                                .origin = p[16]};
    return true;
}

int oc_diag_encode(const struct oc_diag_result *r, uint8_t *out, size_t cap)
{
    if (r == nullptr || out == nullptr || !result_ok(r))
        return -EINVAL;
    if (cap < OC_DIAG_FMT_SIZE)
        return -ENOSPC;
    uint8_t *p = out;
    memset(p, 0, OC_DIAG_FMT_SIZE);
    p[0] = OC_DIAG_FMT_VERSION;
    p[1] = r->method;
    p[2] = r->outcome;
    p[3] = r->guidance;
    p[4] = r->origin;
    p[5] = r->doc_status;
    p[6] = r->timing_status;
    p[7] = (uint8_t)((r->calibration_validated ? FLAG_CAL : 0) | (r->have_pattern ? FLAG_PAT : 0));
    put16(p + 8, r->ctrl_id);
    put16(p + 10, r->table_rev);
    put32(p + 12, r->profile_digest);
    put16(p + 16, (uint16_t)r->code_index);
    p[18] = r->pattern.n_groups;
    for (unsigned g = 0; g < OC_FLASH_MAX_GROUPS; g++)
        p[19 + g] = r->pattern.groups[g];
    p[27] = r->fusion_state;
    p[28] = r->fusion_reason;
    p[29] = r->fusion_detail;
    p[30] = r->flash_reason;
    p[31] = r->position_state;
    put64(p + 32, r->session_id);
    put32(p + 40, r->hub_instance);
    put32(p + 44, r->attempt);
    put_key(p + 48, &r->light);
    put_key(p + 68, &r->distance);
    const struct oc_pulse_quality *q = &r->quality;
    put32(p + 88, q->flags);
    p[92] = q->state;
    p[93] = q->level;
    p[94] = q->last_brk;
    p[95] = q->origin;
    put64(p + 96, q->last_t_ns);
    put32(p + 104, (uint32_t)q->baseline);
    put32(p + 108, (uint32_t)q->envelope_hi);
    put32(p + 112, (uint32_t)q->contrast);
    put32(p + 116, (uint32_t)q->noise);
    put32(p + 120, (uint32_t)q->last_value);
    put64(p + 124, r->quality_age_ns);
    put32(p + 132, (uint32_t)r->dist_min_mm);
    put32(p + 136, (uint32_t)r->dist_max_mm);
    put32(p + 140, r->dist_covering);
    put64(p + 144, r->dist_max_spacing_ns);
    put64(p + 152, r->t_request_ns);
    put64(p + 160, r->t_capture_ns);
    put64(p + 168, r->t_candidate_ns);
    put64(p + 176, r->t_decided_ns);
    put64(p + 184, r->t_entered_ns);
    return (int)OC_DIAG_FMT_SIZE;
}

int oc_diag_decode(const void *payload, size_t len, const struct oc_prov *prov,
                   struct oc_diag_result *out)
{
    if (payload == nullptr || out == nullptr)
        return -EINVAL;
    if (len != OC_DIAG_FMT_SIZE)
        return -EMSGSIZE;
    const uint8_t *p = payload;
    if (p[0] != OC_DIAG_FMT_VERSION)
        return -EPROTONOSUPPORT;
    if ((p[7] & ~(FLAG_CAL | FLAG_PAT)) != 0)
        return -EBADMSG;
    struct oc_diag_result r;
    memset(&r, 0, sizeof r);
    r.method = p[1];
    r.outcome = p[2];
    r.guidance = p[3];
    r.origin = p[4];
    r.doc_status = p[5];
    r.timing_status = p[6];
    r.calibration_validated = (p[7] & FLAG_CAL) != 0;
    r.have_pattern = (p[7] & FLAG_PAT) != 0;
    r.ctrl_id = get16(p + 8);
    r.table_rev = get16(p + 10);
    r.profile_digest = get32(p + 12);
    r.code_index = (int16_t)get16(p + 16);
    r.pattern.n_groups = p[18];
    for (unsigned g = 0; g < OC_FLASH_MAX_GROUPS; g++)
        r.pattern.groups[g] = p[19 + g];
    r.fusion_state = p[27];
    r.fusion_reason = p[28];
    r.fusion_detail = p[29];
    r.flash_reason = p[30];
    r.position_state = p[31];
    r.session_id = get64(p + 32);
    r.hub_instance = get32(p + 40);
    r.attempt = get32(p + 44);
    if (!get_key(p + 48, &r.light) || !get_key(p + 68, &r.distance))
        return -EBADMSG;
    r.quality.flags = get32(p + 88);
    r.quality.state = p[92];
    r.quality.level = p[93];
    r.quality.last_brk = p[94];
    r.quality.origin = p[95];
    r.quality.last_t_ns = get64(p + 96);
    r.quality.baseline = (int32_t)get32(p + 104);
    r.quality.envelope_hi = (int32_t)get32(p + 108);
    r.quality.contrast = (int32_t)get32(p + 112);
    r.quality.noise = (int32_t)get32(p + 116);
    r.quality.last_value = (int32_t)get32(p + 120);
    r.quality_age_ns = get64(p + 124);
    r.dist_min_mm = (int32_t)get32(p + 132);
    r.dist_max_mm = (int32_t)get32(p + 136);
    r.dist_covering = get32(p + 140);
    r.dist_max_spacing_ns = get64(p + 144);
    r.t_request_ns = get64(p + 152);
    r.t_capture_ns = get64(p + 160);
    r.t_candidate_ns = get64(p + 168);
    r.t_decided_ns = get64(p + 176);
    r.t_entered_ns = get64(p + 184);
    if (!result_ok(&r))
        return -EBADMSG;
    if (prov != nullptr) {
        struct oc_prov want;
        if (oc_diag_prov(&r, &want) != 0 || prov->kind != want.kind || prov->origin != want.origin ||
            prov->emitter != want.emitter || prov->flags != 0 || prov->instance != want.instance ||
            prov->session_id != want.session_id)
            return -EBADMSG;
    }
    *out = r;
    return 0;
}

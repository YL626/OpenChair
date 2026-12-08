/* oc_dsess: in-hub diagnostic capture lifecycle (S7.2, #35).
 * Contract: include/oc_dsess.h. */
#include "oc_dsess.h"

#include <errno.h>
#include <string.h>

static bool synthetic(const struct oc_ctrl_def *d)
{
    return d->doc_status == OC_CTRL_DOC_SYNTHETIC || d->timing_status == OC_CTRL_TIMING_SYNTHETIC;
}

int oc_dsess_init(struct oc_dsess *s, const struct oc_dsess_cfg *cfg)
{
    if (s == nullptr || cfg == nullptr || cfg->def == nullptr)
        return -EINVAL;
    const struct oc_ctrl_def *d = cfg->def;
    if (oc_ctrl_check(d, &cfg->fusion.flash.pulse) != 0)
        return -EINVAL;
    if (d->timing_status == OC_CTRL_TIMING_NONE)
        return -EPERM;                      /* no capture profile: cannot capture */
    const uint8_t in = cfg->input_origin;
    if (in != OC_ORIGIN_LIVE && in != OC_ORIGIN_SIMULATED && in != OC_ORIGIN_REPLAYED)
        return -EINVAL;
    if (synthetic(d) && in != OC_ORIGIN_SIMULATED)
        return -EPERM;                      /* synthetic profiles never meet LIVE/REPLAYED data */
    if (in == OC_ORIGIN_LIVE &&
        !(d->doc_status == OC_CTRL_DOC_DOCUMENTED && d->timing_status == OC_CTRL_TIMING_VALIDATED &&
          cfg->calibration_validated))
        return -EPERM;                      /* LIVE automatic diagnosis stays disabled */

    struct oc_dsess tmp;
    memset(&tmp, 0, sizeof tmp);
    tmp.cfg = *cfg;
    tmp.cfg.fusion.flash.prof = d->profile;       /* the definition's own profile */
    tmp.cfg.fusion.required_origin = in;
    tmp.cfg.diag.pulse = tmp.cfg.fusion.flash.pulse;
    if (tmp.cfg.diag.guidance_quality_max_age_ns == 0)
        return -EINVAL;
    int rc = oc_fusion_init(&tmp.fus, &tmp.cfg.fusion);
    if (rc != 0)
        return rc;
    *s = tmp;
    return 0;
}

struct oc_fusion *oc_dsess_fusion(struct oc_dsess *s)
{
    return s == nullptr ? nullptr : &s->fus;
}

int oc_dsess_begin(struct oc_dsess *s, uint64_t now_ns)
{
    if (s == nullptr)
        return -EINVAL;
    int rc = oc_fusion_begin(&s->fus, now_ns);
    if (rc != 0)
        return rc;
    const struct oc_ctrl_def *d = s->cfg.def;
    s->ctx = (struct oc_diag_capture_ctx){
        .ctrl_id = d->id, .table_rev = d->table_rev,
        .profile_digest = oc_ctrl_profile_digest(&s->cfg.fusion.flash.prof),
        .calibration_validated = s->cfg.calibration_validated,
        .session_id = s->cfg.session_id, .hub_instance = s->cfg.hub_instance};
    s->bound_attempt = oc_fusion_result(&s->fus)->attempt;
    s->reported = false;
    return 0;
}

int oc_dsess_cancel(struct oc_dsess *s, uint64_t now_ns)
{
    if (s == nullptr)
        return -EINVAL;
    return oc_fusion_cancel(&s->fus, now_ns);
}

int oc_dsess_poll(struct oc_dsess *s, struct oc_diag_result *out)
{
    if (s == nullptr || out == nullptr)
        return -EINVAL;
    const struct oc_fusion_result *fr = oc_fusion_result(&s->fus);
    const bool terminal = fr->state == OC_FUS_ACCEPTED || fr->state == OC_FUS_REJECTED ||
                          fr->state == OC_FUS_CANCELLED;
    if (s->bound_attempt == 0 || s->reported || !terminal || fr->attempt != s->bound_attempt)
        return 0;
    int rc = oc_diag_from_fusion(&s->cfg.diag, fr, &s->ctx, s->cfg.def, out);
    if (rc != 0)
        return rc;
    s->reported = true;
    return 1;
}

int oc_dsess_manual(struct oc_dsess *s, const char *code_id, uint64_t now_ns,
                    struct oc_diag_result *out)
{
    if (s == nullptr)
        return -EINVAL;
    int rc = oc_diag_manual(s->cfg.def, code_id, now_ns, out);
    if (rc == 0) {
        out->session_id = s->cfg.session_id;     /* who recorded it; still no sensor data */
        out->hub_instance = s->cfg.hub_instance;
    }
    return rc;
}

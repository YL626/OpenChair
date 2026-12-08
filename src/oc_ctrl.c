/* oc_ctrl: compiled-in controller registry, checks and lookup (S7.1, #35).
 * Contract: include/oc_ctrl.h. Research notes: docs/controllers/shark.md. */
#include "oc_ctrl.h"

#include <errno.h>
#include <string.h>

/* ---------- registry ---------- */

#define P1(n) {.n_groups = 1, .groups = {(n)}}

/* Dynamic Controls SHARK, flash codes 1-11: transcription of the "Fault
 * source" column only. All eleven mappings and printed pages were confirmed by
 * an independent visual review (2026-12-02); the status stays PROPOSED until
 * the team approves DOCUMENTED. Repetition (a repeating sequence of flashes
 * separated by a pause) is documented in GBK80262 Issue 7 s6.4 p.75. Each visible code covers several sub-codes that
 * are readable only with an HHP or Wizard, so every entry is a CATEGORY.
 * Remedies and sub-code meanings are deliberately not stored. The guide
 * states no flash timing, so there is no capture profile (timing NONE) and no
 * automatic lookup is possible. Pages are the printed page numbers of the
 * flash-code tables. */
static const struct oc_ctrl_code SHARK_R1_CODES[] = {
    {P1(1), OC_CTRL_CODE_CATEGORY, "1", "User", nullptr, "p.22, Flash Code 1"},
    {P1(2), OC_CTRL_CODE_CATEGORY, "2", "Battery", nullptr, "p.22, Flash Code 2"},
    {P1(3), OC_CTRL_CODE_CATEGORY, "3", "Motor 1", nullptr, "p.23, Flash Code 3/4 table"},
    {P1(4), OC_CTRL_CODE_CATEGORY, "4", "Motor 2", nullptr, "p.23, Flash Code 3/4 table"},
    {P1(5), OC_CTRL_CODE_CATEGORY, "5", "Park brake 1", nullptr, "p.24, Flash Code 5/6 table"},
    {P1(6), OC_CTRL_CODE_CATEGORY, "6", "Park brake 2", nullptr, "p.24, Flash Code 5/6 table"},
    {P1(7), OC_CTRL_CODE_CATEGORY, "7", "Remote",
     "Guide note: holding the power button for more than 4 seconds while powering up also "
     "displays this flash code; this is a safety check, not a fault",
     "p.26, Flash Code 7 and Notes for Flash Code 7"},
    {P1(8), OC_CTRL_CODE_CATEGORY, "8", "Power module", nullptr, "p.26, Flash Code 8"},
    {P1(9), OC_CTRL_CODE_CATEGORY, "9", "Communication", nullptr, "p.26-27, Flash Code 9"},
    {P1(10), OC_CTRL_CODE_CATEGORY, "10", "Unspecified controller fault",
     "Conservative wording: the Quick Start Guide prints \"Internal fault\" (p.27) and the "
     "Power Module Installation Manual GBK80262 Issue 7 prints \"Unknown Fault\" (s6.4, p.75)",
     "p.27, Flash Code 10; GBK80262 Issue 7 s6.4 p.75"},
    {P1(11), OC_CTRL_CODE_CATEGORY, "11", "Wrong remote", nullptr, "p.27, Flash Code 11"},
};

/* The S5/S6 synthetic test profile and pattern: SIMULATED testing only. */
static const struct oc_ctrl_code SYNTH_R1_CODES[] = {
    {{.n_groups = 2, .groups = {2, 3}}, OC_CTRL_CODE_SPECIFIC, "SYN-2-3",
     "synthetic test pattern (no meaning)", nullptr, nullptr},
};

#define MSX(v) ((uint64_t)(v) * 1000000ull)

static const struct oc_ctrl_def REGISTRY[] = {
    {
        .id = OC_CTRL_ID_SHARK, .table_rev = 1,
        .name = "Dynamic Controls SHARK, DK-REMD/REMDB (PROPOSED)",
        .doc_status = OC_CTRL_DOC_PROPOSED, .timing_status = OC_CTRL_TIMING_NONE,
        .src = {
            .manufacturer = "Dynamic Controls",
            .models = "SHARK power modules DK-PMA, DK-PMB, DK-PMC (GBK80262 Issue 7) with "
                      "candidate remote family DK-REMD/REMDB (GBK80258 Issue 3 p.6): "
                      "DK-REMD01/01B, DK-REMD11/11B, DK-REMD21/21B, DK-REMD31/31B. Documented "
                      "candidates only, none individually hardware-validated; hardware and "
                      "firmware revision applicability is not documented [REVIEW]",
            .document = "SHARK Quick Start Guide (Troubleshooting Guide Part 2, pp.22-27); "
                        "DK-REMD/REMDB Installation Manual GBK80258 (pp.6, 7, 16); SHARK Power "
                        "Module Installation Manual GBK80262 (s6.4 p.75)",
            .revision = "Quick Start Guide Issue 1, December 2011; GBK80258 Issue 3, July 2010; "
                        "GBK80262 Issue 7, August 2014",
            .origin_ref = "https://dynamiccontrols.com/wp-content/uploads/2025/09/"
                          "Shark-Quick-Start-Guide-Issue-1.pdf retrieved 2026-12-02, SHA-256 "
                          "7717c46cac09641f873f4615be6cc16eed64773d4fcbf5c3fd6b968351bc17a2; "
                          "mappings and pages confirmed by independent visual review; GBK80258 "
                          "and GBK80262 reviewed externally (shark-remd_db-installation-manual-"
                          "iss3.pdf, SHARK-PMA_PMB_PMC-Installation-Manual-Iss-7.pdf, same site)",
            .led = "dedicated red wrench-shaped fault indicator on the DK-REMD/REMDB keypad "
                   "(GBK80258 p.7; Quick Start Guide 'Fault Indicator LED', p.8, p.22); optical "
                   "isolation from neighbouring LEDs not yet established [MEASURE]",
        },
        .profile = {0},
        .timing_evidence = nullptr,
        .codes = SHARK_R1_CODES,
        .n_codes = sizeof SHARK_R1_CODES / sizeof SHARK_R1_CODES[0],
    },
    {
        .id = OC_CTRL_ID_SYNTHETIC_TEST, .table_rev = 1, .name = "SYNTHETIC TEST (not a controller)",
        .doc_status = OC_CTRL_DOC_SYNTHETIC, .timing_status = OC_CTRL_TIMING_SYNTHETIC,
        .src = {0},
        .profile = {
            .on_min_ns = MSX(100), .on_max_ns = MSX(400),
            .gap_min_ns = MSX(150), .gap_max_ns = MSX(500),
            .group_gap_min_ns = MSX(900), .group_gap_max_ns = MSX(1600),
            .cycle_gap_min_ns = MSX(2500), .cycle_gap_max_ns = MSX(6000),
            .max_groups = OC_FLASH_MAX_GROUPS, .max_flashes = OC_FLASH_MAX_FLASHES,
        },
        .timing_evidence = nullptr,
        .codes = SYNTH_R1_CODES,
        .n_codes = sizeof SYNTH_R1_CODES / sizeof SYNTH_R1_CODES[0],
    },
};

const struct oc_ctrl_def *oc_ctrl_registry(size_t *n)
{
    if (n != nullptr)
        *n = sizeof REGISTRY / sizeof REGISTRY[0];
    return REGISTRY;
}

const struct oc_ctrl_def *oc_ctrl_find(uint16_t id, uint16_t table_rev)
{
    for (size_t i = 0; i < sizeof REGISTRY / sizeof REGISTRY[0]; i++)
        if (REGISTRY[i].id == id && REGISTRY[i].table_rev == table_rev)
            return &REGISTRY[i];
    return nullptr;
}

/* ---------- checks ---------- */

static bool nonempty(const char *s)
{
    return s != nullptr && s[0] != '\0';
}

static bool pattern_ok(const struct oc_flash_pattern *p)
{
    if (p->n_groups < 1 || p->n_groups > OC_FLASH_MAX_GROUPS)
        return false;
    for (uint8_t g = 0; g < p->n_groups; g++)
        if (p->groups[g] < 1 || p->groups[g] > OC_FLASH_MAX_FLASHES)
            return false;
    return true;
}

static bool pattern_eq(const struct oc_flash_pattern *a, const struct oc_flash_pattern *b)
{
    if (a->n_groups != b->n_groups)
        return false;
    for (uint8_t g = 0; g < a->n_groups && g < OC_FLASH_MAX_GROUPS; g++)
        if (a->groups[g] != b->groups[g])
            return false;
    return true;
}

static bool profile_zero(const struct oc_flash_profile *p)
{
    return p->on_min_ns == 0 && p->on_max_ns == 0 && p->gap_min_ns == 0 &&
           p->gap_max_ns == 0 && p->group_gap_min_ns == 0 && p->group_gap_max_ns == 0 &&
           p->cycle_gap_min_ns == 0 && p->cycle_gap_max_ns == 0 && p->max_groups == 0 &&
           p->max_flashes == 0;
}

static bool source_ok(const struct oc_ctrl_source *s)
{
    return nonempty(s->manufacturer) && nonempty(s->models) && nonempty(s->document) &&
           nonempty(s->revision) && nonempty(s->origin_ref) && nonempty(s->led);
}

int oc_ctrl_check(const struct oc_ctrl_def *d, const struct oc_pulse_cfg *pulse)
{
    if (d == nullptr || pulse == nullptr || d->id == 0 || d->table_rev == 0 || !nonempty(d->name))
        return -EINVAL;
    const uint8_t ds = d->doc_status, ts = d->timing_status;
    if (ds < OC_CTRL_DOC_SYNTHETIC || ds > OC_CTRL_DOC_DOCUMENTED ||
        ts < OC_CTRL_TIMING_NONE || ts > OC_CTRL_TIMING_VALIDATED)
        return -EINVAL;
    const bool synth_doc = ds == OC_CTRL_DOC_SYNTHETIC;
    /* synthetic timing only with synthetic docs; synthetic docs never claim real timing */
    if (ts == OC_CTRL_TIMING_SYNTHETIC && !synth_doc)
        return -EINVAL;
    if (synth_doc && ts != OC_CTRL_TIMING_SYNTHETIC && ts != OC_CTRL_TIMING_NONE)
        return -EINVAL;
    if (!synth_doc && !source_ok(&d->src))
        return -EINVAL;
    if ((ts == OC_CTRL_TIMING_PROVISIONAL || ts == OC_CTRL_TIMING_VALIDATED) &&
        !nonempty(d->timing_evidence))
        return -EINVAL;
    if (ts == OC_CTRL_TIMING_NONE) {
        if (!profile_zero(&d->profile))
            return -EINVAL;
    } else {
        struct oc_flash_cfg fc;
        oc_flash_cfg_default(&fc);
        fc.pulse = *pulse;
        fc.prof = d->profile;
        if (oc_flash_cfg_check(&fc) != 0)
            return -EINVAL;
    }
    if (d->codes == nullptr || d->n_codes == 0)
        return -EINVAL;
    for (size_t i = 0; i < d->n_codes; i++) {
        const struct oc_ctrl_code *c = &d->codes[i];
        if (!pattern_ok(&c->pattern) || !nonempty(c->code_id) || !nonempty(c->text) ||
            (c->kind != OC_CTRL_CODE_SPECIFIC && c->kind != OC_CTRL_CODE_CATEGORY))
            return -EINVAL;
        if (!synth_doc && !nonempty(c->cite))
            return -EINVAL;
        if (ts != OC_CTRL_TIMING_NONE) {      /* the capture profile must admit every pattern */
            if (c->pattern.n_groups > d->profile.max_groups)
                return -EINVAL;
            for (uint8_t g = 0; g < c->pattern.n_groups; g++)
                if (c->pattern.groups[g] > d->profile.max_flashes)
                    return -EINVAL;
        }
        for (size_t j = 0; j < i; j++)
            if (pattern_eq(&c->pattern, &d->codes[j].pattern) ||
                strcmp(c->code_id, d->codes[j].code_id) == 0)
                return -EINVAL;
    }
    return 0;
}

/* ---------- lookup ---------- */

int oc_ctrl_lookup(const struct oc_ctrl_def *d, const struct oc_flash_pattern *p,
                   const struct oc_ctrl_code **out)
{
    if (d == nullptr || p == nullptr || out == nullptr || (d->codes == nullptr && d->n_codes != 0))
        return -EINVAL;
    for (size_t i = 0; i < d->n_codes; i++) {
        if (pattern_eq(&d->codes[i].pattern, p)) {
            *out = &d->codes[i];
            return 0;
        }
    }
    return -ENOENT;
}

int oc_ctrl_lookup_id(const struct oc_ctrl_def *d, const char *code_id,
                      const struct oc_ctrl_code **out)
{
    if (d == nullptr || code_id == nullptr || out == nullptr ||
        (d->codes == nullptr && d->n_codes != 0))
        return -EINVAL;
    for (size_t i = 0; i < d->n_codes; i++) {
        if (d->codes[i].code_id != nullptr && strcmp(d->codes[i].code_id, code_id) == 0) {
            *out = &d->codes[i];
            return 0;
        }
    }
    return -ENOENT;
}

/* ---------- digest ---------- */

static uint32_t fnv_bytes(uint32_t h, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= 16777619u;
    }
    return h;
}

static uint32_t fnv_u64(uint32_t h, uint64_t v)
{
    uint8_t b[8];
    for (int i = 0; i < 8; i++)
        b[i] = (uint8_t)(v >> (8 * i));
    return fnv_bytes(h, b, sizeof b);
}

uint32_t oc_ctrl_profile_digest(const struct oc_flash_profile *p)
{
    if (p == nullptr)
        return 0;
    uint32_t h = 2166136261u;
    h = fnv_u64(h, p->on_min_ns);
    h = fnv_u64(h, p->on_max_ns);
    h = fnv_u64(h, p->gap_min_ns);
    h = fnv_u64(h, p->gap_max_ns);
    h = fnv_u64(h, p->group_gap_min_ns);
    h = fnv_u64(h, p->group_gap_max_ns);
    h = fnv_u64(h, p->cycle_gap_min_ns);
    h = fnv_u64(h, p->cycle_gap_max_ns);
    const uint8_t tail[2] = {p->max_groups, p->max_flashes};
    return fnv_bytes(h, tail, sizeof tail);
}

const char *oc_ctrl_doc_status_name(uint8_t s)
{
    static const char *const n[] = {"?", "SYNTHETIC", "PROPOSED", "DOCUMENTED"};
    return s < sizeof n / sizeof n[0] ? n[s] : "?";
}

const char *oc_ctrl_timing_status_name(uint8_t s)
{
    static const char *const n[] = {"?", "NONE", "SYNTHETIC", "PROVISIONAL", "VALIDATED"};
    return s < sizeof n / sizeof n[0] ? n[s] : "?";
}

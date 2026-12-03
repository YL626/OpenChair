/* oc_accuracy: S10.6 (#41) diagnostic-accuracy harness driver. EVALUATION
 * TOOLING ONLY: bench/ is outside src/, so this is never part of openchair.
 *
 * Every input is SYNTHETIC/SIMULATED. Nothing here is a sensor measurement,
 * an LED-emulator recording or a wheelchair controller pattern.
 *
 * What it does. Reads scenario lines (key=value tokens, one scenario per line)
 * and, for each, renders a light stream with tests/optic_synth.h and a
 * distance stream, then delivers samples and hub events to a fresh oc_dsess in
 * receive order, exactly as the hub does (oc_fusion_on_sample /
 * oc_fusion_on_event / oc_fusion_tick, oc_dsess_poll). It prints ONE raw line
 * per scenario: RES (the oc_diag_result) or ERR (the scenario was refused).
 *
 * Ground truth is NOT here. Scenario lines carry only signal and timing
 * parameters; the expected outcome is written by the scenario generator to a
 * separate file this program never reads (bench/accuracy/accuracy.py).
 *
 * Definition. The production pipeline with its shipped defaults
 * (oc_fusion_cfg_default, oc_diag_cfg_default): no threshold is changed. The
 * controller definition is a TEST FIXTURE: the registry's SYNTHETIC_TEST
 * timing profile (copied at run time, not restated) with a larger code table,
 * so that varied patterns can be looked up. Synthetic doc and timing status:
 * oc_dsess refuses it for anything but SIMULATED input, and oc_diag can never
 * return DIAGNOSED for it. It is not a controller family.
 *
 * Exit: 0 every scenario ran; 1 at least one ERR line; 2 usage or I/O error. */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "oc_dsess.h"
#include "optic_synth.h"

#define MS SYN_MS
#define SESSION 0x5106u
#define LIGHT_INST 7u
#define DIST_INST 9u
#define T0_NS (1000 * MS)              /* absolute time of the trial's relative 0 */
#define MAX_DUR_MS 120000u             /* render limit; oc_flash's hard cap is 120 s */
#define TICK_NS (100 * MS)             /* deadline ticks after the streams end */
#define TICK_END_NS (125000 * MS)      /* > flash hard cap (120 s) + arm timeout margin */
#define MAX_LIGHT 8192u                /* >= MAX_DUR_MS / 20 ms + 1 */
#define MAX_DIST 8192u
#define MAX_ITEMS (MAX_LIGHT + MAX_DIST + 8u)
#define LINE_MAX_LEN 1024u

/* ---- fixture definition (TEST FIXTURE, SYNTHETIC; no real controller) ---- */

#define FIX_ID 0xF0ACu
#define P(...) {.n_groups = sizeof((uint8_t[]){__VA_ARGS__}), .groups = {__VA_ARGS__}}
static const struct oc_ctrl_code FIX_CODES[] = {
    {P(2, 3), OC_CTRL_CODE_SPECIFIC, "F-2-3", "fixture code (not a controller fault)", nullptr, nullptr},
    {P(1, 4), OC_CTRL_CODE_SPECIFIC, "F-1-4", "fixture code (not a controller fault)", nullptr, nullptr},
    {P(3), OC_CTRL_CODE_SPECIFIC, "F-3", "fixture code (not a controller fault)", nullptr, nullptr},
    {P(4, 1, 2), OC_CTRL_CODE_SPECIFIC, "F-4-1-2", "fixture code (not a controller fault)", nullptr, nullptr},
    {P(5), OC_CTRL_CODE_SPECIFIC, "F-5", "fixture code (not a controller fault)", nullptr, nullptr},
    {P(2, 2), OC_CTRL_CODE_CATEGORY, "F-2-2", "fixture category (not a controller fault)", nullptr, nullptr},
    {P(1, 1, 1), OC_CTRL_CODE_SPECIFIC, "F-1-1-1", "fixture code (not a controller fault)", nullptr, nullptr},
    {P(6, 2), OC_CTRL_CODE_SPECIFIC, "F-6-2", "fixture code (not a controller fault)", nullptr, nullptr},
};
#undef P

static int make_fixture(struct oc_ctrl_def *out)
{
    const struct oc_ctrl_def *s = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
    if (s == nullptr)
        return -ENOENT;
    *out = (struct oc_ctrl_def){
        .id = FIX_ID, .table_rev = 1, .name = "ACCURACY HARNESS FIXTURE (not a controller)",
        .doc_status = OC_CTRL_DOC_SYNTHETIC, .timing_status = OC_CTRL_TIMING_SYNTHETIC,
        .src = {0}, .profile = s->profile, .timing_evidence = nullptr,
        .codes = FIX_CODES, .n_codes = sizeof FIX_CODES / sizeof FIX_CODES[0]};
    return 0;
}

/* ---- scenario parameters ---- */

struct scen {
    long id;
    uint32_t seed;
    struct oc_flash_pattern groups, alt;
    long alt_cycle;                    /* cycle index showing `alt`; -1 none */
    long cycles;
    long on, gap, ggap, cgap, tjit;    /* ms */
    long lead, phase, dur;             /* ms */
    long dark, amp, noise, ramp, spike_every, spike_amp;
    long ldrop_at, ldrop_len, lstop_at, ldown_at, ldelay_at, ldelay;
    long dmm, dnoise, dper, dmove_at, dmove_mm, ddrift_dmmps;
    long ddrop_at, ddrop_len, dstop_at, ddown_at, ddelay_at, ddelay;
    long labsent, dabsent;
};

static void scen_defaults(struct scen *s)
{
    *s = (struct scen){.id = -1, .alt_cycle = -1, .cycles = 4, .on = 200, .gap = 300,
                       .ggap = 1200, .cgap = 3000, .lead = 1000, .dur = 66000,
                       .dark = 2000, .amp = 3000, .dmm = 40, .dper = 50,
                       .ldrop_at = -1, .lstop_at = -1, .ldown_at = -1, .ldelay_at = -1,
                       .dmove_at = -1, .ddrop_at = -1, .dstop_at = -1, .ddown_at = -1,
                       .ddelay_at = -1};
}

struct key {
    const char *name;
    size_t off;
    long lo, hi;
};

#define K(f, lo, hi) {#f, offsetof(struct scen, f), lo, hi}
static const struct key KEYS[] = {
    K(id, 0, 999999), K(alt_cycle, -1, 7), K(cycles, 1, 8),
    K(on, 1, 10000), K(gap, 1, 10000), K(ggap, 1, 20000), K(cgap, 1, 30000), K(tjit, 0, 500),
    K(lead, 0, 60000), K(phase, 0, 60000), K(dur, 1000, MAX_DUR_MS),
    K(dark, 0, 32000), K(amp, 0, 32000), K(noise, 0, 5000), K(ramp, -5000, 5000),
    K(spike_every, 0, 10000), K(spike_amp, -20000, 20000),
    K(ldrop_at, -1, MAX_DUR_MS), K(ldrop_len, 0, 60000), K(lstop_at, -1, MAX_DUR_MS),
    K(ldown_at, -1, MAX_DUR_MS), K(ldelay_at, -1, MAX_DUR_MS), K(ldelay, 0, 10000),
    K(dmm, 0, 255), K(dnoise, 0, 100), K(dper, 20, 1000), K(dmove_at, -1, MAX_DUR_MS),
    K(dmove_mm, -255, 255), K(ddrift_dmmps, -1000, 1000),
    K(ddrop_at, -1, MAX_DUR_MS), K(ddrop_len, 0, 60000), K(dstop_at, -1, MAX_DUR_MS),
    K(ddown_at, -1, MAX_DUR_MS), K(ddelay_at, -1, MAX_DUR_MS), K(ddelay, 0, 10000),
    K(labsent, 0, 1), K(dabsent, 0, 1),
};
#undef K
#define NKEYS (sizeof KEYS / sizeof KEYS[0])

static int parse_long(const char *v, long lo, long hi, long *out)
{
    char *end = nullptr;
    errno = 0;
    const long x = strtol(v, &end, 10);
    if (errno != 0 || end == v || *end != '\0' || x < lo || x > hi)
        return -1;
    *out = x;
    return 0;
}

static int parse_pattern(const char *v, struct oc_flash_pattern *p)
{
    *p = (struct oc_flash_pattern){0};
    const char *c = v;
    while (*c != '\0') {
        char *end = nullptr;
        errno = 0;
        const long x = strtol(c, &end, 10);
        if (errno != 0 || end == c || x < 1 || x > OC_FLASH_MAX_FLASHES ||
            p->n_groups >= OC_FLASH_MAX_GROUPS)
            return -1;
        p->groups[p->n_groups++] = (uint8_t)x;
        if (*end == ',' && end[1] != '\0')
            c = end + 1;
        else if (*end == '\0')
            c = end;
        else
            return -1;
    }
    return p->n_groups > 0 ? 0 : -1;
}

/* Parses one line into *s. On failure writes a short reason to why. */
static int parse_line(char *line, struct scen *s, const char **why)
{
    scen_defaults(s);
    bool seen[NKEYS + 3] = {false};
    bool have_groups = false;
    char *save = nullptr;
    for (char *tok = strtok_r(line, " \t", &save); tok != nullptr; tok = strtok_r(nullptr, " \t", &save)) {
        char *eq = strchr(tok, '=');
        if (eq == nullptr) {
            *why = "token without '='";
            return -1;
        }
        *eq = '\0';
        const char *k = tok, *v = eq + 1;
        if (strcmp(k, "groups") == 0 || strcmp(k, "alt") == 0 || strcmp(k, "seed") == 0) {
            const size_t slot = NKEYS + (k[0] == 'g' ? 0u : k[0] == 'a' ? 1u : 2u);
            if (seen[slot]) {
                *why = "duplicate key";
                return -1;
            }
            seen[slot] = true;
            if (k[0] == 's') {
                long x;
                if (parse_long(v, 0, (long)UINT32_MAX, &x) != 0) {
                    *why = "bad seed";
                    return -1;
                }
                s->seed = (uint32_t)x;
            } else if (parse_pattern(v, k[0] == 'g' ? &s->groups : &s->alt) != 0) {
                *why = "bad pattern";
                return -1;
            } else if (k[0] == 'g') {
                have_groups = true;
            }
            continue;
        }
        size_t i = 0;
        while (i < NKEYS && strcmp(KEYS[i].name, k) != 0)
            i++;
        if (i == NKEYS) {
            *why = "unknown key";
            return -1;
        }
        if (seen[i]) {
            *why = "duplicate key";
            return -1;
        }
        seen[i] = true;
        long x;
        if (parse_long(v, KEYS[i].lo, KEYS[i].hi, &x) != 0) {
            *why = "value out of range";
            return -1;
        }
        memcpy((char *)s + KEYS[i].off, &x, sizeof x);
    }
    if (s->id < 0) {
        *why = "missing id";
        return -1;
    }
    if (!have_groups) {
        *why = "missing groups";
        return -1;
    }
    if (s->alt_cycle >= 0 && (s->alt.n_groups == 0 || s->alt_cycle >= s->cycles)) {
        *why = "alt_cycle without alt or beyond cycles";
        return -1;
    }
    if (s->tjit * 2 >= s->on || s->tjit * 2 >= s->gap) {
        *why = "tjit must be < half of on and gap";
        return -1;
    }
    return 0;
}

/* ---- stream construction ---- */

struct item {
    uint64_t rx_ns;
    uint8_t kind;                      /* 0 sample, 1 event */
    uint8_t order;                     /* tie-break: events, light, distance */
    uint32_t idx;
    struct oc_hub_event ev;
};

static struct oc_sample LS[MAX_LIGHT], DS[MAX_DIST];
static uint64_t LRX[MAX_LIGHT], DRX[MAX_DIST];
static struct item IT[MAX_ITEMS];
static struct syn_led LED;

static int32_t jit(uint32_t *rng, long a)
{
    return syn_sym(rng, (int32_t)a);
}

/* The LED schedule: `cycles` repetitions starting at lead - phase (ms, may be
 * negative), each interval jittered by +/- tjit (seeded, independent of the
 * sample noise stream). */
static int build_led(const struct scen *s)
{
    syn_led_clear(&LED);
    uint32_t rng = s->seed ^ 0x9E3779B9u;
    int64_t t = ((int64_t)s->lead - (int64_t)s->phase) * (int64_t)MS;
    for (long c = 0; c < s->cycles; c++) {
        const struct oc_flash_pattern *p = c == s->alt_cycle ? &s->alt : &s->groups;
        for (uint8_t g = 0; g < p->n_groups; g++) {
            for (uint8_t f = 0; f < p->groups[g]; f++) {
                const int64_t a = t, b = t + (int64_t)(s->on + jit(&rng, s->tjit)) * (int64_t)MS;
                if (b > 0 && !syn_led_add(&LED, (uint64_t)(a < 0 ? 0 : a), (uint64_t)b))
                    return -1;
                t = b;
                if (f + 1u < p->groups[g])
                    t += (int64_t)(s->gap + jit(&rng, s->tjit)) * (int64_t)MS;
            }
            if (g + 1u < p->n_groups)
                t += (int64_t)(s->ggap + jit(&rng, s->tjit)) * (int64_t)MS;
        }
        t += (int64_t)(s->cgap + jit(&rng, s->tjit)) * (int64_t)MS;
    }
    return 0;
}

static bool in_window(long rel_ms_x1000, long at, long len)
{
    return at >= 0 && rel_ms_x1000 >= at * 1000 && rel_ms_x1000 < (at + len) * 1000;
}

static bool after(long rel_us, long at)
{
    return at >= 0 && rel_us >= at * 1000;
}

/* Renders the light stream; drops, stop and down remove samples (seq numbers
 * keep counting, so a removed sample is a seq gap, as on the wire). */
static size_t render_light(const struct scen *s)
{
    if (s->labsent)
        return 0;
    struct syn_cfg c = syn_cfg_clean();
    c.t0_ns = T0_NS;
    c.dark = (int32_t)s->dark;
    c.amp = (int32_t)s->amp;
    c.noise = (int32_t)s->noise;
    c.ramp_per_s = (int32_t)s->ramp;
    c.spike_every = (uint32_t)s->spike_every;
    c.spike_amp = (int32_t)s->spike_amp;
    c.seed = s->seed;
    static struct oc_sample tmp[MAX_LIGHT];
    const size_t n = syn_render(&c, &LED, (uint64_t)s->dur * MS, tmp, MAX_LIGHT);
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        const long rel_us = (long)((tmp[i].t_mono_ns - T0_NS) / 1000u);
        if (in_window(rel_us, s->ldrop_at, s->ldrop_len) || after(rel_us, s->lstop_at) ||
            after(rel_us, s->ldown_at))
            continue;
        LS[k] = tmp[i];
        LRX[k] = tmp[i].t_mono_ns + MS + (after(rel_us, s->ldelay_at) ? (uint64_t)s->ldelay * MS : 0);
        k++;
    }
    return k;
}

static size_t render_distance(const struct scen *s)
{
    if (s->dabsent)
        return 0;
    uint32_t rng = s->seed ^ 0x85EBCA6Bu;
    size_t k = 0;
    for (uint32_t i = 0;; i++) {
        const uint64_t rel_ns = 5 * MS + (uint64_t)i * (uint64_t)s->dper * MS;
        if (rel_ns >= (uint64_t)s->dur * MS)
            break;
        if (k >= MAX_DIST)
            return SIZE_MAX;
        const long rel_us = (long)(rel_ns / 1000u);
        int64_t v = s->dmm + jit(&rng, s->dnoise);
        if (after(rel_us, s->dmove_at))
            v += s->dmove_mm;
        v += (int64_t)s->ddrift_dmmps * rel_us / 10000000;   /* 0.1 mm/s x us */
        if (v < 0)
            v = 0;
        if (v > OC_FUSION_DIST_MM_MAX)
            v = OC_FUSION_DIST_MM_MAX;
        if (in_window(rel_us, s->ddrop_at, s->ddrop_len) || after(rel_us, s->dstop_at) ||
            after(rel_us, s->ddown_at))
            continue;
        DS[k] = (struct oc_sample){.t_mono_ns = T0_NS + rel_ns, .seq = i, .source = OC_SOURCE_DISTANCE,
                                   .origin = OC_ORIGIN_SIMULATED, .status = OC_ST_OK, .value = (int32_t)v};
        DRX[k] = DS[k].t_mono_ns + MS + (after(rel_us, s->ddelay_at) ? (uint64_t)s->ddelay * MS : 0);
        k++;
    }
    return k;
}

static int cmp_item(const void *a, const void *b)
{
    const struct item *x = a, *y = b;
    if (x->rx_ns != y->rx_ns)
        return x->rx_ns < y->rx_ns ? -1 : 1;
    if (x->order != y->order)
        return x->order < y->order ? -1 : 1;
    return x->idx < y->idx ? -1 : x->idx > y->idx ? 1 : 0;
}

static size_t add_event(size_t n, uint64_t rx, enum oc_hub_event_kind kind, uint8_t src, uint32_t inst)
{
    IT[n] = (struct item){.rx_ns = rx, .kind = 1, .order = 0, .idx = (uint32_t)n,
                          .ev = {.kind = kind, .source = src, .instance = inst, .generation = 1}};
    return n + 1;
}

/* ---- one trial ---- */

struct trial {
    bool have;
    struct oc_diag_result r;
    uint64_t light_fed, dist_fed;
};

static int feed_sample(struct oc_dsess *d, const struct oc_sample *x, uint64_t now, uint32_t *last_seq,
                       bool *have_last)
{
    const bool light = x->source == OC_SOURCE_LIGHT;
    const struct oc_hub_sample_info in = {
        .sample = x, .session_id = SESSION, .instance = light ? LIGHT_INST : DIST_INST, .generation = 1,
        .source = x->source, .origin = x->origin,
        .gap = *have_last ? x->seq - *last_seq - 1u : 0u, .first_of_instance = !*have_last,
        .first_on_connection = !*have_last, .hub_rx_ns = now};
    *last_seq = x->seq;
    *have_last = true;
    return oc_fusion_on_sample(oc_dsess_fusion(d), &in, now);
}

static int run_trial(const struct scen *s, const struct oc_ctrl_def *def, struct trial *t)
{
    *t = (struct trial){0};
    if (build_led(s) != 0)
        return -E2BIG;
    const size_t nl = render_light(s);
    const size_t nd = render_distance(s);
    if (nd == SIZE_MAX)
        return -E2BIG;
    size_t n = 0;
    if (!s->labsent)
        n = add_event(n, T0_NS, OC_HUB_EV_SOURCE_UP, OC_SOURCE_LIGHT, LIGHT_INST);
    if (!s->dabsent)
        n = add_event(n, T0_NS, OC_HUB_EV_SOURCE_UP, OC_SOURCE_DISTANCE, DIST_INST);
    if (!s->labsent && s->ldown_at >= 0)
        n = add_event(n, T0_NS + (uint64_t)s->ldown_at * MS, OC_HUB_EV_SOURCE_DOWN, OC_SOURCE_LIGHT, LIGHT_INST);
    if (!s->dabsent && s->ddown_at >= 0)
        n = add_event(n, T0_NS + (uint64_t)s->ddown_at * MS, OC_HUB_EV_SOURCE_DOWN, OC_SOURCE_DISTANCE, DIST_INST);
    for (size_t i = 0; i < nl; i++)
        IT[n++] = (struct item){.rx_ns = LRX[i], .kind = 0, .order = 1, .idx = (uint32_t)i};
    for (size_t i = 0; i < nd; i++)
        IT[n++] = (struct item){.rx_ns = DRX[i], .kind = 0, .order = 2, .idx = (uint32_t)i};
    qsort(IT, n, sizeof IT[0], cmp_item);

    static struct oc_dsess D;
    struct oc_dsess_cfg c;
    memset(&c, 0, sizeof c);
    c.def = def;
    oc_fusion_cfg_default(&c.fusion);
    oc_diag_cfg_default(&c.diag);
    c.input_origin = OC_ORIGIN_SIMULATED;
    c.calibration_validated = false;
    c.session_id = SESSION;
    c.hub_instance = 1;
    int rc = oc_dsess_init(&D, &c);
    if (rc != 0)
        return rc;
    /* the attempt is requested at the trial's time 0, before any sample arrives */
    rc = oc_dsess_begin(&D, T0_NS);
    if (rc != 0)
        return rc;
    uint32_t lseq = 0, dseq = 0;
    bool lhave = false, dhave = false;
    uint64_t last_now = T0_NS;
    for (size_t i = 0; i < n && !t->have; i++) {
        const struct item *it = &IT[i];
        last_now = it->rx_ns;
        if (it->kind == 1) {
            rc = oc_fusion_on_event(oc_dsess_fusion(&D), &it->ev, it->rx_ns);
        } else if (it->order == 1) {
            rc = feed_sample(&D, &LS[it->idx], it->rx_ns, &lseq, &lhave);
            t->light_fed++;
        } else {
            rc = feed_sample(&D, &DS[it->idx], it->rx_ns, &dseq, &dhave);
            t->dist_fed++;
        }
        if (rc != 0)
            return rc;
        t->have = oc_dsess_poll(&D, &t->r) == 1;
    }
    /* streams ended: let the time-based deadlines fire */
    for (uint64_t now = last_now + TICK_NS; !t->have && now <= T0_NS + TICK_END_NS; now += TICK_NS) {
        rc = oc_fusion_tick(oc_dsess_fusion(&D), now);
        if (rc != 0)
            return rc;
        t->have = oc_dsess_poll(&D, &t->r) == 1;
    }
    return 0;
}

/* ---- output ---- */

static const char *flash_reason_name(uint8_t r)
{
    static const char *const n[] = {"NONE", "DISCONTINUITY", "IDENTITY_CHANGED", "CONFLICT",
                                    "TIMEOUT_NO_SIGNAL", "TIMEOUT_NO_BOUNDARY",
                                    "TIMEOUT_INCOMPLETE", "TIMEOUT_NO_AGREEMENT"};
    static_assert(sizeof n / sizeof n[0] == OC_FR_TIMEOUT_NO_AGREEMENT + 1);
    return r < sizeof n / sizeof n[0] ? n[r] : "?";
}

static void put_pattern(FILE *f, bool have, const struct oc_flash_pattern *p)
{
    if (!have || p->n_groups == 0) {
        fputc('-', f);
        return;
    }
    for (uint8_t g = 0; g < p->n_groups && g < OC_FLASH_MAX_GROUPS; g++)
        fprintf(f, g == 0 ? "%u" : ",%u", (unsigned)p->groups[g]);
}

static uint64_t rel_ms(uint64_t t)
{
    return t >= T0_NS ? (t - T0_NS) / MS : 0;
}

static void print_res(const struct scen *s, const struct oc_ctrl_def *def, const struct trial *t)
{
    if (!t->have) {
        printf("RES id=%ld outcome=NONE pattern=- code_id=- light_fed=%" PRIu64 " dist_fed=%" PRIu64 "\n",
               s->id, t->light_fed, t->dist_fed);
        return;
    }
    const struct oc_diag_result *r = &t->r;
    const char *code_id = "-";
    if (r->code_index >= 0 && (size_t)r->code_index < def->n_codes)
        code_id = def->codes[r->code_index].code_id;
    printf("RES id=%ld outcome=%s pattern=", s->id, oc_diag_outcome_name(r->outcome));
    put_pattern(stdout, r->have_pattern, &r->pattern);
    printf(" code_id=%s code_index=%d fusion_state=%s fusion_reason=%s fusion_detail=%u flash_reason=%s"
           " guidance=%s origin=%u ctrl_id=0x%04X diagnosis=%d position=%s dist_min=%" PRId32
           " dist_max=%" PRId32 " covering=%" PRIu32 " t_capture_ms=%" PRIu64 " t_candidate_ms=%" PRIu64
           " t_decided_ms=%" PRIu64 " light_fed=%" PRIu64 " dist_fed=%" PRIu64 "\n",
           code_id, (int)r->code_index, oc_fusion_state_name(r->fusion_state),
           oc_fusion_reason_name(r->fusion_reason), (unsigned)r->fusion_detail,
           flash_reason_name(r->flash_reason), oc_diag_guidance_name(r->guidance), (unsigned)r->origin,
           (unsigned)r->ctrl_id, oc_diag_is_diagnosis(r) ? 1 : 0, oc_position_state_name(r->position_state),
           r->dist_min_mm, r->dist_max_mm, r->dist_covering, rel_ms(r->t_capture_ns),
           rel_ms(r->t_candidate_ns), rel_ms(r->t_decided_ns), t->light_fed, t->dist_fed);
}

static void list_codes(const struct oc_ctrl_def *def)
{
    for (size_t i = 0; i < def->n_codes; i++) {
        printf("CODE index=%zu code_id=%s pattern=", i, def->codes[i].code_id);
        put_pattern(stdout, true, &def->codes[i].pattern);
        putchar('\n');
    }
    const struct oc_flash_profile *p = &def->profile;
    printf("PROFILE on_ms=%" PRIu64 "..%" PRIu64 " gap_ms=%" PRIu64 "..%" PRIu64 " ggap_ms=%" PRIu64
           "..%" PRIu64 " cgap_ms=%" PRIu64 "..%" PRIu64 " max_groups=%u max_flashes=%u\n",
           (uint64_t)(p->on_min_ns / MS), (uint64_t)(p->on_max_ns / MS), (uint64_t)(p->gap_min_ns / MS), (uint64_t)(p->gap_max_ns / MS),
           (uint64_t)(p->group_gap_min_ns / MS), (uint64_t)(p->group_gap_max_ns / MS), (uint64_t)(p->cycle_gap_min_ns / MS),
           (uint64_t)(p->cycle_gap_max_ns / MS), (unsigned)p->max_groups, (unsigned)p->max_flashes);
}

/* --schedules: the exact LED intervals a scenario renders (us relative to the
 * trial's time 0), for replay by a physical LED emulator (LED_EMULATOR.md). */
static void print_schedule(const struct scen *s)
{
    printf("SCHED id=%ld n=%zu us=", s->id, LED.n);
    for (size_t i = 0; i < LED.n; i++)
        printf(i == 0 ? "%" PRIu64 "-%" PRIu64 : ",%" PRIu64 "-%" PRIu64, (uint64_t)(LED.on_ns[i] / 1000u),
               (uint64_t)(LED.off_ns[i] / 1000u));
    if (LED.n == 0)
        putchar('-');
    putchar('\n');
}

static int usage(void)
{
    fprintf(stderr, "usage: oc_accuracy --scenarios FILE | --schedules FILE | --list-codes\n");
    return 2;
}

int main(int argc, char **argv)
{
    struct oc_ctrl_def def;
    struct oc_pulse_cfg pc;
    oc_pulse_cfg_default(&pc);
    if (make_fixture(&def) != 0 || oc_ctrl_check(&def, &pc) != 0) {
        fprintf(stderr, "oc_accuracy: fixture definition invalid\n");
        return 2;
    }
    if (argc == 2 && strcmp(argv[1], "--list-codes") == 0) {
        list_codes(&def);
        return 0;
    }
    if (argc != 3 || (strcmp(argv[1], "--scenarios") != 0 && strcmp(argv[1], "--schedules") != 0))
        return usage();
    const bool schedules = strcmp(argv[1], "--schedules") == 0;
    FILE *f = fopen(argv[2], "r");
    if (f == nullptr) {
        fprintf(stderr, "oc_accuracy: %s: %s\n", argv[2], strerror(errno));
        return 2;
    }
    if (!schedules)
        printf("HARNESS tool=oc_accuracy input=SIMULATED fixture=0x%04X profile_digest=0x%08" PRIX32
           " calibration_validated=0\n", (unsigned)def.id, oc_ctrl_profile_digest(&def.profile));
    char line[LINE_MAX_LEN + 2];
    int errs = 0;
    long lineno = 0;
    while (fgets(line, sizeof line, f) != nullptr) {
        lineno++;
        const size_t len = strlen(line);
        if (len > 0 && line[len - 1] != '\n' && !feof(f)) {
            printf("ERR line=%ld why=line_too_long\n", lineno);
            errs++;
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {
            }
            continue;
        }
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '\0' || line[0] == '#')
            continue;
        struct scen s;
        const char *why = "?";
        if (parse_line(line, &s, &why) != 0) {
            printf("ERR line=%ld why=\"%s\"\n", lineno, why);
            errs++;
            continue;
        }
        if (schedules) {
            if (build_led(&s) != 0) {
                printf("ERR line=%ld id=%ld why=\"too many LED intervals\"\n", lineno, s.id);
                errs++;
            } else {
                print_schedule(&s);
            }
            continue;
        }
        static struct trial t;
        const int rc = run_trial(&s, &def, &t);
        if (rc != 0) {
            printf("ERR line=%ld id=%ld why=\"trial failed: %s\"\n", lineno, s.id, strerror(-rc));
            errs++;
            continue;
        }
        print_res(&s, &def, &t);
    }
    const bool rerr = ferror(f) != 0;
    if (fclose(f) != 0 || rerr) {
        fprintf(stderr, "oc_accuracy: read error\n");
        return 2;
    }
    if (fflush(stdout) != 0 || ferror(stdout)) {
        fprintf(stderr, "oc_accuracy: write error\n");
        return 2;
    }
    return errs == 0 ? 0 : 1;
}

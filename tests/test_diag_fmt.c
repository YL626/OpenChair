/* Tests for oc_diag_fmt (S7.2, include/oc_diag_fmt.h): the diagnostic result
 * payload codec and its provenance. Results come from the S7.1 decision on
 * SYNTHETIC/registry definitions and hand-built fusion results; nothing here
 * is hardware or controller evidence. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_diag_fmt.h"
#include "same_fields.h"

static int failures;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

#define RUN(test)                          \
    do {                                   \
        fprintf(stderr, "== %s\n", #test); \
        test();                            \
    } while (0)

#define MS 1000000ull

static struct oc_diag_result auto_result(void)
{
    const struct oc_ctrl_def *d = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
    struct oc_diag_result o;
    memset(&o, 0, sizeof o);
    if (d == nullptr)
        return o;
    struct oc_fusion_result fr;
    memset(&fr, 0, sizeof fr);
    fr.state = OC_FUS_ACCEPTED;
    fr.origin = OC_ORIGIN_SIMULATED;
    fr.attempt = 3;
    fr.t_request_ns = 0x0102030405060708ull;
    fr.t_capture_ns = 2 * MS;
    fr.t_candidate_ns = 20 * MS;
    fr.t_decided_ns = 21 * MS;
    fr.light = (struct oc_fusion_key){true, 0x5333c0de00000001ull, 7, 2, OC_ORIGIN_SIMULATED};
    fr.distance = (struct oc_fusion_key){true, 0x5333c0de00000001ull, 9, 1, OC_ORIGIN_SIMULATED};
    fr.dist_min_mm = -3;              /* negative values must survive */
    fr.dist_max_mm = 42;
    fr.dist_covering = 401;
    fr.dist_max_spacing_ns = 51 * MS;
    fr.position.state = OC_POS_STABLE;
    fr.flash.pattern = (struct oc_flash_pattern){.n_groups = 2, .groups = {2, 3}};
    fr.flash.quality = (struct oc_pulse_quality){.flags = OC_PQ_SNR_LOW, .state = 2, .level = 1,
                                                 .last_brk = 0, .origin = OC_ORIGIN_SIMULATED,
                                                 .last_t_ns = 20 * MS, .baseline = 2000,
                                                 .envelope_hi = 5000, .contrast = 3000,
                                                 .noise = -7, .last_value = -12};
    fr.flash.quality_age_ns = 5 * MS;
    const struct oc_diag_capture_ctx x = {
        .ctrl_id = d->id, .table_rev = d->table_rev,
        .profile_digest = oc_ctrl_profile_digest(&d->profile),
        .session_id = 0x5333c0de00000001ull, .hub_instance = 11};
    struct oc_diag_cfg cfg;
    oc_diag_cfg_default(&cfg);
    CHECK(oc_diag_from_fusion(&cfg, &fr, &x, d, &o) == 0);
    CHECK(o.outcome == OC_DIAG_TEST_MATCH);
    return o;
}

static struct oc_diag_result manual_result(void)
{
    struct oc_diag_result o;
    memset(&o, 0, sizeof o);
    const struct oc_ctrl_def *sh = oc_ctrl_find(OC_CTRL_ID_SHARK, 1);
    if (sh != nullptr)
        CHECK(oc_diag_manual(sh, "3", 777, &o) == 0);
    o.session_id = 0x5333c0de00000001ull;
    o.hub_instance = 11;
    return o;
}

static void test_round_trip(void)
{
    const struct oc_diag_result src[2] = {auto_result(), manual_result()};
    for (int k = 0; k < 2; k++) {
        uint8_t buf[OC_DIAG_FMT_SIZE + 8];
        memset(buf, 0xCC, sizeof buf);
        CHECK(oc_diag_encode(&src[k], buf, sizeof buf) == (int)OC_DIAG_FMT_SIZE);
        CHECK(buf[OC_DIAG_FMT_SIZE] == 0xCC);                /* nothing written past the payload */
        struct oc_prov p;
        CHECK(oc_diag_prov(&src[k], &p) == 0);
        struct oc_diag_result back;
        CHECK(oc_diag_decode(buf, OC_DIAG_FMT_SIZE, &p, &back) == 0);
        CHECK(same_diag_result(&back, &src[k]));          /* decoded value, not padding bytes */
        CHECK(oc_diag_decode(buf, OC_DIAG_FMT_SIZE, nullptr, &back) == 0);
    }
}

static void test_golden_bytes(void)
{
    const struct oc_diag_result r = auto_result();
    uint8_t b[OC_DIAG_FMT_SIZE];
    CHECK(oc_diag_encode(&r, b, sizeof b) == (int)OC_DIAG_FMT_SIZE);
    CHECK(b[0] == 1 && b[1] == OC_DIAG_AUTO && b[2] == OC_DIAG_TEST_MATCH);
    CHECK(b[3] == OC_GUIDE_NONE && b[4] == OC_ORIGIN_SIMULATED);
    CHECK(b[5] == OC_CTRL_DOC_SYNTHETIC && b[6] == OC_CTRL_TIMING_SYNTHETIC);
    CHECK(b[7] == 0x02);                                      /* have_pattern, not calibrated */
    CHECK(b[8] == 0x01 && b[9] == 0xF0 && b[10] == 0x01 && b[11] == 0x00);   /* 0xF001, rev 1 */
    CHECK(b[12] == 0xC7 && b[13] == 0x7C && b[14] == 0x0C && b[15] == 0x90); /* digest 0x900c7cc7 */
    CHECK(b[16] == 0x00 && b[17] == 0x00);                    /* code index 0 */
    CHECK(b[18] == 2 && b[19] == 2 && b[20] == 3 && b[21] == 0 && b[26] == 0);
    CHECK(b[27] == OC_FUS_ACCEPTED && b[31] == OC_POS_STABLE);
    CHECK(b[32] == 0x01 && b[39] == 0x53);                    /* session id LE */
    CHECK(b[40] == 11 && b[44] == 3);                         /* hub instance, attempt */
    CHECK(b[48 + 8] == 7 && b[48 + 12] == 2 && b[48 + 17] == 1);   /* light key */
    CHECK(b[116] == 0xF9 && b[117] == 0xFF && b[118] == 0xFF && b[119] == 0xFF);   /* noise -7 */
    CHECK(b[132] == 0xFD && b[135] == 0xFF);                  /* dist_min -3 */
    for (int i = 0; i < 8; i++)
        CHECK(b[152 + i] == (uint8_t)(8 - i));                /* t_request 0x0102030405060708 LE */
    const struct oc_diag_result m = manual_result();
    CHECK(oc_diag_encode(&m, b, sizeof b) == (int)OC_DIAG_FMT_SIZE);
    CHECK(b[1] == OC_DIAG_MANUAL && b[2] == OC_DIAG_MANUAL_UNVERIFIED && b[4] == OC_ORIGIN_NONE);
    CHECK(b[16] == 0xFF && b[17] == 0xFF && b[18] == 0 && b[7] == 0);   /* no code, no pattern */
    CHECK(b[27] == 0);                                        /* no fusion data */
    CHECK(b[184] == 0x09 && b[185] == 0x03);                  /* t_entered 777 */
}

static void test_provenance(void)
{
    struct oc_prov p;
    const struct oc_diag_result a = auto_result(), m = manual_result();
    /* on-disk emitter numbers (oc_emitter.h, format v1): fixed forever */
    CHECK(OC_EMIT_LIGHT_READER == 1 && OC_EMIT_DISTANCE_READER == 2 && OC_EMIT_HUB_DIAG == 3 &&
          OC_EMIT_MANUAL_ENTRY == 4);
    CHECK(oc_diag_prov(&a, &p) == 0);
    CHECK(p.kind == OC_KIND_DERIVED && p.origin == OC_ORIGIN_SIMULATED &&
          p.emitter == OC_EMIT_HUB_DIAG && p.flags == 0 && p.instance == 11 &&
          p.session_id == 0x5333c0de00000001ull);
    CHECK(oc_diag_prov(&m, &p) == 0);
    CHECK(p.kind == OC_KIND_SYSTEM && p.origin == OC_ORIGIN_NONE && p.emitter == OC_EMIT_MANUAL_ENTRY);
    struct oc_diag_result bad = a;
    bad.method = 0;
    CHECK(oc_diag_prov(&bad, &p) == -EINVAL);
    CHECK(oc_diag_prov(nullptr, &p) == -EINVAL);
    CHECK(oc_diag_prov(&a, nullptr) == -EINVAL);
}

static void test_encode_rejects(void)
{
    uint8_t b[OC_DIAG_FMT_SIZE];
    const struct oc_diag_result a = auto_result(), m = manual_result();
    CHECK(oc_diag_encode(nullptr, b, sizeof b) == -EINVAL);
    CHECK(oc_diag_encode(&a, nullptr, sizeof b) == -EINVAL);
    CHECK(oc_diag_encode(&a, b, OC_DIAG_FMT_SIZE - 1) == -ENOSPC);
#define BAD(base, stmt)                                        \
    do {                                                       \
        struct oc_diag_result r = (base);                      \
        stmt;                                                  \
        CHECK(oc_diag_encode(&r, b, sizeof b) == -EINVAL);     \
    } while (0)
    BAD(a, r.method = 0);
    BAD(a, r.method = 3);
    BAD(a, r.outcome = 0);
    BAD(a, r.outcome = OC_DIAG_OUTCOME_COUNT);
    BAD(a, r.outcome = OC_DIAG_MANUAL_DOCUMENTED);            /* manual outcome, AUTO method */
    BAD(m, r.outcome = OC_DIAG_DIAGNOSED);                    /* auto outcome, MANUAL method */
    BAD(a, r.guidance = 0);
    BAD(a, r.guidance = OC_GUIDE_COUNT);
    BAD(a, r.origin = 0);
    BAD(a, r.origin = 6);
    BAD(a, r.origin = OC_ORIGIN_NONE);                        /* AUTO needs a sensor origin */
    BAD(m, r.origin = OC_ORIGIN_LIVE);                        /* MANUAL never claims a sensor */
    BAD(m, r.fusion_state = OC_FUS_ACCEPTED);
    BAD(a, r.fusion_state = 0);
    BAD(a, r.fusion_state = 8);
    BAD(a, r.doc_status = 0);
    BAD(a, r.timing_status = 5);
    BAD(a, r.ctrl_id = 0);
    BAD(a, r.table_rev = 0);
    BAD(a, r.code_index = -2);
    BAD(a, r.pattern.n_groups = 0);
    BAD(a, r.pattern.n_groups = 9);
    BAD(a, r.pattern.groups[5] = 1);                          /* beyond n_groups */
    BAD(a, r.pattern.groups[0] = 0);
    BAD(a, r.pattern.groups[1] = 17);
    BAD(a, r.have_pattern = false);                           /* code index without pattern */
    BAD(m, r.pattern.n_groups = 1);                           /* pattern bytes without the flag */
    BAD(a, r.light.origin = 9);
#undef BAD
}

static void test_decode_rejects(void)
{
    const struct oc_diag_result a = auto_result();
    uint8_t good[OC_DIAG_FMT_SIZE + 1], b[OC_DIAG_FMT_SIZE + 1];
    CHECK(oc_diag_encode(&a, good, sizeof good) == (int)OC_DIAG_FMT_SIZE);
    struct oc_prov p;
    CHECK(oc_diag_prov(&a, &p) == 0);
    struct oc_diag_result out, before;
    memset(&out, 0x77, sizeof out);
    memcpy(&before, &out, sizeof out);   /* byte snapshot: untouched on error */
    CHECK(oc_diag_decode(good, OC_DIAG_FMT_SIZE - 1, &p, &out) == -EMSGSIZE);
    CHECK(oc_diag_decode(good, OC_DIAG_FMT_SIZE + 1, &p, &out) == -EMSGSIZE);
    CHECK(oc_diag_decode(nullptr, OC_DIAG_FMT_SIZE, &p, &out) == -EINVAL);
    CHECK(oc_diag_decode(good, OC_DIAG_FMT_SIZE, &p, nullptr) == -EINVAL);
    memcpy(b, good, sizeof b);
    b[0] = 2;
    CHECK(oc_diag_decode(b, OC_DIAG_FMT_SIZE, &p, &out) == -EPROTONOSUPPORT);
    /* single-byte corruptions that must be rejected */
    const struct { size_t off; uint8_t v; } C[] = {
        {1, 0}, {1, 3}, {2, 0}, {2, OC_DIAG_OUTCOME_COUNT}, {3, 0}, {3, OC_GUIDE_COUNT}, {4, 0},
        {4, 6}, {4, OC_ORIGIN_NONE}, {5, 0}, {5, 4}, {6, 0}, {6, 5}, {7, 0x04}, {7, 0x80},
        {7, 0x00} /* clears have_pattern while a code index is set */, {9, 0} /* id 0, see below */,
        {10, 0}, {17, 0x80} /* code index < -1 */, {18, 0}, {18, 9}, {19, 0}, {20, 17},
        {21, 1} /* group beyond n_groups */, {26, 1}, {27, 0}, {27, 8},
        {48 + 16, 9}, {48 + 17, 2}, {48 + 18, 1}, {68 + 19, 1},
    };
    for (size_t i = 0; i < sizeof C / sizeof C[0]; i++) {
        memcpy(b, good, sizeof b);
        b[C[i].off] = C[i].v;
        if (C[i].off == 9) {                                  /* make the id 0 */
            b[8] = 0;
            b[9] = 0;
        }
        if (C[i].off == 10)
            b[11] = 0;                                        /* table_rev 0 */
        int rc = oc_diag_decode(b, OC_DIAG_FMT_SIZE, &p, &out);
        if (rc != -EBADMSG)
            fprintf(stderr, "  corruption at %zu=%u: rc %d\n", C[i].off, C[i].v, rc);
        CHECK(rc == -EBADMSG);
    }
    CHECK(memcmp(&out, &before, sizeof out) == 0);            /* untouched on every error */
    /* provenance must agree with the payload */
    struct oc_prov q;
#define BADP(stmt)                                                            \
    do {                                                                      \
        q = p;                                                                \
        stmt;                                                                 \
        CHECK(oc_diag_decode(good, OC_DIAG_FMT_SIZE, &q, &out) == -EBADMSG);  \
    } while (0)
    BADP(q.kind = OC_KIND_SENSOR);
    BADP(q.kind = OC_KIND_SYSTEM);
    BADP(q.origin = OC_ORIGIN_LIVE);                          /* a SIMULATED result never reads LIVE */
    BADP(q.emitter = OC_EMIT_MANUAL_ENTRY);
    BADP(q.emitter = 1);
    BADP(q.flags = OC_PROV_INJECTED);
    BADP(q.instance = 12);
    BADP(q.session_id ^= 1);
#undef BADP
    CHECK(memcmp(&out, &before, sizeof out) == 0);
}

int main(void)
{
    RUN(test_round_trip);
    RUN(test_golden_bytes);
    RUN(test_provenance);
    RUN(test_encode_rejects);
    RUN(test_decode_rejects);
    if (failures != 0) {
        fprintf(stderr, "test_diag_fmt: %d failure(s) [SYNTHETIC]\n", failures);
        return 1;
    }
    fprintf(stderr, "test_diag_fmt: all passed [SYNTHETIC]\n");
    return 0;
}

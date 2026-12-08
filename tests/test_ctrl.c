/* Tests for oc_ctrl (S7.1, include/oc_ctrl.h).
 *
 * The definitions built here are TEST FIXTURES: they describe no real
 * controller, and their timings and texts mean nothing. The registry checks
 * pin what the shipped registry may and may not contain. Nothing here is
 * hardware or controller evidence. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_ctrl.h"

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

static struct oc_pulse_cfg PULSE;

static const struct oc_flash_profile TEST_PROF = {
    .on_min_ns = 100 * MS, .on_max_ns = 400 * MS,
    .gap_min_ns = 150 * MS, .gap_max_ns = 500 * MS,
    .group_gap_min_ns = 900 * MS, .group_gap_max_ns = 1600 * MS,
    .cycle_gap_min_ns = 2500 * MS, .cycle_gap_max_ns = 6000 * MS,
    .max_groups = OC_FLASH_MAX_GROUPS, .max_flashes = OC_FLASH_MAX_FLASHES,
};

#define PAT1(a) {.n_groups = 1, .groups = {(a)}}
#define PAT2(a, b) {.n_groups = 2, .groups = {(a), (b)}}

static const struct oc_ctrl_code FIX_CODES[] = {
    {PAT2(2, 3), OC_CTRL_CODE_SPECIFIC, "A", "fixture text A", nullptr, "fixture p.1"},
    {PAT1(4), OC_CTRL_CODE_CATEGORY, "B", "fixture category B", "fixture note", "fixture p.2"},
};

static const struct oc_ctrl_source FIX_SRC = {
    .manufacturer = "TEST FIXTURE", .models = "none", .document = "none",
    .revision = "none", .origin_ref = "tests/test_ctrl.c", .led = "none"};

/* A fully "valid" fixture: exercises the checks only. */
static struct oc_ctrl_def fixture(void)
{
    return (struct oc_ctrl_def){
        .id = 0x7001, .table_rev = 1, .name = "fixture",
        .doc_status = OC_CTRL_DOC_DOCUMENTED, .timing_status = OC_CTRL_TIMING_VALIDATED,
        .src = FIX_SRC, .profile = TEST_PROF, .timing_evidence = "fixture evidence",
        .codes = FIX_CODES, .n_codes = 2};
}

static void test_registry_contents(void)
{
    size_t n = 0;
    const struct oc_ctrl_def *r = oc_ctrl_registry(&n);
    CHECK(r != nullptr && n >= 2);
    if (r == nullptr)
        return;
    for (size_t i = 0; i < n; i++) {
        CHECK(oc_ctrl_check(&r[i], &PULSE) == 0);
        /* the shipped registry never enables automatic LIVE diagnosis */
        CHECK(!(r[i].doc_status == OC_CTRL_DOC_DOCUMENTED &&
                r[i].timing_status == OC_CTRL_TIMING_VALIDATED));
        for (size_t j = i + 1; j < n; j++)
            CHECK(!(r[i].id == r[j].id && r[i].table_rev == r[j].table_rev));
    }
}

/* SHARK is a PROPOSED transcription with no timing; see docs/controllers/shark.md. */
static void test_registry_shark(void)
{
    const struct oc_ctrl_def *d = oc_ctrl_find(OC_CTRL_ID_SHARK, 1);
    CHECK(d != nullptr);
    if (d == nullptr)
        return;
    CHECK(d->doc_status == OC_CTRL_DOC_PROPOSED);
    CHECK(d->timing_status == OC_CTRL_TIMING_NONE);
    CHECK(oc_ctrl_profile_digest(&d->profile) == 0xe4a5accdu);   /* all-zero profile */
    CHECK(strstr(d->src.manufacturer, "Dynamic Controls") != nullptr);
    CHECK(strstr(d->src.revision, "Issue 1") != nullptr);
    CHECK(strstr(d->src.origin_ref, "7717c46c") != nullptr);     /* source checksum recorded */
    CHECK(strstr(d->src.led, "wrench-shaped") != nullptr && strstr(d->src.led, "Fault Indicator") != nullptr);
    CHECK(strstr(d->src.models, "DK-PMA") != nullptr && strstr(d->src.models, "DK-REMD31/31B") != nullptr);
    CHECK(strstr(d->src.revision, "GBK80262 Issue 7") != nullptr);
    CHECK(strstr(d->codes[9].cite, "GBK80262") != nullptr && d->codes[9].note != nullptr);
    CHECK(strcmp(d->codes[4].cite, "p.24, Flash Code 5/6 table") == 0);
    CHECK(d->n_codes == 11);
    static const char *const cat[] = {"User", "Battery", "Motor 1", "Motor 2", "Park brake 1",
                                      "Park brake 2", "Remote", "Power module", "Communication",
                                      "Unspecified controller fault", "Wrong remote"};
    for (size_t i = 0; i < d->n_codes && i < 11; i++) {
        const struct oc_ctrl_code *c = &d->codes[i];
        char id[4];
        snprintf(id, sizeof id, "%zu", i + 1);
        CHECK(c->pattern.n_groups == 1 && c->pattern.groups[0] == i + 1);
        CHECK(strcmp(c->code_id, id) == 0);
        CHECK(c->kind == OC_CTRL_CODE_CATEGORY);   /* sub-codes need an HHP; never guessed */
        CHECK(strcmp(c->text, cat[i]) == 0);
        CHECK(c->cite != nullptr && strstr(c->cite, "p.") != nullptr);
    }
}

static void test_registry_synthetic(void)
{
    const struct oc_ctrl_def *d = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
    CHECK(d != nullptr);
    if (d == nullptr)
        return;
    CHECK(d->doc_status == OC_CTRL_DOC_SYNTHETIC && d->timing_status == OC_CTRL_TIMING_SYNTHETIC);
    CHECK(memcmp(&d->profile, &TEST_PROF, sizeof TEST_PROF) == 0);
    CHECK(oc_ctrl_profile_digest(&d->profile) == 0x900c7cc7u);
    const struct oc_ctrl_code *c = nullptr;
    const struct oc_flash_pattern p = PAT2(2, 3);
    CHECK(oc_ctrl_lookup(d, &p, &c) == 0 && c != nullptr);
}

static void test_find(void)
{
    CHECK(oc_ctrl_find(OC_CTRL_ID_SHARK, 1) != nullptr);
    CHECK(oc_ctrl_find(OC_CTRL_ID_SHARK, 2) == nullptr);     /* never another revision */
    CHECK(oc_ctrl_find(OC_CTRL_ID_SHARK, 0) == nullptr);
    CHECK(oc_ctrl_find(0x1234, 1) == nullptr);
    CHECK(oc_ctrl_find(0, 0) == nullptr);
    size_t n = 99;
    (void)oc_ctrl_registry(&n);
    CHECK(n != 99);
}

static void test_check_rejects(void)
{
    struct oc_ctrl_def ok = fixture();
    CHECK(oc_ctrl_check(&ok, &PULSE) == 0);
    CHECK(oc_ctrl_check(nullptr, &PULSE) == -EINVAL);
    CHECK(oc_ctrl_check(&ok, nullptr) == -EINVAL);

#define BAD(stmt)                                   \
    do {                                            \
        struct oc_ctrl_def b = fixture();           \
        stmt;                                       \
        CHECK(oc_ctrl_check(&b, &PULSE) == -EINVAL); \
    } while (0)
    BAD(b.id = 0);
    BAD(b.table_rev = 0);
    BAD(b.name = nullptr);
    BAD(b.name = "");
    BAD(b.doc_status = 0);
    BAD(b.doc_status = 9);
    BAD(b.timing_status = 0);
    BAD(b.timing_status = 9);
    BAD(b.src.manufacturer = nullptr);
    BAD(b.src.models = "");
    BAD(b.src.document = nullptr);
    BAD(b.src.revision = nullptr);
    BAD(b.src.origin_ref = nullptr);
    BAD(b.src.led = nullptr);
    BAD(b.codes = nullptr);
    BAD(b.n_codes = 0);
    BAD(b.timing_evidence = nullptr);                       /* VALIDATED needs evidence */
    BAD(b.timing_status = OC_CTRL_TIMING_PROVISIONAL; b.timing_evidence = "");
    BAD(b.timing_status = OC_CTRL_TIMING_NONE);             /* NONE needs an all-zero profile */
    BAD(b.profile.gap_max_ns = b.profile.group_gap_min_ns); /* overlapping bands */
    BAD(b.profile.on_min_ns = 10 * MS);                     /* below sampling resolution */
    BAD(b.profile.max_groups = 1);                          /* code A has two groups */
    BAD(b.profile.max_flashes = 3);                         /* code B has four flashes */
    BAD(b.timing_status = OC_CTRL_TIMING_SYNTHETIC);        /* synthetic timing, real doc */
#undef BAD

    /* code table faults */
    struct oc_ctrl_code c[2];
    memcpy(c, FIX_CODES, sizeof c);
    struct oc_ctrl_def b = fixture();
    b.codes = c;
#define BADC(stmt)                                       \
    do {                                                 \
        memcpy(c, FIX_CODES, sizeof c);                  \
        stmt;                                            \
        CHECK(oc_ctrl_check(&b, &PULSE) == -EINVAL);     \
    } while (0)
    BADC(c[1].pattern = c[0].pattern);                    /* duplicate pattern */
    BADC(c[0].pattern.n_groups = 0);
    BADC(c[0].pattern.n_groups = OC_FLASH_MAX_GROUPS + 1);
    BADC(c[0].pattern.groups[1] = 0);
    BADC(c[0].pattern.groups[0] = OC_FLASH_MAX_FLASHES + 1);
    BADC(c[0].code_id = nullptr);
    BADC(c[0].code_id = "");
    BADC(c[1].code_id = "A");                             /* duplicate identifier */
    BADC(c[0].text = nullptr);
    BADC(c[0].cite = nullptr);                            /* real doc: citation required */
    BADC(c[0].kind = 0);
    BADC(c[0].kind = 3);
#undef BADC

    /* SYNTHETIC documentation may omit source fields and citations */
    struct oc_ctrl_def s = fixture();
    s.doc_status = OC_CTRL_DOC_SYNTHETIC;
    s.timing_status = OC_CTRL_TIMING_SYNTHETIC;
    s.src = (struct oc_ctrl_source){0};
    memcpy(c, FIX_CODES, sizeof c);
    c[0].cite = c[1].cite = nullptr;
    s.codes = c;
    CHECK(oc_ctrl_check(&s, &PULSE) == 0);
    /* timing NONE with a zero profile is valid (cannot capture, can be looked up) */
    struct oc_ctrl_def z = fixture();
    z.timing_status = OC_CTRL_TIMING_NONE;
    z.profile = (struct oc_flash_profile){0};
    z.timing_evidence = nullptr;
    CHECK(oc_ctrl_check(&z, &PULSE) == 0);
}

static void test_lookup(void)
{
    struct oc_ctrl_def d = fixture();
    const struct oc_ctrl_code *c = nullptr;
    const struct oc_flash_pattern a = PAT2(2, 3), b = PAT1(4), u = PAT2(3, 2), v = PAT1(2);
    CHECK(oc_ctrl_lookup(&d, &a, &c) == 0 && c == &FIX_CODES[0]);
    CHECK(oc_ctrl_lookup(&d, &b, &c) == 0 && c == &FIX_CODES[1]);
    c = nullptr;
    CHECK(oc_ctrl_lookup(&d, &u, &c) == -ENOENT && c == nullptr);   /* order matters */
    CHECK(oc_ctrl_lookup(&d, &v, &c) == -ENOENT);                   /* a prefix is not a match */
    struct oc_flash_pattern junk = PAT1(4);
    junk.groups[5] = 9;                                              /* unused groups ignored */
    CHECK(oc_ctrl_lookup(&d, &junk, &c) == 0 && c == &FIX_CODES[1]);
    CHECK(oc_ctrl_lookup(nullptr, &a, &c) == -EINVAL);
    CHECK(oc_ctrl_lookup(&d, nullptr, &c) == -EINVAL);
    CHECK(oc_ctrl_lookup(&d, &a, nullptr) == -EINVAL);

    CHECK(oc_ctrl_lookup_id(&d, "B", &c) == 0 && c == &FIX_CODES[1]);
    CHECK(oc_ctrl_lookup_id(&d, "b", &c) == -ENOENT);
    CHECK(oc_ctrl_lookup_id(&d, "", &c) == -ENOENT);
    CHECK(oc_ctrl_lookup_id(&d, nullptr, &c) == -EINVAL);
    const struct oc_ctrl_def *sh = oc_ctrl_find(OC_CTRL_ID_SHARK, 1);
    if (sh != nullptr) {
        CHECK(oc_ctrl_lookup_id(sh, "3", &c) == 0 && strcmp(c->text, "Motor 1") == 0);
        CHECK(oc_ctrl_lookup_id(sh, "12", &c) == -ENOENT);
        CHECK(oc_ctrl_lookup_id(sh, "03", &c) == -ENOENT);
        const struct oc_flash_pattern p11 = PAT1(11), p12 = PAT1(12);
        CHECK(oc_ctrl_lookup(sh, &p11, &c) == 0 && strcmp(c->code_id, "11") == 0);
        CHECK(oc_ctrl_lookup(sh, &p12, &c) == -ENOENT);
    }
}

static void test_digest(void)
{
    CHECK(oc_ctrl_profile_digest(&TEST_PROF) == 0x900c7cc7u);   /* golden, computed independently */
    const struct oc_flash_profile zero = {0};
    CHECK(oc_ctrl_profile_digest(&zero) == 0xe4a5accdu);
    CHECK(oc_ctrl_profile_digest(nullptr) == 0);
    /* every field participates */
    for (int f = 0; f < 10; f++) {
        struct oc_flash_profile p = TEST_PROF;
        switch (f) {
        case 0: p.on_min_ns++; break;
        case 1: p.on_max_ns++; break;
        case 2: p.gap_min_ns++; break;
        case 3: p.gap_max_ns++; break;
        case 4: p.group_gap_min_ns++; break;
        case 5: p.group_gap_max_ns++; break;
        case 6: p.cycle_gap_min_ns++; break;
        case 7: p.cycle_gap_max_ns += 1ull << 40; break;
        case 8: p.max_groups--; break;
        case 9: p.max_flashes--; break;
        }
        CHECK(oc_ctrl_profile_digest(&p) != 0x900c7cc7u);
    }
}

static void test_names(void)
{
    CHECK(strcmp(oc_ctrl_doc_status_name(OC_CTRL_DOC_PROPOSED), "PROPOSED") == 0);
    CHECK(strcmp(oc_ctrl_timing_status_name(OC_CTRL_TIMING_VALIDATED), "VALIDATED") == 0);
    CHECK(strcmp(oc_ctrl_doc_status_name(0), "?") == 0);
    CHECK(strcmp(oc_ctrl_timing_status_name(77), "?") == 0);
}

int main(void)
{
    oc_pulse_cfg_default(&PULSE);
    RUN(test_registry_contents);
    RUN(test_registry_shark);
    RUN(test_registry_synthetic);
    RUN(test_find);
    RUN(test_check_rejects);
    RUN(test_lookup);
    RUN(test_digest);
    RUN(test_names);
    if (failures != 0) {
        fprintf(stderr, "test_ctrl: %d failure(s) [SYNTHETIC fixtures]\n", failures);
        return 1;
    }
    fprintf(stderr, "test_ctrl: all passed [SYNTHETIC fixtures]\n");
    return 0;
}

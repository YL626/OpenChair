/* Tests for oc_diag_store (S7.2, include/oc_diag_store.h) over the real
 * oc_store in a temporary directory. Results are SYNTHETIC (registry test
 * definition, hand-built fusion results) or manual entries; nothing here is
 * hardware evidence. A child process is used where the test must simulate a
 * crash (no close) or a storage failure (RLIMIT_FSIZE) without affecting the
 * test process. */
#include "test_util.h"   /* must come first (_GNU_SOURCE) */

#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>

#include "oc_diag_store.h"
#include "same_fields.h"

#define MS 1000000ull
#define SESSION 0x5333c0de00000001ull

static char g_dir[PATH_MAX];

static struct oc_store_cfg store_cfg(void)
{
    return (struct oc_store_cfg){
        .dir = g_dir,
        .stream = {[OC_STREAM_EVIDENCE] = {4u << 20, 16}, [OC_STREAM_TRACE] = {2u << 20, 16}},
        .batch_records = 32, .batch_ms = 500};
}

static struct oc_store *open_store(void)
{
    struct oc_store_cfg c = store_cfg();
    struct oc_store *st = nullptr;
    struct oc_store_report rep;
    if (oc_store_open(&c, &st, &rep) != 0)
        return nullptr;
    return st;
}

/* SYNTHETIC automatic result for attempt n. */
static struct oc_diag_result auto_result(uint32_t attempt)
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
    fr.attempt = attempt;
    fr.t_request_ns = attempt * 1000 * MS;
    fr.t_capture_ns = fr.t_request_ns + 250 * MS;
    fr.t_decided_ns = fr.t_request_ns + 20000 * MS;
    fr.flash.pattern = d->codes[0].pattern;
    fr.flash.quality_age_ns = 3 * MS;
    const struct oc_diag_capture_ctx x = {.ctrl_id = d->id, .table_rev = d->table_rev,
                                          .profile_digest = oc_ctrl_profile_digest(&d->profile),
                                          .session_id = SESSION, .hub_instance = 2};
    struct oc_diag_cfg cfg;
    oc_diag_cfg_default(&cfg);
    CHECK(oc_diag_from_fusion(&cfg, &fr, &x, d, &o) == 0);
    return o;
}

static struct oc_diag_result manual_result(void)
{
    struct oc_diag_result o;
    memset(&o, 0, sizeof o);
    const struct oc_ctrl_def *sh = oc_ctrl_find(OC_CTRL_ID_SHARK, 1);
    if (sh != nullptr)
        CHECK(oc_diag_manual(sh, "9", 4242, &o) == 0);
    o.session_id = SESSION;
    o.hub_instance = 2;
    return o;
}

static void fresh_dir(void)
{
    if (g_dir[0] != '\0')
        tu_rmrf(g_dir);
    CHECK(tu_mkdtemp(g_dir, sizeof g_dir) == 0);
}

static void test_append_and_history(void)
{
    fresh_dir();
    struct oc_store *st = open_store();
    REQUIRE(st != nullptr);
    const struct oc_diag_result a = auto_result(1), m = manual_result();
    uint64_t s1 = 99, s2 = 99;
    CHECK(oc_diag_append(st, &a, &s1) == 0);
    CHECK(oc_diag_append(st, &m, &s2) == 0);
    CHECK(s2 == s1 + 1);
    struct oc_store_status ss;
    CHECK(oc_store_status(st, &ss) == 0);
    CHECK(ss.stream[OC_STREAM_EVIDENCE].has_durable &&
          ss.stream[OC_STREAM_EVIDENCE].durable_seq >= s2);          /* forced sync */
    CHECK(ss.stream[OC_STREAM_EVIDENCE].uncertain == 0);

    struct oc_diag_hist_entry h[8];
    struct oc_diag_hist info;
    CHECK(oc_diag_history(st, h, 8, &info) == 0);
    CHECK(info.n == 2 && info.results_valid == 2 && info.results_invalid == 0);
    CHECK(h[0].store_seq == s2 && h[1].store_seq == s1);              /* newest first */
    CHECK(same_diag_result(&h[0].result, &m));   /* decoded from the store: value equality */
    CHECK(same_diag_result(&h[1].result, &a));
    /* provenance stays distinct: manual never reads as a sensor result */
    CHECK(h[0].prov.kind == OC_KIND_SYSTEM && h[0].prov.origin == OC_ORIGIN_NONE &&
          h[0].prov.emitter == OC_EMIT_MANUAL_ENTRY && h[0].result.method == OC_DIAG_MANUAL);
    CHECK(h[1].prov.kind == OC_KIND_DERIVED && h[1].prov.origin == OC_ORIGIN_SIMULATED &&
          h[1].prov.emitter == OC_EMIT_HUB_DIAG && h[1].result.outcome == OC_DIAG_TEST_MATCH);
    /* history resolves codes against the stored revision only */
    CHECK(oc_diag_code(&h[1].result) == &oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1)->codes[0]);
    CHECK(oc_diag_code(&h[0].result) == nullptr);                     /* MANUAL_UNVERIFIED */

    /* survives close + reopen (recovery) unchanged */
    CHECK(oc_store_close(st) == 0);
    st = open_store();
    REQUIRE(st != nullptr);
    struct oc_diag_hist_entry h2[8];
    CHECK(oc_diag_history(st, h2, 8, &info) == 0);
    CHECK(info.n == 2 && same_diag_result(&h2[0].result, &m) &&
          same_diag_result(&h2[1].result, &a));
    CHECK(oc_store_close(st) == 0);
out:;
}

static void test_bounded_newest_first(void)
{
    fresh_dir();
    struct oc_store *st = open_store();
    REQUIRE(st != nullptr);
    for (uint32_t i = 1; i <= 40; i++) {
        const struct oc_diag_result r = auto_result(i);
        CHECK(oc_diag_append(st, &r, nullptr) == 0);
    }
    struct oc_diag_hist_entry h[OC_DIAG_HIST_MAX];
    struct oc_diag_hist info;
    CHECK(oc_diag_history(st, h, 8, &info) == 0);
    CHECK(info.n == 8 && info.results_valid == 40);
    for (size_t i = 0; i < 8; i++)
        CHECK(h[i].result.attempt == 40 - i);
    CHECK(oc_diag_history(st, h, 1, &info) == 0 && info.n == 1 && h[0].result.attempt == 40);
    CHECK(oc_diag_history(st, h, OC_DIAG_HIST_MAX, &info) == 0 && info.n == 40);
    CHECK(h[39].result.attempt == 1);
    /* invalid arguments */
    CHECK(oc_diag_history(st, h, 0, &info) == -EINVAL);
    CHECK(oc_diag_history(st, h, OC_DIAG_HIST_MAX + 1, &info) == -EINVAL);
    CHECK(oc_diag_history(nullptr, h, 8, &info) == -EINVAL);
    CHECK(oc_diag_history(st, nullptr, 8, &info) == -EINVAL);
    CHECK(oc_diag_history(st, h, 8, nullptr) == -EINVAL);
    CHECK(oc_diag_append(nullptr, &h[0].result, nullptr) == -EINVAL);
    CHECK(oc_diag_append(st, nullptr, nullptr) == -EINVAL);
    struct oc_diag_result bad = auto_result(1);
    bad.outcome = 0;
    CHECK(oc_diag_append(st, &bad, nullptr) == -EINVAL);                /* never stored */
    CHECK(oc_store_close(st) == 0);
out:;
}

static void test_foreign_and_invalid_records(void)
{
    fresh_dir();
    struct oc_store *st = open_store();
    REQUIRE(st != nullptr);
    const struct oc_diag_result a = auto_result(5);
    uint8_t pay[OC_DIAG_FMT_SIZE];
    CHECK(oc_diag_encode(&a, pay, sizeof pay) == (int)OC_DIAG_FMT_SIZE);
    struct oc_prov good;
    CHECK(oc_diag_prov(&a, &good) == 0);
    const struct oc_prov sys = {.kind = OC_KIND_SYSTEM, .origin = OC_ORIGIN_NONE, .emitter = 9,
                                .session_id = SESSION};
    /* other record types are skipped */
    CHECK(oc_store_append(st, OC_STREAM_EVIDENCE, OC_REC_EVENT, &sys, "startup", 7, 0, nullptr) == 0);
    CHECK(oc_store_append(st, OC_STREAM_EVIDENCE, OC_REC_HEARTBEAT, &sys, "hb", 2, 0, nullptr) == 0);
    /* RESULT records that are garbage, truncated or carry wrong provenance are invalid */
    CHECK(oc_store_append(st, OC_STREAM_EVIDENCE, OC_REC_RESULT, &sys, "garbage!!", 9, 0, nullptr) == 0);
    CHECK(oc_store_append(st, OC_STREAM_EVIDENCE, OC_REC_RESULT, &good, pay, sizeof pay - 1, 0,
                          nullptr) == 0);
    struct oc_prov liar = good;
    liar.origin = OC_ORIGIN_LIVE;                                       /* SIMULATED payload */
    CHECK(oc_store_append(st, OC_STREAM_EVIDENCE, OC_REC_RESULT, &liar, pay, sizeof pay, 0,
                          nullptr) == 0);
    /* a result in the TRACE stream is not history */
    CHECK(oc_store_append(st, OC_STREAM_TRACE, OC_REC_RESULT, &good, pay, sizeof pay, 0, nullptr) == 0);
    CHECK(oc_diag_append(st, &a, nullptr) == 0);                        /* the one valid result */
    struct oc_diag_hist_entry h[8];
    struct oc_diag_hist info;
    CHECK(oc_diag_history(st, h, 8, &info) == 0);
    CHECK(info.n == 1 && info.results_valid == 1 && info.results_invalid == 3);
    CHECK(info.records_seen == 6);
    CHECK(same_diag_result(&h[0].result, &a));
    CHECK(oc_store_close(st) == 0);
out:;
}

/* A stored result names its table revision; it never resolves elsewhere. */
static void test_revision_safety(void)
{
    fresh_dir();
    struct oc_store *st = open_store();
    REQUIRE(st != nullptr);
    struct oc_diag_result future = auto_result(1);
    future.table_rev = 2;                    /* a revision this build does not know */
    struct oc_diag_result tampered = auto_result(2);
    tampered.pattern.groups[1] = 4;          /* index 0 no longer matches its pattern */
    CHECK(oc_diag_append(st, &future, nullptr) == 0);
    CHECK(oc_diag_append(st, &tampered, nullptr) == 0);
    struct oc_diag_hist_entry h[4];
    struct oc_diag_hist info;
    CHECK(oc_diag_history(st, h, 4, &info) == 0 && info.n == 2);
    CHECK(h[1].result.table_rev == 2 && oc_diag_code(&h[1].result) == nullptr);
    CHECK(h[0].result.attempt == 2 && oc_diag_code(&h[0].result) == nullptr);
    CHECK(oc_store_close(st) == 0);
out:;
}

static struct oc_store *g_leak;   /* child-only: deliberately never closed (crash) */

/* Crash after a durable result, then a torn tail: recovery keeps what was
 * durable and never yields a fabricated or partial result. */
static void test_torn_tail_never_fabricates(void)
{
    fresh_dir();
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        g_leak = open_store();
        if (g_leak == nullptr)
            _exit(2);
        for (uint32_t i = 1; i <= 3; i++) {
            const struct oc_diag_result r = auto_result(i);
            if (oc_diag_append(g_leak, &r, nullptr) != 0)
                _exit(3);
        }
        _exit(0);                         /* no close: as if the hub was killed */
    }
    int ws = 0;
    CHECK(waitpid(pid, &ws, 0) == pid && WIFEXITED(ws) && WEXITSTATUS(ws) == 0);
    char seg[PATH_MAX];
    REQUIRE(tu_newest_segment(g_dir, OC_STREAM_EVIDENCE, seg) == 0);
    const off_t size = tu_file_size(seg);
    REQUIRE(size > 10);
    CHECK(tu_truncate(seg, size - 7) == 0);   /* tear the last record */
    struct oc_store_cfg c = store_cfg();
    struct oc_store *st = nullptr;
    struct oc_store_report rep;
    REQUIRE(oc_store_open(&c, &st, &rep) == 0);
    CHECK(rep.stream[OC_STREAM_EVIDENCE].torn_bytes > 0);
    struct oc_diag_hist_entry h[8];
    struct oc_diag_hist info;
    CHECK(oc_diag_history(st, h, 8, &info) == 0);
    CHECK(info.n == 2 && info.results_invalid == 0);
    CHECK(h[0].result.attempt == 2 && h[1].result.attempt == 1);
    CHECK(oc_store_close(st) == 0);
out:;
}

/* A failed append is reported, and the store says FAILED: the caller must
 * show the result as unsaved. Child process: RLIMIT_FSIZE gives a real EFBIG. */
static void test_storage_failure_reported(void)
{
    fresh_dir();
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        struct sigaction ign = {.sa_handler = SIG_IGN};
        sigemptyset(&ign.sa_mask);
        if (sigaction(SIGXFSZ, &ign, nullptr) != 0)
            _exit(10);
        struct oc_store *st = open_store();
        if (st == nullptr)
            _exit(11);
        const struct oc_diag_result r = auto_result(1);
        if (oc_diag_append(st, &r, nullptr) != 0)
            _exit(12);
        char seg[PATH_MAX];
        if (tu_newest_segment(g_dir, OC_STREAM_EVIDENCE, seg) != 0)
            _exit(13);
        struct rlimit rl;
        if (getrlimit(RLIMIT_FSIZE, &rl) != 0)
            _exit(14);
        rl.rlim_cur = (rlim_t)tu_file_size(seg);           /* no room for another record */
        if (setrlimit(RLIMIT_FSIZE, &rl) != 0)
            _exit(15);
        int rc = oc_diag_append(st, &r, nullptr);
        struct oc_store_status ss;
        (void)oc_store_status(st, &ss);
        (void)oc_store_close(st);
        _exit(rc < 0 && ss.state == OC_STORE_FAILED ? 0 : 20);
    }
    int ws = 0;
    CHECK(waitpid(pid, &ws, 0) == pid && WIFEXITED(ws));
    CHECK(WEXITSTATUS(ws) == 0);
    /* the durable first result is still there after recovery */
    struct oc_store *st = open_store();
    REQUIRE(st != nullptr);
    struct oc_diag_hist_entry h[4];
    struct oc_diag_hist info;
    CHECK(oc_diag_history(st, h, 4, &info) == 0 && info.n >= 1 && h[info.n - 1].result.attempt == 1);
    CHECK(oc_store_close(st) == 0);
out:;
}

int main(void)
{
    RUN(test_append_and_history);
    RUN(test_bounded_newest_first);
    RUN(test_foreign_and_invalid_records);
    RUN(test_revision_safety);
    RUN(test_torn_tail_never_fabricates);
    RUN(test_storage_failure_reported);
    tu_rmrf(g_dir);
    return tu_finish("test_diag_store");
}

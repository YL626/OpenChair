#define _GNU_SOURCE   /* signalfd (strict -std=c23 hides it) */

#include "oc_role.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/un.h>
#include <unistd.h>

#include "oc_capture.h"
#include "oc_gpio_btn.h"
#include "oc_role_hub.h"
#include "oc_role_reader.h"
#include "oc_role_supervisor.h"
#include "oc_store.h"   /* enum oc_origin */

/* ---------- option table ---------- */

#define R_HUB 1u
#define R_LIGHT 2u
#define R_DIST 4u
#define R_READER (R_LIGHT | R_DIST)
#define R_ALL (R_HUB | R_READER)

enum opt_id {
    O_SIMULATE, O_INPUT, O_I2C_DEV, O_UNSUP, O_DROPCONN, O_DIR, O_SESSION, O_INSTANCE, O_LIGHT_INST,
    O_DIST_INST, O_PERIOD, O_STAT, O_LIFETIME, O_FAULT, O_HELLO_TO, O_HEADROOM,
    O_CAP_DIR, O_CAP_MS, O_CAP_ARM, O_CAP_FRESH, O_CAP_SEG, O_CAP_TSEG, O_FSIZE,
    O_SUPERVISED, O_HB_MS, O_SIM_FLASH, O_SIM_MOVE, O_SIM_INVALID, O_FUS_BEGIN, O_FUS_ATTEMPTS, O_STORE_DIR,
    O_UI, O_UI_IN, O_UI_OUT, O_UI_FB, O_UI_GPIO, O_COUNT
};

struct optdef {
    const char *name;
    bool has_arg;
    unsigned roles;
    enum opt_id id;
};


int oc_ui_kind_parse(const char *v, uint8_t *out)
{
    static const struct { const char *n; uint8_t k; } K[] = {
        {"cli", OC_UI_CLI}, {"cli3", OC_UI_CLI3}, {"pitft", OC_UI_PITFT}, {"pitft3", OC_UI_PITFT3}};
    if (v == nullptr || out == nullptr)
        return -EINVAL;
    for (size_t i = 0; i < sizeof K / sizeof K[0]; i++)
        if (strcmp(v, K[i].n) == 0) {
            *out = K[i].k;
            return 0;
        }
    return -EINVAL;
}

const char *oc_ui_kind_name(uint8_t ui)
{
    switch (ui) {
    case OC_UI_CLI: return "cli";
    case OC_UI_CLI3: return "cli3";
    case OC_UI_PITFT: return "pitft";
    case OC_UI_PITFT3: return "pitft3";
    default: return "off";
    }
}

static const struct optdef OPTS[] = {
    {"--simulate", false, R_ALL, O_SIMULATE},
    {"--input", true, R_ALL, O_INPUT},
    {"--i2c-dev", true, R_READER, O_I2C_DEV},
    {"--unsupervised-test", false, R_HUB, O_UNSUP},
    {"--drop-conn-on-sigusr1", false, R_READER, O_DROPCONN},
    {"--runtime-dir", true, R_ALL, O_DIR},
    {"--session-id", true, R_ALL, O_SESSION},
    {"--instance", true, R_ALL, O_INSTANCE},          /* hub: only with --supervised */
    {"--light-instance", true, R_HUB, O_LIGHT_INST},
    {"--distance-instance", true, R_HUB, O_DIST_INST},
    {"--period-ms", true, R_READER, O_PERIOD},
    {"--stat-ms", true, R_ALL, O_STAT},
    {"--lifetime-ms", true, R_ALL, O_LIFETIME},
    {"--fault-every", true, R_READER, O_FAULT},
    {"--hello-timeout-ms", true, R_HUB, O_HELLO_TO},
    {"--test-fd-headroom", true, R_HUB, O_HEADROOM},
    {"--capture-dir", true, R_HUB, O_CAP_DIR},
    {"--capture-ms", true, R_HUB, O_CAP_MS},
    {"--capture-arm-timeout-ms", true, R_HUB, O_CAP_ARM},
    {"--capture-fresh-ms", true, R_HUB, O_CAP_FRESH},
    {"--capture-segment-bytes", true, R_HUB, O_CAP_SEG},
    {"--capture-trace-segments", true, R_HUB, O_CAP_TSEG},
    {"--test-fsize-limit", true, R_HUB, O_FSIZE},
    {"--supervised", false, R_ALL, O_SUPERVISED},
    {"--heartbeat-ms", true, R_ALL, O_HB_MS},
    {"--sim-flash-pattern", false, R_LIGHT, O_SIM_FLASH},
    {"--sim-move-after-ms", true, R_DIST, O_SIM_MOVE},
    {"--sim-invalid-after-ms", true, R_READER, O_SIM_INVALID},
    {"--fusion-test-begin-ms", true, R_HUB, O_FUS_BEGIN},
    {"--fusion-test-attempts", true, R_HUB, O_FUS_ATTEMPTS},
    {"--store-dir", true, R_HUB, O_STORE_DIR},
    {"--ui", true, R_HUB, O_UI},
    {"--ui-in", true, R_HUB, O_UI_IN},
    {"--ui-out", true, R_HUB, O_UI_OUT},
    {"--ui-fb", true, R_HUB, O_UI_FB},
    {"--ui-gpio", true, R_HUB, O_UI_GPIO},
};

static int fail(char *err, size_t cap, const char *what, const char *detail)
{
    if (err != nullptr && cap > 0)
        snprintf(err, cap, "%s%s%s", what, detail ? ": " : "", detail ? detail : "");
    return -EINVAL;
}

/* Strict unsigned decimal: digits only (no sign, space or prefix), no
 * trailing junk, no overflow of `max`. */
static bool parse_u64(const char *s, uint64_t max, uint64_t *out)
{
    if (s == nullptr || s[0] < '0' || s[0] > '9')
        return false;
    errno = 0;
    char *end = nullptr;
    unsigned long long v = strtoull(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v > max)
        return false;
    *out = v;
    return true;
}

/* 1..16 hex digits with an optional 0x/0X prefix; nonzero. */
static bool parse_session(const char *s, uint64_t *out)
{
    if (s == nullptr)
        return false;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        s += 2;
    size_t n = strlen(s);
    if (n < 1 || n > 16)
        return false;
    uint64_t v = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        unsigned d;
        if (c >= '0' && c <= '9')
            d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f')
            d = (unsigned)(c - 'a') + 10;
        else if (c >= 'A' && c <= 'F')
            d = (unsigned)(c - 'A') + 10;
        else
            return false;
        v = (v << 4) | d;
    }
    if (v == 0)
        return false;
    *out = v;
    return true;
}

static unsigned role_bit(enum oc_role_kind k)
{
    return k == OC_ROLE_HUB ? R_HUB : k == OC_ROLE_LIGHT ? R_LIGHT : R_DIST;
}

static int apply_opt(struct oc_role_opts *o, const struct optdef *d, const char *val,
                     char *err, size_t errcap)
{
    uint64_t v = 0;
    switch (d->id) {
    case O_SIMULATE:
        if (o->input == OC_INPUT_LIVE)
            return fail(err, errcap, "--simulate conflicts with --input live", nullptr);
        o->input = OC_INPUT_SIM;
        return 0;
    case O_INPUT:
        if (strcmp(val, "sim") == 0) {
            if (o->input == OC_INPUT_LIVE)
                return fail(err, errcap, "--input sim conflicts with --input live", nullptr);
            o->input = OC_INPUT_SIM;
        } else if (strcmp(val, "live") == 0) {
            if (o->input == OC_INPUT_SIM)
                return fail(err, errcap, "--input live conflicts with --simulate/--input sim",
                            nullptr);
            o->input = OC_INPUT_LIVE;
        } else {
            return fail(err, errcap, "--input must be sim or live", val);
        }
        return 0;
    case O_I2C_DEV:
        if (val[0] != '/')
            return fail(err, errcap, "--i2c-dev must be an absolute path", val);
        o->i2c_dev = val;
        return 0;
    case O_UNSUP: o->unsupervised_test = true; return 0;
    case O_DROPCONN: o->drop_conn_on_sigusr1 = true; return 0;
    case O_DIR:
        if (val[0] != '/')
            return fail(err, errcap, "--runtime-dir must be an absolute path", val);
        o->runtime_dir = val;
        return 0;
    case O_SESSION:
        if (!parse_session(val, &o->session_id))
            return fail(err, errcap, "--session-id must be 1..16 hex digits, nonzero", val);
        return 0;
    case O_INSTANCE:
        if (!parse_u64(val, UINT32_MAX, &v))
            return fail(err, errcap, "--instance must be a u32", val);
        o->instance = (uint32_t)v;
        return 0;
    case O_LIGHT_INST:
        if (!parse_u64(val, UINT32_MAX, &v))
            return fail(err, errcap, "--light-instance must be a u32", val);
        o->have_light_instance = true;
        o->light_instance = (uint32_t)v;
        return 0;
    case O_DIST_INST:
        if (!parse_u64(val, UINT32_MAX, &v))
            return fail(err, errcap, "--distance-instance must be a u32", val);
        o->have_distance_instance = true;
        o->distance_instance = (uint32_t)v;
        return 0;
    case O_PERIOD:
        if (!parse_u64(val, 10000, &v) || v < 1)
            return fail(err, errcap, "--period-ms must be 1..10000", val);
        o->period_ms = (uint32_t)v;
        return 0;
    case O_STAT:
        if (!parse_u64(val, 60000, &v))
            return fail(err, errcap, "--stat-ms must be 0..60000", val);
        o->stat_ms = (uint32_t)v;
        return 0;
    case O_LIFETIME:
        if (!parse_u64(val, 86400000ull, &v))
            return fail(err, errcap, "--lifetime-ms must be 0..86400000", val);
        o->lifetime_ms = v;
        return 0;
    case O_FAULT:
        if (!parse_u64(val, 1000000, &v))
            return fail(err, errcap, "--fault-every must be 0..1000000", val);
        o->fault_every = (uint32_t)v;
        return 0;
    case O_HELLO_TO:
        if (!parse_u64(val, 600000, &v) || v < 1)
            return fail(err, errcap, "--hello-timeout-ms must be 1..600000", val);
        o->hello_timeout_ms = (uint32_t)v;
        return 0;
    case O_HEADROOM:
        if (!parse_u64(val, 64, &v))
            return fail(err, errcap, "--test-fd-headroom must be 0..64", val);
        o->fd_headroom = (int)v;
        return 0;
    case O_CAP_DIR:
        if (val[0] != '/')
            return fail(err, errcap, "--capture-dir must be an absolute path", val);
        o->capture_dir = val;
        return 0;
    case O_CAP_MS:
        if (!parse_u64(val, OC_CAPTURE_MAX_MS, &v) || v < 1)
            return fail(err, errcap, "--capture-ms must be 1..600000 (10 minutes)", val);
        o->capture_ms = (uint32_t)v;
        return 0;
    case O_CAP_ARM:
        if (!parse_u64(val, 600000, &v) || v < 1)
            return fail(err, errcap, "--capture-arm-timeout-ms must be 1..600000", val);
        o->capture_arm_timeout_ms = (uint32_t)v;
        return 0;
    case O_CAP_FRESH:
        if (!parse_u64(val, 60000, &v) || v < 1)
            return fail(err, errcap, "--capture-fresh-ms must be 1..60000", val);
        o->capture_fresh_ms = (uint32_t)v;
        return 0;
    case O_CAP_SEG:
        if (!parse_u64(val, 1u << 30, &v) || v < 65624)
            return fail(err, errcap, "--capture-segment-bytes must be 65624..1073741824", val);
        o->capture_segment_bytes = (size_t)v;
        return 0;
    case O_CAP_TSEG:
        if (!parse_u64(val, 64, &v) || v < 1)
            return fail(err, errcap, "--capture-trace-segments must be 1..64", val);
        o->capture_trace_segments = (uint32_t)v;
        return 0;
    case O_FSIZE:
        if (!parse_u64(val, UINT64_MAX / 2, &v) || v < 1)
            return fail(err, errcap, "--test-fsize-limit must be >= 1 byte", val);
        o->test_fsize_limit = v;
        return 0;
    case O_SUPERVISED: o->supervised = true; return 0;
    case O_HB_MS:
        if (!parse_u64(val, 60000, &v) || v < 100)
            return fail(err, errcap, "--heartbeat-ms must be 100..60000", val);
        o->heartbeat_ms = (uint32_t)v;
        return 0;
    case O_SIM_FLASH: o->sim_flash_pattern = true; return 0;
    case O_SIM_MOVE:
        if (!parse_u64(val, 86400000ull, &v) || v < 1)
            return fail(err, errcap, "--sim-move-after-ms must be 1..86400000", val);
        o->sim_move_after_ms = (uint32_t)v;
        return 0;
    case O_SIM_INVALID:
        if (!parse_u64(val, 86400000ull, &v) || v < 1)
            return fail(err, errcap, "--sim-invalid-after-ms must be 1..86400000", val);
        o->sim_invalid_after_ms = (uint32_t)v;
        return 0;
    case O_FUS_BEGIN:
        if (!parse_u64(val, 86400000ull, &v) || v < 1)
            return fail(err, errcap, "--fusion-test-begin-ms must be 1..86400000", val);
        o->fusion_test_begin_ms = (uint32_t)v;
        return 0;
    case O_FUS_ATTEMPTS:
        if (!parse_u64(val, 100, &v) || v < 1)
            return fail(err, errcap, "--fusion-test-attempts must be 1..100", val);
        o->fusion_test_attempts = (uint32_t)v;
        return 0;
    case O_STORE_DIR:
        if (val == nullptr || val[0] != '/')
            return fail(err, errcap, "--store-dir must be an absolute path", val);
        o->store_dir = val;
        return 0;
    case O_UI:
        if (oc_ui_kind_parse(val, &o->ui) != 0)
            return fail(err, errcap, "--ui must be cli, cli3, pitft or pitft3", val);
        return 0;
    case O_UI_FB:
        if (val == nullptr || val[0] != '/')
            return fail(err, errcap, "--ui-fb must be an absolute path", val);
        o->ui_fb = val;
        return 0;
    case O_UI_GPIO: {
        struct oc_gpio_btn_cfg gc;
        const char *why = nullptr;
        if (oc_gpio_btn_parse(val, &gc, &why) != 0)
            return fail(err, errcap, why != nullptr ? why : "bad --ui-gpio", val);
        o->ui_gpio = val;
        return 0;
    }
    case O_UI_IN:
    case O_UI_OUT:
        if (val == nullptr || val[0] != '/')
            return fail(err, errcap, "--ui-in / --ui-out must be absolute paths", val);
        if (d->id == O_UI_IN)
            o->ui_in = val;
        else
            o->ui_out = val;
        return 0;
    case O_COUNT:
        break;
    }
    return fail(err, errcap, "internal option error", nullptr);
}

int oc_role_parse(int argc, char **argv, struct oc_role_opts *o, char *err, size_t errcap)
{
    if (err != nullptr && errcap > 0)
        err[0] = '\0';
    if (o == nullptr || argv == nullptr || argc < 3 || strcmp(argv[1], "--role") != 0)
        return fail(err, errcap, "expected --role <hub|light|distance>", nullptr);

    *o = (struct oc_role_opts){.fd_headroom = -1, .stat_ms = 500};
    if (strcmp(argv[2], "hub") == 0)
        o->role = OC_ROLE_HUB;
    else if (strcmp(argv[2], "light") == 0)
        o->role = OC_ROLE_LIGHT;
    else if (strcmp(argv[2], "distance") == 0)
        o->role = OC_ROLE_DISTANCE;
    else {
        o->role = OC_ROLE_NONE;
        return fail(err, errcap, "unknown role", argv[2]);
    }
    bool seen[O_COUNT] = {false};
    for (int i = 3; i < argc; i++) {
        const struct optdef *d = nullptr;
        for (size_t k = 0; k < sizeof OPTS / sizeof OPTS[0]; k++)
            if (strcmp(argv[i], OPTS[k].name) == 0)
                d = &OPTS[k];
        if (d == nullptr)
            return fail(err, errcap, "unknown option", argv[i]);
        if ((d->roles & role_bit(o->role)) == 0)
            return fail(err, errcap, "option not valid for this role", argv[i]);
        if (seen[d->id])
            return fail(err, errcap, "duplicate option", argv[i]);
        seen[d->id] = true;
        const char *val = nullptr;
        if (d->has_arg) {
            if (i + 1 >= argc)
                return fail(err, errcap, "missing value for", argv[i]);
            val = argv[++i];
        }
        int rc = apply_opt(o, d, val, err, errcap);
        if (rc != 0) {
            o->role = OC_ROLE_NONE;
            return rc;
        }
    }

    if (o->input == OC_INPUT_NONE)
        return fail(err, errcap, "--input sim|live (or --simulate) is required", nullptr);
    o->simulate = o->input == OC_INPUT_SIM;
    if (o->input == OC_INPUT_LIVE) {
        /* Fault injection is for simulated testing only. */
        if (seen[O_FAULT] || seen[O_DROPCONN] || seen[O_HEADROOM] || seen[O_FSIZE])
            return fail(err, errcap, "fault-injection options require --input sim", nullptr);
        /* The synthetic flash generator and test timing profile must never meet LIVE data. */
        if (seen[O_SIM_FLASH] || seen[O_SIM_MOVE] || seen[O_SIM_INVALID] || seen[O_FUS_BEGIN] ||
            seen[O_FUS_ATTEMPTS])
            return fail(err, errcap,
                        "--sim-flash-pattern, --sim-move-after-ms, --sim-invalid-after-ms and "
                        "--fusion-test-begin-ms require --input sim (SYNTHETIC test profile, never a "
                        "LIVE diagnosis)",
                        nullptr);
        if (o->role != OC_ROLE_HUB && o->i2c_dev == nullptr)
            o->i2c_dev = OC_I2C_DEV_DEFAULT;
    } else if (seen[O_I2C_DEV]) {
        return fail(err, errcap, "--i2c-dev requires --input live", nullptr);
    }
    if (!seen[O_PERIOD])
        o->period_ms = o->role == OC_ROLE_LIGHT ? 20
                       : o->input == OC_INPUT_LIVE ? OC_PERIOD_LIVE_DISTANCE_MS : 50;
    if (!seen[O_DIR])
        return fail(err, errcap, "--runtime-dir is required", nullptr);
    if (!seen[O_SESSION])
        return fail(err, errcap, "--session-id is required", nullptr);
    if (seen[O_HB_MS] && !seen[O_SUPERVISED])
        return fail(err, errcap, "--heartbeat-ms requires --supervised", nullptr);
    if (o->role == OC_ROLE_HUB && seen[O_SUPERVISED]) {
        /* Supervised: authorization arrives only as AUTHORIZE over fd 3. */
        if (seen[O_FUS_BEGIN] || seen[O_FUS_ATTEMPTS])
            return fail(err, errcap, "--fusion-test-begin-ms requires --unsupervised-test", nullptr);
        if (seen[O_UI] && !oc_ui_is_pitft(o->ui) && (!seen[O_UI_IN] || !seen[O_UI_OUT]))
            return fail(err, errcap,
                        "--ui under --supervised requires --ui-in and --ui-out (dedicated "
                        "endpoints; never the supervisor's inherited stdio)", nullptr);
        if (seen[O_UNSUP] || seen[O_LIGHT_INST] || seen[O_DIST_INST])
            return fail(err, errcap,
                        "--supervised excludes --unsupervised-test, --light-instance and "
                        "--distance-instance (the supervisor authorizes readers)", nullptr);
        if (!seen[O_INSTANCE])
            return fail(err, errcap, "--instance (the hub's own) is required with --supervised",
                        nullptr);
    } else if (o->role == OC_ROLE_HUB) {
        if (!seen[O_UNSUP])
            return fail(err, errcap,
                        "--unsupervised-test is required (test-only authorization, "
                        "not supervisor authorization)", nullptr);
        if (seen[O_INSTANCE])
            return fail(err, errcap, "hub --instance requires --supervised", nullptr);
    } else if (!seen[O_INSTANCE]) {
        return fail(err, errcap, "--instance is required", nullptr);
    }
    if (o->role == OC_ROLE_HUB) {
        const bool cap_opts = seen[O_CAP_MS] || seen[O_CAP_ARM] || seen[O_CAP_FRESH] ||
                              seen[O_CAP_SEG] || seen[O_CAP_TSEG];
        if (cap_opts && !seen[O_CAP_DIR])
            return fail(err, errcap, "capture options require --capture-dir", nullptr);
        if (seen[O_FSIZE] && !seen[O_CAP_DIR] && !seen[O_STORE_DIR])
            return fail(err, errcap, "--test-fsize-limit requires --capture-dir or --store-dir",
                        nullptr);
        if (seen[O_STORE_DIR] && seen[O_CAP_DIR])
            return fail(err, errcap,
                        "--store-dir and --capture-dir are mutually exclusive (one store per hub)",
                        nullptr);
        if (seen[O_STORE_DIR] && oc_role_paths_overlap(o->store_dir, o->runtime_dir))
            return fail(err, errcap, "--store-dir must be separate from --runtime-dir",
                        o->store_dir);
        if ((seen[O_UI_IN] || seen[O_UI_OUT]) && !seen[O_UI])
            return fail(err, errcap, "--ui-in / --ui-out require --ui", nullptr);
        if (oc_ui_is_pitft(o->ui)) {
            if (!seen[O_UI_FB] || !seen[O_UI_GPIO])
                return fail(err, errcap, "--ui pitft|pitft3 requires --ui-fb and --ui-gpio", nullptr);
            if (seen[O_UI_IN] || seen[O_UI_OUT])
                return fail(err, errcap, "--ui pitft|pitft3 excludes --ui-in / --ui-out", nullptr);
            struct oc_gpio_btn_cfg gc;
            (void)oc_gpio_btn_parse(o->ui_gpio, &gc, nullptr);   /* validated at parse */
            const bool back = (gc.present_mask & OC_BTN_BIT(OC_BTN_BACK)) != 0;
            if (back != (o->ui == OC_UI_PITFT))
                return fail(err, errcap, "--ui pitft needs BACK in --ui-gpio; pitft3 must not list BACK",
                            o->ui_gpio);
        } else if (seen[O_UI_FB] || seen[O_UI_GPIO]) {
            return fail(err, errcap, "--ui-fb / --ui-gpio require --ui pitft|pitft3", nullptr);
        }
        if (seen[O_UI_IN] != seen[O_UI_OUT])
            return fail(err, errcap, "--ui-in and --ui-out go together", nullptr);
        if (seen[O_UI_IN] && oc_role_paths_overlap(o->ui_in, o->ui_out))
            return fail(err, errcap, "--ui-in and --ui-out must be different endpoints", o->ui_in);
        if (seen[O_UI_IN] && (oc_role_paths_overlap(o->ui_in, o->runtime_dir) ||
                              oc_role_paths_overlap(o->ui_out, o->runtime_dir)))
            return fail(err, errcap, "UI endpoints must be outside --runtime-dir", nullptr);
        if (seen[O_UI] && (seen[O_FUS_BEGIN] || seen[O_CAP_DIR]))
            return fail(err, errcap,
                        "--ui excludes --fusion-test-begin-ms and --capture-dir (the UI owns the "
                        "capture session)", nullptr);
        if (seen[O_FUS_ATTEMPTS] && !seen[O_FUS_BEGIN])
            return fail(err, errcap, "--fusion-test-attempts requires --fusion-test-begin-ms",
                        nullptr);
        if (o->fusion_test_attempts == 0)
            o->fusion_test_attempts = 1;
        if (seen[O_CAP_DIR] && oc_role_paths_overlap(o->capture_dir, o->runtime_dir))
            return fail(err, errcap,
                        "--capture-dir must be separate from --runtime-dir (the runtime "
                        "directory is deleted by test cleanup; captured evidence must not be)",
                        o->capture_dir);
    }
    return 0;
}

/* Splits an absolute path into components, ignoring empty ones. Returns the
 * count or -1 if the path is not absolute or has more than max components. */
static int split_path(const char *p, const char **start, size_t *len, int max)
{
    if (p == nullptr || p[0] != '/')
        return -1;
    int n = 0;
    while (*p != '\0') {
        while (*p == '/')
            p++;
        if (*p == '\0')
            break;
        const char *s = p;
        while (*p != '\0' && *p != '/')
            p++;
        if (n >= max)
            return -1;
        start[n] = s;
        len[n] = (size_t)(p - s);
        n++;
    }
    return n;
}

bool oc_role_paths_overlap(const char *a, const char *b)
{
    enum { MAXC = 64 };
    const char *as[MAXC], *bs[MAXC];
    size_t al[MAXC], bl[MAXC];
    int na = split_path(a, as, al, MAXC), nb = split_path(b, bs, bl, MAXC);
    if (na < 0 || nb < 0)
        return true;                    /* cannot prove they are apart: fail closed */
    int n = na < nb ? na : nb;
    for (int i = 0; i < n; i++)
        if (al[i] != bl[i] || memcmp(as[i], bs[i], al[i]) != 0)
            return false;               /* diverge: neither contains the other */
    return true;                        /* one is a prefix of (or equal to) the other */
}

int oc_role_socket_path(const struct oc_role_opts *o, char *out, size_t cap)
{
    if (o == nullptr || o->runtime_dir == nullptr || out == nullptr || cap == 0)
        return -EINVAL;
    static const char NAME[] = "/hub.sock";
    size_t dl = strlen(o->runtime_dir);
    while (dl > 1 && o->runtime_dir[dl - 1] == '/')
        dl--;
    if (dl == 0)
        return -EINVAL;
    size_t need = dl + sizeof NAME;                       /* incl. NUL */
    if (need > cap || need > sizeof(((struct sockaddr_un *)nullptr)->sun_path))
        return -ENAMETOOLONG;
    memcpy(out, o->runtime_dir, dl);
    memcpy(out + dl, NAME, sizeof NAME);
    return 0;
}

const char *oc_role_origin_name(uint8_t origin)
{
    switch (origin) {
    case OC_ORIGIN_LIVE: return "LIVE";
    case OC_ORIGIN_SIMULATED: return "SIMULATED";
    case OC_ORIGIN_REPLAYED: return "REPLAYED";
    default: return "?";
    }
}

uint8_t oc_role_input_origin(enum oc_input_mode m)
{
    return m == OC_INPUT_LIVE ? OC_ORIGIN_LIVE : m == OC_INPUT_SIM ? OC_ORIGIN_SIMULATED : 0;
}

void oc_role_usage(FILE *out)
{
    fputs("usage: openchair --role hub (--input sim|live | --simulate) --unsupervised-test\n"
          "                 --runtime-dir DIR\n"
          "                 --session-id HEX [--light-instance N] [--distance-instance N]\n"
          "                 [--stat-ms N] [--lifetime-ms N]\n"
          "                 [--capture-dir DIR [--capture-ms N] [--capture-arm-timeout-ms N]\n"
          "                  [--capture-fresh-ms N]]   (M3-A: store SIMULATED samples via oc_store)\n"
          "                 [--hello-timeout-ms N] [--test-fd-headroom N]   (testing)\n"
          "                 [--capture-segment-bytes N] [--capture-trace-segments N]\n"
          "                 [--test-fsize-limit BYTES]                      (testing)\n"
          "                 [--fusion-test-begin-ms N [--fusion-test-attempts N]]   (sim only:\n"
          "                  position-gated captures with the SYNTHETIC test definition)\n"
          "                 [--store-dir DIR]   (S7.2: keep diagnostic results; not with --capture-dir)\n"
          "                 [--ui cli|cli3 [--ui-in FIFO --ui-out FIFO]]   (S9.2/S10.1: text UI; keys\n"
          "                  u/d/b/e, SCREEN lines; on stdin/stderr, or on the dedicated FIFOs the hub\n"
          "                  opens itself (required under --supervised); cli3 = no BACK key)\n"
          "                 [--ui pitft|pitft3 --ui-fb DEV --ui-gpio SPEC]   (Stage 2C: physical PiTFT;\n"
          "                  SPEC = CHIP:UP=N,DOWN=N,ENTER=N[,BACK=N]:active-low|active-high:\n"
          "                  pull-up|pull-down|bias-off|as-is; pitft3 = no BACK)\n"
          "       openchair --role light|distance (--input sim|live | --simulate)\n"
          "                 --runtime-dir DIR --session-id HEX --instance N\n"
          "                 [--i2c-dev PATH]   (live only; default " OC_I2C_DEV_DEFAULT ")\n"
          "                 [--period-ms N] [--stat-ms N] [--lifetime-ms N]\n"
          "                 [--fault-every N] [--drop-conn-on-sigusr1]      (sim only, testing)\n"
          "                 [--sim-flash-pattern] (light) [--sim-move-after-ms N] (distance)\n"
          "                 [--sim-invalid-after-ms N] (readers: no target / saturated)\n"
          "                                                                 (sim only, testing)\n"
          "       openchair --role hub|light|distance ... --supervised [--heartbeat-ms N]\n"
          "                 (S4: run under the supervisor with the control channel on fd 3;\n"
          "                  the hub then takes --instance N and no test authorization flags)\n"
          "       openchair --role supervisor ...   (S4: see `--role supervisor` usage)\n"
          "       openchair --role help\n"
          "Input mode is explicit: sim = synthetic readings (origin SIMULATED), live = real\n"
          "ADS1115/VL6180X over I2C (origin LIVE). The hub and its readers must agree. The hub's\n"
          "authorized instances come from the flags above (test configuration, not supervisor\n"
          "authorization). Fault-injection options are rejected with --input live.\n",
          out);
}

int oc_role_main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[2], "help") == 0) {
        oc_role_usage(stdout);
        return OC_ROLE_EXIT_OK;
    }
    if (argc >= 3 && strcmp(argv[2], "supervisor") == 0)
        return oc_role_supervisor_main(argc, argv);
    struct oc_role_opts o;
    char err[160];
    if (oc_role_parse(argc, argv, &o, err, sizeof err) != 0) {
        fprintf(stderr, "openchair: --role: %s\n", err);
        oc_role_usage(stderr);
        return OC_ROLE_EXIT_USAGE;
    }
    return o.role == OC_ROLE_HUB ? oc_role_hub_run(&o) : oc_role_reader_run(&o);
}

/* ---------- signals ---------- */

int oc_signalfd_open(const int *sigs, size_t n)
{
    sigset_t set, old;
    sigemptyset(&set);
    for (size_t i = 0; i < n; i++)
        sigaddset(&set, sigs[i]);
    sigset_t block = set;
    sigaddset(&block, SIGPIPE);
    if (sigprocmask(SIG_BLOCK, &block, &old) != 0)       /* single-threaded process */
        return -errno;
    int fd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
    if (fd < 0) {
        int e = errno;
        sigprocmask(SIG_SETMASK, &old, nullptr);
        return -e;
    }
    return fd;
}

int oc_signalfd_drain(int sfd, int *out, size_t cap)
{
    size_t stored = 0;
    for (;;) {
        struct signalfd_siginfo si;
        ssize_t r = read(sfd, &si, sizeof si);
        if (r < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return (int)stored;
            return -errno;
        }
        if (r != (ssize_t)sizeof si)
            return -EIO;
        if (stored < cap)
            out[stored++] = (int)si.ssi_signo;
    }
}

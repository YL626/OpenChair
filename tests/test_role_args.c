/* Unit tests for role option parsing (no processes, no sockets). */
#include <errno.h>
#include <stdio.h>
#include <string.h>

#include "oc_role.h"

static int failures;
#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

#define PARSE(rc, o, ...)                                                    \
    do {                                                                     \
        char *argv_[] = {"openchair", "--role", __VA_ARGS__, nullptr};       \
        int argc_ = (int)(sizeof argv_ / sizeof argv_[0]) - 1;               \
        memset(&(o), 0, sizeof(o));                                          \
        (rc) = oc_role_parse(argc_, argv_, &(o), err, sizeof err);           \
    } while (0)

static void test_reader_ok(void)
{
    struct oc_role_opts o;
    char err[128] = "";
    int rc;
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id",
          "0xA11CE5E551014", "--instance", "7", "--period-ms", "5", "--stat-ms", "100",
          "--fault-every", "10", "--drop-conn-on-sigusr1");
    CHECK(rc == 0);
    CHECK(o.role == OC_ROLE_LIGHT && o.simulate && o.instance == 7);
    CHECK(o.session_id == 0xA11CE5E551014ull);
    CHECK(o.period_ms == 5 && o.stat_ms == 100 && o.fault_every == 10);
    CHECK(o.drop_conn_on_sigusr1);
    CHECK(strcmp(o.runtime_dir, "/tmp/x") == 0);
    char path[108];
    CHECK(oc_role_socket_path(&o, path, sizeof path) == 0);
    CHECK(strcmp(path, "/tmp/x/hub.sock") == 0);
}

static void test_role_defaults(void)
{
    struct oc_role_opts o;
    char err[128] = "";
    int rc;
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "0");
    CHECK(rc == 0 && o.period_ms == 20 && o.stat_ms == 500 && o.instance == 0);
    PARSE(rc, o, "distance", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "0");
    CHECK(rc == 0 && o.role == OC_ROLE_DISTANCE && o.period_ms == 50);
}

static void test_hub_ok(void)
{
    struct oc_role_opts o;
    char err[128] = "";
    int rc;
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "ff", "--light-instance", "7", "--distance-instance", "9",
          "--hello-timeout-ms", "4000", "--test-fd-headroom", "3");
    CHECK(rc == 0);
    CHECK(o.role == OC_ROLE_HUB && o.unsupervised_test);
    CHECK(o.have_light_instance && o.light_instance == 7);
    CHECK(o.have_distance_instance && o.distance_instance == 9);
    CHECK(o.hello_timeout_ms == 4000 && o.fd_headroom == 3);
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "ff");
    CHECK(rc == 0 && !o.have_light_instance && o.fd_headroom == -1);
}

static void test_rejections(void)
{
    struct oc_role_opts o;
    char err[128];
    int rc;
    const char *const base_ok = "x";
    (void)base_ok;

    /* readers must name an input mode (--input sim|live or --simulate) */
    PARSE(rc, o, "light", "--runtime-dir", "/tmp/x", "--session-id", "1", "--instance", "1");
    CHECK(rc == -EINVAL && err[0] != '\0');
    /* hub must acknowledge test-only authorization */
    PARSE(rc, o, "hub", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1");
    CHECK(rc == -EINVAL);
    /* missing required */
    PARSE(rc, o, "light", "--simulate", "--session-id", "1", "--instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1");
    CHECK(rc == -EINVAL);
    /* session id: zero, non-hex, too long, negative */
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "0",
          "--instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "xyz",
          "--instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id",
          "11112222333344445", "--instance", "1");
    CHECK(rc == -EINVAL);
    /* numbers: negative, trailing junk, overflow, empty */
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "-1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "7x");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "4294967296");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "");
    CHECK(rc == -EINVAL);
    /* zero period, relative dir, unknown option, duplicate, missing value */
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "1", "--period-ms", "0");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "rel", "--session-id", "1",
          "--instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "1", "--bogus");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "1", "--instance", "2");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance");
    CHECK(rc == -EINVAL);
    /* options of the other role */
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "1", "--light-instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--fault-every", "3");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--instance", "3");
    CHECK(rc == -EINVAL);
    /* unknown role */
    PARSE(rc, o, "bogus", "--simulate");
    CHECK(rc == -EINVAL);
    /* a failed parse reports into err and never claims a role */
    PARSE(rc, o, "light", "--simulate");
    CHECK(rc == -EINVAL && strlen(err) > 0);
}


static void test_capture_options(void)
{
    struct oc_role_opts o;
    char err[160];
    int rc;
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/rt", "--session-id", "1",
          "--capture-dir", "/tmp/cap", "--capture-ms", "600000", "--capture-arm-timeout-ms", "1500",
          "--capture-fresh-ms", "250", "--capture-segment-bytes", "65624", "--capture-trace-segments", "4",
          "--test-fsize-limit", "100000");
    CHECK(rc == 0);
    CHECK(strcmp(o.capture_dir, "/tmp/cap") == 0 && o.capture_ms == 600000 && o.capture_arm_timeout_ms == 1500 &&
          o.capture_fresh_ms == 250 && o.capture_segment_bytes == 65624 && o.capture_trace_segments == 4 &&
          o.test_fsize_limit == 100000);
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/rt", "--session-id", "1");
    CHECK(rc == 0 && o.capture_dir == nullptr && o.capture_ms == 0);            /* capture off by default */

    /* the 10-minute cap is enforced at the CLI */
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/rt", "--session-id", "1",
          "--capture-dir", "/tmp/cap", "--capture-ms", "600001");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/rt", "--session-id", "1",
          "--capture-dir", "/tmp/cap", "--capture-ms", "0");
    CHECK(rc == -EINVAL);
    /* capture sub-options need --capture-dir */
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/rt", "--session-id", "1",
          "--capture-ms", "1000");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/rt", "--session-id", "1",
          "--test-fsize-limit", "1000");
    CHECK(rc == -EINVAL);
    /* absolute, and never the runtime dir or inside/around it */
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/rt", "--session-id", "1",
          "--capture-dir", "cap");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/rt", "--session-id", "1",
          "--capture-dir", "/tmp/rt");
    CHECK(rc == -EINVAL && strstr(err, "separate") != nullptr);
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/rt", "--session-id", "1",
          "--capture-dir", "/tmp/rt/captures");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/rt/sub", "--session-id", "1",
          "--capture-dir", "/tmp");
    CHECK(rc == -EINVAL);
    /* segment below the store's minimum */
    PARSE(rc, o, "hub", "--simulate", "--unsupervised-test", "--runtime-dir", "/tmp/rt", "--session-id", "1",
          "--capture-dir", "/tmp/cap", "--capture-segment-bytes", "65623");
    CHECK(rc == -EINVAL);
    /* readers do not take capture options */
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/rt", "--session-id", "1", "--instance", "1",
          "--capture-dir", "/tmp/cap");
    CHECK(rc == -EINVAL);
}

static void test_input_modes(void)
{
    struct oc_role_opts o;
    char err[128] = "";
    int rc;

    /* --simulate is an alias for --input sim */
    PARSE(rc, o, "light", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "1");
    CHECK(rc == 0 && o.input == OC_INPUT_SIM && o.simulate && o.i2c_dev == nullptr);
    PARSE(rc, o, "light", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "1");
    CHECK(rc == 0 && o.input == OC_INPUT_SIM && o.simulate);
    PARSE(rc, o, "light", "--simulate", "--input", "sim", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--instance", "1");           /* redundant, not conflicting */
    CHECK(rc == 0 && o.input == OC_INPUT_SIM);

    /* LIVE: default device, role defaults */
    PARSE(rc, o, "light", "--input", "live", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "1");
    CHECK(rc == 0 && o.input == OC_INPUT_LIVE && !o.simulate);
    CHECK(o.i2c_dev != nullptr && strcmp(o.i2c_dev, "/dev/i2c-1") == 0 && o.period_ms == 20);
    PARSE(rc, o, "distance", "--input", "live", "--i2c-dev", "/dev/i2c-3", "--runtime-dir",
          "/tmp/x", "--session-id", "1", "--instance", "1");
    CHECK(rc == 0 && strcmp(o.i2c_dev, "/dev/i2c-3") == 0 && o.period_ms == 150);
    PARSE(rc, o, "distance", "--input", "live", "--period-ms", "80", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--instance", "1");           /* configurable */
    CHECK(rc == 0 && o.period_ms == 80);
    PARSE(rc, o, "distance", "--simulate", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "1");
    CHECK(rc == 0 && o.period_ms == 50);                     /* simulated default unchanged */

    /* conflicts and missing mode */
    PARSE(rc, o, "light", "--simulate", "--input", "live", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--instance", "1");
    CHECK(rc == -EINVAL && err[0] != '\0');
    PARSE(rc, o, "light", "--input", "live", "--simulate", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--input", "sim", "--input", "live", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--instance", "1");           /* duplicate option */
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--input", "bogus", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--input", "LIVE", "--runtime-dir", "/tmp/x", "--session-id", "1",
          "--instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--input");
    CHECK(rc == -EINVAL);

    /* --i2c-dev: readers only, LIVE only, absolute */
    PARSE(rc, o, "light", "--simulate", "--i2c-dev", "/dev/i2c-1", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--input", "live", "--i2c-dev", "i2c-1", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "hub", "--input", "live", "--i2c-dev", "/dev/i2c-1", "--unsupervised-test",
          "--runtime-dir", "/tmp/x", "--session-id", "1");
    CHECK(rc == -EINVAL);

    /* fault injection stays simulated-only */
    PARSE(rc, o, "light", "--input", "live", "--fault-every", "5", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--input", "live", "--drop-conn-on-sigusr1", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--instance", "1");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "hub", "--input", "live", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--test-fd-headroom", "4");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "hub", "--input", "live", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--capture-dir", "/tmp/c", "--test-fsize-limit", "100000");
    CHECK(rc == -EINVAL);

    /* LIVE controlled demonstrations keep --lifetime-ms and --unsupervised-test */
    PARSE(rc, o, "hub", "--input", "live", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "1", "--light-instance", "1", "--distance-instance", "2",
          "--lifetime-ms", "60000", "--capture-dir", "/tmp/c", "--capture-ms", "60000");
    CHECK(rc == 0 && o.input == OC_INPUT_LIVE && o.lifetime_ms == 60000 && o.unsupervised_test);
    PARSE(rc, o, "hub", "--input", "live", "--runtime-dir", "/tmp/x", "--session-id", "1");
    CHECK(rc == -EINVAL);                                    /* still needs --unsupervised-test */
    PARSE(rc, o, "hub", "--runtime-dir", "/tmp/x", "--session-id", "1", "--unsupervised-test");
    CHECK(rc == -EINVAL);                                    /* hub needs a mode too */

    CHECK(oc_role_input_origin(OC_INPUT_LIVE) == 1 && oc_role_input_origin(OC_INPUT_SIM) == 2);
    CHECK(oc_role_input_origin(OC_INPUT_NONE) == 0);
    CHECK(strcmp(oc_role_origin_name(1), "LIVE") == 0);
    CHECK(strcmp(oc_role_origin_name(2), "SIMULATED") == 0);
    CHECK(strcmp(oc_role_origin_name(9), "?") == 0);
}

static void test_paths_overlap(void)
{
    CHECK(oc_role_paths_overlap("/tmp/a", "/tmp/a"));
    CHECK(oc_role_paths_overlap("/tmp/a/", "/tmp/a"));
    CHECK(oc_role_paths_overlap("/tmp//a", "/tmp/a/b"));
    CHECK(oc_role_paths_overlap("/tmp/a/b", "/tmp/a"));
    CHECK(oc_role_paths_overlap("/", "/tmp/a"));
    CHECK(!oc_role_paths_overlap("/tmp/a", "/tmp/ab"));               /* a prefix of the NAME is not a parent */
    CHECK(!oc_role_paths_overlap("/tmp/a", "/tmp/b"));
    CHECK(!oc_role_paths_overlap("/var/cap", "/tmp/oc-s3c-x"));
    CHECK(oc_role_paths_overlap("rel", "/tmp/a"));                    /* not absolute: fail closed */
    CHECK(oc_role_paths_overlap("/tmp/a", nullptr));
}

static void test_socket_path_limits(void)
{
    struct oc_role_opts o = {.runtime_dir = "/tmp/x"};
    char path[15];   /* "/tmp/x/hub.sock" needs 16 with the NUL */
    CHECK(oc_role_socket_path(&o, path, sizeof path) == -ENAMETOOLONG);
    char big[200];
    memset(big, 'a', sizeof big);
    big[0] = '/';
    big[sizeof big - 1] = '\0';
    o.runtime_dir = big;
    char out[256];
    CHECK(oc_role_socket_path(&o, out, sizeof out) == -ENAMETOOLONG);   /* > sun_path */
    o.runtime_dir = nullptr;
    CHECK(oc_role_socket_path(&o, out, sizeof out) == -EINVAL);
}

/* S4 slice 4B: --supervised (control channel on fd 3) and --heartbeat-ms. */
static void test_supervised_options(void)
{
    struct oc_role_opts o;
    char err[160] = "";
    int rc;
    PARSE(rc, o, "hub", "--input", "sim", "--supervised", "--runtime-dir", "/tmp/x", "--session-id",
          "5", "--instance", "1");
    CHECK(rc == 0 && o.role == OC_ROLE_HUB && o.supervised && !o.unsupervised_test && o.instance == 1);
    CHECK(o.heartbeat_ms == 0);   /* 0 = the role default */
    PARSE(rc, o, "hub", "--input", "sim", "--supervised", "--runtime-dir", "/tmp/x", "--session-id",
          "5", "--instance", "1", "--heartbeat-ms", "200", "--capture-dir", "/tmp/cap");
    CHECK(rc == 0 && o.heartbeat_ms == 200 && o.capture_dir != nullptr);
    PARSE(rc, o, "hub", "--input", "sim", "--supervised", "--runtime-dir", "/tmp/x", "--session-id", "5");
    CHECK(rc == -EINVAL && strstr(err, "--instance") != nullptr);       /* the hub's own instance */
    PARSE(rc, o, "hub", "--input", "sim", "--supervised", "--unsupervised-test", "--runtime-dir",
          "/tmp/x", "--session-id", "5", "--instance", "1");
    CHECK(rc == -EINVAL);                                              /* two authorization modes */
    PARSE(rc, o, "hub", "--input", "sim", "--supervised", "--runtime-dir", "/tmp/x", "--session-id",
          "5", "--instance", "1", "--light-instance", "3");
    CHECK(rc == -EINVAL);                                              /* only AUTHORIZE authorizes */
    PARSE(rc, o, "hub", "--input", "sim", "--supervised", "--runtime-dir", "/tmp/x", "--session-id",
          "5", "--instance", "1", "--distance-instance", "3");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "hub", "--input", "sim", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "5", "--instance", "1");
    CHECK(rc == -EINVAL);                                              /* hub --instance needs --supervised */
    PARSE(rc, o, "hub", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5");
    CHECK(rc == -EINVAL);                                              /* manual hub still needs the flag */
    PARSE(rc, o, "light", "--input", "sim", "--supervised", "--runtime-dir", "/tmp/x", "--session-id",
          "5", "--instance", "2", "--heartbeat-ms", "100");
    CHECK(rc == 0 && o.supervised && o.heartbeat_ms == 100 && o.instance == 2);
    PARSE(rc, o, "distance", "--input", "live", "--supervised", "--runtime-dir", "/tmp/x",
          "--session-id", "5", "--instance", "3");
    CHECK(rc == 0 && o.supervised && o.input == OC_INPUT_LIVE);        /* LIVE stays compatible */
    PARSE(rc, o, "light", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "2", "--heartbeat-ms", "200");
    CHECK(rc == -EINVAL);                                              /* only with --supervised */
    PARSE(rc, o, "light", "--input", "sim", "--supervised", "--runtime-dir", "/tmp/x", "--session-id",
          "5", "--instance", "2", "--heartbeat-ms", "99");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--input", "sim", "--supervised", "--runtime-dir", "/tmp/x", "--session-id",
          "5", "--instance", "2", "--heartbeat-ms", "60001");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--input", "sim", "--supervised", "--supervised", "--runtime-dir", "/tmp/x",
          "--session-id", "5", "--instance", "2");
    CHECK(rc == -EINVAL);
}

/* S6.2 test options: SIMULATED only, never LIVE, never under the supervisor. */
static void test_fusion_options(void)
{
    struct oc_role_opts o;
    char err[200] = "";
    int rc;
    PARSE(rc, o, "hub", "--input", "sim", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "5", "--fusion-test-begin-ms", "1000");
    CHECK(rc == 0 && o.fusion_test_begin_ms == 1000);
    PARSE(rc, o, "light", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--sim-flash-pattern");
    CHECK(rc == 0 && o.sim_flash_pattern);
    PARSE(rc, o, "distance", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--sim-move-after-ms", "6000");
    CHECK(rc == 0 && o.sim_move_after_ms == 6000);
    PARSE(rc, o, "hub", "--input", "sim", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "5");
    CHECK(rc == 0 && o.fusion_test_begin_ms == 0);                   /* fusion off by default */

    /* the synthetic profile and generators can never meet LIVE input */
    PARSE(rc, o, "hub", "--input", "live", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "5", "--fusion-test-begin-ms", "1000");
    CHECK(rc == -EINVAL && strstr(err, "--input sim") != nullptr);
    PARSE(rc, o, "light", "--input", "live", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--sim-flash-pattern");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "distance", "--input", "live", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--sim-move-after-ms", "10");
    CHECK(rc == -EINVAL);
    /* not under the supervisor */
    PARSE(rc, o, "hub", "--input", "sim", "--supervised", "--runtime-dir", "/tmp/x", "--session-id",
          "5", "--instance", "1", "--fusion-test-begin-ms", "1000");
    CHECK(rc == -EINVAL && strstr(err, "--unsupervised-test") != nullptr);
    /* wrong role, bad values */
    PARSE(rc, o, "light", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--sim-move-after-ms", "10");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "distance", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--sim-flash-pattern");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--fusion-test-begin-ms", "10");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "hub", "--input", "sim", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "5", "--fusion-test-begin-ms", "0");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "distance", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--sim-move-after-ms", "0");
    CHECK(rc == -EINVAL);

    /* Stage 2B: a working sensor without a usable measurement (readers, sim only) */
    PARSE(rc, o, "distance", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--sim-invalid-after-ms", "1");
    CHECK(rc == 0 && o.sim_invalid_after_ms == 1);
    PARSE(rc, o, "light", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--sim-invalid-after-ms", "86400000");
    CHECK(rc == 0 && o.sim_invalid_after_ms == 86400000);
    PARSE(rc, o, "light", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1");
    CHECK(rc == 0 && o.sim_invalid_after_ms == 0);                   /* off by default */
    PARSE(rc, o, "distance", "--input", "live", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--sim-invalid-after-ms", "10");
    CHECK(rc == -EINVAL && strstr(err, "--input sim") != nullptr);  /* never with LIVE input */
    PARSE(rc, o, "hub", "--input", "sim", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "5", "--sim-invalid-after-ms", "10");
    CHECK(rc == -EINVAL);                                            /* readers only */
    PARSE(rc, o, "distance", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--sim-invalid-after-ms", "0");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "distance", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--sim-invalid-after-ms", "86400001");
    CHECK(rc == -EINVAL);
}

/* S7.2: hub-owned result store and repeated test attempts. */
static void test_store_options(void)
{
    struct oc_role_opts o;
    char err[200] = "";
    int rc;
#define HUB(...) PARSE(rc, o, "hub", "--input", "sim", "--unsupervised-test", "--runtime-dir", \
                       "/tmp/x", "--session-id", "5", __VA_ARGS__)
    HUB("--store-dir", "/tmp/st");
    CHECK(rc == 0 && o.store_dir != nullptr && strcmp(o.store_dir, "/tmp/st") == 0);
    HUB("--store-dir", "rel/dir");
    CHECK(rc == -EINVAL);                                              /* absolute only */
    HUB("--store-dir", "/tmp/x/sub");
    CHECK(rc == -EINVAL);                                              /* inside the runtime dir */
    HUB("--store-dir", "/tmp/st", "--capture-dir", "/tmp/cap");
    CHECK(rc == -EINVAL && strstr(err, "mutually exclusive") != nullptr);   /* one store per hub */
    HUB("--store-dir", "/tmp/st", "--test-fsize-limit", "1");
    CHECK(rc == 0 && o.test_fsize_limit == 1);
    HUB("--test-fsize-limit", "1");
    CHECK(rc == -EINVAL);                                              /* needs a store */
    HUB("--fusion-test-begin-ms", "1000");
    CHECK(rc == 0 && o.fusion_test_attempts == 1);                     /* default */
    HUB("--fusion-test-begin-ms", "1000", "--fusion-test-attempts", "3");
    CHECK(rc == 0 && o.fusion_test_attempts == 3);
    HUB("--fusion-test-attempts", "3");
    CHECK(rc == -EINVAL);                                              /* needs the trigger */
    HUB("--fusion-test-begin-ms", "1000", "--fusion-test-attempts", "0");
    CHECK(rc == -EINVAL);
    HUB("--fusion-test-begin-ms", "1000", "--fusion-test-attempts", "101");
    CHECK(rc == -EINVAL);
#undef HUB
    PARSE(rc, o, "hub", "--input", "live", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "5", "--fusion-test-begin-ms", "1000", "--fusion-test-attempts", "2");
    CHECK(rc == -EINVAL);                                              /* never LIVE */
    PARSE(rc, o, "hub", "--input", "live", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "5", "--store-dir", "/tmp/st");
    CHECK(rc == 0);                                                    /* storing results is fine */
    PARSE(rc, o, "hub", "--input", "sim", "--supervised", "--runtime-dir", "/tmp/x", "--session-id",
          "5", "--instance", "1", "--store-dir", "/tmp/st");
    CHECK(rc == 0 && o.store_dir != nullptr);
    PARSE(rc, o, "hub", "--input", "sim", "--supervised", "--runtime-dir", "/tmp/x", "--session-id",
          "5", "--instance", "1", "--fusion-test-attempts", "2");
    CHECK(rc == -EINVAL);
    PARSE(rc, o, "light", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--store-dir", "/tmp/st");
    CHECK(rc == -EINVAL);                                              /* hub only */
}

/* S9.2: --ui (hub only, unsupervised for now, excludes the test trigger and capture). */
static void test_ui_options(void)
{
    struct oc_role_opts o;
    char err[200] = "";
    int rc;
#define HUB(...) PARSE(rc, o, "hub", "--input", "sim", "--unsupervised-test", "--runtime-dir", \
                       "/tmp/x", "--session-id", "5", __VA_ARGS__)
    HUB("--store-dir", "/tmp/st");
    CHECK(rc == 0 && o.ui == OC_UI_OFF);                               /* headless by default */
    HUB("--ui", "cli", "--store-dir", "/tmp/st");
    CHECK(rc == 0 && o.ui == OC_UI_CLI);
    HUB("--ui", "cli3");
    CHECK(rc == 0 && o.ui == OC_UI_CLI3);
    HUB("--ui", "pitft");
    CHECK(rc == -EINVAL);                                              /* needs --ui-fb and --ui-gpio */
    HUB("--ui", "cli", "--fusion-test-begin-ms", "1000");
    CHECK(rc == -EINVAL);                                              /* one owner of the session */
    HUB("--ui", "cli", "--capture-dir", "/tmp/cap");
    CHECK(rc == -EINVAL);
#undef HUB
    PARSE(rc, o, "hub", "--input", "live", "--unsupervised-test", "--runtime-dir", "/tmp/x",
          "--session-id", "5", "--ui", "cli");
    CHECK(rc == 0 && o.ui == OC_UI_CLI);                               /* oc_dsess still refuses LIVE capture */
    PARSE(rc, o, "light", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--ui", "cli");
    CHECK(rc == -EINVAL);                                              /* hub only */
}

/* S10.1 (#42): dedicated UI endpoints, required under the supervisor. */
static void test_ui_endpoints(void)
{
    struct oc_role_opts o;
    char err[200] = "";
    int rc;
#define SUP(...) PARSE(rc, o, "hub", "--input", "sim", "--supervised", "--runtime-dir", "/tmp/x", \
                       "--session-id", "5", "--instance", "1", __VA_ARGS__)
#define UNS(...) PARSE(rc, o, "hub", "--input", "sim", "--unsupervised-test", "--runtime-dir", \
                       "/tmp/x", "--session-id", "5", __VA_ARGS__)
    SUP("--ui", "cli", "--ui-in", "/tmp/ui/keys", "--ui-out", "/tmp/ui/screen");
    CHECK(rc == 0 && o.ui == OC_UI_CLI && o.ui_in != nullptr && strcmp(o.ui_in, "/tmp/ui/keys") == 0 &&
          o.ui_out != nullptr && strcmp(o.ui_out, "/tmp/ui/screen") == 0);
    SUP("--ui", "cli3", "--ui-in", "/tmp/ui/keys", "--ui-out", "/tmp/ui/screen", "--store-dir", "/tmp/st");
    CHECK(rc == 0 && o.ui == OC_UI_CLI3 && o.store_dir != nullptr);
    SUP("--ui", "cli");                                                /* never the inherited stdio */
    CHECK(rc == -EINVAL && strstr(err, "--ui-in") != nullptr);
    SUP("--ui", "cli", "--ui-in", "/tmp/ui/keys");
    CHECK(rc == -EINVAL);
    SUP("--ui", "cli", "--ui-out", "/tmp/ui/screen");
    CHECK(rc == -EINVAL);
    SUP("--ui-in", "/tmp/ui/keys", "--ui-out", "/tmp/ui/screen");      /* endpoints need --ui */
    CHECK(rc == -EINVAL);
    SUP("--ui", "cli", "--ui-in", "ui/keys", "--ui-out", "/tmp/ui/screen");
    CHECK(rc == -EINVAL);                                              /* absolute only */
    SUP("--ui", "cli", "--ui-in", "/tmp/ui/keys", "--ui-out", "screen");
    CHECK(rc == -EINVAL);
    SUP("--ui", "cli", "--ui-in", "/tmp/ui/k", "--ui-out", "/tmp/ui//k/");
    CHECK(rc == -EINVAL);                                              /* one endpoint, two roles */
    SUP("--ui", "cli", "--ui-in", "/tmp/x/keys", "--ui-out", "/tmp/ui/screen");
    CHECK(rc == -EINVAL);                                              /* not in the runtime dir */
    SUP("--ui", "cli", "--ui-in", "/tmp/ui/keys", "--ui-out", "/tmp/x/screen");
    CHECK(rc == -EINVAL);
    SUP("--ui", "cli", "--ui-in", "/tmp/ui/keys", "--ui-out", "/tmp/ui/screen", "--ui-in", "/tmp/k2");
    CHECK(rc == -EINVAL);                                              /* duplicate */
    SUP("--ui", "cli", "--ui-in", "/tmp/ui/keys", "--ui-out", "/tmp/ui/screen", "--capture-dir", "/tmp/c");
    CHECK(rc == -EINVAL);                                              /* the UI owns the session */
    /* Unsupervised: endpoints optional (stdin/stderr otherwise), same rules when given. */
    UNS("--ui", "cli");
    CHECK(rc == 0 && o.ui_in == nullptr && o.ui_out == nullptr);
    UNS("--ui", "cli", "--ui-in", "/tmp/ui/keys", "--ui-out", "/tmp/ui/screen");
    CHECK(rc == 0 && o.ui_in != nullptr && o.ui_out != nullptr);
    UNS("--ui", "cli", "--ui-in", "/tmp/ui/keys");
    CHECK(rc == -EINVAL);                                              /* both or neither */
#undef SUP
#undef UNS
    PARSE(rc, o, "light", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--ui-in", "/tmp/ui/keys");
    CHECK(rc == -EINVAL);                                              /* hub only */
}

/* Stage 2C (#36): physical PiTFT options. */
#define G3 "/dev/gpiochip0:UP=17,DOWN=22,ENTER=23:active-low:pull-up"
#define G4 "/dev/gpiochip0:UP=17,DOWN=22,ENTER=23,BACK=27:active-low:pull-up"
static void test_ui_pitft(void)
{
    struct oc_role_opts o;
    char err[200] = "";
    int rc;
#define SUP(...) PARSE(rc, o, "hub", "--input", "live", "--supervised", "--runtime-dir", "/tmp/x", \
                       "--session-id", "5", "--instance", "1", __VA_ARGS__)
#define UNS(...) PARSE(rc, o, "hub", "--input", "sim", "--unsupervised-test", "--runtime-dir", \
                       "/tmp/x", "--session-id", "5", __VA_ARGS__)
    SUP("--ui", "pitft3", "--ui-fb", "/dev/fb1", "--ui-gpio", G3, "--store-dir", "/tmp/st");
    CHECK(rc == 0 && o.ui == OC_UI_PITFT3 && strcmp(o.ui_fb, "/dev/fb1") == 0 && strcmp(o.ui_gpio, G3) == 0 &&
          o.ui_in == nullptr && o.ui_out == nullptr);
    SUP("--ui", "pitft", "--ui-fb", "/dev/fb1", "--ui-gpio", G4);
    CHECK(rc == 0 && o.ui == OC_UI_PITFT);
    UNS("--ui", "pitft3", "--ui-fb", "/dev/fb1", "--ui-gpio", G3);
    CHECK(rc == 0 && o.ui == OC_UI_PITFT3);
    SUP("--ui", "pitft", "--ui-fb", "/dev/fb1", "--ui-gpio", G3);
    CHECK(rc == -EINVAL && strstr(err, "BACK") != nullptr);
    SUP("--ui", "pitft3", "--ui-fb", "/dev/fb1", "--ui-gpio", G4);
    CHECK(rc == -EINVAL);
    SUP("--ui", "pitft3", "--ui-fb", "/dev/fb1");
    CHECK(rc == -EINVAL);
    SUP("--ui", "pitft3", "--ui-gpio", G3);
    CHECK(rc == -EINVAL);
    SUP("--ui", "pitft3", "--ui-fb", "dev/fb1", "--ui-gpio", G3);
    CHECK(rc == -EINVAL);
    SUP("--ui", "pitft3", "--ui-fb", "/dev/fb1", "--ui-gpio", "/dev/gpiochip0:UP=17,DOWN=17,ENTER=23:active-low:pull-up");
    CHECK(rc == -EINVAL);
    SUP("--ui", "pitft3", "--ui-fb", "/dev/fb1", "--ui-gpio", G3, "--ui-in", "/tmp/ui/k", "--ui-out", "/tmp/ui/s");
    CHECK(rc == -EINVAL);
    SUP("--ui", "cli", "--ui-in", "/tmp/ui/k", "--ui-out", "/tmp/ui/s", "--ui-gpio", G3);
    CHECK(rc == -EINVAL);
    SUP("--ui-fb", "/dev/fb1");
    CHECK(rc == -EINVAL);
    UNS("--ui", "pitft3", "--ui-fb", "/dev/fb1", "--ui-gpio", G3, "--capture-dir", "/tmp/cap");
    CHECK(rc == -EINVAL);
#undef SUP
#undef UNS
    PARSE(rc, o, "light", "--input", "sim", "--runtime-dir", "/tmp/x", "--session-id", "5",
          "--instance", "1", "--ui-fb", "/dev/fb1");
    CHECK(rc == -EINVAL);                                              /* hub only */
}

int main(void)
{
    test_supervised_options();
    test_reader_ok();
    test_role_defaults();
    test_hub_ok();
    test_rejections();
    test_socket_path_limits();
    test_capture_options();
    test_paths_overlap();
    test_input_modes();
    test_fusion_options();
    test_store_options();
    test_ui_options();
    test_ui_endpoints();
    test_ui_pitft();
    if (failures != 0) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    puts("test_role_args: all passed");
    return 0;
}

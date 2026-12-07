/* Tests for oc_vl6180x (driver) and oc_distance (oc_sample adapter).
 *
 * Every transaction is SIMULATED by tests/fake_vl6180x.h: a scripted VL6180X
 * register model and a fake clock. Passing proves driver and adapter logic
 * against that model only. It is not evidence about a real VL6180X, the I2C
 * bus or real timing; that comes from the live probe (docs/vl6180x.md). */

#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_distance.h"
#include "oc_sample.h"
#include "oc_vl6180x.h"
#include "fake_vl6180x.h"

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

struct rig {
    struct fv f;
    struct oc_i2c_bus bus;
    struct oc_clock clk;
    struct oc_vl6180x_cfg cfg;
    struct oc_vl6180x d;
};

static void rig_init(struct rig *r)
{
    fv_init(&r->f);
    fv_bus(&r->f, &r->bus, &r->clk);
    r->cfg = (struct oc_vl6180x_cfg)OC_VL6180X_CFG_DEFAULT;
    CHECK(oc_vl6180x_init(&r->d, &r->bus, &r->clk, &r->cfg) == 0);
}

/* Index of the first logged transfer that wrote reg, or -1. */
static int find_write(const struct fv *f, uint16_t reg)
{
    for (unsigned i = 0; i < f->calls && i < FV_MAX_LOG; i++)
        if (!f->log[i].read && f->log[i].reg == reg)
            return (int)i;
    return -1;
}

/* ---- driver: init and setup ---- */

static void test_init_validates_before_hardware(void)
{
    struct rig r;
    rig_init(&r);
    struct oc_vl6180x d;
    struct oc_vl6180x_cfg cfg = OC_VL6180X_CFG_DEFAULT;

    CHECK(oc_vl6180x_init(nullptr, &r.bus, &r.clk, &cfg) == -EINVAL);
    CHECK(oc_vl6180x_init(&d, nullptr, &r.clk, &cfg) == -EINVAL);
    CHECK(oc_vl6180x_init(&d, &r.bus, nullptr, &cfg) == -EINVAL);
    CHECK(oc_vl6180x_init(&d, &r.bus, &r.clk, nullptr) == -EINVAL);

    struct oc_i2c_bus bus = r.bus;
    bus.xfer = nullptr;
    CHECK(oc_vl6180x_init(&d, &bus, &r.clk, &cfg) == -EINVAL);
    static const uint8_t bad_origin[] = {0, OC_ORIGIN_MIXED, OC_ORIGIN_NONE, 99};
    for (size_t i = 0; i < sizeof bad_origin; i++) {
        bus = r.bus;
        bus.origin = bad_origin[i];
        CHECK(oc_vl6180x_init(&d, &bus, &r.clk, &cfg) == -EINVAL);
    }
    struct oc_clock clk = r.clk;
    clk.now_ns = nullptr;
    CHECK(oc_vl6180x_init(&d, &r.bus, &clk, &cfg) == -EINVAL);
    clk = r.clk;
    clk.sleep_until_ns = nullptr;
    CHECK(oc_vl6180x_init(&d, &r.bus, &clk, &cfg) == -EINVAL);
    static const uint8_t bad_addr[] = {0x00, 0x07, 0x78, 0x80, 0xFF};
    for (size_t i = 0; i < sizeof bad_addr; i++) {
        cfg.addr = bad_addr[i];
        CHECK(oc_vl6180x_init(&d, &r.bus, &r.clk, &cfg) == -EINVAL);
    }
    CHECK(r.f.calls == 0);   /* nothing touched the bus */
}

/* Fresh out of reset: the mandatory settings are loaded, then the flag is
 * cleared, and the ranging configuration is written. */
static void test_setup_fresh_device(void)
{
    struct rig r;
    rig_init(&r);
    CHECK(oc_vl6180x_setup(&r.d) == 0);
    CHECK(r.f.private_writes == 28);   /* 30 settings; the fake counts RANGE_SCALER apart */
    CHECK(r.f.regs[0x0207] == 0x01 && r.f.regs[0x0097] == 0xFD && r.f.regs[0x0030] == 0x00);
    CHECK(r.f.regs[0x0016] == 0x00);          /* fresh-out-of-reset cleared */
    CHECK(r.f.regs[0x0014] == 0x24);          /* "new sample ready" interrupt */
    CHECK(r.f.regs[0x010A] == 0x30);
    /* The flag is cleared only after every private setting was written. */
    int clear = find_write(&r.f, 0x0016);
    CHECK(clear >= 0 && find_write(&r.f, 0x0030) < clear);
    /* The first transaction reads the model ID at 0x29, address high byte first. */
    CHECK(r.f.log[0].read && r.f.log[0].reg == 0x0000 && r.f.log[0].addr == 0x29);
}

/* Already set up (not fresh): the private settings are not reloaded, but
 * the ranging configuration is still written. */
static void test_setup_not_fresh(void)
{
    struct rig r;
    rig_init(&r);
    r.f.regs[0x0016] = 0x00;
    CHECK(oc_vl6180x_setup(&r.d) == 0);
    CHECK(r.f.private_writes == 0);
    CHECK(r.f.regs[0x0014] == 0x24);
}

/* Something answers at the address but is not a VL6180X: nothing is written. */
static void test_setup_wrong_model_id(void)
{
    struct rig r;
    rig_init(&r);
    r.f.regs[0x0000] = 0xAA;
    CHECK(oc_vl6180x_setup(&r.d) == -EPROTO);
    CHECK(r.f.calls == 1);
    CHECK(r.f.regs[0x0016] == 0x01);
}

static void test_setup_bus_errors_pass_through(void)
{
    for (unsigned k = 1; k <= 3; k++) {   /* model ID read, fresh read, first write */
        struct rig r;
        rig_init(&r);
        r.f.fail_call = k;
        r.f.fail_errno = EREMOTEIO;
        CHECK(oc_vl6180x_setup(&r.d) == -EREMOTEIO);
    }
    struct rig r;
    rig_init(&r);
    r.f.unplugged = true;
    CHECK(oc_vl6180x_setup(&r.d) == -ENXIO);
}

/* Index of the first logged register read of reg at or after index from, or -1. */
static int find_read_from(const struct fv *f, uint16_t reg, int from)
{
    for (unsigned i = (unsigned)(from < 0 ? 0 : from); i < f->calls && i < FV_MAX_LOG; i++)
        if (f->log[i].read && f->log[i].reg == reg)
            return (int)i;
    return -1;
}

static const uint16_t verified_regs[] = {
    0x0011, 0x010A, 0x0031, 0x0014, 0x001C, 0x02A3, 0x0096, 0x0097,
};

/* Every ranging setting the driver relies on is written explicitly, also on
 * a device that is not fresh and was left with other values, and each one is
 * read back after it was written. */
static void test_setup_writes_and_verifies_ranging_config(void)
{
    struct rig r;
    rig_init(&r);
    r.f.regs[0x0016] = 0x00;   /* not fresh: someone else configured it */
    r.f.regs[0x001C] = 0x3F;   /* longer convergence */
    r.f.regs[0x02A3] = 0x01;   /* interleaved mode on */
    r.f.regs[0x0096] = 0x00;
    r.f.regs[0x0097] = 0x7F;   /* 2x scaling */
    CHECK(oc_vl6180x_setup(&r.d) == 0);
    CHECK(r.f.private_writes == 0);
    CHECK(r.f.regs[0x001C] == 0x31);
    CHECK(r.f.regs[0x02A3] == 0x00);
    CHECK(r.f.regs[0x0096] == 0x00 && r.f.regs[0x0097] == 0xFD);
    CHECK(r.f.regs[0x0011] == 0x10 && r.f.regs[0x010A] == 0x30 && r.f.regs[0x0031] == 0xFF);
    CHECK(r.f.vhv_recalibrations == 1);   /* triggered, and not "verified" (it self-clears) */
    for (size_t i = 0; i < sizeof verified_regs / sizeof verified_regs[0]; i++) {
        int w = find_write(&r.f, verified_regs[i]);
        CHECK(w >= 0);
        CHECK(find_read_from(&r.f, verified_regs[i], w + 1) > w);
    }
    /* the fresh flag is re-read last, after the settings */
    int last_fresh = -1;
    for (unsigned i = 0; i < r.f.calls; i++)
        if (r.f.log[i].read && r.f.log[i].reg == 0x0016)
            last_fresh = (int)i;
    CHECK(last_fresh == (int)r.f.calls - 1);
}

/* A setting that does not read back as written fails setup with -EPROTO; the
 * self-clearing VHV recalibration trigger is not checked. */
static void test_setup_readback_mismatch_is_eproto(void)
{
    for (size_t i = 0; i < sizeof verified_regs / sizeof verified_regs[0]; i++) {
        struct rig r;
        rig_init(&r);
        r.f.corrupt_reg = verified_regs[i];
        CHECK(oc_vl6180x_setup(&r.d) == -EPROTO);
    }
    struct rig r;
    rig_init(&r);
    r.f.corrupt_reg = 0x002E;
    CHECK(oc_vl6180x_setup(&r.d) == 0);
}

/* If the fresh-out-of-reset flag does not stay cleared, reset detection would
 * be blind, so setup refuses. */
static void test_setup_fresh_flag_must_clear(void)
{
    struct rig r;
    rig_init(&r);
    r.f.fresh_sticks = true;
    CHECK(oc_vl6180x_setup(&r.d) == -EPROTO);
}

static void test_fresh_out_of_reset_reads_flag(void)
{
    struct rig r;
    rig_init(&r);
    bool fresh = false;
    CHECK(oc_vl6180x_fresh_out_of_reset(&r.d, &fresh) == 0 && fresh);
    CHECK(oc_vl6180x_setup(&r.d) == 0);
    CHECK(oc_vl6180x_fresh_out_of_reset(&r.d, &fresh) == 0 && !fresh);
    fv_power_on(&r.f);   /* silent reset: no failed transfer in between */
    CHECK(oc_vl6180x_fresh_out_of_reset(&r.d, &fresh) == 0 && fresh);
    r.f.unplugged = true;
    fresh = false;
    CHECK(oc_vl6180x_fresh_out_of_reset(&r.d, &fresh) == -ENXIO && !fresh);
    CHECK(oc_vl6180x_fresh_out_of_reset(nullptr, &fresh) == -EINVAL);
    CHECK(oc_vl6180x_fresh_out_of_reset(&r.d, nullptr) == -EINVAL);
}

static void test_range_error_names(void)
{
    static const char *const want[16] = {
        "NONE", "SYSERR_1", "SYSERR_2", "SYSERR_3", "SYSERR_4", "SYSERR_5",
        "ECE_FAIL", "NO_CONVERGE", "RANGE_IGNORE", "UNDEFINED_9", "UNDEFINED_10",
        "SNR", "RAW_UFLOW", "RAW_OFLOW", "RANGE_UFLOW", "RANGE_OFLOW",
    };
    for (uint8_t c = 0; c < 16; c++) {
        CHECK(strcmp(oc_vl6180x_range_error_name(c), want[c]) == 0);
        CHECK(oc_vl6180x_range_error_is_system(c) == (c >= 1 && c <= 5));
    }
    CHECK(strcmp(oc_vl6180x_range_error_name(16), "?") == 0);
    CHECK(strcmp(oc_vl6180x_range_error_name(255), "?") == 0);
    CHECK(!oc_vl6180x_range_error_is_system(16));
}

/* ---- driver: offset calibration ---- */

/* FACTORY (the default) never writes the offset register. */
static void test_offset_factory_writes_nothing(void)
{
    struct rig r;
    rig_init(&r);
    r.f.factory_offset = -3;
    fv_power_on(&r.f);
    CHECK(r.d.offset_origin == OC_VL6180X_OFFSET_ORIGIN_UNKNOWN);
    CHECK(oc_vl6180x_setup(&r.d) == 0);
    CHECK(find_write(&r.f, 0x0024) < 0);
    int8_t off = 0;
    CHECK(oc_vl6180x_read_offset(&r.d, &off) == 0 && off == -3);
    CHECK(oc_vl6180x_read_offset(nullptr, &off) == -EINVAL);
    CHECK(oc_vl6180x_read_offset(&r.d, nullptr) == -EINVAL);
    /* fresh out of reset: the register still holds the power-on (NVM) value */
    CHECK(r.d.offset_origin == OC_VL6180X_OFFSET_ORIGIN_NVM && r.d.offset_mm == -3);
    /* a second setup on the same powered device can no longer vouch for it */
    CHECK(oc_vl6180x_setup(&r.d) == 0);
    CHECK(r.d.offset_origin == OC_VL6180X_OFFSET_ORIGIN_INHERITED && r.d.offset_mm == -3);
    CHECK(find_write(&r.f, 0x0024) < 0);
}

/* SET then FACTORY on a device that stays powered (distance_probe --offset,
 * then the reader process): FACTORY cannot restore the factory value, so it
 * preserves the SET value, writes nothing, and reports it as INHERITED rather
 * than NVM. Only a power-cycle brings the factory value back. */
static void test_offset_set_then_factory_without_reset(void)
{
    struct fv f;
    fv_init(&f);
    f.factory_offset = 2;
    fv_power_on(&f);
    struct oc_i2c_bus bus;
    struct oc_clock clk;
    fv_bus(&f, &bus, &clk);

    struct oc_vl6180x_cfg set = {.addr = 0x29, .offset_mode = OC_VL6180X_OFFSET_SET,
                                 .offset_mm = -7};
    struct oc_vl6180x probe;
    CHECK(oc_vl6180x_init(&probe, &bus, &clk, &set) == 0);
    CHECK(oc_vl6180x_setup(&probe) == 0);
    CHECK(probe.offset_origin == OC_VL6180X_OFFSET_ORIGIN_SET && probe.offset_mm == -7);
    CHECK(f.regs[0x0016] == 0x00);   /* the probe's setup cleared fresh-out-of-reset */

    const struct oc_vl6180x_cfg factory = OC_VL6180X_CFG_DEFAULT;
    struct oc_vl6180x reader;
    CHECK(oc_vl6180x_init(&reader, &bus, &clk, &factory) == 0);
    const unsigned before = f.calls;
    CHECK(oc_vl6180x_setup(&reader) == 0);
    for (unsigned i = before; i < f.calls && i < FV_MAX_LOG; i++)
        CHECK(f.log[i].read || f.log[i].reg != 0x0024);   /* FACTORY wrote no offset */
    CHECK(f.regs[0x0024] == (uint8_t)-7);                 /* the SET value is still in effect */
    int8_t off = 0;
    CHECK(oc_vl6180x_read_offset(&reader, &off) == 0 && off == -7);
    CHECK(reader.offset_origin == OC_VL6180X_OFFSET_ORIGIN_INHERITED);
    CHECK(reader.offset_mm == -7);

    /* power-cycle: the NVM value is back and is reported as such */
    fv_power_on(&f);
    CHECK(oc_vl6180x_setup(&reader) == 0);
    CHECK(reader.offset_origin == OC_VL6180X_OFFSET_ORIGIN_NVM && reader.offset_mm == 2);

    /* a failed setup forgets the provenance instead of keeping a stale one */
    f.unplugged = true;
    CHECK(oc_vl6180x_setup(&reader) == -ENXIO);
    CHECK(reader.offset_origin == OC_VL6180X_OFFSET_ORIGIN_UNKNOWN && reader.offset_mm == 0);

    CHECK(strcmp(oc_vl6180x_offset_origin_name(OC_VL6180X_OFFSET_ORIGIN_UNKNOWN), "UNKNOWN") == 0);
    CHECK(strcmp(oc_vl6180x_offset_origin_name(OC_VL6180X_OFFSET_ORIGIN_NVM), "NVM") == 0);
    CHECK(strcmp(oc_vl6180x_offset_origin_name(OC_VL6180X_OFFSET_ORIGIN_INHERITED),
                 "INHERITED") == 0);
    CHECK(strcmp(oc_vl6180x_offset_origin_name(OC_VL6180X_OFFSET_ORIGIN_SET), "SET") == 0);
    CHECK(strcmp(oc_vl6180x_offset_origin_name(4), "?") == 0);
}

/* SET writes the two's complement value and verifies it by readback. */
static void test_offset_set_written_and_verified(void)
{
    struct rig r;
    fv_init(&r.f);
    fv_bus(&r.f, &r.bus, &r.clk);
    r.cfg = (struct oc_vl6180x_cfg){.addr = 0x29, .offset_mode = OC_VL6180X_OFFSET_SET,
                                    .offset_mm = -5};
    CHECK(oc_vl6180x_init(&r.d, &r.bus, &r.clk, &r.cfg) == 0);
    CHECK(oc_vl6180x_setup(&r.d) == 0);
    CHECK(r.f.regs[0x0024] == 0xFB);
    int8_t off = 0;
    CHECK(oc_vl6180x_read_offset(&r.d, &off) == 0 && off == -5);
    CHECK(r.d.offset_origin == OC_VL6180X_OFFSET_ORIGIN_SET && r.d.offset_mm == -5);

    fv_power_on(&r.f);
    r.f.corrupt_reg = 0x0024;
    CHECK(oc_vl6180x_setup(&r.d) == -EPROTO);

    struct oc_vl6180x d;
    r.cfg.offset_mode = 2;
    CHECK(oc_vl6180x_init(&d, &r.bus, &r.clk, &r.cfg) == -EINVAL);
}

static void fill(uint8_t *a, size_t n, uint8_t v)
{
    for (size_t i = 0; i < n; i++)
        a[i] = v;
}

static void test_offset_suggest(void)
{
    uint8_t mm[20];
    struct oc_vl6180x_offset_fit fit;

    fill(mm, 10, 47);   /* reads 3 mm short at a 50 mm target */
    CHECK(oc_vl6180x_offset_suggest(50, mm, 10, 0, &fit) == 0);
    CHECK(fit.suggested_mm == 3 && fit.mean_x10_mm == 470 && fit.spread_mm == 0 && fit.n == 10);
    CHECK(oc_vl6180x_offset_suggest(50, mm, 10, -2, &fit) == 0 && fit.suggested_mm == 1);

    fill(mm, 10, 47);   /* mean 47.5: +2.5 rounds away from zero to +3 */
    fill(mm, 5, 48);
    CHECK(oc_vl6180x_offset_suggest(50, mm, 10, 0, &fit) == 0);
    CHECK(fit.mean_x10_mm == 475 && fit.suggested_mm == 3 && fit.spread_mm == 1);
    fill(mm, 10, 52);   /* mean 52.5: -2.5 rounds to -3 */
    fill(mm, 5, 53);
    CHECK(oc_vl6180x_offset_suggest(50, mm, 10, 0, &fit) == 0 && fit.suggested_mm == -3);

    fill(mm, 20, 50);
    CHECK(oc_vl6180x_offset_suggest(50, mm, OC_VL6180X_CAL_MIN_SAMPLES - 1, 0, &fit) == -ENODATA);
    mm[3] = 50 + OC_VL6180X_CAL_MAX_SPREAD_MM + 1;   /* the target moved */
    CHECK(oc_vl6180x_offset_suggest(50, mm, 20, 0, &fit) == -EDOM);
    CHECK(fit.spread_mm == OC_VL6180X_CAL_MAX_SPREAD_MM + 1);
    mm[3] = 50 + OC_VL6180X_CAL_MAX_SPREAD_MM;       /* exactly at the limit is accepted */
    CHECK(oc_vl6180x_offset_suggest(50, mm, 20, 0, &fit) == 0);

    fill(mm, 10, 5);    /* 250 mm short with +127 already applied: does not fit int8 */
    CHECK(oc_vl6180x_offset_suggest(255, mm, 10, 127, &fit) == -ERANGE && fit.suggested_mm == 0);
    fill(mm, 10, 255);
    CHECK(oc_vl6180x_offset_suggest(1, mm, 10, -128, &fit) == -ERANGE);
    fill(mm, 10, 177);  /* -127 from 0 is the lowest that still fits... */
    CHECK(oc_vl6180x_offset_suggest(50, mm, 10, 0, &fit) == 0 && fit.suggested_mm == -127);
    fill(mm, 10, 179);  /* ...and -129 does not */
    CHECK(oc_vl6180x_offset_suggest(50, mm, 10, 0, &fit) == -ERANGE);

    CHECK(oc_vl6180x_offset_suggest(0, mm, 10, 0, &fit) == -EINVAL);
    CHECK(oc_vl6180x_offset_suggest(50, nullptr, 10, 0, &fit) == -EINVAL);
    CHECK(oc_vl6180x_offset_suggest(50, mm, 10, 0, nullptr) == -EINVAL);
}

/* ---- driver: ranging ---- */

static void test_range_transactions(void)
{
    struct rig r;
    rig_init(&r);
    r.f.regs[0x0016] = 0x00;
    fv_push(&r.f, 123, 0);
    CHECK(oc_vl6180x_setup(&r.d) == 0);
    unsigned base = r.f.calls;

    uint8_t mm = 0, st = 0xEE;
    CHECK(oc_vl6180x_range(&r.d, &mm, &st) == 0);
    CHECK(mm == 123);
    CHECK(st == 0x01);   /* error code 0, device ready */
    CHECK(oc_vl6180x_range_error(st) == OC_VL6180X_RANGE_OK);

    /* ready check, clear, start, poll, value, status, clear */
    const struct fv_rec *l = &r.f.log[base];
    CHECK(r.f.calls - base == 7);
    CHECK(l[0].read && l[0].reg == 0x004D);
    CHECK(!l[1].read && l[1].reg == 0x0015 && l[1].value == 0x07);
    CHECK(!l[2].read && l[2].reg == 0x0018 && l[2].value == 0x01);
    CHECK(l[3].read && l[3].reg == 0x004F);
    CHECK(l[4].read && l[4].reg == 0x0062);
    CHECK(l[5].read && l[5].reg == 0x004D);
    CHECK(!l[6].read && l[6].reg == 0x0015 && l[6].value == 0x07);
    for (unsigned i = 0; i < 7; i++)
        CHECK(l[i].addr == 0x29);
    CHECK(r.f.starts == 1);
}

static void test_range_uses_configured_address(void)
{
    struct rig r;
    fv_init(&r.f);
    fv_bus(&r.f, &r.bus, &r.clk);
    r.cfg = (struct oc_vl6180x_cfg){.addr = 0x30};
    CHECK(oc_vl6180x_init(&r.d, &r.bus, &r.clk, &r.cfg) == 0);
    uint8_t mm, st;
    CHECK(oc_vl6180x_range(&r.d, &mm, &st) == 0);
    for (unsigned i = 0; i < r.f.calls; i++)
        CHECK(r.f.log[i].addr == 0x30);
}

/* The value is never read before "new sample ready", however long the range
 * takes within the deadline. */
static void test_range_waits_for_new_sample(void)
{
    struct rig r;
    rig_init(&r);
    r.f.meas_polls = 20;
    r.f.not_ready_polls = 3;
    fv_push(&r.f, 77, 0);
    uint8_t mm = 0, st = 0;
    CHECK(oc_vl6180x_range(&r.d, &mm, &st) == 0);
    CHECK(mm == 77);
    CHECK(r.f.early_value_reads == 0);
}

/* Every call starts a new range and returns that range's result. */
static void test_no_duplicate_samples(void)
{
    struct rig r;
    rig_init(&r);
    fv_push(&r.f, 10, 0);
    fv_push(&r.f, 20, 0);
    fv_push(&r.f, 30, 0);
    uint8_t mm, st;
    for (uint8_t want = 10; want <= 30; want += 10) {
        CHECK(oc_vl6180x_range(&r.d, &mm, &st) == 0);
        CHECK(mm == want);
    }
    CHECK(r.f.starts == 3);
}

/* An attempt that fails after its range completed leaves "new sample ready"
 * set. The next attempt must clear it before starting, so it waits for its
 * own range instead of returning the stale one. */
static void test_stale_result_is_not_returned(void)
{
    struct rig r;
    rig_init(&r);
    fv_push(&r.f, 11, 0);
    fv_push(&r.f, 22, 0);
    r.f.meas_polls = 2;
    r.f.fail_call = 7;   /* ready, clear, start, 3 polls (done on the 3rd), value read fails */
    r.f.fail_errno = EIO;
    uint8_t mm = 0, st = 0;
    CHECK(oc_vl6180x_range(&r.d, &mm, &st) == -EIO);
    CHECK(r.f.int_status == 0x04);   /* the stale result is still flagged */
    CHECK(oc_vl6180x_range(&r.d, &mm, &st) == 0);
    CHECK(mm == 22);
    CHECK(r.f.early_value_reads == 0);
}

/* A range flagged invalid by the device is returned, not hidden: 0 with the
 * error code in bits 7:4 of the status byte. */
static void test_range_error_code_is_reported(void)
{
    struct rig r;
    rig_init(&r);
    fv_push(&r.f, 255, 11);
    uint8_t mm = 0, st = 0;
    CHECK(oc_vl6180x_range(&r.d, &mm, &st) == 0);
    CHECK(oc_vl6180x_range_error(st) == 11);
    CHECK(st == (11u << 4 | 0x01u));
}

static void test_range_timeout_never_completes(void)
{
    struct rig r;
    rig_init(&r);
    r.f.stuck = true;
    uint64_t t0 = r.f.now;
    uint8_t mm = 0xAB, st = 0xCD;
    CHECK(oc_vl6180x_range(&r.d, &mm, &st) == -ETIMEDOUT);
    CHECK(mm == 0xAB && st == 0xCD);   /* outputs untouched */
    CHECK(r.f.now - t0 >= OC_VL6180X_TIMEOUT_NS);
    CHECK(r.f.now - t0 <= OC_VL6180X_TIMEOUT_NS + OC_VL6180X_POLL_NS);
    CHECK(r.f.max_sleep_ns <= OC_VL6180X_POLL_NS);
    CHECK(r.f.early_value_reads == 0);
}

static void test_range_timeout_device_never_ready(void)
{
    struct rig r;
    rig_init(&r);
    r.f.not_ready_polls = 1000000;
    uint8_t mm, st;
    CHECK(oc_vl6180x_range(&r.d, &mm, &st) == -ETIMEDOUT);
    CHECK(r.f.starts == 0);   /* never started while not ready */
}

/* A clock that never advances must not hang the reader. */
static void test_timeout_terminates_with_frozen_clock(void)
{
    struct rig r;
    rig_init(&r);
    r.f.stuck = true;
    r.f.frozen = true;
    uint8_t mm, st;
    CHECK(oc_vl6180x_range(&r.d, &mm, &st) == -ETIMEDOUT);
    CHECK(r.f.calls < 2 * (OC_VL6180X_TIMEOUT_NS / OC_VL6180X_POLL_NS) + 10);
}

static void test_range_bus_errors_pass_through_each_step(void)
{
    for (unsigned k = 1; k <= 7; k++) {
        struct rig r;
        rig_init(&r);
        fv_push(&r.f, 50, 0);
        r.f.fail_call = k;
        r.f.fail_errno = EREMOTEIO;
        uint8_t mm = 0xAB, st = 0xCD;
        CHECK(oc_vl6180x_range(&r.d, &mm, &st) == -EREMOTEIO);
        CHECK(mm == 0xAB && st == 0xCD);
    }
}

static void test_range_clock_failure_stops_before_bus(void)
{
    struct rig r;
    rig_init(&r);
    r.f.now_fail_from = 1;
    r.f.now_errno = EINVAL;
    uint8_t mm, st;
    CHECK(oc_vl6180x_range(&r.d, &mm, &st) == -EINVAL);
    CHECK(r.f.calls == 0);
    CHECK(oc_vl6180x_range(nullptr, &mm, &st) == -EINVAL);
    CHECK(oc_vl6180x_range(&r.d, nullptr, &st) == -EINVAL);
    CHECK(oc_vl6180x_range(&r.d, &mm, nullptr) == -EINVAL);
    CHECK(oc_vl6180x_setup(nullptr) == -EINVAL);
}

/* ---- adapter: oc_distance -> oc_sample ---- */

struct drig {
    struct fv f;
    struct oc_i2c_bus bus;
    struct oc_clock clk;
    struct oc_distance dist;
};

static void drig_init(struct drig *r)
{
    fv_init(&r->f);
    fv_bus(&r->f, &r->bus, &r->clk);
    struct oc_vl6180x_cfg cfg = OC_VL6180X_CFG_DEFAULT;
    CHECK(oc_distance_init(&r->dist, &r->bus, &r->clk, &cfg) == 0);
}

static void test_status_mapping(void)
{
    CHECK(oc_distance_status_for_errno(-ENXIO) == OC_ST_NACK);
    CHECK(oc_distance_status_for_errno(-EREMOTEIO) == OC_ST_NACK);
    CHECK(oc_distance_status_for_errno(-ETIMEDOUT) == OC_ST_TIMEOUT);
    CHECK(oc_distance_status_for_errno(-EPROTO) == OC_ST_IO_ERR);
    CHECK(oc_distance_status_for_errno(-EIO) == OC_ST_IO_ERR);
    CHECK(oc_distance_status_for_errno(-EBUSY) == OC_ST_IO_ERR);
}

static void test_distance_init_validation(void)
{
    struct drig r;
    drig_init(&r);
    struct oc_vl6180x_cfg cfg = OC_VL6180X_CFG_DEFAULT;
    CHECK(oc_distance_init(nullptr, &r.bus, &r.clk, &cfg) == -EINVAL);
    CHECK(oc_distance_init(&r.dist, nullptr, &r.clk, &cfg) == -EINVAL);
    cfg.addr = 0;
    CHECK(oc_distance_init(&r.dist, &r.bus, &r.clk, &cfg) == -EINVAL);
    struct oc_sample s;
    CHECK(oc_distance_sample(nullptr, &s, nullptr) == -EINVAL);
    CHECK(oc_distance_sample(&r.dist, nullptr, nullptr) == -EINVAL);
    CHECK(r.f.calls == 0);
}

/* The first attempt sets the device up, then ranges: a valid OK sample. */
static void test_distance_ok_sample(void)
{
    struct drig r;
    drig_init(&r);
    r.f.meas_polls = 5;
    fv_push(&r.f, 87, 0);
    uint64_t before = r.f.now;
    struct oc_sample s;
    int io = 99;
    CHECK(oc_distance_sample(&r.dist, &s, &io) == 0);
    CHECK(io == 0);
    CHECK(s.status == OC_ST_OK && s.value == 87);
    CHECK(s.source == OC_SOURCE_DISTANCE);
    CHECK(s.origin == OC_ORIGIN_SIMULATED);
    CHECK(s.seq == 0);
    CHECK(s.aux == 0x01);                  /* raw range status: code 0, ready */
    CHECK(s.t_mono_ns > before);           /* taken after the attempt */
    CHECK(r.f.regs[0x0016] == 0x00);       /* setup ran on the first attempt */
    CHECK(oc_sample_validate(&s) == 0);
}

/* A device-flagged invalid range is RANGE_ERR with value 0 and the raw
 * status byte in aux; it is not a bus failure, so no re-setup follows. */
static void test_distance_range_error(void)
{
    struct drig r;
    drig_init(&r);
    fv_push(&r.f, 255, 15);   /* range overflow: nothing in range */
    fv_push(&r.f, 40, 0);
    struct oc_sample s;
    int io = 99;
    CHECK(oc_distance_sample(&r.dist, &s, &io) == 0);
    CHECK(io == 0);
    CHECK(s.status == OC_ST_RANGE_ERR && s.value == 0);
    CHECK(s.aux == (15u << 4 | 0x01u));
    unsigned mark = r.f.calls;
    CHECK(oc_distance_sample(&r.dist, &s, &io) == 0);
    CHECK(s.status == OC_ST_OK && s.value == 40);
    for (unsigned i = mark; i < r.f.calls; i++)   /* no setup: model ID not re-read */
        CHECK(!(r.f.log[i].read && r.f.log[i].reg == 0x0000));
}

/* Bus failures map to statuses with value 0 and aux 0; the errno comes back
 * through io_errno. */
static void test_distance_failures_map_and_zero_value(void)
{
    struct { bool unplug; bool stuck; uint8_t model; int want_io; uint8_t want_st; } c[] = {
        {true, false, 0xB4, -ENXIO, OC_ST_NACK},
        {false, true, 0xB4, -ETIMEDOUT, OC_ST_TIMEOUT},
        {false, false, 0xAA, -EPROTO, OC_ST_IO_ERR},
    };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        struct drig r;
        drig_init(&r);
        r.f.unplugged = c[i].unplug;
        r.f.stuck = c[i].stuck;
        r.f.regs[0x0000] = c[i].model;
        fv_push(&r.f, 99, 0);
        struct oc_sample s;
        int io = 0;
        CHECK(oc_distance_sample(&r.dist, &s, &io) == 0);
        CHECK(io == c[i].want_io);
        CHECK(s.status == c[i].want_st);
        CHECK(s.value == 0 && s.aux == 0);
        CHECK(oc_sample_validate(&s) == 0);
    }
}

static void test_distance_seq_counts_attempts(void)
{
    struct drig r;
    drig_init(&r);
    struct oc_sample s;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0 && s.seq == 0);
    r.f.unplugged = true;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0 && s.seq == 1);
    CHECK(s.status == OC_ST_NACK);
    r.f.unplugged = false;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0 && s.seq == 2);

    r.dist.seq = UINT32_MAX;   /* wraps like the light reader */
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0 && s.seq == UINT32_MAX);
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0 && s.seq == 0);
}

/* Unplugging the sensor gives NACK samples; when it comes back power-cycled
 * (settings lost, fresh out of reset) the next attempt sets it up again and
 * readings resume, with no restart of the reader. */
static void test_distance_unplug_and_replug_recovers(void)
{
    struct drig r;
    drig_init(&r);
    fv_push(&r.f, 10, 0);
    fv_push(&r.f, 20, 0);
    struct oc_sample s;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0 && s.status == OC_ST_OK);
    CHECK(r.f.private_writes == 28);

    r.f.unplugged = true;
    for (int i = 0; i < 3; i++) {
        CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);
        CHECK(s.status == OC_ST_NACK && s.value == 0);
    }

    r.f.unplugged = false;
    fv_power_on(&r.f);   /* re-plugged: power-cycled, settings gone */
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);
    CHECK(s.status == OC_ST_OK && s.value == 20);
    CHECK(r.f.private_writes == 56);    /* mandatory settings reloaded */
    CHECK(r.f.regs[0x0016] == 0x00);
    CHECK(r.f.regs[0x0014] == 0x24);
}

static void test_distance_origin_fixed_at_init(void)
{
    struct drig r;
    fv_init(&r.f);
    fv_bus(&r.f, &r.bus, &r.clk);
    r.bus.origin = OC_ORIGIN_REPLAYED;
    struct oc_vl6180x_cfg cfg = OC_VL6180X_CFG_DEFAULT;
    CHECK(oc_distance_init(&r.dist, &r.bus, &r.clk, &cfg) == 0);
    r.bus.origin = OC_ORIGIN_LIVE;   /* later edits to the caller's bus do not reach samples */
    struct oc_sample s;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);
    CHECK(s.origin == OC_ORIGIN_REPLAYED);
}

/* A failed clock read means no timestamp: no sample is produced, the attempt's
 * errno is still reported, and seq is consumed. */
static void test_distance_clock_failure_is_not_fabricated(void)
{
    struct drig r;
    drig_init(&r);
    r.f.unplugged = true;
    struct oc_sample s, before;
    memset(&s, 0x5A, sizeof s);
    before = s;
    r.f.now_fail_from = 1;
    r.f.now_errno = EINVAL;
    int io = 0;
    /* setup's NACK happens before any clock use; the timestamp read fails */
    CHECK(oc_distance_sample(&r.dist, &s, &io) == -EINVAL);
    CHECK(io == -ENXIO);
    CHECK(memcmp(&s, &before, sizeof s) == 0);
    CHECK(r.dist.seq == 1);
}

static void test_distance_samples_survive_the_wire(void)
{
    struct drig r;
    drig_init(&r);
    fv_push(&r.f, 200, 0);
    fv_push(&r.f, 0, 11);
    for (int i = 0; i < 2; i++) {
        struct oc_sample s, back;
        CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);
        uint8_t wire[OC_MSG_SAMPLE_SIZE];
        size_t n = 0;
        CHECK(oc_msg_sample_encode(&s, wire, sizeof wire, &n) == 0 && n == OC_MSG_SAMPLE_SIZE);
        CHECK(oc_msg_sample_decode(wire, n, &back) == 0);
        /* field by field: memcmp would also compare uninitialised padding */
        CHECK(s.t_mono_ns == back.t_mono_ns && s.seq == back.seq &&
              s.source == back.source && s.origin == back.origin &&
              s.status == back.status && s.value == back.value && s.aux == back.aux);
    }
}

/* A silent reset (brownout, or unplug and replug between two attempts) fails
 * no transfer, so only the fresh-out-of-reset check can see it. The next
 * attempt reloads the mandatory settings before ranging. */
static void test_distance_silent_reset_detected(void)
{
    struct drig r;
    drig_init(&r);
    fv_push(&r.f, 10, 0);
    fv_push(&r.f, 20, 0);
    fv_push(&r.f, 30, 0);
    struct oc_sample s;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0 && s.status == OC_ST_OK);
    CHECK(r.f.private_writes == 28);

    fv_power_on(&r.f);   /* reset with no failed transfer */
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);
    CHECK(s.status == OC_ST_OK && s.value == 20);
    CHECK(r.f.private_writes == 56);
    CHECK(r.f.regs[0x0016] == 0x00 && r.f.regs[0x0014] == 0x24);

    unsigned mark = r.f.calls;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0 && s.value == 30);
    CHECK(r.f.private_writes == 56);   /* no further reload */
    for (unsigned i = mark; i < r.f.calls; i++)
        CHECK(!(r.f.log[i].read && r.f.log[i].reg == 0x0000));

    struct oc_distance_stats st;
    CHECK(oc_distance_get_stats(&r.dist, &st) == 0);
    CHECK(st.silent_resets == 1 && st.setups == 2 && st.setup_failures == 0);
}

/* On a set-up device the first transfer of every attempt is the fresh check,
 * before anything that could start a range. */
static void test_distance_fresh_check_precedes_range(void)
{
    struct drig r;
    drig_init(&r);
    struct oc_sample s;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);
    for (int k = 0; k < 3; k++) {
        unsigned mark = r.f.calls;
        CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0 && s.status == OC_ST_OK);
        CHECK(r.f.log[mark].read && r.f.log[mark].reg == 0x0016);
        CHECK(r.f.calls - mark == 8);   /* fresh check + the 7 range transfers */
    }
}

/* A range carrying a system error code (1-5) is reported as RANGE_ERR with
 * the raw byte, and the next attempt sets the device up again. */
static void test_distance_system_error_forces_setup(void)
{
    struct drig r;
    drig_init(&r);
    fv_push(&r.f, 0, 4);
    fv_push(&r.f, 33, 0);
    struct oc_sample s;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);
    CHECK(s.status == OC_ST_RANGE_ERR && s.value == 0 && s.aux == (4u << 4 | 0x01u));
    unsigned mark = r.f.calls;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);
    CHECK(s.status == OC_ST_OK && s.value == 33);
    CHECK(r.f.log[mark].read && r.f.log[mark].reg == 0x0000);   /* setup ran first */
    struct oc_distance_stats st;
    CHECK(oc_distance_get_stats(&r.dist, &st) == 0);
    CHECK(st.system_errors == 1 && st.setups == 2 && st.range_errors[4] == 1);
}

static void test_distance_stats_count_outcomes(void)
{
    struct drig r;
    drig_init(&r);
    fv_push(&r.f, 50, 0);
    fv_push(&r.f, 255, 11);
    fv_push(&r.f, 51, 0);
    struct oc_sample s;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);   /* setup + OK */
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);   /* SNR */
    r.f.unplugged = true;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);   /* fresh check NACKs */
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);   /* setup NACKs */
    r.f.unplugged = false;
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);   /* setup + OK */
    CHECK(s.status == OC_ST_OK && s.value == 51);

    struct oc_distance_stats st;
    CHECK(oc_distance_get_stats(&r.dist, &st) == 0);
    CHECK(st.attempts == 5);
    CHECK(st.setups == 3 && st.setup_failures == 1);
    CHECK(st.io_failures == 2);
    CHECK(st.range_errors[0] == 2 && st.range_errors[11] == 1);
    CHECK(st.system_errors == 0 && st.silent_resets == 0);
    CHECK(oc_distance_get_stats(nullptr, &st) == -EINVAL);
    CHECK(oc_distance_get_stats(&r.dist, nullptr) == -EINVAL);
}

/* ---- hardware health (oc_distance_health) ---- */

#define HEALTH_SENTINEL 0xEEu

static struct oc_sample health_sample(uint8_t status, uint32_t aux)
{
    return (struct oc_sample){.t_mono_ns = 1, .seq = 0, .source = OC_SOURCE_DISTANCE,
                              .origin = OC_ORIGIN_LIVE, .status = status,
                              .value = status == OC_ST_OK ? 87 : 0, .aux = aux};
}

/* Health of (status, aux), or HEALTH_SENTINEL when the call is rejected; a
 * rejected call must also leave *out untouched and return exactly -EINVAL. */
static uint8_t health_of(uint8_t status, uint32_t aux)
{
    const struct oc_sample s = health_sample(status, aux);
    uint8_t h = HEALTH_SENTINEL;
    const int rc = oc_distance_health(&s, &h);
    CHECK(rc == 0 || rc == -EINVAL);
    if (rc != 0)
        CHECK(h == HEALTH_SENTINEL);
    return rc == 0 ? h : HEALTH_SENTINEL;
}

/* Every range error code, as the adapter reports it (code in bits 7:4 and the
 * ready bit set): scene codes are NO_RANGE, chip and unused codes are FAULT,
 * and code 0 is not a RANGE_ERR the adapter can produce. */
static void test_health_range_error_codes(void)
{
    static const uint8_t want[16] = {
        [0] = HEALTH_SENTINEL,
        [1] = OC_DIST_HEALTH_FAULT, [2] = OC_DIST_HEALTH_FAULT, [3] = OC_DIST_HEALTH_FAULT,
        [4] = OC_DIST_HEALTH_FAULT, [5] = OC_DIST_HEALTH_FAULT,
        [6] = OC_DIST_HEALTH_NO_RANGE,    /* ECE_FAIL */
        [7] = OC_DIST_HEALTH_NO_RANGE,    /* NO_CONVERGE: what the Pi reported with no target */
        [8] = OC_DIST_HEALTH_NO_RANGE,    /* RANGE_IGNORE */
        [9] = OC_DIST_HEALTH_FAULT,       /* unused in the datasheet */
        [10] = OC_DIST_HEALTH_FAULT,      /* unused in the datasheet */
        [11] = OC_DIST_HEALTH_NO_RANGE,   /* SNR */
        [12] = OC_DIST_HEALTH_NO_RANGE, [13] = OC_DIST_HEALTH_NO_RANGE,   /* RAW_UFLOW/OFLOW */
        [14] = OC_DIST_HEALTH_NO_RANGE, [15] = OC_DIST_HEALTH_NO_RANGE,   /* RANGE_UFLOW/OFLOW */
    };
    for (uint32_t code = 0; code < 16; code++) {
        const uint8_t got = health_of(OC_ST_RANGE_ERR, code << 4 | 0x01u);
        if (got != want[code])
            fprintf(stderr, "  code %u: got %u want %u\n", code, got, want[code]);
        CHECK(got == want[code]);
        /* The scene/fault split must agree with the driver's own system-error test. */
        if (code != 0)
            CHECK(oc_vl6180x_range_error_is_system((uint8_t)code) ==
                  (code >= 1 && code <= 5));
    }
}

static void test_health_statuses(void)
{
    CHECK(health_of(OC_ST_OK, 0x01) == OC_DIST_HEALTH_MEASURED);   /* what the adapter sends */
    CHECK(health_of(OC_ST_OK, 0x00) == OC_DIST_HEALTH_MEASURED);   /* simulation sends aux 0 */
    CHECK(health_of(OC_ST_NACK, 0) == OC_DIST_HEALTH_FAULT);
    CHECK(health_of(OC_ST_TIMEOUT, 0) == OC_DIST_HEALTH_FAULT);
    CHECK(health_of(OC_ST_IO_ERR, 0) == OC_DIST_HEALTH_FAULT);
}

/* Bits 3:0 of the range-status byte (ready flags) never change the answer. */
static void test_health_ignores_low_bits(void)
{
    for (uint32_t lo = 0; lo < 16; lo++) {
        CHECK(health_of(OC_ST_OK, lo) == OC_DIST_HEALTH_MEASURED);
        CHECK(health_of(OC_ST_RANGE_ERR, 7u << 4 | lo) == OC_DIST_HEALTH_NO_RANGE);
        CHECK(health_of(OC_ST_RANGE_ERR, 4u << 4 | lo) == OC_DIST_HEALTH_FAULT);
    }
}

/* Anything the adapter cannot produce is rejected, never classified. */
static void test_health_rejects_invalid(void)
{
    struct oc_sample s = health_sample(OC_ST_OK, 0x01);
    uint8_t h = HEALTH_SENTINEL;
    CHECK(oc_distance_health(nullptr, &h) == -EINVAL && h == HEALTH_SENTINEL);
    CHECK(oc_distance_health(&s, nullptr) == -EINVAL);

    s.source = OC_SOURCE_LIGHT;
    CHECK(oc_distance_health(&s, &h) == -EINVAL && h == HEALTH_SENTINEL);
    s = health_sample(OC_ST_OK, 0x01);
    s.origin = 0;   /* not a legal sample origin */
    CHECK(oc_distance_health(&s, &h) == -EINVAL && h == HEALTH_SENTINEL);
    s = health_sample(OC_ST_RANGE_ERR, 7u << 4 | 1u);
    s.value = 5;    /* non-OK with a value: illegal sample */
    CHECK(oc_distance_health(&s, &h) == -EINVAL && h == HEALTH_SENTINEL);

    CHECK(health_of(OC_ST_SATURATED, 0) == HEALTH_SENTINEL);   /* light-only status */
    CHECK(health_of(OC_ST_STALE, 0) == HEALTH_SENTINEL);
    CHECK(health_of(0, 0) == HEALTH_SENTINEL);
    CHECK(health_of(99, 0) == HEALTH_SENTINEL);
    CHECK(health_of(OC_ST_OK, 7u << 4 | 1u) == HEALTH_SENTINEL);         /* OK with an error code */
    CHECK(health_of(OC_ST_RANGE_ERR, 0x01) == HEALTH_SENTINEL);         /* RANGE_ERR, code 0 */
    CHECK(health_of(OC_ST_RANGE_ERR, 0x171) == HEALTH_SENTINEL);        /* aux wider than a byte */
    CHECK(health_of(OC_ST_OK, 0xFFFFFFFFu) == HEALTH_SENTINEL);
    CHECK(health_of(OC_ST_NACK, 7u << 4 | 1u) == HEALTH_SENTINEL);      /* bus failure carries aux 0 */
    CHECK(health_of(OC_ST_TIMEOUT, 1) == HEALTH_SENTINEL);
    CHECK(health_of(OC_ST_IO_ERR, 0x40) == HEALTH_SENTINEL);
}

static void test_health_names(void)
{
    CHECK(strcmp(oc_distance_health_name(OC_DIST_HEALTH_MEASURED), "MEASURED") == 0);
    CHECK(strcmp(oc_distance_health_name(OC_DIST_HEALTH_NO_RANGE), "NO_RANGE") == 0);
    CHECK(strcmp(oc_distance_health_name(OC_DIST_HEALTH_FAULT), "FAULT") == 0);
    CHECK(strcmp(oc_distance_health_name(0), "?") == 0);
    CHECK(strcmp(oc_distance_health_name(4), "?") == 0);
    CHECK(strcmp(oc_distance_health_name(255), "?") == 0);
}

/* Classifies the adapter's own sample, and the same sample after a trip over
 * the wire (the hub and supervisor will classify decoded samples). */
static uint8_t health_after_wire(const struct oc_sample *s)
{
    uint8_t a = HEALTH_SENTINEL, b = HEALTH_SENTINEL;
    CHECK(oc_distance_health(s, &a) == 0);
    uint8_t buf[OC_MSG_SAMPLE_SIZE];
    size_t n = 0;
    struct oc_sample back;
    CHECK(oc_msg_sample_encode(s, buf, sizeof buf, &n) == 0);
    CHECK(oc_msg_sample_decode(buf, n, &back) == 0);
    CHECK(oc_distance_health(&back, &b) == 0);
    CHECK(a == b);
    return a;
}

/* End to end through the adapter and the simulated device: a working sensor
 * with nothing in front of it is NO_RANGE, never FAULT; bus failures, chip
 * faults and a wrong device are FAULT; recovery is MEASURED again. */
static void test_health_end_to_end(void)
{
    struct drig r;
    drig_init(&r);
    fv_push(&r.f, 87, 0);
    fv_push(&r.f, 255, 7);    /* NO_CONVERGE, as the Pi reported with no target */
    fv_push(&r.f, 255, 15);   /* RANGE_OFLOW */
    fv_push(&r.f, 0, 4);      /* chip system error */
    fv_push(&r.f, 255, 9);    /* unused code */
    fv_push(&r.f, 41, 0);
    struct oc_sample s;
    static const uint8_t want[] = {OC_DIST_HEALTH_MEASURED, OC_DIST_HEALTH_NO_RANGE,
                                   OC_DIST_HEALTH_NO_RANGE, OC_DIST_HEALTH_FAULT,
                                   OC_DIST_HEALTH_FAULT, OC_DIST_HEALTH_MEASURED};
    for (size_t i = 0; i < sizeof want; i++) {
        CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);
        CHECK(health_after_wire(&s) == want[i]);
    }

    r.f.unplugged = true;     /* NACK */
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);
    CHECK(s.status == OC_ST_NACK && health_after_wire(&s) == OC_DIST_HEALTH_FAULT);
    r.f.unplugged = false;
    fv_push(&r.f, 50, 0);
    CHECK(oc_distance_sample(&r.dist, &s, nullptr) == 0);   /* re-setup, then OK */
    CHECK(s.status == OC_ST_OK && health_after_wire(&s) == OC_DIST_HEALTH_MEASURED);

    struct drig t;
    drig_init(&t);
    t.f.stuck = true;         /* TIMEOUT */
    fv_push(&t.f, 50, 0);
    CHECK(oc_distance_sample(&t.dist, &s, nullptr) == 0);
    CHECK(s.status == OC_ST_TIMEOUT && health_after_wire(&s) == OC_DIST_HEALTH_FAULT);

    struct drig w;
    drig_init(&w);
    w.f.regs[0x0000] = 0xAA;  /* wrong model ID: IO_ERR (-EPROTO) */
    CHECK(oc_distance_sample(&w.dist, &s, nullptr) == 0);
    CHECK(s.status == OC_ST_IO_ERR && health_after_wire(&s) == OC_DIST_HEALTH_FAULT);
}

int main(void)
{
    RUN(test_init_validates_before_hardware);
    RUN(test_setup_fresh_device);
    RUN(test_setup_not_fresh);
    RUN(test_setup_wrong_model_id);
    RUN(test_setup_bus_errors_pass_through);
    RUN(test_setup_writes_and_verifies_ranging_config);
    RUN(test_setup_readback_mismatch_is_eproto);
    RUN(test_setup_fresh_flag_must_clear);
    RUN(test_fresh_out_of_reset_reads_flag);
    RUN(test_range_error_names);
    RUN(test_offset_factory_writes_nothing);
    RUN(test_offset_set_written_and_verified);
    RUN(test_offset_set_then_factory_without_reset);
    RUN(test_offset_suggest);
    RUN(test_range_transactions);
    RUN(test_range_uses_configured_address);
    RUN(test_range_waits_for_new_sample);
    RUN(test_no_duplicate_samples);
    RUN(test_stale_result_is_not_returned);
    RUN(test_range_error_code_is_reported);
    RUN(test_range_timeout_never_completes);
    RUN(test_range_timeout_device_never_ready);
    RUN(test_timeout_terminates_with_frozen_clock);
    RUN(test_range_bus_errors_pass_through_each_step);
    RUN(test_range_clock_failure_stops_before_bus);
    RUN(test_status_mapping);
    RUN(test_distance_init_validation);
    RUN(test_distance_ok_sample);
    RUN(test_distance_range_error);
    RUN(test_distance_failures_map_and_zero_value);
    RUN(test_distance_seq_counts_attempts);
    RUN(test_distance_unplug_and_replug_recovers);
    RUN(test_distance_origin_fixed_at_init);
    RUN(test_distance_clock_failure_is_not_fabricated);
    RUN(test_distance_samples_survive_the_wire);
    RUN(test_distance_silent_reset_detected);
    RUN(test_distance_fresh_check_precedes_range);
    RUN(test_distance_system_error_forces_setup);
    RUN(test_distance_stats_count_outcomes);
    RUN(test_health_range_error_codes);
    RUN(test_health_statuses);
    RUN(test_health_ignores_low_bits);
    RUN(test_health_rejects_invalid);
    RUN(test_health_names);
    RUN(test_health_end_to_end);

    if (failures != 0) {
        fprintf(stderr, "test_distance: %d check(s) failed\n", failures);
        return 1;
    }
    printf("test_distance: all passed\n");
    return 0;
}

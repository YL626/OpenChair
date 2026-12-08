#ifndef OC_HUB_UI_H
#define OC_HUB_UI_H

/* oc_hub_ui: runs the S9.1 UI (oc_app) inside the hub process (S9.2, #37).
 *
 * It owns the screen model (oc_disp), the button queue (oc_input) and the
 * state machine (oc_app). It executes oc_app's commands through the hub's
 * callbacks (ops), which wrap the hub's own oc_dsess and result reporting, so
 * no diagnostic algorithm or lifecycle state is duplicated here.
 *
 * CLI mode (--ui cli / cli3), the only front end until the PiTFT backend
 * exists:
 *   input   bytes from a nonblocking descriptor (stdin, or since S10.1 the
 *           hub's own --ui-in FIFO): u/k = UP, d/j = DOWN,
 *           b/h = BACK, e/l = ENTER; whitespace ignored; anything else, and b
 *           in three-button mode, is counted and ignored. At most
 *           OC_HUB_UI_READ_MAX bytes are read per pass. EOF or a read error
 *           is an input failure: oc_app cancels any capture and the UI goes
 *           headless; the descriptor leaves the poll set.
 *   output  on its OWN descriptor (stderr, or the hub's own --ui-out FIFO), never the hub's
 *           report channel: each changed row as one line
 *             SCREEN f=<frame> r=<row> |<text>| <attr map>
 *           followed by SCREEN_END f=<frame>, through a private nonblocking
 *           oc_runlog (O_NONBLOCK is set and then verified). A full pipe drops
 *           the line (counted) and the whole screen is resent on a later pass;
 *           a dead consumer (EPIPE, EBADF ...) is a display failure. Neither
 *           can delay or fail the hub's CRITICAL report lines, which stay on
 *           stdout. Lines are well under PIPE_BUF, so a pipe never sees a
 *           partial one.
 *
 * Commands: SELECT_CTRL -> ops.bind; BEGIN -> ops.begin; CANCEL -> refused
 * with -ESTALE if it names an attempt that is not ops.attempt()'s current one,
 * else ops.cancel; MANUAL -> oc_diag_manual, then ops.report (persist + log)
 * and oc_app_result with the command's seq. AUTO results are passed in by the
 * hub with oc_hub_ui_result after it has reported them, so each result is
 * persisted and listed exactly once.
 *
 * Bounded per pass: one read, at most 4 commands before and 4 after the step,
 * one oc_app_step (O(rows)). The service duration is measured with
 * CLOCK_MONOTONIC into a small histogram (host numbers only).
 *
 * Ownership: both descriptors belong to the caller; init sets O_NONBLOCK on
 * them and oc_hub_ui_close restores their flags (call it before the caller
 * restores any descriptor sharing the same open file description). A process
 * killed before that leaves them nonblocking, as oc_runlog does for stdout.
 * Single-threaded; owned by the hub loop. */

#include <stddef.h>
#include <stdint.h>

#include "oc_app.h"
#include "oc_fbdev.h"
#include "oc_gpio_btn.h"
#include "oc_runlog.h"

/* Stage 2C: PITFT / PITFT3 run the same oc_app on the physical PiTFT. The
 * screen is drawn by oc_fbdev (cfg.fb) and raw switch levels come from
 * oc_gpio_btn (cfg.gpio), debounced by oc_input with
 * OC_INPUT_DEBOUNCE_DEFAULT_NS (never the CLI's OC_HUB_UI_DEBOUNCE_NS).
 * Both objects are opened, owned and closed by the caller; in_fd / screen_fd
 * are unused (-1). The GPIO descriptor is the poll descriptor; every pass also
 * samples the line values, and oc_hub_ui_next_ns includes the debounce
 * settle deadline so a press surfaces without waiting for the refresh tick.
 * There is no stale-input discard: a button already held when the UI starts
 * settles as held without an event (oc_input), so it cannot act by itself.
 * A GPIO read error is an input failure, an fbdev write error a display
 * failure: either makes the UI headless (UI_FAIL), sensing continues. */
enum oc_hub_ui_mode : uint8_t { OC_HUB_UI_OFF = 0, OC_HUB_UI_CLI, OC_HUB_UI_CLI3, OC_HUB_UI_PITFT, OC_HUB_UI_PITFT3 };

#define OC_HUB_UI_READ_MAX 64u
#define OC_HUB_UI_REFRESH_NS 250000000ull   /* live status redraw cadence */
#define OC_HUB_UI_DEBOUNCE_NS 1000000ull    /* oc_input config; CLI keys are injected */
/* S10.1: stale input. Bytes already pending on the input when init runs were
 * typed against no screen of this process (e.g. while a previous hub was
 * down): init reads and discards at most OC_HUB_UI_DISCARD_MAX of them. If
 * more remain, `discarding` stays set and each later pass discards at most
 * OC_HUB_UI_DISCARD_PASS bytes (reading even without a readiness hint) until a
 * read finds the input empty (EAGAIN). Keys are accepted only after that, so
 * continuous input can delay navigation but never init, the hub's READY or a
 * loop pass. EOF or a read error while discarding ends the discard and takes
 * the normal input-failure path. */
#define OC_HUB_UI_DISCARD_MAX 4096u
#define OC_HUB_UI_DISCARD_PASS 256u

struct oc_hub_ui_ops {
    void *ctx;
    int (*bind)(void *ctx, const struct oc_ctrl_def *def);                  /* oc_dsess_init's rc */
    int (*begin)(void *ctx, uint64_t now_ns, uint32_t *attempt);            /* oc_dsess_begin's rc */
    int (*cancel)(void *ctx, uint64_t now_ns);                              /* oc_dsess_cancel's rc */
    uint32_t (*attempt)(void *ctx);                                         /* current attempt, 0 none */
    bool (*report)(void *ctx, const struct oc_diag_result *r, uint64_t *store_seq);   /* true = saved */
};

struct oc_hub_ui_cfg {
    uint8_t mode;                        /* CLI, CLI3, PITFT or PITFT3 */
    uint8_t origin;                      /* hub input origin */
    uint64_t session_id;                 /* carried in BEGIN acks (oc_dsess results use the same) */
    int in_fd;                           /* key input; not owned (CLI modes) */
    int screen_fd;                       /* SCREEN output; not owned; never the report channel (CLI modes) */
    struct oc_fbdev *fb;                 /* PITFT modes: opened display; not owned */
    struct oc_gpio_btn *gpio;            /* PITFT modes: requested buttons; not owned */
    const struct oc_ctrl_def *defs;
    size_t n_defs;
    struct oc_hub_ui_ops ops;
    const struct oc_diag_hist_entry *hist;   /* start-up readback, newest first */
    size_t n_hist;
    uint8_t cols, rows;                  /* 0 = OC_DISP_DEFAULT_* (provisional) */
};

#define OC_HUB_UI_HIST_BUCKETS 5u        /* service time: <100us <1ms <10ms <100ms >=100ms */

struct oc_hub_ui_stats {
    uint64_t passes, keys, keys_ignored, cmds, screen_lines, screen_dropped, resyncs, frames;
    uint64_t stale_discarded;            /* S10.1: pending input bytes discarded, never keys */
    bool discard_capped;                 /* init hit OC_HUB_UI_DISCARD_MAX */
    bool in_eof;
    int in_err;                          /* read errno (negative), 0 none */
    int out_err;                         /* fatal SCREEN / framebuffer write error, 0 none */
    uint64_t svc_ns_max, svc_ns_sum;
    uint64_t svc_hist[OC_HUB_UI_HIST_BUCKETS];
};

struct oc_hub_ui {
    struct oc_hub_ui_cfg cfg;
    struct oc_disp d;
    struct oc_input in;
    struct oc_app app;
    struct oc_runlog scr;                /* private writer on screen_fd */
    int in_flags_orig;
    bool active;                         /* init succeeded; close restores the flags once */
    bool in_open;
    bool discarding;                     /* S10.1: stale input still being discarded */
    bool resync;
    uint64_t next_resync_ns;             /* full-screen resend at most every OC_HUB_UI_REFRESH_NS */
    bool fail_reported;
    uint64_t frame;
    struct oc_hub_ui_stats st;
};

/* 0, -EINVAL (bad config, or a descriptor that does not stay O_NONBLOCK),
 * or -errno from fcntl. On error both descriptors keep their flags and the
 * hub runs without a UI. */
int oc_hub_ui_init(struct oc_hub_ui *u, const struct oc_hub_ui_cfg *cfg);

/* Descriptor to poll for input, or -1 (closed, failed or headless). */
int oc_hub_ui_in_fd(const struct oc_hub_ui *u);

/* Next time the UI wants a pass (live redraw, resync, ack timeouts). */
uint64_t oc_hub_ui_next_ns(const struct oc_hub_ui *u, uint64_t now_ns);

/* One pass. in_ready: the input descriptor polled readable (or hung up).
 * Returns 0, or (once) the negative error with which the UI went headless;
 * the hub reports UI_FAIL and keeps sensing. */
int oc_hub_ui_service(struct oc_hub_ui *u, uint64_t now_ns, const struct oc_app_view *v, bool in_ready);

/* An AUTO result the hub has already persisted and reported. */
void oc_hub_ui_result(struct oc_hub_ui *u, const struct oc_diag_result *r, bool saved, uint64_t store_seq);

/* Restores the input descriptor's flags. Idempotent. */
void oc_hub_ui_close(struct oc_hub_ui *u);

#endif

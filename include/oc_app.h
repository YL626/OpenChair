#ifndef OC_APP_H
#define OC_APP_H

/* oc_app: the diagnostic user interface state machine (S9.1, #37, #51).
 *
 * Hardware-independent. It draws into an oc_disp and drains an oc_input it
 * does not own, and it never calls oc_dsess, oc_store or a clock: the hub
 * (S9.2) executes its COMMANDS, reports ACKNOWLEDGEMENTS and RESULTS, and
 * passes a VIEW snapshot and the time into each step. Every workflow can
 * therefore be driven by simulated events in a unit test.
 *
 * Commands (one in flight at a time):
 *   SELECT_CTRL  bind the capture session to a controller definition; the
 *                ack rc is oc_dsess_init's (0 = automatic capture possible,
 *                -EPERM / -EINVAL = unavailable). The app never re-implements
 *                the controller/input compatibility rules.
 *   BEGIN        start an attempt; the ack carries (session_id, attempt).
 *                The capture is shown as active only after a 0 ack.
 *   CANCEL       cancel the attempt named in cmd.attempt (0 = unknown, after
 *                an abandoned BEGIN); the executor must refuse a nonzero
 *                attempt that is not the current one with -ESTALE, so a late
 *                CANCEL never touches a newer attempt. -EALREADY / -ESTALE
 *                are fine: the app waits for that attempt's result.
 *   MANUAL       oc_diag_manual for one code of the selected definition;
 *                answered by oc_app_result with the command's seq, or by a
 *                negative ack.
 * oc_app_take_cmd hands out a command once and starts its ack timer; an ack
 * with any other seq is ignored (counted). If no ack arrives within
 * ack_timeout_ns the command is abandoned ("No response"); an abandoned
 * BEGIN is followed by a CANCEL, because it may have started.
 *
 * Results: every result passed to oc_app_result enters the 16-entry
 * recent-results ring. It becomes the CURRENT result only if it matches what
 * the UI is waiting for: AUTO by (ctrl id, table_rev, session_id, attempt) of
 * the acked BEGIN; MANUAL by the MANUAL command's seq. Anything else (an older
 * attempt, a previous controller) is history only and never shown as current.
 *
 * History: the ring is filled once from the start-up readback
 * (oc_app_history_load, durable entries with their store seq) and then by
 * each result. Unsaved results are marked session-only, carry no store seq
 * and are lost at restart. The app never scans the store.
 *
 * Input rules, per oc_app_step:
 *   - overflow: if oc_input dropped any event since the last step, the whole
 *     batch is discarded (an ENTER never acts on a cursor that lost moves);
 *   - stale screen: if the screen changed since it was last flushed (e.g. a
 *     result arrived), the batch is discarded: the user pressed against a
 *     screen they no longer see;
 *   - transition: once an event changes the screen, the rest of the batch is
 *     discarded, so a queued ENTER never confirms on a screen not yet shown.
 * Status text inside a screen (ARMING / CAPTURING / CLOSING, guidance) does
 * not count as a screen change, so Cancel stays valid throughout a capture.
 *
 * Cancellation: on the capture screen BACK (four buttons) or ENTER on the
 * only item, "Cancel" (three buttons), cancels; UP/DOWN do nothing. If either
 * the display or the input fails while a capture is starting or active, the
 * app requests CANCEL first and then goes headless (no drawing, no input;
 * commands, acks and results are still processed).
 *
 * Wording (#51) uses the view's readiness, position and optical-quality
 * measurements only. Unreliable optics suggest repositioning or shielding the
 * LED; nothing says "move closer" or names ambient light as the cause.
 *
 * Controller status: definitions that are not DOCUMENTED never show code
 * meanings (manual lookup yields MANUAL_UNVERIFIED from oc_diag_manual).
 * SYNTHETIC definitions are listed only with SIMULATED input, tagged [TEST].
 *
 * Concurrency: single-threaded, owned by the hub loop. Bounded: fixed memory,
 * O(rows + batch) per step. */

#include <stddef.h>
#include <stdint.h>

#include "oc_ctrl.h"
#include "oc_diag.h"
#include "oc_diag_store.h"
#include "oc_disp.h"
#include "oc_fusion.h"
#include "oc_input.h"
#include "oc_ui_list.h"

#define OC_APP_RING 16u
#define OC_APP_MIN_COLS 16u
#define OC_APP_MIN_ROWS 6u
#define OC_APP_ACK_TIMEOUT_DEFAULT_NS 5000000000ull
#define OC_APP_MAX_DEFS 16u

enum oc_app_cmd_kind : uint8_t {
    OC_APP_CMD_NONE = 0,
    OC_APP_CMD_SELECT_CTRL,
    OC_APP_CMD_BEGIN,
    OC_APP_CMD_CANCEL,
    OC_APP_CMD_MANUAL
};

struct oc_app_cmd {
    uint8_t kind;                    /* enum oc_app_cmd_kind */
    uint32_t seq;                    /* nonzero, unique per app */
    const struct oc_ctrl_def *def;   /* SELECT_CTRL, MANUAL */
    uint16_t code_index;             /* MANUAL: index into def->codes */
    uint32_t attempt;                /* CANCEL: the acked attempt it targets, 0 = unknown */
};

enum oc_app_screen : uint8_t {
    OC_SCR_MAIN = 1,
    OC_SCR_CTRL,
    OC_SCR_DIAG_READY,       /* readiness, guidance; Start */
    OC_SCR_DIAG_UNAVAIL,     /* automatic capture unavailable for this controller */
    OC_SCR_DIAG_ACTIVE,      /* STARTING, then ARMING / CAPTURING / CLOSING; Cancel */
    OC_SCR_DIAG_CANCELLING,  /* CANCEL sent; waiting for the attempt's result */
    OC_SCR_RESULT,           /* current AUTO or MANUAL result */
    OC_SCR_MANUAL,           /* code list from the definition */
    OC_SCR_MANUAL_WAIT,
    OC_SCR_HISTORY,
    OC_SCR_HIST_DETAIL,
    OC_SCR_STATUS,
    OC_SCR_MESSAGE,          /* error / no response; Back */
    OC_SCR_HEADLESS
};

enum oc_app_store : uint8_t { OC_APP_STORE_NONE = 0, OC_APP_STORE_OK, OC_APP_STORE_FAILED };

/* The hub's state, passed into every step. */
struct oc_app_view {
    bool light_up, light_valid;          /* reader connected; recent valid sample */
    bool distance_up, distance_valid;
    uint8_t store;                       /* enum oc_app_store */
    bool have_fusion;                    /* a capture session exists */
    struct oc_fusion_status fs;          /* valid if have_fusion */
    uint32_t fus_attempt;                /* oc_fusion_result()->attempt */
};

struct oc_app_result_in {
    struct oc_diag_result r;
    uint32_t cmd_seq;                    /* MANUAL: the command's seq; AUTO: 0 */
    bool saved;                          /* oc_diag_append returned 0 (durable) */
    uint64_t store_seq;                  /* only if saved */
};

struct oc_app_cfg {
    const struct oc_ctrl_def *defs;      /* e.g. oc_ctrl_registry(); not copied */
    size_t n_defs;                       /* 1..OC_APP_MAX_DEFS */
    uint8_t input_origin;                /* hub input: LIVE / SIMULATED / REPLAYED */
    struct oc_disp *disp;                /* initialised; not owned */
    struct oc_input *in;                 /* initialised; not owned */
    uint64_t ack_timeout_ns;             /* 0 = default */
};

struct oc_app_entry {
    struct oc_diag_result r;
    bool saved;
    uint64_t store_seq;                  /* valid only if saved */
};

struct oc_app_stats {
    uint64_t events, discarded_overflow, discarded_stale, discarded_transition;
    uint64_t cmds, acks_ignored, results_ignored, timeouts, results_not_current;
};

struct oc_app {
    struct oc_app_cfg cfg;
    uint8_t screen;
    uint32_t gen;                        /* bumps on every screen change */
    uint32_t shown_gen;                  /* gen at the last good flush */
    struct oc_ui_list list;
    uint16_t list_map[OC_APP_MAX_DEFS];  /* CTRL: list item -> defs index */
    uint8_t acts[4];                     /* action screens: item -> action */
    uint8_t n_acts;
    char lbl[OC_DISP_MAX_COLS + 1];      /* label scratch for list rendering */
    /* controller */
    int sel_def;                         /* index into defs, -1 none */
    bool sel_acked;
    int sel_rc;                          /* SELECT ack rc once acked */
    /* commands */
    uint32_t next_seq;
    struct oc_app_cmd pending;           /* queued, not yet taken (kind NONE = empty) */
    struct oc_app_cmd inflight;          /* taken, not yet acked/answered */
    uint64_t inflight_since;
    bool cancel_after_begin;             /* cancel as soon as BEGIN is acked */
    /* attempt */
    bool attempt_active;
    uint64_t att_session;
    uint32_t att_attempt;
    uint64_t att_t;                      /* step time of the BEGIN ack */
    uint32_t manual_seq;                 /* MANUAL awaiting its result, 0 none */
    /* current result */
    bool have_current;
    struct oc_app_entry current;
    uint64_t current_t;                  /* step time when it became current */
    /* history ring, newest first */
    struct oc_app_entry ring[OC_APP_RING];
    size_t ring_n;
    int detail;                          /* ring index shown in HIST_DETAIL */
    /* misc */
    const char *message;                 /* OC_SCR_MESSAGE text (static) */
    const char *notice;                  /* bottom-line notice (static), cleared on screen change */
    uint64_t now, last_dropped;
    bool disp_failed, in_failed;
    struct oc_app_view view;
    struct oc_app_stats st;
};

/* 0, or -EINVAL for NULL, a missing disp/in, n_defs out of range, a grid
 * smaller than OC_APP_MIN_*, or no definition visible for input_origin.
 * Queues SELECT_CTRL for the default controller (first visible
 * non-SYNTHETIC definition, else the first visible). */
int oc_app_init(struct oc_app *a, const struct oc_app_cfg *cfg);

/* Start-up readback, newest first (as oc_diag_history returns it); all are
 * durable. Call before the first result. 0 or -EINVAL. */
int oc_app_history_load(struct oc_app *a, const struct oc_diag_hist_entry *e, size_t n);

/* Hands out the queued command (once) and starts its ack timer. */
bool oc_app_take_cmd(struct oc_app *a, uint64_t now_ns, struct oc_app_cmd *out);

/* Ack for the in-flight SELECT_CTRL / BEGIN / CANCEL, or a failed MANUAL.
 * session_id/attempt are read for a successful BEGIN only. 0, or -ESRCH if
 * seq is not in flight (ignored, counted). */
int oc_app_ack(struct oc_app *a, uint32_t seq, int rc, uint64_t session_id, uint32_t attempt);

/* A decided result (AUTO from oc_dsess_poll, or MANUAL). 0 or -EINVAL. */
int oc_app_result(struct oc_app *a, const struct oc_app_result_in *res);

/* One pass: timeouts, input, render, flush, failure handling. Returns 0, or
 * the display/input error the step turned headless on (once). */
int oc_app_step(struct oc_app *a, uint64_t now_ns, const struct oc_app_view *v);

bool oc_app_headless(const struct oc_app *a);

/* Text helpers (oc_app_text.c), exposed for tests. All return static
 * strings that fit OC_APP_MIN_COLS-wide wrapping. */
const char *oc_app_guidance_text(const struct oc_app_view *v, bool *ok);
const char *oc_app_origin_tag(uint8_t origin);   /* "LIVE" "SIM" "REPLAY" "MIXED" "MAN" "?" */
const char *oc_app_outcome_text(uint8_t outcome);
const char *oc_app_result_guide_text(uint8_t guidance);   /* "" for NONE */

#endif

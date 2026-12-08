#ifndef OC_GPIO_BTN_H
#define OC_GPIO_BTN_H

/* oc_gpio_btn: PiTFT tactile switches as raw levels for oc_input (Stage 2C, #36).
 *
 * Interface: the Linux GPIO character device, uAPI v2 (<linux/gpio.h>:
 * GPIO_V2_GET_LINE_IOCTL, edge events, GPIO_V2_LINE_GET_VALUES_IOCTL). This is
 * the kernel ABI libgpiod v2 wraps; calling it directly keeps the host,
 * ASan/UBSan and Valgrind builds free of a libgpiod link dependency (libgpiod
 * is not installed on the WSL2 host). The libgpiod v2 command-line tools
 * (gpioinfo, gpioget, gpiomon) are used on the Pi to verify the same lines.
 *
 * Nothing about the wiring is assumed: the chip, the chip-relative line
 * offset of every logical button, the active polarity and the bias all come
 * from one configuration string (no compiled-in mapping):
 *
 *   CHIP:UP=N,DOWN=N,ENTER=N[,BACK=N]:active-low|active-high:pull-up|pull-down|bias-off|as-is
 *
 *   e.g. /dev/gpiochip0:UP=17,DOWN=22,ENTER=23:active-low:pull-up
 *   (an example of the syntax only; the real offsets and order are verified
 *   on the hardware first).
 *
 * Levels, not presses: this module only reports raw logical levels with
 * timestamps; oc_input does the debouncing, held-at-start protection and
 * event queueing (no second debounce here, no auto-repeat).
 *
 * Service (one bounded pass, never blocks):
 *   1. at most OC_GPIO_BTN_EV_MAX edge events are read from the nonblocking
 *      request descriptor (EAGAIN = none); each becomes oc_input_level(btn,
 *      rising, t) with t = the event's CLOCK_MONOTONIC timestamp clamped into
 *      [last accepted input time, now] so it can never be a time regression;
 *   2. the current logical values are read (GET_VALUES) and fed at now. This
 *      is the authoritative level: it corrects for edge events lost to a full
 *      kernel buffer and for any polarity disagreement.
 *   A read/ioctl error (other than EAGAIN/EINTR) is returned as a negative
 *   errno; the caller latches it with oc_input_fault (UI headless, sensing
 *   continues). The descriptor polls readable when edges are pending.
 *
 * Ownership: oc_gpio_btn_open opens the chip only for the request ioctl and
 * closes it; the request descriptor (close-on-exec, O_NONBLOCK) is owned until
 * oc_gpio_btn_close (idempotent; the kernel releases the lines on close).
 * A zero-initialised struct is safe to close. Single-threaded; hub loop. */

#include <stddef.h>
#include <stdint.h>

#include <linux/gpio.h>
#include <sys/types.h>   /* ssize_t */

#include "oc_input.h"

#define OC_GPIO_BTN_EV_MAX 16u
#define OC_GPIO_BTN_PATH_MAX 64u
#define OC_GPIO_BTN_CONSUMER "openchair-ui"

enum oc_gpio_bias : uint8_t { OC_GPIO_BIAS_AS_IS = 0, OC_GPIO_BIAS_DISABLE, OC_GPIO_BIAS_PULL_UP, OC_GPIO_BIAS_PULL_DOWN };

struct oc_gpio_btn_cfg {
    char chip[OC_GPIO_BTN_PATH_MAX];   /* absolute /dev path */
    uint32_t line[OC_BTN_COUNT];       /* chip-relative offsets; valid where present */
    uint8_t present_mask;              /* OC_INPUT_MASK_3 or OC_INPUT_MASK_4 */
    bool active_low;
    uint8_t bias;                      /* enum oc_gpio_bias */
};

/* Parses the configuration string. 0 or -EINVAL; on error, if err is
 * non-NULL, a short reason is stored there. Rejects: a relative chip path,
 * a missing UP/DOWN/ENTER, a repeated button or offset, an offset above
 * 1023, unknown keys, polarity or bias words. */
int oc_gpio_btn_parse(const char *spec, struct oc_gpio_btn_cfg *out, const char **err);

/* Formats cfg back as a configuration string (for logs). */
int oc_gpio_btn_describe(const struct oc_gpio_btn_cfg *cfg, char *buf, size_t cap);

/* Syscall seam (tests replace it; nullptr = the real syscalls). */
struct oc_gpio_btn_sys {
    void *ctx;
    ssize_t (*read)(void *ctx, int fd, void *buf, size_t len);         /* -1 + errno like read(2) */
    int (*get_values)(void *ctx, int fd, struct gpio_v2_line_values *v); /* -1 + errno like ioctl(2) */
};

struct oc_gpio_btn {
    int fd;                            /* line request; owned; -1 none */
    struct oc_gpio_btn_cfg cfg;
    uint8_t nlines;
    uint8_t btn_of[OC_BTN_COUNT];      /* request index -> enum oc_btn */
    const struct oc_gpio_btn_sys *sys;
    uint64_t events, polls, ev_clamped, ev_unknown;
    uint32_t kernel_seqno_last;
    uint64_t kernel_seq_gaps;          /* line_seqno gaps: edges lost in the kernel buffer */
};

/* Requests the configured lines as inputs with both-edge detection, the
 * configured polarity and bias. 0 or a negative errno (open/ioctl/fcntl);
 * nothing is left open on error. */
int oc_gpio_btn_open(struct oc_gpio_btn *g, const struct oc_gpio_btn_cfg *cfg);

/* Test seam: adopts fd as an already-requested line descriptor (borrowed
 * semantics are not offered: it is closed by oc_gpio_btn_close). */
int oc_gpio_btn_adopt(struct oc_gpio_btn *g, const struct oc_gpio_btn_cfg *cfg, int fd,
                      const struct oc_gpio_btn_sys *sys);

int oc_gpio_btn_fd(const struct oc_gpio_btn *g);

/* One bounded pass (see above). 0 or a negative errno. */
int oc_gpio_btn_service(struct oc_gpio_btn *g, struct oc_input *in, uint64_t now_ns);

void oc_gpio_btn_close(struct oc_gpio_btn *g);

#endif

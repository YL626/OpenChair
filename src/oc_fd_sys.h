#ifndef OC_FD_SYS_H
#define OC_FD_SYS_H

/* Private: thin syscall wrappers used by oc_spawn. Kept in their own
 * translation unit so a test binary can replace them with -Wl,--wrap to force
 * the fallback paths (a kernel without close_range). */

/* close_range(first, last, 0). Returns 0 or a negative errno; -ENOSYS when the
 * kernel or the build headers lack it. Async-signal-safe. */
int oc_fd_sys_close_range(unsigned int first, unsigned int last);

#endif

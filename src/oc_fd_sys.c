#define _GNU_SOURCE   /* syscall() (strict -std=c23 hides it) */

#include "oc_fd_sys.h"

#include <errno.h>
#include <sys/syscall.h>
#include <unistd.h>

int oc_fd_sys_close_range(unsigned int first, unsigned int last)
{
#ifdef SYS_close_range
    /* Raw syscall: glibc only gained a close_range() wrapper in 2.34, and
     * Raspberry Pi OS releases differ. Linux >= 5.9 implements it. */
    if (syscall(SYS_close_range, first, last, 0u) == 0)
        return 0;
    return -errno;
#else
    (void)first;
    (void)last;
    return -ENOSYS;
#endif
}

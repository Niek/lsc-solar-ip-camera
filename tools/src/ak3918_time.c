/*
 * time() for the 2K, linked with -Wl,--wrap=time. On the stock AK3918 kernel
 * glibc's time() returns -1, and its clock_gettime() (which tries the 64-bit
 * clock_gettime64 syscall first) can return without writing a time. Ask the
 * kernel through the ARM time32 clock_gettime syscall instead, like
 * monotonic_ms() in rtsp_server.c.
 */
#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

time_t __wrap_time(time_t *result);

time_t __wrap_time(time_t *result) {
    struct {
        int32_t tv_sec;
        int32_t tv_nsec;
    } ts;
    time_t now = (time_t)-1;

    if (syscall(SYS_clock_gettime, CLOCK_REALTIME, &ts) == 0)
        now = (time_t)ts.tv_sec;
    if (result != NULL)
        *result = now;
    return now;
}

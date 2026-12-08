/* macOS (x86-64 under Rosetta 2) counterparts of the Linux calls the runtime uses. Included
 * through runtime.h; the macros below only replace calls in this project's own sources. */
#ifndef BB_COMPAT_MAC_H
#define BB_COMPAT_MAC_H
#ifdef __APPLE__
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <time.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>

/* struct stat names its nanosecond times st_*timespec. */
#define st_atim st_atimespec
#define st_mtim st_mtimespec
#define st_ctim st_ctimespec
#ifndef CLOCK_REALTIME_COARSE
#define CLOCK_REALTIME_COARSE CLOCK_REALTIME
#endif
#ifndef PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP
#define PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP PTHREAD_RECURSIVE_MUTEX_INITIALIZER
#endif

/* No clock_nanosleep: absolute CLOCK_MONOTONIC deadlines (the audio ports) sleep the remainder. */
#ifndef TIMER_ABSTIME
#define TIMER_ABSTIME 1
#endif
int compat_clock_nanosleep(clockid_t clock, int flags, const struct timespec *request, struct timespec *remain);
#define clock_nanosleep compat_clock_nanosleep
/* No pthread_mutex_timedlock: tries until the CLOCK_REALTIME deadline. */
int compat_mutex_timedlock(pthread_mutex_t *mutex, const struct timespec *deadline);
#define pthread_mutex_timedlock compat_mutex_timedlock
/* Condition variables wait on CLOCK_REALTIME only (runtime_sema.c's WAIT_CLOCK). */
static inline int compat_condattr_setclock(pthread_condattr_t *attr, clockid_t clock) {
    (void)attr; return clock==CLOCK_REALTIME ? 0 : EINVAL;
}
#define pthread_condattr_setclock compat_condattr_setclock
/* kern.arandom: arc4random never fails. */
void arc4random_buf(void *buffer, size_t size);
static inline ssize_t compat_getrandom(void *buffer, size_t size, unsigned flags) {
    (void)flags; arc4random_buf(buffer,size); return (ssize_t)size;
}
#define getrandom compat_getrandom
/* User and system CPU time of the process (who=0) or calling thread (who=1), microseconds:
 * no RUSAGE_THREAD. Same contract as compat_win.h's. */
int compat_cpu_times(int who, int64_t *user_us, int64_t *kernel_us);
/* An anonymous shared memory object for the guest pool (no memfd): -1 on failure. */
int compat_anonymous_shm(void);
#endif
#endif

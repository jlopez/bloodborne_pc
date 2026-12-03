/* macOS implementations of compat_mac.h, and the low heap for guest-visible host objects. */
#ifdef __APPLE__
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <mach/mach.h>

int compat_clock_nanosleep(clockid_t clock, int flags, const struct timespec *request, struct timespec *remain) {
    struct timespec wait=*request;
    if (flags & TIMER_ABSTIME) {
        struct timespec now;
        if (clock_gettime(clock,&now)) return errno;
        int64_t ns=((int64_t)request->tv_sec-now.tv_sec)*1000000000+(request->tv_nsec-now.tv_nsec);
        if (ns<=0) return 0;
        wait=(struct timespec){(time_t)(ns/1000000000),(long)(ns%1000000000)};
        remain=NULL; /* an absolute sleep is simply repeated */
    }
    return nanosleep(&wait,remain) ? errno : 0;
}
/* Yields first, then naps 1 ms, like the Windows rwlock's take_until. */
int compat_mutex_timedlock(pthread_mutex_t *mutex, const struct timespec *deadline) {
    for (unsigned tries=0;;++tries) {
        int e=pthread_mutex_trylock(mutex);
        if (e!=EBUSY) return e;
        struct timespec now;
        clock_gettime(CLOCK_REALTIME,&now);
        if (now.tv_sec>deadline->tv_sec || (now.tv_sec==deadline->tv_sec && now.tv_nsec>=deadline->tv_nsec)) return ETIMEDOUT;
        if (tries<64) sched_yield();
        else { struct timespec nap={0,1000000}; nanosleep(&nap,NULL); }
    }
}
int compat_cpu_times(int who, int64_t *user_us, int64_t *kernel_us) {
    if (!who) {
        struct rusage r;
        if (getrusage(RUSAGE_SELF,&r)) return -1;
        *user_us=(int64_t)r.ru_utime.tv_sec*1000000+r.ru_utime.tv_usec;
        *kernel_us=(int64_t)r.ru_stime.tv_sec*1000000+r.ru_stime.tv_usec;
        return 0;
    }
    thread_basic_info_data_t info;
    mach_msg_type_number_t count=THREAD_BASIC_INFO_COUNT;
    mach_port_t self=mach_thread_self();
    kern_return_t k=thread_info(self,THREAD_BASIC_INFO,(thread_info_t)&info,&count);
    mach_port_deallocate(mach_task_self(),self);
    if (k!=KERN_SUCCESS) return -1;
    *user_us=(int64_t)info.user_time.seconds*1000000+info.user_time.microseconds;
    *kernel_us=(int64_t)info.system_time.seconds*1000000+info.system_time.microseconds;
    return 0;
}
/* POSIX shared memory, unlinked at once: only the descriptor (and the views) keep it. Its size
 * can be set once, by the first ftruncate. */
int compat_anonymous_shm(void) {
    static unsigned serial;
    for (int attempt=0; attempt<16; ++attempt) {
        char name[64];
        snprintf(name,sizeof(name),"/bb-guest-%d-%u",(int)getpid(),__atomic_add_fetch(&serial,1,__ATOMIC_RELAXED));
        int fd=shm_open(name,O_RDWR|O_CREAT|O_EXCL,0600);
        if (fd<0) { if (errno==EEXIST) continue; return -1; }
        shm_unlink(name);
        fcntl(fd,F_SETFD,FD_CLOEXEC);
        return fd;
    }
    return -1;
}

/* ---- Low heap ----
 * Host objects the guest keeps pointers to (thread, attribute, mutex, condition and rwlock
 * handles, TLS blocks) are placed below 1 TiB as on Linux and Windows, whose heaps are low;
 * macOS's malloc zones are not (0x6000... and 0x7f...). Power-of-two classes from 64 bytes,
 * carved from runtime_low_map slabs; each block is 64-byte aligned behind a 64-byte header
 * that holds its class. Freed blocks are reused for their class; slabs are never returned. */
enum { HEADER=64, MIN_SHIFT=7, CLASSES=14, SLAB=1024*1024 };
typedef struct Free { struct Free *next; } Free;
static pthread_mutex_t heap_lock=PTHREAD_MUTEX_INITIALIZER;
static Free *free_blocks[CLASSES];
static unsigned char *slab_next, *slab_end;
void *runtime_guest_calloc(size_t count, size_t size) {
    if (size && count>(SIZE_MAX-HEADER)/size) return NULL;
    size_t total=count*size+HEADER;
    unsigned cls=0;
    while (cls<CLASSES && ((size_t)1<<(MIN_SHIFT+cls))<total) ++cls;
    unsigned char *block;
    if (cls==CLASSES) { /* larger than a slab: a mapping of its own, its size in the header */
        block=runtime_low_map(total,PROT_READ|PROT_WRITE);
        if (!block) return NULL;
        ((uint64_t *)block)[1]=total;
    } else {
        size_t bytes=(size_t)1<<(MIN_SHIFT+cls);
        pthread_mutex_lock(&heap_lock);
        if ((block=(unsigned char *)free_blocks[cls])) free_blocks[cls]=free_blocks[cls]->next;
        else {
            if ((size_t)(slab_end-slab_next)<bytes) {
                /* the slab's tail is dropped: classes are carved in arrival order */
                slab_next=runtime_low_map(SLAB,PROT_READ|PROT_WRITE);
                if (!slab_next) { slab_end=NULL; pthread_mutex_unlock(&heap_lock); return NULL; }
                slab_end=slab_next+SLAB;
            }
            block=slab_next; slab_next+=bytes;
        }
        pthread_mutex_unlock(&heap_lock);
        memset(block,0,bytes);
    }
    *(uint32_t *)block=cls;
    return block+HEADER;
}
void runtime_guest_free(void *p) {
    if (!p) return;
    unsigned char *block=(unsigned char *)p-HEADER;
    uint32_t cls=*(uint32_t *)block;
    if (cls>=CLASSES) { munmap(block,((size_t)((uint64_t *)block)[1]+16383)&~(size_t)16383); return; } /* runtime_low_map's rounding */
    pthread_mutex_lock(&heap_lock);
    ((Free *)block)->next=free_blocks[cls]; free_blocks[cls]=(Free *)block;
    pthread_mutex_unlock(&heap_lock);
}
#endif

// SPDX-License-Identifier: GPL-2.0-or-later
// bbport(mac): small Linux calls the renderer uses for thread identity, for the x86-64 macOS
// build (build-mac.sh). Force-included into every C++ file of the GPU library on macOS only
// (CMakeLists.txt), in the spirit of bb_win_compat.h.
#pragma once
#ifdef __APPLE__
#include <pthread.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
// The kernel's 64-bit thread id, cut to the int Linux returns: callers only compare ids of
// live threads (the GPU thread check) and log them.
static inline int gettid(void) {
    uint64_t id = 0;
    pthread_threadid_np(NULL, &id);
    return (int)id;
}
#ifdef __cplusplus
}
#endif
#endif

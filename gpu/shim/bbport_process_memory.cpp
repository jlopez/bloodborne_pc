// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the process's own memory, for the once-a-minute memory line in the log.
#include "bbport_process_memory.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>
#elif defined(__APPLE__)
#include <mach/mach.h>
#else
#include <cstdio>
#include <unistd.h>
#endif

namespace BbProcessMemory {

Usage Get() {
    Usage usage{};
#ifdef _WIN32
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(),
                                reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                                sizeof(counters))) {
        usage.private_bytes = counters.PrivateUsage;
        usage.working_set = counters.WorkingSetSize;
    }
#elif defined(__APPLE__)
    // bbport(mac): no /proc; the task's physical footprint (what Activity Monitor shows as its
    // memory) and resident size.
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&info), &count) ==
        KERN_SUCCESS) {
        usage.private_bytes = info.phys_footprint;
        usage.working_set = info.resident_size;
    }
#else
    if (std::FILE* f = std::fopen("/proc/self/statm", "r")) {
        unsigned long long size = 0, resident = 0;
        if (std::fscanf(f, "%llu %llu", &size, &resident) == 2) {
            const unsigned long long page = static_cast<unsigned long long>(sysconf(_SC_PAGESIZE));
            usage.private_bytes = size * page;
            usage.working_set = resident * page;
        }
        std::fclose(f);
    }
#endif
    return usage;
}

} // namespace BbProcessMemory

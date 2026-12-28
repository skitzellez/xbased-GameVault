/*
 * xbased native core — the memory the computer has to spare (hostmem.h).
 */
#include "native/core/hostmem.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#ifdef XBASED_UWP
#include "native/compat/uwp/uwp.h"
#endif
#elif defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

uint64_t nc_host_memory(uint64_t *total)
{
    uint64_t all = 0, avail = 0;
#ifdef _WIN32
    MEMORYSTATUSEX ms = {.dwLength = sizeof(ms)};
    if (GlobalMemoryStatusEx(&ms)) {
        all = ms.ullTotalPhys;
        avail = ms.ullAvailPhys;
    }
#ifdef XBASED_UWP
    const uint64_t limit = uwp_mem_limit(), used = uwp_mem_usage();
    if (limit && used) {
        all = limit;
        avail = used < limit ? limit - used : 0;
    }
#endif
#elif defined(__APPLE__)
    /* the pages free, inactive or purgeable (what Activity Monitor counts as
     * available, near enough) */
    vm_statistics64_data_t s;
    mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&s, &n) == KERN_SUCCESS) {
        avail = ((uint64_t)s.free_count + s.inactive_count + s.purgeable_count) * (uint64_t)vm_page_size;
    }
    size_t len = sizeof(all);
    if (sysctlbyname("hw.memsize", &all, &len, NULL, 0) != 0) {
        all = 0;
    }
#else
    FILE *f = fopen("/proc/meminfo", "r");
    char line[128];
    while (f && !(all && avail) && fgets(line, sizeof(line), f)) {
        unsigned long long kb;
        if (sscanf(line, "MemTotal: %llu kB", &kb) == 1) {
            all = (uint64_t)kb << 10;
        } else if (sscanf(line, "MemAvailable: %llu kB", &kb) == 1) {
            avail = (uint64_t)kb << 10;
        }
    }
    if (f) {
        fclose(f);
    }
#endif
    if (total) {
        *total = all;
    }
    return avail;
}

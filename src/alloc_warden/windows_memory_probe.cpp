#if defined(_WIN32)

#include "alloc_warden/windows_memory_probe.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif

// clang-format off
#include <windows.h>
#include <psapi.h>
// clang-format on

namespace alloc_warden {

MemoryObservation WindowsMemoryProbe::sample(MemoryDetail detail) const {
    MemoryObservation observation;
    observation.detail = detail;
    // Stamp before Win32 queries so freshness checks remain conservative.
    observation.sampled_at = std::chrono::steady_clock::now();

    PROCESS_MEMORY_COUNTERS counters{};
    counters.cb = static_cast<DWORD>(sizeof(counters));
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &counters,
                                static_cast<DWORD>(sizeof(counters))) != 0) {
        observation.process.resident = static_cast<Bytes>(counters.WorkingSetSize);
        observation.process.resident_source = ResidentMemorySource::WindowsProcessMemory;
        if (counters.PeakWorkingSetSize > 0) {
            observation.process.peak_resident = static_cast<Bytes>(counters.PeakWorkingSetSize);
        }
    }

    MEMORYSTATUSEX status{};
    status.dwLength = static_cast<DWORD>(sizeof(status));
    if (GlobalMemoryStatusEx(&status) != 0) {
        if (status.ullTotalPhys > 0) {
            observation.device.total = static_cast<Bytes>(status.ullTotalPhys);
        }
        Bytes avail = static_cast<Bytes>(status.ullAvailPhys);
        if (observation.device.total && avail > *observation.device.total) {
            avail = *observation.device.total;
        }
        observation.device.available = avail;
    }

    return observation;
}

}  // namespace alloc_warden

#endif  // defined(_WIN32)

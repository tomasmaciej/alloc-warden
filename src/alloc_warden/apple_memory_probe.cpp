#if defined(__APPLE__)

#include "alloc_warden/apple_memory_probe.hpp"

#include <TargetConditionals.h>
#include <mach/mach.h>
#include <mach/task_info.h>
#include <mach/vm_statistics.h>
#include <sys/sysctl.h>

#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
#include <os/proc.h>
#endif

#include <cstddef>
#include <cstdint>
#include <limits>

namespace alloc_warden {
namespace {

std::optional<Bytes> query_device_total() noexcept {
    std::uint64_t memsize = 0;
    std::size_t size = sizeof(memsize);
    if (sysctlbyname("hw.memsize", &memsize, &size, nullptr, 0) == 0 && size == sizeof(memsize) &&
        memsize > 0) {
        return static_cast<Bytes>(memsize);
    }
    return std::nullopt;
}

std::optional<Bytes> query_host_available(std::optional<Bytes> total) noexcept {
    vm_size_t page_size = 0;
    const mach_port_t host = mach_host_self();
    if (host_page_size(host, &page_size) != KERN_SUCCESS || page_size == 0) {
        return std::nullopt;
    }

    vm_statistics64_data_t vm_stats{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    const kern_return_t kr =
        host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm_stats), &count);
    if (kr != KERN_SUCCESS) {
        return std::nullopt;
    }

    // Conservative reclaimable estimate: free pages (which include speculative) + inactive pages.
    const Bytes pages =
        static_cast<Bytes>(vm_stats.free_count) + static_cast<Bytes>(vm_stats.inactive_count);
    const Bytes page_bytes = static_cast<Bytes>(page_size);
    if (pages > std::numeric_limits<Bytes>::max() / page_bytes) {
        return total;
    }
    const Bytes available = pages * page_bytes;
    if (total && available > *total) {
        return *total;
    }
    return available;
}

}  // namespace

MemoryObservation AppleMemoryProbe::sample(MemoryDetail detail) const {
    MemoryObservation observation;
    observation.detail = detail;
    // Stamp before Mach/sysctl reads so freshness checks remain conservative.
    observation.sampled_at = std::chrono::steady_clock::now();

    task_vm_info_data_t vm_info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vm_info),
                  &count) == KERN_SUCCESS) {
        observation.process.resident = static_cast<Bytes>(vm_info.resident_size);
        observation.process.resident_source = ResidentMemorySource::MachTaskInfo;
        // phys_footprint is Apple's authoritative dirty + compressed footprint (Jetsam metric).
        observation.process.proportional = static_cast<Bytes>(vm_info.phys_footprint);
#if defined(TASK_VM_INFO_REV1_COUNT)
        if (count >= TASK_VM_INFO_REV1_COUNT && vm_info.resident_size_peak > 0) {
            observation.process.peak_resident = static_cast<Bytes>(vm_info.resident_size_peak);
        }
#endif
    }

    observation.device.total = query_device_total();
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
    const std::size_t proc_avail = os_proc_available_memory();
    if (proc_avail > 0) {
        Bytes avail = static_cast<Bytes>(proc_avail);
        if (observation.device.total && avail > *observation.device.total) {
            avail = *observation.device.total;
        }
        observation.device.available = avail;
    } else {
        // iOS Simulator can report 0 from os_proc_available_memory(); fall back to host stats.
        observation.device.available = query_host_available(observation.device.total);
    }
#else
    observation.device.available = query_host_available(observation.device.total);
#endif

    return observation;
}

}  // namespace alloc_warden

#endif  // defined(__APPLE__)

#pragma once

#include "alloc_warden/memory_probe.hpp"

namespace alloc_warden {

// Best-effort Apple (macOS, iOS, tvOS, watchOS, visionOS) memory probe backed by
// Mach task_info(TASK_VM_INFO), sysctl(hw.memsize), os_proc_available_memory (on iOS
// family), and host_statistics64(HOST_VM_INFO64).
class AppleMemoryProbe final : public MemoryProbe {
   public:
    AppleMemoryProbe() = default;
    [[nodiscard]] MemoryObservation sample(
        MemoryDetail detail = MemoryDetail::Basic) const override;
};

}  // namespace alloc_warden

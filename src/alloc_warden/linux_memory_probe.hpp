#pragma once

#include <filesystem>

#include "alloc_warden/memory_probe.hpp"

namespace alloc_warden {

// Linux/Android procfs and cgroup v2 implementation. Both roots can be overridden for
// fixture-based tests; passing an empty cgroup_root disables cgroup v2 probing.
// Device values start from /proc/meminfo and are conservatively bounded by effective cgroup v2
// memory.max / memory.current limits along the process hierarchy when present.
// VmSwap covers swapped private anonymous memory, not all shared swap.
class LinuxMemoryProbe final : public MemoryProbe {
   public:
    explicit LinuxMemoryProbe(std::filesystem::path proc_root = "/proc",
                              std::filesystem::path cgroup_root = "/sys/fs/cgroup");

    [[nodiscard]] MemoryObservation sample(
        MemoryDetail detail = MemoryDetail::Basic) const override;

   private:
    const std::filesystem::path proc_root_;
    const std::filesystem::path cgroup_root_;
};

}  // namespace alloc_warden

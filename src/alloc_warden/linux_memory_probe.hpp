#pragma once

#include <filesystem>

#include "alloc_warden/memory_probe.hpp"

namespace alloc_warden {

// Linux/Android procfs implementation. The proc root can be overridden for fixture-based tests.
// Device values describe /proc/meminfo, not cgroup limits or per-process budgets.
// VmSwap covers swapped private anonymous memory, not all shared swap.
class LinuxMemoryProbe final : public MemoryProbe {
   public:
    explicit LinuxMemoryProbe(std::filesystem::path proc_root = "/proc");

    [[nodiscard]] MemoryObservation sample(
        MemoryDetail detail = MemoryDetail::Basic) const override;

   private:
    const std::filesystem::path proc_root_;
};

}  // namespace alloc_warden

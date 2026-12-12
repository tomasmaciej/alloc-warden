#pragma once

#include "alloc_warden/memory_probe.hpp"

namespace alloc_warden {

// Best-effort Windows memory probe backed by K32GetProcessMemoryInfo and GlobalMemoryStatusEx.
// Process proportional memory (PSS) and process swap have no direct Windows equivalents and
// remain unset.
class WindowsMemoryProbe final : public MemoryProbe {
   public:
    WindowsMemoryProbe() = default;
    [[nodiscard]] MemoryObservation sample(
        MemoryDetail detail = MemoryDetail::Basic) const override;
};

}  // namespace alloc_warden

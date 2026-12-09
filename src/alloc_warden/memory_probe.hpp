#pragma once

#include <chrono>
#include <memory>
#include <optional>

#include "alloc_warden/memory_governor.hpp"

namespace alloc_warden {

enum class MemoryDetail { Basic, Detailed };
enum class ResidentMemorySource { Unavailable, ProcessStatus, SmapsRollup };

// Physical memory observations, independent of MemoryGovernor's estimated reservations.
// Missing values are unknown, not zero. All sizes are in bytes.
struct ProcessMemory {
    std::optional<Bytes> resident;       // RSS, not exclusive process memory.
    std::optional<Bytes> proportional;   // PSS, if measured by the platform.
    std::optional<Bytes> peak_resident;  // Lifetime high-water mark, if reported.
    std::optional<Bytes> swap;           // Platform-reported process swap.
    ResidentMemorySource resident_source = ResidentMemorySource::Unavailable;
};

struct DeviceMemory {
    std::optional<Bytes> total;
    std::optional<Bytes> available;
};

struct MemoryObservation {
    ProcessMemory process;
    DeviceMemory device;
    MemoryDetail detail = MemoryDetail::Basic;
    std::chrono::steady_clock::time_point sampled_at{};
};

class MemoryProbe {
   public:
    virtual ~MemoryProbe() = default;

    // Basic is intended for occasional polling; Detailed may be significantly more expensive.
    // Observations are best effort and are not an atomic snapshot or an allocation guarantee.
    [[nodiscard]] virtual MemoryObservation sample(
        MemoryDetail detail = MemoryDetail::Basic) const = 0;
};

// Returns nullptr on platforms without a system implementation.
[[nodiscard]] std::unique_ptr<MemoryProbe> make_system_memory_probe();

}  // namespace alloc_warden

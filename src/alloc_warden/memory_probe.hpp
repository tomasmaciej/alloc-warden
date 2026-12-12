#pragma once

#include <chrono>
#include <memory>
#include <optional>

#include "alloc_warden/memory_governor.hpp"

namespace alloc_warden {

enum class MemoryDetail { Basic, Detailed };

enum class ResidentMemorySource {
    Unavailable,
    ProcessStatus,
    SmapsRollup,
    MachTaskInfo,
    WindowsProcessMemory
};

struct ProcessMemory {
    std::optional<Bytes> resident;
    std::optional<Bytes> proportional;
    std::optional<Bytes> peak_resident;
    std::optional<Bytes> swap;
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
    [[nodiscard]] virtual MemoryObservation sample(
        MemoryDetail detail = MemoryDetail::Basic) const = 0;
};

[[nodiscard]] std::unique_ptr<MemoryProbe> make_system_memory_probe();

}  // namespace alloc_warden

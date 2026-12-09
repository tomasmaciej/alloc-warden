#pragma once

#include <chrono>
#include <cstddef>
#include <optional>

#include "alloc_warden/memory_probe.hpp"
#include "alloc_warden/resource_manager.hpp"

namespace alloc_warden {

enum class MemoryPressure { Unknown, Normal, Low, Critical };

struct MemoryPressureOptions {
    Bytes safety_reserve = 256ULL * 1024 * 1024;
    // Additional headroom above the safety reserve at which pressure becomes Normal.
    Bytes low_headroom = 128ULL * 1024 * 1024;
    std::chrono::milliseconds max_sample_age{5000};
    bool trim_on_critical = true;
};

struct MemoryPressureResult {
    MemoryObservation observation;
    MemoryPressure pressure = MemoryPressure::Unknown;
    Bytes observed_headroom = 0;
    // Empty if the sample was superseded by a concurrent lifecycle change or limit update.
    std::optional<AdmissionSnapshot> applied;
    std::size_t evicted = 0;
};

// Explicit polling, no background thread. Use one controller/polling loop per manager.
// This is an advisory admission gate, not a physical memory cap or an OOM guarantee.
class MemoryPressureController final {
   public:
    explicit MemoryPressureController(MemoryPressureOptions options = {});

    // Missing, inconsistent or stale observations close the gate (Unknown).
    // Probe exceptions close the gate if the revision is still current, then propagate.
    // A critical observation may trim idle resources; only a new sample restores credit.
    // The sample and native destruction run outside the manager lock.
    // Refresh before new work: age is checked at refresh, not continuously thereafter.
    [[nodiscard]] MemoryPressureResult refresh(ResourceManager& manager,
                                               const MemoryProbe& probe) const;

   private:
    MemoryPressureOptions options_;
};

}  // namespace alloc_warden

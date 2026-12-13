#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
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
    // Recovery margin above safety_reserve (for Critical) and low_headroom (for Low) required
    // before transitioning back to a less severe state. Zero disables hysteresis.
    Bytes hysteresis = 0;
};

struct MemoryPressureResult {
    MemoryObservation observation;
    MemoryPressure pressure = MemoryPressure::Unknown;
    Bytes observed_headroom = 0;
    // Empty if the sample was superseded by a concurrent lifecycle change or limit update.
    std::optional<AdmissionSnapshot> applied;
    std::size_t evicted = 0;
};

// Explicit polling, no background thread. Use one controller per manager and do not reuse a
// controller (or its copy) with a different ResourceManager instance (hysteresis state is tied
// to that manager's monotonic admission revision). Serialized polling gives the most
// deterministic hysteresis transitions; calls to refresh() and last_pressure() on a live
// controller are thread-safe so stale concurrent refreshes cannot roll back newer transitions.
// Destruction must not race with member calls.
// This is an advisory admission gate, not a physical memory cap or an OOM guarantee.
class MemoryPressureController final {
   public:
    explicit MemoryPressureController(MemoryPressureOptions options = {});
    MemoryPressureController(const MemoryPressureController& other);
    MemoryPressureController& operator=(const MemoryPressureController& other);
    MemoryPressureController(MemoryPressureController&& other);
    MemoryPressureController& operator=(MemoryPressureController&& other);

    // Last applied non-Unknown pressure level, or Unknown before the first applied valid sample.
    [[nodiscard]] MemoryPressure last_pressure() const;

    // Missing, inconsistent or stale observations close the gate (Unknown) without clearing
    // hysteresis memory. Probe exceptions close the gate if the revision is still current, then
    // propagate. A critical observation (including one retained by hysteresis) keeps the gate
    // closed and may trim idle resources; only a new sample restores credit.
    // The sample and native destruction run outside any lock.
    // Refresh before new work: age is checked at refresh, not continuously thereafter.
    [[nodiscard]] MemoryPressureResult refresh(ResourceManager& manager,
                                               const MemoryProbe& probe) const;

   private:
    MemoryPressureOptions options_;
    mutable std::mutex state_mutex_;
    mutable MemoryPressure last_pressure_ = MemoryPressure::Unknown;
    mutable std::uint64_t last_revision_ = 0;
    mutable bool has_last_revision_ = false;
};

}  // namespace alloc_warden

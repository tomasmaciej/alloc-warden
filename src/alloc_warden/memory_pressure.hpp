#pragma once

#include <atomic>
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

// Explicit polling, no background thread. Use one controller/polling loop per manager.
// This is an advisory admission gate, not a physical memory cap or an OOM guarantee.
// Retains the last applied non-Unknown pressure state to apply hysteresis across refreshes.
class MemoryPressureController final {
   public:
    explicit MemoryPressureController(MemoryPressureOptions options = {});
    MemoryPressureController(const MemoryPressureController& other) noexcept;
    MemoryPressureController& operator=(const MemoryPressureController& other) noexcept;
    MemoryPressureController(MemoryPressureController&& other) noexcept;
    MemoryPressureController& operator=(MemoryPressureController&& other) noexcept;

    // Last applied non-Unknown pressure level, or Unknown before the first applied valid sample.
    [[nodiscard]] MemoryPressure last_pressure() const noexcept;

    // Missing, inconsistent or stale observations close the gate (Unknown) without clearing
    // hysteresis memory. Probe exceptions close the gate if the revision is still current, then
    // propagate. A critical observation (including one retained by hysteresis) keeps the gate
    // closed and may trim idle resources; only a new sample restores credit.
    // The sample and native destruction run outside the manager lock.
    // Refresh before new work: age is checked at refresh, not continuously thereafter.
    [[nodiscard]] MemoryPressureResult refresh(ResourceManager& manager,
                                               const MemoryProbe& probe) const;

   private:
    MemoryPressureOptions options_;
    mutable std::atomic<MemoryPressure> last_pressure_{MemoryPressure::Unknown};
};

}  // namespace alloc_warden

#include "alloc_warden/memory_pressure.hpp"

#include <stdexcept>

namespace alloc_warden {

MemoryPressureController::MemoryPressureController(MemoryPressureOptions options)
    : options_(options) {
    if (options_.max_sample_age <= std::chrono::milliseconds::zero()) {
        throw std::invalid_argument("max_sample_age must be positive");
    }
}

MemoryPressureResult MemoryPressureController::refresh(ResourceManager& manager,
                                                       const MemoryProbe& probe) const {
    const auto revision = manager.admission().revision;
    MemoryPressureResult result;
    try {
        result.observation = probe.sample(MemoryDetail::Basic);
    } catch (...) {
        (void)manager.update_admission_limit(revision, 0);
        throw;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto& observation = result.observation;
    const auto& device = observation.device;
    // Convert before subtraction so even extreme external timestamps cannot overflow.
    using Seconds = std::chrono::duration<long double>;
    const auto age =
        Seconds(now.time_since_epoch()) - Seconds(observation.sampled_at.time_since_epoch());
    if (device.available && (!device.total || *device.available <= *device.total) &&
        observation.sampled_at != std::chrono::steady_clock::time_point{} &&
        observation.sampled_at <= now && age <= options_.max_sample_age) {
        if (*device.available <= options_.safety_reserve) {
            result.pressure = MemoryPressure::Critical;
        } else {
            result.observed_headroom = *device.available - options_.safety_reserve;
            result.pressure = result.observed_headroom < options_.low_headroom
                                  ? MemoryPressure::Low
                                  : MemoryPressure::Normal;
        }
    }
    result.applied = manager.update_admission_limit(revision, result.observed_headroom);
    if (result.applied && result.pressure == MemoryPressure::Critical &&
        options_.trim_on_critical) {
        result.evicted = manager.trim_idle();
    }
    return result;
}

}  // namespace alloc_warden

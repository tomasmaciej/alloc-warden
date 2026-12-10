#include "alloc_warden/memory_pressure.hpp"

#include <stdexcept>

namespace alloc_warden {
namespace {

bool is_sample_fresh(std::chrono::steady_clock::time_point sampled_at,
                     std::chrono::steady_clock::time_point now,
                     std::chrono::milliseconds max_sample_age) noexcept {
    if (sampled_at == std::chrono::steady_clock::time_point{} || sampled_at > now) {
        return false;
    }
    using ClockDuration = std::chrono::steady_clock::duration;
    const auto max_representable_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(ClockDuration::max());
    if (max_sample_age >= max_representable_ms) {
        return true;
    }
    const auto max_age = std::chrono::duration_cast<ClockDuration>(max_sample_age);
    // Guard against signed underflow when now is near ClockDuration::min().
    if (now.time_since_epoch() < ClockDuration::min() + max_age) {
        return true;
    }
    return sampled_at >= now - max_age;
}

}  // namespace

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
    if (device.available && (!device.total || *device.available <= *device.total) &&
        is_sample_fresh(observation.sampled_at, now, options_.max_sample_age)) {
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

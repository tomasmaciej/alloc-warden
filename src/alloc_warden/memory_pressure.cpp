#include "alloc_warden/memory_pressure.hpp"

#include <limits>
#include <ratio>
#include <stdexcept>
#include <type_traits>

namespace alloc_warden {
namespace {

bool is_sample_fresh(std::chrono::steady_clock::time_point sampled_at,
                     std::chrono::steady_clock::time_point now,
                     std::chrono::milliseconds max_sample_age) noexcept {
    if (sampled_at == std::chrono::steady_clock::time_point{} || sampled_at > now ||
        max_sample_age <= std::chrono::milliseconds::zero()) {
        return false;
    }
    using ClockDuration = std::chrono::steady_clock::duration;
    using Rep = ClockDuration::rep;
    using Period = ClockDuration::period;

    if constexpr (std::is_integral_v<Rep>) {
        using URep = std::make_unsigned_t<Rep>;
        using UMs = std::make_unsigned_t<std::chrono::milliseconds::rep>;
        // Unsigned modular difference is exact for any sampled_at <= now without signed overflow.
        const URep elapsed_ticks = static_cast<URep>(now.time_since_epoch().count()) -
                                   static_cast<URep>(sampled_at.time_since_epoch().count());
        const UMs max_ms = static_cast<UMs>(max_sample_age.count());

        using TicksPerMs = std::ratio_divide<std::milli, Period>;
        static_assert(TicksPerMs::num > 0 && TicksPerMs::den > 0);
        if constexpr (TicksPerMs::den == 1) {
            constexpr URep ticks_per_ms = static_cast<URep>(TicksPerMs::num);
            const URep elapsed_ms = elapsed_ticks / ticks_per_ms;
            const URep rem_ticks = elapsed_ticks % ticks_per_ms;
            return elapsed_ms < max_ms || (elapsed_ms == max_ms && rem_ticks == 0);
        } else {
            constexpr URep num = static_cast<URep>(TicksPerMs::num);
            constexpr URep den = static_cast<URep>(TicksPerMs::den);
            const UMs whole_groups = max_ms / den;
            const UMs rem_ms = max_ms % den;
            if (whole_groups > std::numeric_limits<URep>::max() / num) {
                return true;
            }
            const URep whole_ticks = static_cast<URep>(whole_groups) * num;
            const URep extra_ticks = static_cast<URep>((rem_ms * num) / den);
            if (extra_ticks > std::numeric_limits<URep>::max() - whole_ticks) {
                return true;
            }
            return elapsed_ticks <= whole_ticks + extra_ticks;
        }
    } else {
        using Seconds = std::chrono::duration<long double>;
        const auto age = Seconds(now.time_since_epoch()) - Seconds(sampled_at.time_since_epoch());
        return age <= max_sample_age;
    }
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

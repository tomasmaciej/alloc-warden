#include "alloc_warden/memory_calibration.hpp"

#include <algorithm>
#include <limits>

namespace alloc_warden {
namespace {

constexpr Bytes kMaxBytes = std::numeric_limits<Bytes>::max();

Bytes positive_delta(Bytes high, Bytes low) {
    return high > low ? high - low : 0;
}

std::optional<Bytes> padded(Bytes value, std::uint32_t percent) {
    // Split before multiplying; the remainder product fits in uint64_t for any uint32_t.
    const Bytes whole = value / 100;
    const Bytes remainder = (value % 100) * static_cast<Bytes>(percent);
    const Bytes tail = remainder / 100 + (remainder % 100 != 0 ? 1 : 0);
    if (percent != 0 && whole > kMaxBytes / percent) {
        return std::nullopt;
    }
    const Bytes extra = whole * percent;
    if (tail > kMaxBytes - extra || extra + tail > kMaxBytes - value) {
        return std::nullopt;
    }
    return value + extra + tail;
}

MemoryCalibrationResult failure(CalibrationError error) {
    return {error, std::nullopt, std::nullopt};
}

}  // namespace

MemoryCalibrationResult calibrate_memory(const MemoryCalibrationRun& run, MemoryEstimate floor,
                                         MemoryCalibrationOptions options) {
    if (options.metric != CalibrationMetric::Proportional &&
        options.metric != CalibrationMetric::Resident) {
        return failure(CalibrationError::InvalidMetric);
    }
    if (run.loading.empty() || run.working.empty()) {
        return failure(CalibrationError::MissingSamples);
    }
    const auto source = run.baseline.process.resident_source;
    auto previous = run.baseline.sampled_at;
    const auto read = [&](const MemoryObservation& observation, Bytes& value) {
        if (observation.sampled_at == std::chrono::steady_clock::time_point{} ||
            observation.sampled_at < previous) {
            return CalibrationError::InvalidChronology;
        }
        previous = observation.sampled_at;
        const auto& process = observation.process;
        const auto& metric = options.metric == CalibrationMetric::Proportional
                                 ? process.proportional
                                 : process.resident;
        if (!metric) {
            return CalibrationError::MissingMetric;
        }
        if (options.metric == CalibrationMetric::Resident &&
            (source == ResidentMemorySource::Unavailable || process.resident_source != source)) {
            return CalibrationError::InconsistentSource;
        }
        value = *metric;
        return CalibrationError::None;
    };
    Bytes baseline = 0;
    if (const auto error = read(run.baseline, baseline); error != CalibrationError::None) {
        return failure(error);
    }
    Bytes loading_peak = baseline;
    for (const auto& sample : run.loading) {
        Bytes value = 0;
        if (const auto error = read(sample, value); error != CalibrationError::None) {
            return failure(error);
        }
        loading_peak = std::max(loading_peak, value);
    }
    Bytes resident = 0;
    if (const auto error = read(run.resident, resident); error != CalibrationError::None) {
        return failure(error);
    }
    Bytes working_peak = resident;
    for (const auto& sample : run.working) {
        Bytes value = 0;
        if (const auto error = read(sample, value); error != CalibrationError::None) {
            return failure(error);
        }
        working_peak = std::max(working_peak, value);
    }
    // Subtract the measured resident increment, not a possibly inflated existing estimate.
    // When the process shrinks during loading, use the larger baseline for the load delta.
    const Bytes resident_delta = positive_delta(resident, baseline);
    const MemoryEstimate observed{resident_delta,
                                  positive_delta(loading_peak, std::max(baseline, resident)),
                                  positive_delta(working_peak, resident)};
    const auto r = padded(observed.resident, options.safety_margin_percent);
    const auto i = padded(observed.initialization_extra, options.safety_margin_percent);
    const auto w = padded(observed.working_extra, options.safety_margin_percent);
    if (!r || !i || !w) {
        return {CalibrationError::Overflow, observed, std::nullopt};
    }
    const MemoryEstimate recommendation{std::max(floor.resident, *r),
                                        std::max(floor.initialization_extra, *i),
                                        std::max(floor.working_extra, *w)};
    if (std::max(recommendation.initialization_extra, recommendation.working_extra) >
        kMaxBytes - recommendation.resident) {
        return {CalibrationError::Overflow, observed, std::nullopt};
    }
    return {CalibrationError::None, observed, recommendation};
}

}  // namespace alloc_warden

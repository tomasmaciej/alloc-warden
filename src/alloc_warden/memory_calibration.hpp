#pragma once

#include <cstdint>
#include <optional>
#include <span>

#include "alloc_warden/memory_probe.hpp"
#include "alloc_warden/resource.hpp"

namespace alloc_warden {

enum class CalibrationMetric { Proportional, Resident };
enum class CalibrationError {
    None,
    MissingSamples,
    MissingMetric,
    InconsistentSource,
    InvalidChronology,
    Overflow,
    InvalidMetric
};

struct MemoryCalibrationOptions {
    CalibrationMetric metric = CalibrationMetric::Proportional;
    std::uint32_t safety_margin_percent = 20;
};

// One externally controlled profiling run. Keep unrelated allocations as stable as possible.
// Samples must be chronological: baseline, loading, resident, working. The resident sample
// is taken after initialization and before work. Spans are borrowed only during calibration.
struct MemoryCalibrationRun {
    MemoryObservation baseline;
    std::span<const MemoryObservation> loading;
    MemoryObservation resident;
    std::span<const MemoryObservation> working;
};

struct MemoryCalibrationResult {
    CalibrationError error = CalibrationError::None;
    // Process-wide deltas, not exclusive resource costs or true interval peaks.
    std::optional<MemoryEstimate> observed;
    // Each component is at least its supplied floor and the rounded-up padded observation.
    std::optional<MemoryEstimate> recommended;
};

// Pure calculation: never loads a resource, starts a sampling thread or mutates a manager.
// Requires at least one sample in each active phase. RSS sources must match across the run;
// PSS and RSS are never mixed. Sampling can miss transient peaks and unrelated allocations
// can distort results. Repeat representative workloads and retain conservative estimates.
[[nodiscard]] MemoryCalibrationResult calibrate_memory(const MemoryCalibrationRun& run,
                                                       MemoryEstimate floor,
                                                       MemoryCalibrationOptions options = {});

}  // namespace alloc_warden

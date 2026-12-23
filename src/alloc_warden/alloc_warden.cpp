#include "alloc_warden/alloc_warden.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <ratio>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <type_traits>
#include <utility>
#include <vector>

#include "alloc_warden/memory_calibration.hpp"
#include "alloc_warden/memory_pressure.hpp"
#include "alloc_warden/resource_manager.hpp"
#include "alloc_warden/task_scheduler.hpp"

namespace aw = alloc_warden;

struct aw_manager {
    std::shared_ptr<aw::ResourceManager> impl;
    aw_manager(uint64_t budget, aw::EvictionPolicy policy)
        : impl(std::make_shared<aw::ResourceManager>(budget, policy)) {}
};

struct aw_lease {
    aw::ResourceManager::Lease impl;
};

struct aw_shared_lease {
    aw::ResourceManager::SharedLease impl;
};

struct aw_scheduler {
    aw::TaskScheduler impl;
    aw_scheduler(std::shared_ptr<aw::ResourceManager> manager, aw::SchedulerOptions options)
        : impl(std::move(manager), options) {}
};
struct aw_task {
    std::optional<aw::TaskScheduler::TaskHandle> impl;
};
struct aw_stop_token {
    std::stop_token impl;
};
struct aw_stop_callback {
    struct Invoker {
        aw_stop_callback_fn callback = nullptr;
        void* context = nullptr;

        void operator()() const noexcept {
            if (callback) {
                try {
                    callback(context);
                } catch (...) {
                }
            }
        }
    };

    std::stop_callback<Invoker> impl;
    aw_stop_callback(std::stop_token token, aw_stop_callback_fn callback, void* context)
        : impl(std::move(token), Invoker{callback, context}) {}
};
struct aw_memory_probe {
    std::unique_ptr<aw::MemoryProbe> impl;
};
struct aw_pressure_controller {
    aw::MemoryPressureController impl;
    explicit aw_pressure_controller(aw::MemoryPressureOptions options) : impl(options) {}
};

namespace {

// Keep the fixed C ABI independent of accidental C++ enum reordering.
static_assert(static_cast<int32_t>(aw::TaskPriority::Low) == AW_PRIORITY_LOW);
static_assert(static_cast<int32_t>(aw::TaskPriority::Normal) == AW_PRIORITY_NORMAL);
static_assert(static_cast<int32_t>(aw::TaskPriority::High) == AW_PRIORITY_HIGH);
static_assert(static_cast<int32_t>(aw::TaskStatus::Completed) == AW_TASK_COMPLETED);
static_assert(static_cast<int32_t>(aw::TaskStatus::Cancelled) == AW_TASK_CANCELLED);
static_assert(static_cast<int32_t>(aw::TaskStatus::ResourceUnavailable) ==
              AW_TASK_RESOURCE_UNAVAILABLE);
static_assert(static_cast<int32_t>(aw::TaskStatus::Failed) == AW_TASK_FAILED);
static_assert(static_cast<int32_t>(aw::TaskStatus::QueueFull) == AW_TASK_QUEUE_FULL);
static_assert(static_cast<int32_t>(aw::TaskStatus::Stopped) == AW_TASK_STOPPED);
static_assert(static_cast<int32_t>(aw::MemoryDetail::Basic) == AW_MEMORY_BASIC);
static_assert(static_cast<int32_t>(aw::MemoryDetail::Detailed) == AW_MEMORY_DETAILED);
static_assert(static_cast<int32_t>(aw::ResidentMemorySource::Unavailable) ==
              AW_RESIDENT_UNAVAILABLE);
static_assert(static_cast<int32_t>(aw::ResidentMemorySource::ProcessStatus) ==
              AW_RESIDENT_PROCESS_STATUS);
static_assert(static_cast<int32_t>(aw::ResidentMemorySource::SmapsRollup) ==
              AW_RESIDENT_SMAPS_ROLLUP);
static_assert(static_cast<int32_t>(aw::ResidentMemorySource::MachTaskInfo) ==
              AW_RESIDENT_MACH_TASK_INFO);
static_assert(static_cast<int32_t>(aw::ResidentMemorySource::WindowsProcessMemory) ==
              AW_RESIDENT_WINDOWS_PROCESS_MEMORY);
static_assert(static_cast<int32_t>(aw::MemoryPressure::Unknown) == AW_PRESSURE_UNKNOWN);
static_assert(static_cast<int32_t>(aw::MemoryPressure::Normal) == AW_PRESSURE_NORMAL);
static_assert(static_cast<int32_t>(aw::MemoryPressure::Low) == AW_PRESSURE_LOW);
static_assert(static_cast<int32_t>(aw::MemoryPressure::Critical) == AW_PRESSURE_CRITICAL);
static_assert(static_cast<int32_t>(aw::CalibrationMetric::Proportional) == AW_CALIBRATION_PSS);
static_assert(static_cast<int32_t>(aw::CalibrationMetric::Resident) == AW_CALIBRATION_RSS);
static_assert(static_cast<int32_t>(aw::CalibrationError::None) == AW_CALIBRATION_OK);
static_assert(static_cast<int32_t>(aw::CalibrationError::MissingSamples) ==
              AW_CALIBRATION_MISSING_SAMPLES);
static_assert(static_cast<int32_t>(aw::CalibrationError::MissingMetric) ==
              AW_CALIBRATION_MISSING_METRIC);
static_assert(static_cast<int32_t>(aw::CalibrationError::InconsistentSource) ==
              AW_CALIBRATION_INCONSISTENT_SOURCE);
static_assert(static_cast<int32_t>(aw::CalibrationError::InvalidChronology) ==
              AW_CALIBRATION_INVALID_CHRONOLOGY);
static_assert(static_cast<int32_t>(aw::CalibrationError::Overflow) == AW_CALIBRATION_OVERFLOW);
static_assert(static_cast<int32_t>(aw::CalibrationError::InvalidMetric) ==
              AW_CALIBRATION_INVALID_METRIC);

struct CallbackFailure {
    aw_status status;
};

class CallbackResource final : public aw::Resource {
   public:
    CallbackResource(void* context, aw_resource_destroy_fn destroy)
        : context_(context), destroy_(destroy) {}
    ~CallbackResource() override {
        if (native_) {
            // Callbacks are required to be non-throwing. Defensively contain C++
            // exceptions from misbehaving C++ adapters even during destruction.
            try {
                destroy_(context_, native_);
            } catch (...) {
            }
        }
    }
    void* native_ = nullptr;

   private:
    void* context_;
    aw_resource_destroy_fn destroy_;
};

template <typename Function>
aw_status boundary(Function&& function) noexcept {
    try {
        return function();
    } catch (const std::bad_alloc&) {
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        return AW_INTERNAL_ERROR;
    }
}

bool valid_id(const char* id) {
    return id && *id;
}

aw_status acquire_status(aw::AcquireError error) {
    switch (error) {
        case aw::AcquireError::None:
            return AW_OK;
        case aw::AcquireError::UnknownResource:
            return AW_UNKNOWN_RESOURCE;
        case aw::AcquireError::Busy:
            return AW_BUSY;
        case aw::AcquireError::BudgetExceeded:
            return AW_BUDGET_EXCEEDED;
        case aw::AcquireError::LoadFailed:
            return AW_LOAD_FAILED;
        case aw::AcquireError::MemoryPressure:
            return AW_MEMORY_PRESSURE;
        case aw::AcquireError::Cancelled:
            return AW_CANCELLED;
    }
    return AW_INTERNAL_ERROR;
}

aw_task_result map_task_result(const aw::TaskResult& result) {
    aw_task_result mapped{static_cast<aw_task_status>(result.status),
                          acquire_status(result.acquire_error), AW_OK};
    if (result.status == aw::TaskStatus::Failed) {
        mapped.callback_status = AW_INTERNAL_ERROR;
        if (result.exception) {
            try {
                std::rethrow_exception(result.exception);
            } catch (const CallbackFailure& failure) {
                mapped.callback_status = failure.status;
            } catch (const std::bad_alloc&) {
                mapped.callback_status = AW_OUT_OF_MEMORY;
            } catch (...) {
            }
        }
    }
    return mapped;
}

aw_status map_state(aw::ResourceState state, aw_resource_state& out) {
    switch (state) {
        case aw::ResourceState::Unloaded:
            out = AW_RESOURCE_UNLOADED;
            break;
        case aw::ResourceState::Ready:
            out = AW_RESOURCE_READY;
            break;
        case aw::ResourceState::InUse:
            out = AW_RESOURCE_IN_USE;
            break;
        case aw::ResourceState::Loading:
            out = AW_RESOURCE_LOADING;
            break;
        case aw::ResourceState::Unloading:
            out = AW_RESOURCE_UNLOADING;
            break;
        default:
            return AW_INTERNAL_ERROR;
    }
    return AW_OK;
}

aw_optional_bytes to_c(std::optional<aw::Bytes> value) {
    return {value.value_or(0), value.has_value() ? 1u : 0u, 0u};
}
std::optional<aw::Bytes> from_c(aw_optional_bytes value) {
    return value.present ? std::optional<aw::Bytes>{value.value} : std::nullopt;
}
aw_memory_estimate to_c(aw::MemoryEstimate value) {
    return {value.resident, value.initialization_extra, value.working_extra};
}
aw::MemoryEstimate from_c(aw_memory_estimate value) {
    return {value.resident, value.initialization_extra, value.working_extra};
}
aw_admission_snapshot to_c(aw::AdmissionSnapshot value) {
    return {to_c(value.remaining), value.revision};
}
aw_manager_stats to_c(const aw::ResourceManagerStats& value) {
    return {value.acquire_hits,        value.acquire_misses,    value.loads_succeeded,
            value.loads_failed,        value.evictions_lru,     value.evictions_manual,
            value.evictions_trim,      value.rejections_busy,   value.rejections_budget,
            value.rejections_pressure, value.rejections_unknown};
}
aw_scheduler_stats to_c(const aw::TaskSchedulerStats& value) {
    return {value.submitted,        value.dispatched,   value.completed,
            value.cancelled,        value.failed,       value.resource_unavailable,
            value.queue_full,       value.stopped,      value.pending_current,
            value.running_current,  value.pending_peak, value.total_queue_wait_ns,
            value.max_queue_wait_ns};
}

int64_t steady_time_point_to_ns(std::chrono::steady_clock::time_point tp) {
    using Duration = std::chrono::steady_clock::duration;
    using Rep = Duration::rep;
    using Period = Duration::period;
    const auto raw = tp.time_since_epoch();

    if constexpr (std::ratio_equal_v<Period, std::nano> && std::is_integral_v<Rep>) {
        const Rep ticks = raw.count();
        if constexpr (std::is_signed_v<Rep>) {
            if constexpr (sizeof(Rep) > sizeof(int64_t)) {
                if (ticks < std::numeric_limits<int64_t>::min() ||
                    ticks > std::numeric_limits<int64_t>::max()) {
                    throw std::overflow_error("Memory sample timestamp out of range");
                }
            }
            return static_cast<int64_t>(ticks);
        } else {
            if (ticks > static_cast<Rep>(std::numeric_limits<int64_t>::max())) {
                throw std::overflow_error("Memory sample timestamp out of range");
            }
            return static_cast<int64_t>(ticks);
        }
    } else if constexpr (std::ratio_greater_v<Period, std::nano>) {
        using Target = std::chrono::duration<int64_t, std::nano>;
        constexpr auto min_src = std::chrono::duration_cast<Duration>(Target::min() + Target{1});
        constexpr auto max_src = std::chrono::duration_cast<Duration>(Target::max() - Target{1});
        if (raw < min_src || raw > max_src) {
            throw std::overflow_error("Memory sample timestamp out of range");
        }
        return std::chrono::duration_cast<Target>(raw).count();
    } else {
        using Target = std::chrono::duration<int64_t, std::nano>;
        return std::chrono::duration_cast<Target>(raw).count();
    }
}

aw_memory_observation to_c(const aw::MemoryObservation& value) {
    return {to_c(value.process.resident),
            to_c(value.process.proportional),
            to_c(value.process.peak_resident),
            to_c(value.process.swap),
            to_c(value.device.total),
            to_c(value.device.available),
            static_cast<aw_resident_source>(value.process.resident_source),
            static_cast<aw_memory_detail>(value.detail),
            steady_time_point_to_ns(value.sampled_at)};
}
aw_pressure_result to_c(const aw::MemoryPressureResult& result) {
    aw_pressure_result mapped{};
    mapped.observation = to_c(result.observation);
    mapped.pressure = static_cast<aw_memory_pressure>(result.pressure);
    mapped.applied = result.applied.has_value();
    mapped.observed_headroom = result.observed_headroom;
    if (result.applied) {
        mapped.admission = to_c(*result.applied);
    }
    mapped.evicted = result.evicted;
    return mapped;
}
bool valid_optional(aw_optional_bytes value) {
    return value.present <= 1 && value.reserved == 0;
}
bool valid_observation(const aw_memory_observation& value) {
    return valid_optional(value.resident) && valid_optional(value.proportional) &&
           valid_optional(value.peak_resident) && valid_optional(value.swap) &&
           valid_optional(value.total) && valid_optional(value.available) &&
           value.resident_source >= AW_RESIDENT_UNAVAILABLE &&
           value.resident_source <= AW_RESIDENT_WINDOWS_PROCESS_MEMORY &&
           (value.detail == AW_MEMORY_BASIC || value.detail == AW_MEMORY_DETAILED);
}
aw::MemoryObservation from_c(const aw_memory_observation& value) {
    return {{from_c(value.resident), from_c(value.proportional), from_c(value.peak_resident),
             from_c(value.swap), static_cast<aw::ResidentMemorySource>(value.resident_source)},
            {from_c(value.total), from_c(value.available)},
            static_cast<aw::MemoryDetail>(value.detail),
            std::chrono::steady_clock::time_point{std::chrono::steady_clock::duration{1}}};
}

}  // namespace

extern "C" {

uint32_t aw_abi_version(void) {
    return AW_ABI_VERSION;
}

aw_status aw_manager_create(uint64_t budget, aw_eviction_policy policy, aw_manager** out_manager) {
    if (!out_manager) {
        return AW_INVALID_ARGUMENT;
    }
    *out_manager = nullptr;
    if (policy != AW_EVICTION_MANUAL && policy != AW_EVICTION_LRU) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        *out_manager = new aw_manager(budget, policy == AW_EVICTION_MANUAL
                                                  ? aw::EvictionPolicy::Manual
                                                  : aw::EvictionPolicy::LeastRecentlyUsed);
        return AW_OK;
    });
}

void aw_manager_destroy(aw_manager* manager) {
    delete manager;
}

aw_status aw_manager_register(aw_manager* manager, const aw_resource_spec* spec) {
    if (!manager || !spec || !valid_id(spec->id) || !spec->load || !spec->destroy) {
        return AW_INVALID_ARGUMENT;
    }
    const auto cost = spec->memory;
    if (std::max(cost.initialization_extra, cost.working_extra) >
        std::numeric_limits<uint64_t>::max() - cost.resident) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        const auto load = spec->load;
        const auto destroy = spec->destroy;
        auto* context = spec->context;
        const bool registered = manager->impl->register_resource(
            {spec->id,
             {cost.resident, cost.initialization_extra, cost.working_extra},
             [load, destroy, context]() -> std::unique_ptr<aw::Resource> {
                 // Allocate the wrapper before transferring ownership of the native object.
                 auto resource = std::make_unique<CallbackResource>(context, destroy);
                 resource->native_ = load(context);
                 if (!resource->native_) {
                     return nullptr;
                 }
                 return resource;
             }});
        return registered ? AW_OK : AW_ALREADY_REGISTERED;
    });
}

aw_status aw_manager_register_ex(aw_manager* manager, const aw_resource_spec_ex* spec) {
    if (!manager || !spec || !valid_id(spec->id) || !spec->load || !spec->destroy) {
        return AW_INVALID_ARGUMENT;
    }
    const auto cost = spec->memory;
    if (std::max(cost.initialization_extra, cost.working_extra) >
        std::numeric_limits<uint64_t>::max() - cost.resident) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        const auto load = spec->load;
        const auto destroy = spec->destroy;
        auto* context = spec->context;
        aw::ResourceSpec cpp_spec;
        cpp_spec.id = spec->id;
        cpp_spec.memory = {cost.resident, cost.initialization_extra, cost.working_extra};
        cpp_spec.cancellable_factory =
            [load, destroy, context](std::stop_token token) -> std::unique_ptr<aw::Resource> {
            // Allocate the wrapper before transferring ownership of the native object.
            auto resource = std::make_unique<CallbackResource>(context, destroy);
            const aw_stop_token stop{std::move(token)};
            resource->native_ = load(context, &stop);
            if (!resource->native_) {
                return nullptr;
            }
            return resource;
        };
        const bool registered = manager->impl->register_resource(std::move(cpp_spec));
        return registered ? AW_OK : AW_ALREADY_REGISTERED;
    });
}

aw_status aw_manager_unregister(aw_manager* manager, const char* id) {
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        switch (manager->impl->try_unregister(id)) {
            case aw::UnregisterError::None:
                return AW_OK;
            case aw::UnregisterError::UnknownResource:
                return AW_UNKNOWN_RESOURCE;
            case aw::UnregisterError::Busy:
                return AW_BUSY;
        }
        return AW_INTERNAL_ERROR;
    });
}

aw_status aw_manager_acquire(aw_manager* manager, const char* id, aw_lease** out_lease) {
    if (!out_lease) {
        return AW_INVALID_ARGUMENT;
    }
    *out_lease = nullptr;
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        auto lease = std::make_unique<aw_lease>();
        auto result = manager->impl->acquire(id);
        if (!result) {
            return result.error == aw::AcquireError::None ? AW_INTERNAL_ERROR
                                                          : acquire_status(result.error);
        }
        lease->impl = std::move(result.lease);
        *out_lease = lease.release();
        return AW_OK;
    });
}

aw_status aw_manager_acquire_shared(aw_manager* manager, const char* id,
                                    aw_shared_lease** out_lease) {
    if (!out_lease) {
        return AW_INVALID_ARGUMENT;
    }
    *out_lease = nullptr;
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        auto lease = std::make_unique<aw_shared_lease>();
        auto result = manager->impl->acquire_shared(id);
        if (!result) {
            return result.error == aw::AcquireError::None ? AW_INTERNAL_ERROR
                                                          : acquire_status(result.error);
        }
        lease->impl = std::move(result.lease);
        *out_lease = lease.release();
        return AW_OK;
    });
}

aw_status aw_manager_unload(aw_manager* manager, const char* id) {
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        switch (manager->impl->try_unload(id)) {
            case aw::UnloadError::None:
                return AW_OK;
            case aw::UnloadError::UnknownResource:
                return AW_UNKNOWN_RESOURCE;
            case aw::UnloadError::Busy:
                return AW_BUSY;
        }
        return AW_INTERNAL_ERROR;
    });
}

aw_status aw_manager_set_pinned(aw_manager* manager, const char* id, uint32_t pinned) {
    if (!manager || !valid_id(id) || pinned > 1) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        return manager->impl->set_pinned(id, pinned != 0) ? AW_OK : AW_UNKNOWN_RESOURCE;
    });
}

aw_status aw_manager_is_pinned(const aw_manager* manager, const char* id, uint32_t* out_pinned) {
    if (!out_pinned) {
        return AW_INVALID_ARGUMENT;
    }
    *out_pinned = 0;
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        const auto pinned = manager->impl->is_pinned(id);
        if (!pinned) {
            return AW_UNKNOWN_RESOURCE;
        }
        *out_pinned = *pinned ? 1u : 0u;
        return AW_OK;
    });
}

aw_status aw_manager_set_eviction_weight(aw_manager* manager, const char* id, uint32_t weight) {
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        return manager->impl->set_eviction_weight(id, weight) ? AW_OK : AW_UNKNOWN_RESOURCE;
    });
}

aw_status aw_manager_get_eviction_weight(const aw_manager* manager, const char* id,
                                         uint32_t* out_weight) {
    if (!out_weight) {
        return AW_INVALID_ARGUMENT;
    }
    *out_weight = 0;
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        const auto weight = manager->impl->eviction_weight(id);
        if (!weight) {
            return AW_UNKNOWN_RESOURCE;
        }
        *out_weight = *weight;
        return AW_OK;
    });
}

aw_status aw_manager_trim_idle(aw_manager* manager, uint64_t* out_count) {
    if (!out_count) {
        return AW_INVALID_ARGUMENT;
    }
    *out_count = 0;
    if (!manager) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        *out_count = manager->impl->trim_idle();
        return AW_OK;
    });
}

aw_status aw_manager_get_state(const aw_manager* manager, const char* id,
                               aw_resource_state* out_state) {
    if (!out_state) {
        return AW_INVALID_ARGUMENT;
    }
    *out_state = 0;
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        const auto state = manager->impl->state(id);
        return state ? map_state(*state, *out_state) : AW_UNKNOWN_RESOURCE;
    });
}

aw_status aw_manager_get_memory(const aw_manager* manager, aw_memory_snapshot* out_memory) {
    if (!out_memory) {
        return AW_INVALID_ARGUMENT;
    }
    *out_memory = {};
    if (!manager) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        const auto memory = manager->impl->memory();
        *out_memory = {memory.budget, memory.reserved, memory.available};
        return AW_OK;
    });
}

aw_status aw_manager_set_budget(aw_manager* manager, uint64_t budget) {
    if (!manager) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        return manager->impl->set_budget(budget) ? AW_OK : AW_BUDGET_EXCEEDED;
    });
}

aw_status aw_manager_get_estimate(const aw_manager* manager, const char* id,
                                  aw_memory_estimate* out_estimate) {
    if (!out_estimate) {
        return AW_INVALID_ARGUMENT;
    }
    *out_estimate = {};
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        const auto cost = manager->impl->memory_estimate(id);
        if (!cost) {
            return AW_UNKNOWN_RESOURCE;
        }
        *out_estimate = {cost->resident, cost->initialization_extra, cost->working_extra};
        return AW_OK;
    });
}

aw_status aw_manager_get_stats(const aw_manager* manager, aw_manager_stats* out_stats) {
    if (!out_stats) {
        return AW_INVALID_ARGUMENT;
    }
    *out_stats = {};
    if (!manager) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        *out_stats = to_c(manager->impl->stats());
        return AW_OK;
    });
}

aw_status aw_lease_get(const aw_lease* lease, void** out_resource) {
    if (!out_resource) {
        return AW_INVALID_ARGUMENT;
    }
    *out_resource = nullptr;
    if (!lease) {
        return AW_INVALID_ARGUMENT;
    }
    auto* resource = static_cast<CallbackResource*>(lease->impl.get());
    if (!resource) {
        return AW_INTERNAL_ERROR;
    }
    *out_resource = resource->native_;
    return AW_OK;
}

void aw_lease_destroy(aw_lease* lease) {
    delete lease;
}

aw_status aw_shared_lease_get(const aw_shared_lease* lease, const void** out_resource) {
    if (!out_resource) {
        return AW_INVALID_ARGUMENT;
    }
    *out_resource = nullptr;
    if (!lease) {
        return AW_INVALID_ARGUMENT;
    }
    const auto* resource = static_cast<const CallbackResource*>(lease->impl.get());
    if (!resource) {
        return AW_INTERNAL_ERROR;
    }
    *out_resource = resource->native_;
    return AW_OK;
}

void aw_shared_lease_destroy(aw_shared_lease* lease) {
    delete lease;
}

aw_status aw_scheduler_create(aw_manager* manager, const aw_scheduler_options* options,
                              aw_scheduler** out_scheduler) {
    if (!out_scheduler)
        return AW_INVALID_ARGUMENT;
    *out_scheduler = nullptr;
    if (!manager || (options && (!options->max_concurrent_tasks || !options->max_pending_tasks))) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        aw::SchedulerOptions config;
        if (options)
            config = {options->max_concurrent_tasks, options->max_pending_tasks};
        *out_scheduler = new aw_scheduler(manager->impl, config);
        return AW_OK;
    });
}

aw_status aw_scheduler_create_ex(aw_manager* manager, const aw_scheduler_options_ex* options,
                                 aw_scheduler** out_scheduler) {
    if (!out_scheduler)
        return AW_INVALID_ARGUMENT;
    *out_scheduler = nullptr;
    if (!manager) {
        return AW_INVALID_ARGUMENT;
    }
    if (options) {
        constexpr auto kMaxAgingMs =
            static_cast<uint64_t>(std::chrono::milliseconds::max().count());
        if (!options->max_concurrent_tasks || !options->max_pending_tasks ||
            options->aging_interval_ms > kMaxAgingMs) {
            return AW_INVALID_ARGUMENT;
        }
    }
    return boundary([&]() -> aw_status {
        aw::SchedulerOptions config;
        if (options) {
            config = aw::SchedulerOptions{
                .max_concurrent_tasks = options->max_concurrent_tasks,
                .max_pending_tasks = options->max_pending_tasks,
                .aging_interval = std::chrono::milliseconds(
                    static_cast<std::chrono::milliseconds::rep>(options->aging_interval_ms)),
            };
        }
        *out_scheduler = new aw_scheduler(manager->impl, config);
        return AW_OK;
    });
}

void aw_scheduler_destroy(aw_scheduler* scheduler) {
    delete scheduler;
}

aw_status aw_scheduler_request_stop(aw_scheduler* scheduler) {
    if (!scheduler) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        scheduler->impl.request_stop();
        return AW_OK;
    });
}

aw_status aw_scheduler_get_stats(const aw_scheduler* scheduler, aw_scheduler_stats* out_stats) {
    if (!out_stats) {
        return AW_INVALID_ARGUMENT;
    }
    *out_stats = {};
    if (!scheduler) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        *out_stats = to_c(scheduler->impl.stats());
        return AW_OK;
    });
}

aw_status aw_scheduler_submit(aw_scheduler* scheduler, const char* id, aw_task_priority priority,
                              aw_task_fn callback, void* context, aw_task** out_task) {
    return aw_scheduler_submit_ex(scheduler, id, priority, callback, nullptr, nullptr, context,
                                  out_task);
}

aw_status aw_scheduler_submit_ex(aw_scheduler* scheduler, const char* id, aw_task_priority priority,
                                 aw_task_fn callback, aw_task_complete_fn on_complete,
                                 aw_context_destroy_fn context_destroy, void* context,
                                 aw_task** out_task) {
    if (!out_task)
        return AW_INVALID_ARGUMENT;
    *out_task = nullptr;
    if (!scheduler || !valid_id(id) || !callback || priority < AW_PRIORITY_LOW ||
        priority > AW_PRIORITY_HIGH)
        return AW_INVALID_ARGUMENT;
    return boundary([&]() -> aw_status {
        auto task = std::make_unique<aw_task>();
        aw::TaskCompletionCallback completion;
        if (on_complete || context_destroy) {
            // Runs exactly once in Job::finish after task callback has returned and before
            // the future is satisfied. Never invoked if submit() fails before enqueue.
            completion = [on_complete, context_destroy, context](const aw::TaskResult& result) {
                if (on_complete) {
                    const aw_task_result mapped = map_task_result(result);
                    try {
                        on_complete(context, &mapped);
                    } catch (...) {
                    }
                }
                if (context_destroy) {
                    try {
                        context_destroy(context);
                    } catch (...) {
                    }
                }
            };
        }
        // Allocate the public handle before submitting: after enqueue no allocation is needed.
        static_assert(std::is_nothrow_move_constructible_v<aw::TaskScheduler::TaskHandle>);
        task->impl.emplace(scheduler->impl.submit(
            id,
            [callback, context](aw::Resource& resource, std::stop_token token) {
                const aw_stop_token stop{token};
                const auto code =
                    callback(context, static_cast<CallbackResource&>(resource).native_, &stop);
                if (code != AW_OK)
                    throw CallbackFailure{code};
            },
            static_cast<aw::TaskPriority>(priority), std::move(completion)));
        *out_task = task.release();
        return AW_OK;
    });
}

aw_status aw_scheduler_submit_multi_ex(aw_scheduler* scheduler, const char* const* ids,
                                       size_t id_count, aw_task_priority priority,
                                       aw_multi_task_fn callback, aw_task_complete_fn on_complete,
                                       aw_context_destroy_fn context_destroy, void* context,
                                       aw_task** out_task) {
    if (!out_task)
        return AW_INVALID_ARGUMENT;
    *out_task = nullptr;
    if (!scheduler || !ids || id_count == 0 || !callback || priority < AW_PRIORITY_LOW ||
        priority > AW_PRIORITY_HIGH) {
        return AW_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < id_count; ++i) {
        if (!valid_id(ids[i])) {
            return AW_INVALID_ARGUMENT;
        }
    }
    return boundary([&]() -> aw_status {
        std::vector<std::string> resource_ids;
        resource_ids.reserve(id_count);
        for (size_t i = 0; i < id_count; ++i) {
            resource_ids.emplace_back(ids[i]);
        }
        auto task = std::make_unique<aw_task>();
        aw::TaskCompletionCallback completion;
        if (on_complete || context_destroy) {
            completion = [on_complete, context_destroy, context](const aw::TaskResult& result) {
                if (on_complete) {
                    const aw_task_result mapped = map_task_result(result);
                    try {
                        on_complete(context, &mapped);
                    } catch (...) {
                    }
                }
                if (context_destroy) {
                    try {
                        context_destroy(context);
                    } catch (...) {
                    }
                }
            };
        }
        static_assert(std::is_nothrow_move_constructible_v<aw::TaskScheduler::TaskHandle>);
        try {
            task->impl.emplace(scheduler->impl.submit(
                std::move(resource_ids),
                [callback, context](std::span<aw::Resource* const> resources,
                                    std::stop_token token) {
                    constexpr size_t kInlineResources = 8;
                    std::array<void*, kInlineResources> inline_natives{};
                    std::vector<void*> heap_natives;
                    void** native_ptr = inline_natives.data();
                    if (resources.size() > kInlineResources) {
                        heap_natives.resize(resources.size());
                        native_ptr = heap_natives.data();
                    }
                    for (size_t i = 0; i < resources.size(); ++i) {
                        native_ptr[i] = static_cast<CallbackResource*>(resources[i])->native_;
                    }
                    const aw_stop_token stop{std::move(token)};
                    const auto code = callback(context, native_ptr, resources.size(), &stop);
                    if (code != AW_OK)
                        throw CallbackFailure{code};
                },
                static_cast<aw::TaskPriority>(priority), std::move(completion)));
        } catch (const std::invalid_argument&) {
            return AW_INVALID_ARGUMENT;
        }
        *out_task = task.release();
        return AW_OK;
    });
}

void aw_task_destroy(aw_task* task) {
    delete task;
}

aw_status aw_task_cancel(const aw_task* task, uint32_t* out_accepted) {
    if (!out_accepted)
        return AW_INVALID_ARGUMENT;
    *out_accepted = 0;
    if (!task)
        return AW_INVALID_ARGUMENT;
    return boundary([&]() -> aw_status {
        *out_accepted = task->impl->cancel();
        return AW_OK;
    });
}

aw_status aw_task_wait(const aw_task* task, uint32_t timeout_ms, aw_task_result* out_result) {
    if (!out_result)
        return AW_INVALID_ARGUMENT;
    *out_result = {};
    if (!task)
        return AW_INVALID_ARGUMENT;
    return boundary([&]() -> aw_status {
        auto future = task->impl->result();
        if (timeout_ms != UINT32_MAX &&
            future.wait_for(std::chrono::milliseconds(timeout_ms)) != std::future_status::ready) {
            return AW_TIMEOUT;
        }
        *out_result = map_task_result(future.get());
        return AW_OK;
    });
}

aw_status aw_stop_requested(const aw_stop_token* stop, uint32_t* out_requested) {
    if (!out_requested)
        return AW_INVALID_ARGUMENT;
    *out_requested = 0;
    if (!stop)
        return AW_INVALID_ARGUMENT;
    *out_requested = stop->impl.stop_requested();
    return AW_OK;
}

aw_status aw_stop_callback_register(const aw_stop_token* stop, aw_stop_callback_fn callback,
                                    void* context, aw_stop_callback** out_callback) {
    if (!out_callback)
        return AW_INVALID_ARGUMENT;
    *out_callback = nullptr;
    if (!stop || !callback)
        return AW_INVALID_ARGUMENT;
    return boundary([&]() -> aw_status {
        *out_callback = new aw_stop_callback(stop->impl, callback, context);
        return AW_OK;
    });
}

void aw_stop_callback_destroy(aw_stop_callback* callback) {
    delete callback;
}

aw_status aw_memory_probe_create(aw_memory_probe** out_probe) {
    if (!out_probe)
        return AW_INVALID_ARGUMENT;
    *out_probe = nullptr;
    return boundary([&]() -> aw_status {
        auto probe = aw::make_system_memory_probe();
        if (!probe)
            return AW_UNSUPPORTED;
        *out_probe = new aw_memory_probe{std::move(probe)};
        return AW_OK;
    });
}

void aw_memory_probe_destroy(aw_memory_probe* probe) {
    delete probe;
}

aw_status aw_memory_probe_sample(const aw_memory_probe* probe, aw_memory_detail detail,
                                 aw_memory_observation* out_observation) {
    if (!out_observation)
        return AW_INVALID_ARGUMENT;
    *out_observation = {};
    if (!probe || (detail != AW_MEMORY_BASIC && detail != AW_MEMORY_DETAILED)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        *out_observation = to_c(probe->impl->sample(static_cast<aw::MemoryDetail>(detail)));
        return AW_OK;
    });
}

aw_status aw_manager_get_admission(const aw_manager* manager, aw_admission_snapshot* out_snapshot) {
    if (!out_snapshot)
        return AW_INVALID_ARGUMENT;
    *out_snapshot = {};
    if (!manager)
        return AW_INVALID_ARGUMENT;
    return boundary([&]() -> aw_status {
        *out_snapshot = to_c(manager->impl->admission());
        return AW_OK;
    });
}

aw_status aw_manager_update_admission(aw_manager* manager, uint64_t expected_revision,
                                      aw_optional_bytes headroom,
                                      aw_admission_snapshot* out_snapshot) {
    if (!out_snapshot)
        return AW_INVALID_ARGUMENT;
    *out_snapshot = {};
    if (!manager || !valid_optional(headroom))
        return AW_INVALID_ARGUMENT;
    return boundary([&]() -> aw_status {
        auto result = manager->impl->update_admission_limit(expected_revision, from_c(headroom));
        if (!result)
            return AW_BUSY;
        *out_snapshot = to_c(*result);
        return AW_OK;
    });
}

aw_status aw_manager_refresh_pressure(aw_manager* manager, const aw_memory_probe* probe,
                                      const aw_pressure_options* options,
                                      aw_pressure_result* out_result) {
    if (!out_result) {
        return AW_INVALID_ARGUMENT;
    }
    *out_result = {};
    if (!manager || !probe ||
        (options && (!options->max_sample_age_ms || options->trim_on_critical > 1))) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        aw::MemoryPressureOptions config;
        if (options) {
            config = aw::MemoryPressureOptions{
                .safety_reserve = options->safety_reserve,
                .low_headroom = options->low_headroom,
                .max_sample_age = std::chrono::milliseconds(options->max_sample_age_ms),
                .trim_on_critical = options->trim_on_critical != 0,
                .hysteresis = 0,
            };
        }
        auto result = aw::MemoryPressureController(config).refresh(*manager->impl, *probe->impl);
        *out_result = to_c(result);
        return AW_OK;
    });
}

aw_status aw_pressure_controller_create(const aw_pressure_controller_options* options,
                                        aw_pressure_controller** out_controller) {
    if (!out_controller) {
        return AW_INVALID_ARGUMENT;
    }
    *out_controller = nullptr;
    if (options && (!options->max_sample_age_ms || options->trim_on_critical > 1)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        aw::MemoryPressureOptions config;
        if (options) {
            config = aw::MemoryPressureOptions{
                .safety_reserve = options->safety_reserve,
                .low_headroom = options->low_headroom,
                .max_sample_age = std::chrono::milliseconds(options->max_sample_age_ms),
                .trim_on_critical = options->trim_on_critical != 0,
                .hysteresis = options->hysteresis,
            };
        }
        *out_controller = new aw_pressure_controller(config);
        return AW_OK;
    });
}

void aw_pressure_controller_destroy(aw_pressure_controller* controller) {
    delete controller;
}

aw_status aw_pressure_controller_last_pressure(const aw_pressure_controller* controller,
                                               aw_memory_pressure* out_pressure) {
    if (!out_pressure) {
        return AW_INVALID_ARGUMENT;
    }
    *out_pressure = AW_PRESSURE_UNKNOWN;
    if (!controller) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        *out_pressure = static_cast<aw_memory_pressure>(controller->impl.last_pressure());
        return AW_OK;
    });
}

aw_status aw_pressure_controller_refresh(aw_pressure_controller* controller, aw_manager* manager,
                                         const aw_memory_probe* probe,
                                         aw_pressure_result* out_result) {
    if (!out_result) {
        return AW_INVALID_ARGUMENT;
    }
    *out_result = {};
    if (!controller || !manager || !probe) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        auto result = controller->impl.refresh(*manager->impl, *probe->impl);
        *out_result = to_c(result);
        return AW_OK;
    });
}

aw_status aw_manager_raise_estimate(aw_manager* manager, const char* id,
                                    aw_memory_estimate minimum) {
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        switch (manager->impl->try_raise_memory_estimate(id, from_c(minimum))) {
            case aw::EstimateUpdateError::None:
                return AW_OK;
            case aw::EstimateUpdateError::UnknownResource:
                return AW_UNKNOWN_RESOURCE;
            case aw::EstimateUpdateError::Busy:
                return AW_BUSY;
            case aw::EstimateUpdateError::Overflow:
                return AW_ESTIMATE_REJECTED;
        }
        return AW_INTERNAL_ERROR;
    });
}

aw_status aw_manager_set_estimate(aw_manager* manager, const char* id,
                                  aw_memory_estimate estimate) {
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        switch (manager->impl->try_set_memory_estimate(id, from_c(estimate))) {
            case aw::EstimateUpdateError::None:
                return AW_OK;
            case aw::EstimateUpdateError::UnknownResource:
                return AW_UNKNOWN_RESOURCE;
            case aw::EstimateUpdateError::Busy:
                return AW_BUSY;
            case aw::EstimateUpdateError::Overflow:
                return AW_ESTIMATE_REJECTED;
        }
        return AW_INTERNAL_ERROR;
    });
}

aw_status aw_calibrate_memory(const aw_calibration_run* run, aw_memory_estimate floor,
                              const aw_calibration_options* options,
                              aw_calibration_result* out_result) {
    if (!out_result)
        return AW_INVALID_ARGUMENT;
    *out_result = {};
    if (!run || (run->loading_count && !run->loading) || (run->working_count && !run->working)) {
        return AW_INVALID_ARGUMENT;
    }
    if (run->loading_count > std::numeric_limits<size_t>::max() ||
        run->working_count > std::numeric_limits<size_t>::max()) {
        return AW_INVALID_ARGUMENT;
    }
    if (!valid_observation(run->baseline) || !valid_observation(run->resident)) {
        return AW_INVALID_ARGUMENT;
    }
    const auto loading_count = static_cast<size_t>(run->loading_count);
    const auto working_count = static_cast<size_t>(run->working_count);
    for (size_t i = 0; i < loading_count; ++i) {
        if (!valid_observation(run->loading[i])) {
            return AW_INVALID_ARGUMENT;
        }
    }
    for (size_t i = 0; i < working_count; ++i) {
        if (!valid_observation(run->working[i])) {
            return AW_INVALID_ARGUMENT;
        }
    }
    return boundary([&]() -> aw_status {
        aw::MemoryCalibrationOptions config;
        if (options) {
            if (options->metric != AW_CALIBRATION_PSS && options->metric != AW_CALIBRATION_RSS) {
                out_result->error = AW_CALIBRATION_INVALID_METRIC;
                return AW_OK;
            }
            config = {static_cast<aw::CalibrationMetric>(options->metric),
                      options->safety_margin_percent};
        }
        if (!loading_count || !working_count) {
            out_result->error = AW_CALIBRATION_MISSING_SAMPLES;
            return AW_OK;
        }
        // Core only uses monotonic timestamps for order/nonzero validation, not elapsed time.
        // Validate exact C timestamps first; normalize to a nonzero native tick without narrowing.
        int64_t previous = run->baseline.sampled_at_ns;
        auto convert = [&](const aw_memory_observation& sample) {
            const bool ordered = sample.sampled_at_ns > 0 && sample.sampled_at_ns >= previous;
            previous = sample.sampled_at_ns;
            auto converted = from_c(sample);
            if (!ordered)
                converted.sampled_at = {};
            return converted;
        };
        auto baseline = convert(run->baseline);
        std::vector<aw::MemoryObservation> loading;
        loading.reserve(loading_count);
        for (size_t i = 0; i < loading_count; ++i)
            loading.push_back(convert(run->loading[i]));
        auto resident = convert(run->resident);
        std::vector<aw::MemoryObservation> working;
        working.reserve(working_count);
        for (size_t i = 0; i < working_count; ++i)
            working.push_back(convert(run->working[i]));
        auto result =
            aw::calibrate_memory({baseline, loading, resident, working}, from_c(floor), config);
        out_result->error = static_cast<aw_calibration_error>(result.error);
        out_result->has_observed = result.observed.has_value();
        out_result->has_recommended = result.recommended.has_value();
        out_result->reserved = 0;
        if (result.observed)
            out_result->observed = to_c(*result.observed);
        if (result.recommended)
            out_result->recommended = to_c(*result.recommended);
        return AW_OK;
    });
}

}  // extern "C"

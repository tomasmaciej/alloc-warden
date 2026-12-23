#ifndef ALLOC_WARDEN_ALLOC_WARDEN_H
#define ALLOC_WARDEN_ALLOC_WARDEN_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32) || defined(__CYGWIN__)
#if defined(AW_SHARED_BUILD)
#define AW_API __declspec(dllexport)
#elif defined(AW_SHARED)
#define AW_API __declspec(dllimport)
#else
#define AW_API
#endif
#elif (defined(__GNUC__) || defined(__clang__)) && defined(AW_SHARED_BUILD)
#define AW_API __attribute__((visibility("default")))
#else
#define AW_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ABI v1. Published numeric constants and struct layouts must not change.
 * Future incompatible layouts require new types/functions or an ABI major bump. */
#define AW_ABI_VERSION 1u

AW_API uint32_t aw_abi_version(void);

typedef struct aw_manager aw_manager;
typedef struct aw_lease aw_lease;
typedef struct aw_shared_lease aw_shared_lease;
typedef struct aw_stop_token aw_stop_token;

/* Fixed-width types, not compiler-dependent C enum layouts. */
typedef int32_t aw_status;
enum {
    AW_OK = 0,
    AW_INVALID_ARGUMENT = 1,
    AW_UNKNOWN_RESOURCE = 2,
    AW_BUSY = 3,
    AW_BUDGET_EXCEEDED = 4,
    AW_LOAD_FAILED = 5,
    AW_MEMORY_PRESSURE = 6,
    AW_ALREADY_REGISTERED = 7,
    AW_OUT_OF_MEMORY = 8,
    AW_INTERNAL_ERROR = 9,
    AW_TIMEOUT = 10,
    AW_UNSUPPORTED = 11,
    AW_ESTIMATE_REJECTED = 12,
    /* Reserved for cooperative load/acquire cancellation and callback status reporting.
     * Direct aw_manager_acquire/acquire_shared pass a non-cancellable token; cooperative
     * load cancellation is triggered via TaskScheduler (AW_TASK_CANCELLED). */
    AW_CANCELLED = 13
};

typedef int32_t aw_eviction_policy;
enum { AW_EVICTION_MANUAL = 0, AW_EVICTION_LRU = 1 };

typedef int32_t aw_resource_state;
enum {
    AW_RESOURCE_UNLOADED = 0,
    AW_RESOURCE_READY = 1,
    AW_RESOURCE_IN_USE = 2,
    AW_RESOURCE_LOADING = 3,
    AW_RESOURCE_UNLOADING = 4
};

typedef struct aw_memory_estimate {
    uint64_t resident;
    uint64_t initialization_extra;
    uint64_t working_extra;
} aw_memory_estimate;

typedef struct aw_memory_snapshot {
    uint64_t budget;
    uint64_t reserved;
    uint64_t available;
} aw_memory_snapshot;

/* Load transfers one non-null native handle to AllocWarden, or returns NULL on
 * failure (the callback cleans up partial initialization). Destroy is called
 * exactly once for each successfully transferred handle. Callbacks must not
 * throw, unwind across C frames or re-enter the manager. Different resources
 * may run concurrently; destruction can run on any thread. */
typedef void* (*aw_resource_load_fn)(void* context);
typedef void (*aw_resource_destroy_fn)(void* context, void* resource);

typedef struct aw_resource_spec {
    const char* id;
    aw_memory_estimate memory;
    aw_resource_load_fn load;
    aw_resource_destroy_fn destroy;
    void* context;
} aw_resource_spec;

/* Cooperative cancellable load variant. The stop token is always non-NULL and
 * borrowed strictly for the dynamic extent of load. Any aw_stop_callback
 * registered on it must be destroyed before load returns. On cancellation,
 * clean up partial initialization and return NULL. */
typedef void* (*aw_resource_load_ex_fn)(void* context, const aw_stop_token* stop);

typedef struct aw_resource_spec_ex {
    const char* id;
    aw_memory_estimate memory;
    aw_resource_load_ex_fn load;
    aw_resource_destroy_fn destroy;
    void* context;
} aw_resource_spec_ex;

/* Handles are owned by the caller and must be destroyed exactly once. NULL
 * destruction is a no-op. Calls on a live manager are thread-safe; destroying
 * it requires all manager calls to have returned. Leases may outlive it and
 * move between threads, but concurrent use/destruction of a lease is forbidden.
 * Callers must provide valid pointers, NUL-terminated IDs and writable outputs.
 * Output storage must not overlap inputs or contain an unreleased owned handle.
 * Non-null outputs are cleared on failure. No C++ exception crosses this API. */
AW_API aw_status aw_manager_create(uint64_t budget, aw_eviction_policy policy,
                                   aw_manager** out_manager);
AW_API void aw_manager_destroy(aw_manager* manager);

/* The ID and descriptor are copied. The context is borrowed, not freed by
 * AllocWarden. Keep it and callback code valid until the manager AND every
 * outstanding lease and scheduler from it are destroyed. On registration failure no callback
 * is invoked. Registering an ID does not load it. */
AW_API aw_status aw_manager_register(aw_manager* manager, const aw_resource_spec* spec);
/* Registers a resource with a cooperative cancellable load callback receiving a
 * borrowed aw_stop_token. Follows the same lifetime and ownership rules as
 * aw_manager_register. Cooperative cancellation is driven by TaskScheduler tasks
 * (aw_task_cancel / aw_scheduler_request_stop); direct aw_manager_acquire and
 * aw_manager_acquire_shared pass a non-cancellable token. */
AW_API aw_status aw_manager_register_ex(aw_manager* manager, const aw_resource_spec_ex* spec);
/* Removes an unloaded resource from the manager catalog. Returns AW_UNKNOWN_RESOURCE
 * or AW_BUSY if the resource is loaded (Ready/InUse) or transitioning (Loading/Unloading).
 * Once AW_OK is returned, the registration's callbacks and context are no longer retained
 * and the same ID may be registered again. */
AW_API aw_status aw_manager_unregister(aw_manager* manager, const char* id);
AW_API aw_status aw_manager_acquire(aw_manager* manager, const char* id, aw_lease** out_lease);
/* Acquires a shared read-only lease. Multiple concurrent callers may hold shared leases
 * for the same loaded resource; returns AW_BUSY if exclusively leased or transitioning. */
AW_API aw_status aw_manager_acquire_shared(aw_manager* manager, const char* id,
                                           aw_shared_lease** out_lease);
AW_API aw_status aw_manager_unload(aw_manager* manager, const char* id);
/* Pins or unpins a resource (pinned must be 0 or 1). Pinned resources are skipped by
 * automatic LRU eviction and aw_manager_trim_idle(). */
AW_API aw_status aw_manager_set_pinned(aw_manager* manager, const char* id, uint32_t pinned);
AW_API aw_status aw_manager_is_pinned(const aw_manager* manager, const char* id,
                                      uint32_t* out_pinned);
/* Sets or queries LRU eviction retention weight (default 1). Lower weights are evicted first;
 * ties fall back to least-recently-used order. */
AW_API aw_status aw_manager_set_eviction_weight(aw_manager* manager, const char* id,
                                                uint32_t weight);
AW_API aw_status aw_manager_get_eviction_weight(const aw_manager* manager, const char* id,
                                                uint32_t* out_weight);
AW_API aw_status aw_manager_trim_idle(aw_manager* manager, uint64_t* out_count);
AW_API aw_status aw_manager_get_state(const aw_manager* manager, const char* id,
                                      aw_resource_state* out_state);
AW_API aw_status aw_manager_get_memory(const aw_manager* manager, aw_memory_snapshot* out_memory);
AW_API aw_status aw_manager_set_budget(aw_manager* manager, uint64_t budget);
AW_API aw_status aw_manager_get_estimate(const aw_manager* manager, const char* id,
                                         aw_memory_estimate* out_estimate);

/* Lifetime resource manager counters captured consistently under the manager lock.
 * Invariant: acquire_misses == loads_succeeded + loads_failed (cancelled cold loads that
 * return NULL are counted in loads_failed to preserve this invariant). */
typedef struct aw_manager_stats {
    uint64_t acquire_hits;
    uint64_t acquire_misses;
    uint64_t loads_succeeded;
    uint64_t loads_failed;
    uint64_t evictions_lru;
    uint64_t evictions_manual;
    uint64_t evictions_trim;
    uint64_t rejections_busy;
    uint64_t rejections_budget;
    uint64_t rejections_pressure;
    uint64_t rejections_unknown;
} aw_manager_stats;
AW_API aw_status aw_manager_get_stats(const aw_manager* manager, aw_manager_stats* out_stats);

/* The native handle is borrowed, valid only until the lease is destroyed.
 * Do not free it or use it after releasing the lease. */
AW_API aw_status aw_lease_get(const aw_lease* lease, void** out_resource);
AW_API void aw_lease_destroy(aw_lease* lease);
/* Borrowed read-only handle valid until aw_shared_lease_destroy. Multiple shared leases
 * may exist concurrently for the same resource and may outlive the manager. */
AW_API aw_status aw_shared_lease_get(const aw_shared_lease* lease, const void** out_resource);
AW_API void aw_shared_lease_destroy(aw_shared_lease* lease);

/* Scheduler retains the manager, even after its original handle is destroyed.
 * Destruction stops admission, cancels pending work and joins active callbacks.
 * Do not destroy a scheduler from its callbacks or wait for tasks on its own
 * workers. Destruction must not race with calls on the same handle. */
typedef struct aw_scheduler aw_scheduler;
typedef struct aw_task aw_task;
typedef struct aw_stop_callback aw_stop_callback;
typedef int32_t aw_task_priority;
enum { AW_PRIORITY_LOW = 0, AW_PRIORITY_NORMAL = 1, AW_PRIORITY_HIGH = 2 };
typedef int32_t aw_task_status;
enum {
    AW_TASK_COMPLETED = 0,
    AW_TASK_CANCELLED = 1,
    AW_TASK_RESOURCE_UNAVAILABLE = 2,
    AW_TASK_FAILED = 3,
    AW_TASK_QUEUE_FULL = 4,
    AW_TASK_STOPPED = 5
};
typedef struct aw_scheduler_options {
    uint32_t max_concurrent_tasks;
    uint32_t max_pending_tasks;
} aw_scheduler_options;
typedef struct aw_scheduler_options_ex {
    uint32_t max_concurrent_tasks;
    uint32_t max_pending_tasks;
    /* Priority aging interval in milliseconds (0 disables aging). */
    uint64_t aging_interval_ms;
} aw_scheduler_options_ex;
typedef struct aw_task_result {
    aw_task_status status;
    aw_status acquire_status;
    aw_status callback_status;
} aw_task_result;

/* Callback is synchronous and may run before submit returns. A nonzero return
 * produces AW_TASK_FAILED (unless cancelled). Resource and stop token are
 * borrowed only during this callback. Callbacks must not throw or unwind across C frames.
 * Context is borrowed until terminal result or scheduler destruction (or context_destroy),
 * even if the task handle is destroyed earlier. */
typedef aw_status (*aw_task_fn)(void* context, void* resource, const aw_stop_token* stop);
/* Multi-resource task callback. `resources` points to a borrowed array of
 * `resource_count` non-NULL native handles in the exact order of `ids` passed
 * to aw_scheduler_submit_multi_ex. The array, handles, and `stop` are valid
 * strictly during this callback. */
typedef aw_status (*aw_multi_task_fn)(void* context, void* const* resources, size_t resource_count,
                                      const aw_stop_token* stop);
typedef void (*aw_task_complete_fn)(void* context, const aw_task_result* result);
typedef void (*aw_context_destroy_fn)(void* context);
typedef void (*aw_stop_callback_fn)(void* context);

AW_API aw_status aw_scheduler_create(aw_manager* manager, const aw_scheduler_options* options,
                                     aw_scheduler** out_scheduler);
/* Creates a scheduler with extended options (including anti-starvation priority aging).
 * NULL options selects core defaults. */
AW_API aw_status aw_scheduler_create_ex(aw_manager* manager, const aw_scheduler_options_ex* options,
                                        aw_scheduler** out_scheduler);
AW_API void aw_scheduler_destroy(aw_scheduler* scheduler);
AW_API aw_status aw_scheduler_request_stop(aw_scheduler* scheduler);
/* Lifetime scheduler counters and live queue gauges captured atomically. */
typedef struct aw_scheduler_stats {
    uint64_t submitted;
    uint64_t dispatched;
    uint64_t completed;
    uint64_t cancelled;
    uint64_t failed;
    uint64_t resource_unavailable;
    uint64_t queue_full;
    uint64_t stopped;
    uint64_t pending_current;
    uint64_t running_current;
    uint64_t pending_peak;
    uint64_t total_queue_wait_ns;
    uint64_t max_queue_wait_ns;
} aw_scheduler_stats;
AW_API aw_status aw_scheduler_get_stats(const aw_scheduler* scheduler,
                                        aw_scheduler_stats* out_stats);
/* QueueFull/Stopped are terminal task results, not submission API errors. */
AW_API aw_status aw_scheduler_submit(aw_scheduler* scheduler, const char* id,
                                     aw_task_priority priority, aw_task_fn callback, void* context,
                                     aw_task** out_task);
/* Extended submission with optional terminal completion notification and context destructor.
 * On submission failure (non-AW_OK return), neither callback, on_complete nor context_destroy
 * is invoked. Once AW_OK is returned, on_complete (if non-NULL) is invoked exactly once when
 * the task reaches a terminal state (including QueueFull, Stopped, Cancelled, ResourceUnavailable,
 * Failed or Completed), followed by context_destroy (if non-NULL) exactly once. Neither callback
 * may throw, unwind across C frames, wait on this task or destroy the scheduler. */
AW_API aw_status aw_scheduler_submit_ex(aw_scheduler* scheduler, const char* id,
                                        aw_task_priority priority, aw_task_fn callback,
                                        aw_task_complete_fn on_complete,
                                        aw_context_destroy_fn context_destroy, void* context,
                                        aw_task** out_task);
/* Multi-resource submission with deterministic sorted acquisition (deadlock-free).
 * Rejects NULL/empty arrays, NULL/empty IDs, or duplicate IDs with AW_INVALID_ARGUMENT.
 * Shares the exact on_complete and context_destroy semantics of aw_scheduler_submit_ex. */
AW_API aw_status aw_scheduler_submit_multi_ex(aw_scheduler* scheduler, const char* const* ids,
                                              size_t id_count, aw_task_priority priority,
                                              aw_multi_task_fn callback,
                                              aw_task_complete_fn on_complete,
                                              aw_context_destroy_fn context_destroy, void* context,
                                              aw_task** out_task);
/* Task handles can outlive the scheduler. Destroying a task handle does not cancel it.
 * Wait/cancel on a live task may run concurrently; destruction must not race. */
AW_API void aw_task_destroy(aw_task* task);
AW_API aw_status aw_task_cancel(const aw_task* task, uint32_t* out_accepted);
/* Timeout 0 polls; UINT32_MAX waits indefinitely. Timeout clears output. */
AW_API aw_status aw_task_wait(const aw_task* task, uint32_t timeout_ms, aw_task_result* out_result);
AW_API aw_status aw_stop_requested(const aw_stop_token* stop, uint32_t* out_requested);
/* Registers a cooperative stop callback on a borrowed stop token. If stop was already requested,
 * callback may run synchronously before this function returns. Destroy the handle before context
 * becomes invalid; destruction waits for any in-progress callback invocation to return. */
AW_API aw_status aw_stop_callback_register(const aw_stop_token* stop, aw_stop_callback_fn callback,
                                           void* context, aw_stop_callback** out_callback);
AW_API void aw_stop_callback_destroy(aw_stop_callback* callback);

/* Best-effort system measurements. A missing value is not a zero measurement.
 * All sizes are bytes; present flags must be 0 or 1 and reserved fields must be 0 on input.
 * Probe destruction must not race
 * with sampling or pressure refresh. Calls on a live system probe may run concurrently. */
typedef struct aw_memory_probe aw_memory_probe;
typedef int32_t aw_memory_detail;
enum { AW_MEMORY_BASIC = 0, AW_MEMORY_DETAILED = 1 };
typedef int32_t aw_resident_source;
enum {
    AW_RESIDENT_UNAVAILABLE = 0,
    AW_RESIDENT_PROCESS_STATUS = 1,
    AW_RESIDENT_SMAPS_ROLLUP = 2,
    AW_RESIDENT_MACH_TASK_INFO = 3,
    AW_RESIDENT_WINDOWS_PROCESS_MEMORY = 4
};
typedef struct aw_optional_bytes {
    uint64_t value;
    uint32_t present;
    uint32_t reserved;
} aw_optional_bytes;
typedef struct aw_memory_observation {
    aw_optional_bytes resident;
    aw_optional_bytes proportional;
    aw_optional_bytes peak_resident;
    aw_optional_bytes swap;
    aw_optional_bytes total;
    aw_optional_bytes available;
    aw_resident_source resident_source;
    aw_memory_detail detail;
    /* Monotonic nanoseconds, unspecified epoch; non-positive values are invalid for
     * calibration. */
    int64_t sampled_at_ns;
} aw_memory_observation;
AW_API aw_status aw_memory_probe_create(aw_memory_probe** out_probe);
AW_API void aw_memory_probe_destroy(aw_memory_probe* probe);
AW_API aw_status aw_memory_probe_sample(const aw_memory_probe* probe, aw_memory_detail detail,
                                        aw_memory_observation* out_observation);

typedef struct aw_admission_snapshot {
    aw_optional_bytes remaining;
    uint64_t revision;
} aw_admission_snapshot;
typedef int32_t aw_memory_pressure;
enum {
    AW_PRESSURE_UNKNOWN = 0,
    AW_PRESSURE_NORMAL = 1,
    AW_PRESSURE_LOW = 2,
    AW_PRESSURE_CRITICAL = 3
};
typedef struct aw_pressure_options {
    uint64_t safety_reserve;
    uint64_t low_headroom;
    uint32_t max_sample_age_ms;
    uint32_t trim_on_critical;
} aw_pressure_options;
typedef struct aw_pressure_result {
    aw_memory_observation observation;
    aw_memory_pressure pressure;
    uint32_t applied;
    uint64_t observed_headroom;
    aw_admission_snapshot admission;
    uint64_t evicted;
} aw_pressure_result;
AW_API aw_status aw_manager_get_admission(const aw_manager* manager,
                                          aw_admission_snapshot* out_snapshot);
/* Revision mismatch returns AW_BUSY. A missing headroom explicitly disables the gate. */
AW_API aw_status aw_manager_update_admission(aw_manager* manager, uint64_t expected_revision,
                                             aw_optional_bytes headroom,
                                             aw_admission_snapshot* out_snapshot);
/* Explicit polling; NULL options selects core defaults. An unapplied result is not an API error.
 * The applied admission snapshot precedes any critical-pressure trim; query again for current
 * state. */
AW_API aw_status aw_manager_refresh_pressure(aw_manager* manager, const aw_memory_probe* probe,
                                             const aw_pressure_options* options,
                                             aw_pressure_result* out_result);
/* Stateful pressure controller supporting hysteresis across refreshes. NULL options
 * selects core defaults. Use one controller per manager and do not reuse a controller
 * with a different manager instance (hysteresis state tracks that manager's monotonic
 * admission revision). Serialized polling provides deterministic hysteresis transitions;
 * calls to refresh and last_pressure on a live controller are thread-safe (stale
 * concurrent refreshes cannot roll back newer hysteresis state). Controller destruction
 * must not race with refresh or last_pressure calls. */
typedef struct aw_pressure_controller aw_pressure_controller;
typedef struct aw_pressure_controller_options {
    uint64_t safety_reserve;
    uint64_t low_headroom;
    uint64_t hysteresis;
    uint32_t max_sample_age_ms;
    uint32_t trim_on_critical;
} aw_pressure_controller_options;
AW_API aw_status aw_pressure_controller_create(const aw_pressure_controller_options* options,
                                               aw_pressure_controller** out_controller);
AW_API void aw_pressure_controller_destroy(aw_pressure_controller* controller);
AW_API aw_status aw_pressure_controller_last_pressure(const aw_pressure_controller* controller,
                                                      aw_memory_pressure* out_pressure);
AW_API aw_status aw_pressure_controller_refresh(aw_pressure_controller* controller,
                                                aw_manager* manager, const aw_memory_probe* probe,
                                                aw_pressure_result* out_result);
/* Returns AW_BUSY for active/loaded resources and AW_ESTIMATE_REJECTED on overflow,
 * without changing existing estimates. */
AW_API aw_status aw_manager_raise_estimate(aw_manager* manager, const char* id,
                                           aw_memory_estimate minimum);
/* Replaces the estimate (may raise or lower) for an unloaded resource. Returns AW_BUSY
 * for loaded/transitioning resources and AW_ESTIMATE_REJECTED on overflow, without
 * changing existing estimates. */
AW_API aw_status aw_manager_set_estimate(aw_manager* manager, const char* id,
                                         aw_memory_estimate estimate);

typedef int32_t aw_calibration_metric;
enum { AW_CALIBRATION_PSS = 0, AW_CALIBRATION_RSS = 1 };
typedef int32_t aw_calibration_error;
enum {
    AW_CALIBRATION_OK = 0,
    AW_CALIBRATION_MISSING_SAMPLES = 1,
    AW_CALIBRATION_MISSING_METRIC = 2,
    AW_CALIBRATION_INCONSISTENT_SOURCE = 3,
    AW_CALIBRATION_INVALID_CHRONOLOGY = 4,
    AW_CALIBRATION_OVERFLOW = 5,
    AW_CALIBRATION_INVALID_METRIC = 6
};
typedef struct aw_calibration_options {
    aw_calibration_metric metric;
    uint32_t safety_margin_percent;
} aw_calibration_options;
typedef struct aw_calibration_run {
    aw_memory_observation baseline;
    const aw_memory_observation* loading;
    uint64_t loading_count;
    aw_memory_observation resident;
    const aw_memory_observation* working;
    uint64_t working_count;
} aw_calibration_run;
typedef struct aw_calibration_result {
    aw_calibration_error error;
    uint32_t has_observed;
    uint32_t has_recommended;
    uint32_t reserved;
    aw_memory_estimate observed;
    aw_memory_estimate recommended;
} aw_calibration_result;
/* Arrays are borrowed only during this call. NULL options selects core defaults.
 * A valid call returns AW_OK even for a rejected calibration; inspect error. */
AW_API aw_status aw_calibrate_memory(const aw_calibration_run* run, aw_memory_estimate floor,
                                     const aw_calibration_options* options,
                                     aw_calibration_result* out_result);

#ifdef __cplusplus
}
#endif

#endif /* ALLOC_WARDEN_ALLOC_WARDEN_H */

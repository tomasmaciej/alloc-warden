#ifndef ALLOC_WARDEN_ALLOC_WARDEN_H
#define ALLOC_WARDEN_ALLOC_WARDEN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ABI v1. Published numeric constants and struct layouts must not change.
 * Future incompatible layouts require new types/functions or an ABI major bump. */
#define AW_ABI_VERSION 1u

uint32_t aw_abi_version(void);

typedef struct aw_manager aw_manager;
typedef struct aw_lease aw_lease;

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
    AW_INTERNAL_ERROR = 9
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

/* Handles are owned by the caller and must be destroyed exactly once. NULL
 * destruction is a no-op. Calls on a live manager are thread-safe; destroying
 * it requires all manager calls to have returned. Leases may outlive it and
 * move between threads, but concurrent use/destruction of a lease is forbidden.
 * Callers must provide valid pointers, NUL-terminated IDs and writable outputs.
 * Output storage must not overlap inputs or contain an unreleased owned handle.
 * Non-null outputs are cleared on failure. No C++ exception crosses this API. */
aw_status aw_manager_create(uint64_t budget, aw_eviction_policy policy, aw_manager** out_manager);
void aw_manager_destroy(aw_manager* manager);

/* The ID and descriptor are copied. The context is borrowed, not freed by
 * AllocWarden. Keep it and callback code valid until the manager AND every
 * outstanding lease from it are destroyed. On registration failure no callback
 * is invoked. Registering an ID does not load it. */
aw_status aw_manager_register(aw_manager* manager, const aw_resource_spec* spec);
aw_status aw_manager_acquire(aw_manager* manager, const char* id, aw_lease** out_lease);
aw_status aw_manager_unload(aw_manager* manager, const char* id);
aw_status aw_manager_trim_idle(aw_manager* manager, uint64_t* out_count);
aw_status aw_manager_get_state(const aw_manager* manager, const char* id,
                               aw_resource_state* out_state);
aw_status aw_manager_get_memory(const aw_manager* manager, aw_memory_snapshot* out_memory);
aw_status aw_manager_set_budget(aw_manager* manager, uint64_t budget);
aw_status aw_manager_get_estimate(const aw_manager* manager, const char* id,
                                  aw_memory_estimate* out_estimate);

/* The native handle is borrowed, valid only until the lease is destroyed.
 * Do not free it or use it after releasing the lease. */
aw_status aw_lease_get(const aw_lease* lease, void** out_resource);
void aw_lease_destroy(aw_lease* lease);

#ifdef __cplusplus
}
#endif

#endif /* ALLOC_WARDEN_ALLOC_WARDEN_H */

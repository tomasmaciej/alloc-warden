#include <stddef.h>
#include <stdint.h>

#include "alloc_warden/alloc_warden.h"

static void* sample_load(void* context) {
    return context;
}

static void* sample_load_ex(void* context, const aw_stop_token* stop) {
    uint32_t requested = 1;
    if (stop == NULL || aw_stop_requested(stop, &requested) != AW_OK || requested != 0) {
        return NULL;
    }
    return context;
}

static void sample_destroy(void* context, void* resource) {
    (void)context;
    (void)resource;
}

static aw_status sample_multi_task(void* context, void* const* resources, size_t count,
                                   const aw_stop_token* stop) {
    int* expected = context;
    uint32_t requested = 1;
    if (resources == NULL || count != 2 || resources[0] != &expected[0] ||
        resources[1] != &expected[1] || aw_stop_requested(stop, &requested) != AW_OK ||
        requested != 0) {
        return AW_INTERNAL_ERROR;
    }
    return AW_OK;
}

int main(void) {
    if (aw_abi_version() != AW_ABI_VERSION) {
        return 1;
    }
    aw_manager* manager = NULL;
    if (aw_manager_create(1024, AW_EVICTION_LRU, &manager) != AW_OK || manager == NULL) {
        return 2;
    }
    int tokens[2] = {42, 84};
    aw_resource_spec spec = {"sample", {128, 32, 16}, sample_load, sample_destroy, &tokens[0]};
    if (aw_manager_register(manager, &spec) != AW_OK) {
        aw_manager_destroy(manager);
        return 3;
    }
    aw_resource_spec_ex spec_ex = {
        "cancellable", {128, 32, 16}, sample_load_ex, sample_destroy, &tokens[1]};
    if (aw_manager_register_ex(manager, &spec_ex) != AW_OK) {
        aw_manager_destroy(manager);
        return 4;
    }
    aw_lease* lease = NULL;
    if (aw_manager_acquire(manager, "sample", &lease) != AW_OK || lease == NULL) {
        aw_manager_destroy(manager);
        return 5;
    }
    void* resource = NULL;
    if (aw_lease_get(lease, &resource) != AW_OK || resource != &tokens[0]) {
        aw_lease_destroy(lease);
        aw_manager_destroy(manager);
        return 6;
    }
    aw_lease_destroy(lease);

    aw_shared_lease* shared = NULL;
    const void* shared_res = NULL;
    if (aw_manager_acquire_shared(manager, "cancellable", &shared) != AW_OK || shared == NULL ||
        aw_shared_lease_get(shared, &shared_res) != AW_OK || shared_res != &tokens[1]) {
        aw_shared_lease_destroy(shared);
        aw_manager_destroy(manager);
        return 7;
    }
    aw_shared_lease_destroy(shared);

    uint32_t pinned = 0;
    uint32_t weight = 0;
    if (aw_manager_set_pinned(manager, "sample", 1) != AW_OK ||
        aw_manager_is_pinned(manager, "sample", &pinned) != AW_OK || pinned != 1 ||
        aw_manager_set_eviction_weight(manager, "sample", 5) != AW_OK ||
        aw_manager_get_eviction_weight(manager, "sample", &weight) != AW_OK || weight != 5) {
        aw_manager_destroy(manager);
        return 8;
    }

    aw_scheduler* scheduler = NULL;
    aw_scheduler_options_ex opts = {2, 16, 25};
    if (aw_scheduler_create_ex(manager, &opts, &scheduler) != AW_OK || scheduler == NULL) {
        aw_manager_destroy(manager);
        return 9;
    }
    const char* ids[] = {"sample", "cancellable"};
    aw_task* task = NULL;
    aw_task_result result = {0};
    if (aw_scheduler_submit_multi_ex(scheduler, ids, 2, AW_PRIORITY_HIGH, sample_multi_task, NULL,
                                     NULL, tokens, &task) != AW_OK ||
        aw_task_wait(task, 5000, &result) != AW_OK || result.status != AW_TASK_COMPLETED) {
        aw_task_destroy(task);
        aw_scheduler_destroy(scheduler);
        aw_manager_destroy(manager);
        return 10;
    }
    aw_task_destroy(task);
    aw_scheduler_destroy(scheduler);
    aw_manager_destroy(manager);
    return 0;
}

#include <stddef.h>

#include "alloc_warden/alloc_warden.h"

static void* sample_load(void* context) {
    return context;
}

static void sample_destroy(void* context, void* resource) {
    (void)context;
    (void)resource;
}

int main(void) {
    if (aw_abi_version() != AW_ABI_VERSION) {
        return 1;
    }
    aw_manager* manager = NULL;
    if (aw_manager_create(1024, AW_EVICTION_LRU, &manager) != AW_OK || manager == NULL) {
        return 2;
    }
    int token = 42;
    aw_resource_spec spec = {"sample", {128, 32, 16}, sample_load, sample_destroy, &token};
    if (aw_manager_register(manager, &spec) != AW_OK) {
        aw_manager_destroy(manager);
        return 3;
    }
    aw_lease* lease = NULL;
    if (aw_manager_acquire(manager, "sample", &lease) != AW_OK || lease == NULL) {
        aw_manager_destroy(manager);
        return 4;
    }
    void* resource = NULL;
    if (aw_lease_get(lease, &resource) != AW_OK || resource != &token) {
        aw_lease_destroy(lease);
        aw_manager_destroy(manager);
        return 5;
    }
    aw_lease_destroy(lease);
    aw_manager_destroy(manager);
    return 0;
}

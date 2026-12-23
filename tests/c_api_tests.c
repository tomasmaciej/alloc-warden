#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alloc_warden/alloc_warden.h"

#define CHECK(expr)                                                    \
    do {                                                               \
        if (!(expr)) {                                                 \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
            exit(1);                                                   \
        }                                                              \
    } while (0)

_Static_assert(sizeof(aw_status) == 4, "status ABI");
_Static_assert(sizeof(aw_resource_state) == 4, "state ABI");
_Static_assert(sizeof(aw_eviction_policy) == 4, "policy ABI");
_Static_assert(sizeof(aw_memory_estimate) == 24, "estimate ABI");
_Static_assert(sizeof(aw_memory_snapshot) == 24, "snapshot ABI");
_Static_assert(sizeof(aw_resource_spec_ex) == sizeof(aw_resource_spec), "spec_ex ABI");

typedef struct fixture {
    unsigned loads;
    unsigned destroys;
    int fail;
} fixture;

static void* load_resource(void* context) {
    fixture* f = context;
    ++f->loads;
    if (f->fail)
        return NULL;
    unsigned* native = malloc(sizeof(*native));
    CHECK(native != NULL);
    *native = 42;
    return native;
}

static void destroy_resource(void* context, void* resource) {
    fixture* f = context;
    CHECK(resource != NULL && *(unsigned*)resource == 42);
    ++f->destroys;
    free(resource);
}

static aw_manager* manager_create(uint64_t budget, aw_eviction_policy policy) {
    aw_manager* manager = NULL;
    CHECK(aw_manager_create(budget, policy, &manager) == AW_OK);
    CHECK(manager != NULL);
    return manager;
}

static aw_resource_spec spec_create(const char* id, fixture* f) {
    const aw_resource_spec spec = {id, {40, 20, 10}, load_resource, destroy_resource, f};
    return spec;
}

static void register_resource(aw_manager* manager, const char* id, fixture* f) {
    const aw_resource_spec spec = spec_create(id, f);
    CHECK(aw_manager_register(manager, &spec) == AW_OK);
}

static aw_lease* acquire(aw_manager* manager, const char* id) {
    aw_lease* lease = NULL;
    CHECK(aw_manager_acquire(manager, id, &lease) == AW_OK);
    CHECK(lease != NULL);
    return lease;
}

static void check_memory(const aw_manager* manager, uint64_t budget, uint64_t reserved) {
    aw_memory_snapshot memory;
    CHECK(aw_manager_get_memory(manager, &memory) == AW_OK);
    CHECK(memory.budget == budget && memory.reserved == reserved);
    CHECK(memory.available == budget - reserved);
}

static void check_state(const aw_manager* manager, const char* id, aw_resource_state expected) {
    aw_resource_state state = -1;
    CHECK(aw_manager_get_state(manager, id, &state) == AW_OK);
    CHECK(state == expected);
}

static void test_version(void) {
    CHECK(aw_abi_version() == AW_ABI_VERSION && AW_ABI_VERSION == 1);
    CHECK(AW_OK == 0 && AW_MEMORY_PRESSURE == 6 && AW_INTERNAL_ERROR == 9 && AW_CANCELLED == 13);
    CHECK(AW_RESOURCE_UNLOADED == 0 && AW_RESOURCE_UNLOADING == 4);
}

static void test_invalid(void) {
    aw_manager* manager = NULL;
    CHECK(aw_manager_create(10, AW_EVICTION_MANUAL, NULL) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_create(10, -1, &manager) == AW_INVALID_ARGUMENT && manager == NULL);
    manager = manager_create(100, AW_EVICTION_MANUAL);
    fixture f = {0};
    aw_resource_spec spec = spec_create("x", &f);
    CHECK(aw_manager_register(NULL, &spec) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_register(manager, NULL) == AW_INVALID_ARGUMENT);
    spec.id = NULL;
    CHECK(aw_manager_register(manager, &spec) == AW_INVALID_ARGUMENT);
    spec.id = "";
    CHECK(aw_manager_register(manager, &spec) == AW_INVALID_ARGUMENT);
    spec = spec_create("x", &f);
    spec.load = NULL;
    CHECK(aw_manager_register(manager, &spec) == AW_INVALID_ARGUMENT);
    spec = spec_create("x", &f);
    spec.destroy = NULL;
    CHECK(aw_manager_register(manager, &spec) == AW_INVALID_ARGUMENT);
    spec = spec_create("x", &f);
    spec.memory.resident = UINT64_MAX;
    CHECK(aw_manager_register(manager, &spec) == AW_INVALID_ARGUMENT);
    register_resource(manager, "x", &f);
    spec = spec_create("x", &f);
    CHECK(aw_manager_register(manager, &spec) == AW_ALREADY_REGISTERED);
    aw_lease* lease = NULL;
    CHECK(aw_manager_acquire(manager, "missing", &lease) == AW_UNKNOWN_RESOURCE && !lease);
    CHECK(aw_manager_acquire(manager, NULL, &lease) == AW_INVALID_ARGUMENT && !lease);
    CHECK(aw_manager_acquire(manager, "x", NULL) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_unload(manager, "missing") == AW_UNKNOWN_RESOURCE);
    CHECK(aw_manager_unload(NULL, "x") == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_unregister(manager, "missing") == AW_UNKNOWN_RESOURCE);
    CHECK(aw_manager_unregister(NULL, "x") == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_unregister(manager, NULL) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_unregister(manager, "") == AW_INVALID_ARGUMENT);
    aw_resource_state state = -1;
    CHECK(aw_manager_get_state(manager, "missing", &state) == AW_UNKNOWN_RESOURCE && state == 0);
    CHECK(aw_manager_get_state(manager, "x", NULL) == AW_INVALID_ARGUMENT);
    aw_memory_estimate estimate = {1, 2, 3};
    CHECK(aw_manager_get_estimate(manager, "missing", &estimate) == AW_UNKNOWN_RESOURCE);
    CHECK(!estimate.resident && !estimate.initialization_extra && !estimate.working_extra);
    CHECK(aw_manager_get_estimate(manager, "x", NULL) == AW_INVALID_ARGUMENT);
    aw_memory_snapshot memory = {1, 2, 3};
    CHECK(aw_manager_get_memory(NULL, &memory) == AW_INVALID_ARGUMENT);
    CHECK(!memory.budget && !memory.reserved && !memory.available);
    CHECK(aw_manager_get_memory(manager, NULL) == AW_INVALID_ARGUMENT);
    uint64_t count = 99;
    CHECK(aw_manager_trim_idle(NULL, &count) == AW_INVALID_ARGUMENT && count == 0);
    CHECK(aw_manager_trim_idle(manager, NULL) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_set_budget(NULL, 0) == AW_INVALID_ARGUMENT);
    void* native = &f;
    CHECK(aw_lease_get(NULL, &native) == AW_INVALID_ARGUMENT && native == NULL);
    CHECK(aw_lease_get(NULL, NULL) == AW_INVALID_ARGUMENT);
    aw_lease_destroy(NULL);
    aw_manager_destroy(NULL);
    aw_manager_destroy(manager);
    CHECK(f.loads == 0 && f.destroys == 0);
}

static void test_lifecycle(void) {
    fixture f = {0};
    aw_manager* manager = manager_create(100, AW_EVICTION_MANUAL);
    register_resource(manager, "model", &f);
    check_state(manager, "model", AW_RESOURCE_UNLOADED);
    aw_memory_estimate estimate;
    CHECK(aw_manager_get_estimate(manager, "model", &estimate) == AW_OK);
    CHECK(estimate.resident == 40 && estimate.initialization_extra == 20 &&
          estimate.working_extra == 10);
    aw_lease* lease = acquire(manager, "model");
    check_state(manager, "model", AW_RESOURCE_IN_USE);
    check_memory(manager, 100, 50);
    aw_lease* other = NULL;
    CHECK(aw_manager_acquire(manager, "model", &other) == AW_BUSY && !other);
    CHECK(aw_manager_unload(manager, "model") == AW_BUSY);
    void* native = NULL;
    CHECK(aw_lease_get(lease, &native) == AW_OK && *(unsigned*)native == 42);
    aw_lease_destroy(lease);
    check_state(manager, "model", AW_RESOURCE_READY);
    check_memory(manager, 100, 40);
    lease = acquire(manager, "model");
    void* same = NULL;
    CHECK(aw_lease_get(lease, &same) == AW_OK && same == native);
    aw_lease_destroy(lease);
    CHECK(f.loads == 1 && f.destroys == 0);
    CHECK(aw_manager_unload(manager, "model") == AW_OK);
    CHECK(aw_manager_unload(manager, "model") == AW_OK);
    check_state(manager, "model", AW_RESOURCE_UNLOADED);
    check_memory(manager, 100, 0);
    aw_manager_destroy(manager);
    CHECK(f.loads == 1 && f.destroys == 1);
}

static void test_budget(void) {
    fixture f = {0};
    aw_manager* manager = manager_create(59, AW_EVICTION_MANUAL);
    register_resource(manager, "model", &f);
    aw_lease* lease = NULL;
    CHECK(aw_manager_acquire(manager, "model", &lease) == AW_BUDGET_EXCEEDED && !lease);
    CHECK(f.loads == 0);
    CHECK(aw_manager_set_budget(manager, 60) == AW_OK);
    lease = acquire(manager, "model");
    CHECK(aw_manager_set_budget(manager, 49) == AW_BUDGET_EXCEEDED);
    check_memory(manager, 60, 50);
    CHECK(aw_manager_set_budget(manager, 50) == AW_OK);
    aw_lease_destroy(lease);
    aw_manager_destroy(manager);
    CHECK(f.loads == 1 && f.destroys == 1);
}

static void test_lru(void) {
    fixture a = {0}, b = {0};
    aw_manager* manager = manager_create(60, AW_EVICTION_LRU);
    register_resource(manager, "a", &a);
    register_resource(manager, "b", &b);
    aw_lease_destroy(acquire(manager, "a"));
    aw_lease* lease = acquire(manager, "b");
    CHECK(a.destroys == 1 && b.loads == 1);
    check_state(manager, "a", AW_RESOURCE_UNLOADED);
    check_memory(manager, 60, 50);
    aw_lease* blocked = NULL;
    CHECK(aw_manager_acquire(manager, "a", &blocked) == AW_BUDGET_EXCEEDED && !blocked);
    aw_lease_destroy(lease);
    aw_manager_destroy(manager);
    CHECK(b.destroys == 1);
}

static void test_load_failure(void) {
    fixture f = {0, 0, 1};
    aw_manager* manager = manager_create(60, AW_EVICTION_MANUAL);
    register_resource(manager, "model", &f);
    aw_lease* lease = NULL;
    CHECK(aw_manager_acquire(manager, "model", &lease) == AW_LOAD_FAILED && !lease);
    check_memory(manager, 60, 0);
    check_state(manager, "model", AW_RESOURCE_UNLOADED);
    CHECK(f.loads == 1 && f.destroys == 0);
    f.fail = 0;
    aw_lease_destroy(acquire(manager, "model"));
    aw_manager_destroy(manager);
    CHECK(f.loads == 2 && f.destroys == 1);
}

static void test_lease_lifetime(void) {
    fixture a = {0}, b = {0};
    aw_manager* manager = manager_create(200, AW_EVICTION_MANUAL);
    register_resource(manager, "a", &a);
    register_resource(manager, "b", &b);
    aw_lease* lease = acquire(manager, "a");
    aw_lease_destroy(acquire(manager, "b"));
    aw_manager_destroy(manager);
    CHECK(a.destroys == 0 && b.destroys == 1);
    void* native = NULL;
    CHECK(aw_lease_get(lease, &native) == AW_OK && *(unsigned*)native == 42);
    aw_lease_destroy(lease);
    CHECK(a.destroys == 1);
}

static void test_descriptor_copy(void) {
    fixture f = {0};
    aw_manager* manager = manager_create(100, AW_EVICTION_MANUAL);
    {
        char id[] = "model";
        aw_resource_spec spec = spec_create(id, &f);
        CHECK(aw_manager_register(manager, &spec) == AW_OK);
        memset(id, 'x', sizeof(id) - 1);
        memset(&spec, 0, sizeof(spec));
    }
    aw_lease_destroy(acquire(manager, "model"));
    aw_manager_destroy(manager);
    CHECK(f.loads == 1 && f.destroys == 1);
}

static void test_trim(void) {
    fixture a = {0}, b = {0};
    aw_manager* manager = manager_create(200, AW_EVICTION_MANUAL);
    register_resource(manager, "a", &a);
    register_resource(manager, "b", &b);
    aw_lease* lease = acquire(manager, "a");
    aw_lease_destroy(acquire(manager, "b"));
    uint64_t count = 0;
    CHECK(aw_manager_trim_idle(manager, &count) == AW_OK && count == 1);
    CHECK(a.destroys == 0 && b.destroys == 1);
    check_memory(manager, 200, 50);
    aw_lease_destroy(lease);
    CHECK(aw_manager_trim_idle(manager, &count) == AW_OK && count == 1);
    CHECK(aw_manager_trim_idle(manager, &count) == AW_OK && count == 0);
    aw_manager_destroy(manager);
    CHECK(a.destroys == 1 && b.destroys == 1);
}

static void test_unregister(void) {
    fixture a = {0}, b = {0};
    aw_manager* manager = manager_create(100, AW_EVICTION_MANUAL);
    register_resource(manager, "model", &a);
    aw_lease* lease = acquire(manager, "model");
    CHECK(aw_manager_unregister(manager, "model") == AW_BUSY);
    aw_lease_destroy(lease);
    CHECK(aw_manager_unregister(manager, "model") == AW_BUSY);
    CHECK(aw_manager_unload(manager, "model") == AW_OK);
    CHECK(aw_manager_unregister(manager, "model") == AW_OK);
    CHECK(aw_manager_unregister(manager, "model") == AW_UNKNOWN_RESOURCE);
    aw_resource_state state = -1;
    CHECK(aw_manager_get_state(manager, "model", &state) == AW_UNKNOWN_RESOURCE && state == 0);
    aw_lease* missing = NULL;
    CHECK(aw_manager_acquire(manager, "model", &missing) == AW_UNKNOWN_RESOURCE && !missing);
    /* Re-register with a different context and estimate. */
    const aw_resource_spec replacement = {"model", {20, 5, 5}, load_resource, destroy_resource, &b};
    CHECK(aw_manager_register(manager, &replacement) == AW_OK);
    aw_lease_destroy(acquire(manager, "model"));
    aw_manager_destroy(manager);
    CHECK(a.loads == 1 && a.destroys == 1 && b.loads == 1 && b.destroys == 1);
}

static void noop_stop_cb(void* context) {
    (void)context;
}

static void* load_resource_ex(void* context, const aw_stop_token* stop) {
    uint32_t requested = 99;
    aw_stop_callback* cb = NULL;
    CHECK(stop != NULL);
    CHECK(aw_stop_requested(stop, &requested) == AW_OK && requested == 0);
    CHECK(aw_stop_callback_register(stop, noop_stop_cb, NULL, &cb) == AW_OK && cb != NULL);
    aw_stop_callback_destroy(cb);
    return load_resource(context);
}

static void test_register_ex(void) {
    fixture f = {0};
    aw_manager* manager = manager_create(100, AW_EVICTION_MANUAL);
    aw_resource_spec_ex spec = {
        "cancellable", {40, 20, 10}, load_resource_ex, destroy_resource, &f};

    CHECK(aw_manager_register_ex(NULL, &spec) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_register_ex(manager, NULL) == AW_INVALID_ARGUMENT);
    spec.id = NULL;
    CHECK(aw_manager_register_ex(manager, &spec) == AW_INVALID_ARGUMENT);
    spec.id = "";
    CHECK(aw_manager_register_ex(manager, &spec) == AW_INVALID_ARGUMENT);
    spec.id = "cancellable";
    spec.load = NULL;
    CHECK(aw_manager_register_ex(manager, &spec) == AW_INVALID_ARGUMENT);
    spec.load = load_resource_ex;
    spec.destroy = NULL;
    CHECK(aw_manager_register_ex(manager, &spec) == AW_INVALID_ARGUMENT);
    spec.destroy = destroy_resource;
    spec.memory.resident = UINT64_MAX;
    CHECK(aw_manager_register_ex(manager, &spec) == AW_INVALID_ARGUMENT);

    spec.memory = (aw_memory_estimate){40, 20, 10};
    CHECK(aw_manager_register_ex(manager, &spec) == AW_OK);
    CHECK(aw_manager_register_ex(manager, &spec) == AW_ALREADY_REGISTERED);

    aw_lease* lease = acquire(manager, "cancellable");
    void* native = NULL;
    CHECK(aw_lease_get(lease, &native) == AW_OK && *(unsigned*)native == 42);
    aw_lease_destroy(lease);
    CHECK(f.loads == 1 && f.destroys == 0);
    CHECK(aw_manager_unload(manager, "cancellable") == AW_OK);
    CHECK(f.destroys == 1);
    CHECK(aw_manager_unregister(manager, "cancellable") == AW_OK);
    aw_manager_destroy(manager);
}

static void test_shared_lease(void) {
    fixture f = {0};
    aw_manager* manager = manager_create(100, AW_EVICTION_MANUAL);
    register_resource(manager, "weights", &f);

    aw_shared_lease* s1 = NULL;
    aw_shared_lease* s2 = NULL;
    CHECK(aw_manager_acquire_shared(NULL, "weights", &s1) == AW_INVALID_ARGUMENT && !s1);
    CHECK(aw_manager_acquire_shared(manager, "", &s1) == AW_INVALID_ARGUMENT && !s1);
    CHECK(aw_manager_acquire_shared(manager, "weights", NULL) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_acquire_shared(manager, "missing", &s1) == AW_UNKNOWN_RESOURCE && !s1);

    CHECK(aw_manager_acquire_shared(manager, "weights", &s1) == AW_OK && s1 != NULL);
    CHECK(aw_manager_acquire_shared(manager, "weights", &s2) == AW_OK && s2 != NULL);
    check_state(manager, "weights", AW_RESOURCE_IN_USE);
    check_memory(manager, 100, 60); /* 40 resident + 2 * 10 working */

    const void* p1 = NULL;
    const void* p2 = NULL;
    CHECK(aw_shared_lease_get(NULL, &p1) == AW_INVALID_ARGUMENT && !p1);
    CHECK(aw_shared_lease_get(s1, NULL) == AW_INVALID_ARGUMENT);
    CHECK(aw_shared_lease_get(s1, &p1) == AW_OK && p1 != NULL && *(const unsigned*)p1 == 42);
    CHECK(aw_shared_lease_get(s2, &p2) == AW_OK && p2 == p1);

    aw_lease* excl = NULL;
    CHECK(aw_manager_acquire(manager, "weights", &excl) == AW_BUSY && !excl);
    CHECK(aw_manager_unload(manager, "weights") == AW_BUSY);

    aw_shared_lease_destroy(s1);
    check_state(manager, "weights", AW_RESOURCE_IN_USE);
    check_memory(manager, 100, 50);

    aw_shared_lease_destroy(s2);
    aw_shared_lease_destroy(NULL);
    check_state(manager, "weights", AW_RESOURCE_READY);
    check_memory(manager, 100, 40);

    /* Exclusive lease blocks shared acquire. */
    excl = acquire(manager, "weights");
    CHECK(aw_manager_acquire_shared(manager, "weights", &s1) == AW_BUSY && !s1);
    aw_lease_destroy(excl);
    aw_manager_destroy(manager);
    CHECK(f.loads == 1 && f.destroys == 1);
}

static void test_pinning_weights(void) {
    fixture a = {0}, b = {0}, c = {0}, d = {0};
    aw_manager* manager = manager_create(120, AW_EVICTION_LRU);
    const aw_resource_spec sa = {"a", {40, 0, 0}, load_resource, destroy_resource, &a};
    const aw_resource_spec sb = {"b", {40, 0, 0}, load_resource, destroy_resource, &b};
    const aw_resource_spec sc = {"c", {40, 0, 0}, load_resource, destroy_resource, &c};
    const aw_resource_spec sd = {"d", {40, 0, 0}, load_resource, destroy_resource, &d};
    CHECK(aw_manager_register(manager, &sa) == AW_OK);
    CHECK(aw_manager_register(manager, &sb) == AW_OK);
    CHECK(aw_manager_register(manager, &sc) == AW_OK);
    CHECK(aw_manager_register(manager, &sd) == AW_OK);

    /* Invalid arguments & unknown IDs. */
    uint32_t pinned = 99;
    uint32_t weight = 99;
    CHECK(aw_manager_set_pinned(NULL, "a", 1) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_set_pinned(manager, "", 1) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_set_pinned(manager, "a", 2) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_set_pinned(manager, "missing", 1) == AW_UNKNOWN_RESOURCE);
    CHECK(aw_manager_is_pinned(manager, "missing", &pinned) == AW_UNKNOWN_RESOURCE && pinned == 0);
    CHECK(aw_manager_is_pinned(manager, "a", NULL) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_set_eviction_weight(NULL, "a", 5) == AW_INVALID_ARGUMENT);
    CHECK(aw_manager_set_eviction_weight(manager, "missing", 5) == AW_UNKNOWN_RESOURCE);
    CHECK(aw_manager_get_eviction_weight(manager, "missing", &weight) == AW_UNKNOWN_RESOURCE &&
          weight == 0);
    CHECK(aw_manager_get_eviction_weight(manager, "a", NULL) == AW_INVALID_ARGUMENT);

    CHECK(aw_manager_is_pinned(manager, "a", &pinned) == AW_OK && pinned == 0);
    CHECK(aw_manager_get_eviction_weight(manager, "a", &weight) == AW_OK && weight == 1);

    /* Pin a, give b weight 10, give c weight 0. Load a, b, c in that order. */
    CHECK(aw_manager_set_pinned(manager, "a", 1) == AW_OK);
    CHECK(aw_manager_is_pinned(manager, "a", &pinned) == AW_OK && pinned == 1);
    CHECK(aw_manager_set_eviction_weight(manager, "b", 10) == AW_OK);
    CHECK(aw_manager_get_eviction_weight(manager, "b", &weight) == AW_OK && weight == 10);
    CHECK(aw_manager_set_eviction_weight(manager, "c", 0) == AW_OK);

    aw_lease_destroy(acquire(manager, "a"));
    aw_lease_destroy(acquire(manager, "b"));
    aw_lease_destroy(acquire(manager, "c"));

    /* Acquiring d must evict c (weight 0) over older b (weight 10) and pinned a. */
    aw_lease_destroy(acquire(manager, "d"));
    check_state(manager, "c", AW_RESOURCE_UNLOADED);
    check_state(manager, "b", AW_RESOURCE_READY);
    check_state(manager, "a", AW_RESOURCE_READY);

    /* trim_idle evicts b and d while keeping pinned a. */
    uint64_t evicted = 0;
    CHECK(aw_manager_trim_idle(manager, &evicted) == AW_OK && evicted == 2);
    check_state(manager, "a", AW_RESOURCE_READY);
    CHECK(aw_manager_set_pinned(manager, "a", 0) == AW_OK);
    CHECK(aw_manager_trim_idle(manager, &evicted) == AW_OK && evicted == 1);
    check_state(manager, "a", AW_RESOURCE_UNLOADED);
    aw_manager_destroy(manager);
    CHECK(a.destroys == 1 && b.destroys == 1 && c.destroys == 1 && d.destroys == 1);
}

int main(int argc, char** argv) {
    const struct {
        const char* name;
        void (*run)(void);
    } tests[] = {{"c_api_version", test_version},
                 {"c_api_invalid", test_invalid},
                 {"c_api_lifecycle", test_lifecycle},
                 {"c_api_budget", test_budget},
                 {"c_api_lru", test_lru},
                 {"c_api_load_failure", test_load_failure},
                 {"c_api_lease_lifetime", test_lease_lifetime},
                 {"c_api_descriptor_copy", test_descriptor_copy},
                 {"c_api_trim", test_trim},
                 {"c_api_unregister", test_unregister},
                 {"c_api_register_ex", test_register_ex},
                 {"c_api_shared_lease", test_shared_lease},
                 {"c_api_pinning_weights", test_pinning_weights}};
    CHECK(argc == 2);
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); ++i) {
        if (strcmp(argv[1], tests[i].name) == 0) {
            tests[i].run();
            return 0;
        }
    }
    return 1;
}

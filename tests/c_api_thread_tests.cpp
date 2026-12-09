#include <atomic>
#include <cstdlib>
#include <iostream>
#include <latch>
#include <thread>

#include "alloc_warden/alloc_warden.h"

namespace {

#define CHECK(expr)                                 \
    do {                                            \
        if (!(expr)) {                              \
            std::cerr << __LINE__ << ": " << #expr; \
            std::abort();                           \
        }                                           \
    } while (false)

struct Fixture {
    std::latch entered{1};
    std::latch proceed{1};
    std::atomic<int> loads{0};
    std::atomic<int> destroys{0};
    int native = 42;
};

extern "C" void* load_resource(void* context) {
    auto& fixture = *static_cast<Fixture*>(context);
    ++fixture.loads;
    fixture.entered.count_down();
    fixture.proceed.wait();
    return &fixture.native;
}

extern "C" void destroy_resource(void* context, void* native) {
    auto& fixture = *static_cast<Fixture*>(context);
    CHECK(native == &fixture.native);
    ++fixture.destroys;
}

}  // namespace

int main() {
    Fixture fixture;
    aw_manager* manager = nullptr;
    CHECK(aw_manager_create(100, AW_EVICTION_MANUAL, &manager) == AW_OK);
    const aw_resource_spec spec{"model", {40, 20, 10}, load_resource, destroy_resource, &fixture};
    CHECK(aw_manager_register(manager, &spec) == AW_OK);
    aw_lease* lease = nullptr;
    std::jthread loader([&] { CHECK(aw_manager_acquire(manager, "model", &lease) == AW_OK); });
    fixture.entered.wait();
    aw_resource_state state = AW_RESOURCE_UNLOADED;
    CHECK(aw_manager_get_state(manager, "model", &state) == AW_OK && state == AW_RESOURCE_LOADING);
    aw_memory_snapshot memory{};
    CHECK(aw_manager_get_memory(manager, &memory) == AW_OK && memory.reserved == 60);
    aw_lease* blocked = nullptr;
    CHECK(aw_manager_acquire(manager, "model", &blocked) == AW_BUSY && !blocked);
    CHECK(aw_manager_unload(manager, "model") == AW_BUSY);
    fixture.proceed.count_down();
    loader.join();
    CHECK(aw_manager_get_state(manager, "model", &state) == AW_OK && state == AW_RESOURCE_IN_USE);
    aw_manager_destroy(manager);
    CHECK(fixture.destroys == 0);
    std::jthread releaser([&] {
        void* native = nullptr;
        CHECK(aw_lease_get(lease, &native) == AW_OK && native == &fixture.native);
        aw_lease_destroy(lease);
    });
    releaser.join();
    CHECK(fixture.loads == 1 && fixture.destroys == 1);
}

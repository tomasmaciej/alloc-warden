#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>

#include "alloc_warden/alloc_warden.h"

#define CHECK(expr)                                                         \
    do {                                                                    \
        if (!(expr)) {                                                      \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
            std::abort();                                                   \
        }                                                                   \
    } while (false)

namespace {
struct Fixture {
    std::latch entered{1};
    std::latch stopped{1};
    std::latch release{1};
    std::atomic<int> destroyed{0};
};
void* load(void* context) {
    return context;
}
void destroy(void* context, void* resource) {
    CHECK(context == resource);
    ++static_cast<Fixture*>(context)->destroyed;
}
aw_status work(void* context, void* resource, const aw_stop_token* stop) {
    CHECK(context == resource);
    auto& f = *static_cast<Fixture*>(context);
    f.entered.count_down();
    uint32_t requested = 0;
    do {
        CHECK(aw_stop_requested(stop, &requested) == AW_OK);
        std::this_thread::yield();
    } while (!requested);
    f.stopped.count_down();
    f.release.wait();
    return AW_OK;
}
aw_status never(void*, void*, const aw_stop_token*) {
    CHECK(false);
    return AW_INTERNAL_ERROR;
}
}  // namespace

int main() {
    Fixture f;
    aw_manager* m = nullptr;
    CHECK(aw_manager_create(100, AW_EVICTION_MANUAL, &m) == AW_OK);
    aw_resource_spec spec{"model", {40, 20, 10}, load, destroy, &f};
    CHECK(aw_manager_register(m, &spec) == AW_OK);
    aw_scheduler* s = nullptr;
    const aw_scheduler_options options{1, 1};
    CHECK(aw_scheduler_create(m, &options, &s) == AW_OK);
    aw_task* running = nullptr;
    CHECK(aw_scheduler_submit(s, "model", AW_PRIORITY_NORMAL, work, &f, &running) == AW_OK);
    f.entered.wait();
    aw_task_result result{};
    CHECK(aw_task_wait(running, 0, &result) == AW_TIMEOUT);
    aw_task* pending = nullptr;
    CHECK(aw_scheduler_submit(s, "model", AW_PRIORITY_HIGH, never, &f, &pending) == AW_OK);
    aw_task* full = nullptr;
    CHECK(aw_scheduler_submit(s, "model", AW_PRIORITY_LOW, never, &f, &full) == AW_OK);
    CHECK(aw_task_wait(full, 0, &result) == AW_OK && result.status == AW_TASK_QUEUE_FULL);
    aw_task_destroy(full);
    uint32_t accepted = 0;
    CHECK(aw_task_cancel(pending, &accepted) == AW_OK && accepted);
    CHECK(aw_task_wait(pending, 0, &result) == AW_OK && result.status == AW_TASK_CANCELLED);
    aw_task_destroy(pending);
    CHECK(aw_task_cancel(running, &accepted) == AW_OK && accepted);
    f.stopped.wait();
    CHECK(aw_task_wait(running, 1, &result) == AW_TIMEOUT);
    aw_memory_snapshot memory{};
    CHECK(aw_manager_get_memory(m, &memory) == AW_OK && memory.reserved == 50);
    CHECK(aw_manager_unload(m, "model") == AW_BUSY);
    f.release.count_down();
    CHECK(aw_task_wait(running, 5000, &result) == AW_OK && result.status == AW_TASK_CANCELLED);
    CHECK(aw_manager_get_memory(m, &memory) == AW_OK && memory.reserved == 40);
    aw_scheduler_destroy(s);
    aw_task_destroy(running);
    aw_manager_destroy(m);
    CHECK(f.destroyed == 1);
}

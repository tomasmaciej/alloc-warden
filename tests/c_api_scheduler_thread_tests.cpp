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
    std::atomic<int> stop_callbacks{0};
    std::atomic<int> completed_ex{0};
    std::atomic<int> destroyed_ex{0};
};
void* load(void* context) {
    return context;
}
void destroy(void* context, void* resource) {
    CHECK(context == resource);
    ++static_cast<Fixture*>(context)->destroyed;
}
void on_stop(void* context) {
    auto& f = *static_cast<Fixture*>(context);
    f.stop_callbacks.fetch_add(1);
    f.stopped.count_down();
}
void on_stop_sync(void* context) {
    static_cast<Fixture*>(context)->stop_callbacks.fetch_add(1);
}
void on_ex_complete(void* context, const aw_task_result* result) {
    CHECK(result != nullptr);
    static_cast<Fixture*>(context)->completed_ex.fetch_add(1);
}
void on_ex_destroy(void* context) {
    static_cast<Fixture*>(context)->destroyed_ex.fetch_add(1);
}
aw_status work(void* context, void* resource, const aw_stop_token* stop) {
    CHECK(context == resource);
    auto& f = *static_cast<Fixture*>(context);
    aw_stop_callback* cb = nullptr;
    CHECK(aw_stop_callback_register(stop, on_stop, &f, &cb) == AW_OK && cb != nullptr);
    f.entered.count_down();
    f.stopped.wait();
    uint32_t requested = 0;
    CHECK(aw_stop_requested(stop, &requested) == AW_OK && requested == 1);
    // Registering after stop is already requested must invoke callback synchronously.
    aw_stop_callback* sync_cb = nullptr;
    CHECK(aw_stop_callback_register(stop, on_stop_sync, &f, &sync_cb) == AW_OK &&
          sync_cb != nullptr);
    aw_stop_callback_destroy(sync_cb);
    aw_stop_callback_destroy(cb);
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
    CHECK(aw_scheduler_submit_ex(s, "model", AW_PRIORITY_NORMAL, work, on_ex_complete,
                                 on_ex_destroy, &f, &running) == AW_OK);
    f.entered.wait();
    aw_task_result result{};
    CHECK(aw_task_wait(running, 0, &result) == AW_TIMEOUT);
    aw_task* pending = nullptr;
    CHECK(aw_scheduler_submit_ex(s, "model", AW_PRIORITY_HIGH, never, on_ex_complete, on_ex_destroy,
                                 &f, &pending) == AW_OK);
    aw_task* full = nullptr;
    CHECK(aw_scheduler_submit_ex(s, "model", AW_PRIORITY_LOW, never, on_ex_complete, on_ex_destroy,
                                 &f, &full) == AW_OK);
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
    CHECK(f.stop_callbacks.load() == 2);
    CHECK(f.completed_ex.load() == 3);
    CHECK(f.destroyed_ex.load() == 3);
}

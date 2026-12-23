#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <latch>
#include <thread>
#include <vector>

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
struct LoadCancelFixture {
    std::latch entered{1};
    std::latch stop_fired{1};
    std::atomic<int> loads{0};
    std::atomic<int> destroys{0};
    std::atomic<int> stop_callbacks{0};
};

void on_load_stop(void* context) {
    auto& f = *static_cast<LoadCancelFixture*>(context);
    f.stop_callbacks.fetch_add(1);
    f.stop_fired.count_down();
}

void* cancellable_load(void* context, const aw_stop_token* stop) {
    auto& f = *static_cast<LoadCancelFixture*>(context);
    f.loads.fetch_add(1);
    aw_stop_callback* cb = nullptr;
    CHECK(aw_stop_callback_register(stop, on_load_stop, &f, &cb) == AW_OK && cb != nullptr);
    f.entered.count_down();
    f.stop_fired.wait();
    uint32_t requested = 0;
    CHECK(aw_stop_requested(stop, &requested) == AW_OK && requested == 1);
    aw_stop_callback_destroy(cb);
    return nullptr;
}

void cancellable_destroy(void* context, void*) {
    static_cast<LoadCancelFixture*>(context)->destroys.fetch_add(1);
}

struct AgingOrderFixture {
    std::latch entered{1};
    std::latch release{1};
    std::atomic<int> first_id{0};
    std::atomic<int> second_id{0};
};

aw_status aging_blocker(void* context, void*, const aw_stop_token*) {
    auto& f = *static_cast<AgingOrderFixture*>(context);
    f.entered.count_down();
    f.release.wait();
    return AW_OK;
}

template <int Tag>
aw_status aging_record(void* context, void*, const aw_stop_token*) {
    auto& f = *static_cast<AgingOrderFixture*>(context);
    int expected = 0;
    if (!f.first_id.compare_exchange_strong(expected, Tag)) {
        f.second_id.store(Tag);
    }
    return AW_OK;
}

void* aging_load(void* context) {
    return context;
}

void aging_destroy(void*, void*) {}

struct MultiThreadFixture {
    int a_val = 11;
    int b_val = 22;
    std::atomic<int> completed{0};
    std::atomic<int> destroyed{0};
};

void* multi_load_a(void* context) {
    return &static_cast<MultiThreadFixture*>(context)->a_val;
}
void* multi_load_b(void* context) {
    return &static_cast<MultiThreadFixture*>(context)->b_val;
}
void multi_destroy_noop(void*, void*) {}

aw_status multi_check_ab(void*, void* const* resources, size_t count, const aw_stop_token*) {
    CHECK(count == 2 && *static_cast<int*>(resources[0]) == 11 &&
          *static_cast<int*>(resources[1]) == 22);
    return AW_OK;
}

aw_status multi_check_ba(void*, void* const* resources, size_t count, const aw_stop_token*) {
    CHECK(count == 2 && *static_cast<int*>(resources[0]) == 22 &&
          *static_cast<int*>(resources[1]) == 11);
    return AW_OK;
}

void multi_thread_complete(void* context, const aw_task_result* res) {
    CHECK(res != nullptr && res->status == AW_TASK_COMPLETED);
    static_cast<MultiThreadFixture*>(context)->completed.fetch_add(1);
}

void multi_thread_ctx_destroy(void* context) {
    static_cast<MultiThreadFixture*>(context)->destroyed.fetch_add(1);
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

    // Verify cancellable resource load via aw_manager_register_ex interrupts mid-load.
    {
        LoadCancelFixture lf;
        aw_manager* lm = nullptr;
        CHECK(aw_manager_create(100, AW_EVICTION_MANUAL, &lm) == AW_OK);
        const aw_resource_spec_ex lspec{
            "slow_ex", {40, 20, 10}, cancellable_load, cancellable_destroy, &lf};
        CHECK(aw_manager_register_ex(lm, &lspec) == AW_OK);
        aw_scheduler* ls = nullptr;
        CHECK(aw_scheduler_create(lm, nullptr, &ls) == AW_OK);
        aw_task* task = nullptr;
        CHECK(aw_scheduler_submit(ls, "slow_ex", AW_PRIORITY_NORMAL, never, nullptr, &task) ==
              AW_OK);
        lf.entered.wait();
        aw_resource_state st = AW_RESOURCE_UNLOADED;
        CHECK(aw_manager_get_state(lm, "slow_ex", &st) == AW_OK && st == AW_RESOURCE_LOADING);
        uint32_t cancel_ok = 0;
        CHECK(aw_task_cancel(task, &cancel_ok) == AW_OK && cancel_ok == 1);
        aw_task_result lres{};
        CHECK(aw_task_wait(task, 5000, &lres) == AW_OK && lres.status == AW_TASK_CANCELLED);
        CHECK(aw_manager_get_state(lm, "slow_ex", &st) == AW_OK && st == AW_RESOURCE_UNLOADED);
        aw_memory_snapshot lmem{};
        CHECK(aw_manager_get_memory(lm, &lmem) == AW_OK && lmem.reserved == 0);
        CHECK(lf.loads.load() == 1 && lf.destroys.load() == 0 && lf.stop_callbacks.load() == 1);
        aw_task_destroy(task);
        aw_scheduler_destroy(ls);
        aw_manager_destroy(lm);
    }

    // Verify anti-starvation priority aging via aw_scheduler_create_ex.
    {
        AgingOrderFixture af;
        aw_manager* am = nullptr;
        CHECK(aw_manager_create(100, AW_EVICTION_MANUAL, &am) == AW_OK);
        const aw_resource_spec aspec{"m", {20, 0, 0}, aging_load, aging_destroy, &af};
        CHECK(aw_manager_register(am, &aspec) == AW_OK);
        aw_scheduler* as = nullptr;
        const aw_scheduler_options_ex aopts{1, 8, 15};
        CHECK(aw_scheduler_create_ex(am, &aopts, &as) == AW_OK);

        aw_task* blk = nullptr;
        CHECK(aw_scheduler_submit(as, "m", AW_PRIORITY_NORMAL, aging_blocker, &af, &blk) == AW_OK);
        af.entered.wait();

        aw_task* low = nullptr;
        CHECK(aw_scheduler_submit(as, "m", AW_PRIORITY_LOW, aging_record<1>, &af, &low) == AW_OK);
        std::this_thread::sleep_for(std::chrono::milliseconds(45));
        aw_task* high = nullptr;
        CHECK(aw_scheduler_submit(as, "m", AW_PRIORITY_HIGH, aging_record<2>, &af, &high) == AW_OK);

        af.release.count_down();
        aw_task_result res{};
        CHECK(aw_task_wait(blk, 5000, &res) == AW_OK && res.status == AW_TASK_COMPLETED);
        CHECK(aw_task_wait(low, 5000, &res) == AW_OK && res.status == AW_TASK_COMPLETED);
        CHECK(aw_task_wait(high, 5000, &res) == AW_OK && res.status == AW_TASK_COMPLETED);
        CHECK(af.first_id.load() == 1 && af.second_id.load() == 2);

        aw_task_destroy(blk);
        aw_task_destroy(low);
        aw_task_destroy(high);
        aw_scheduler_destroy(as);
        aw_manager_destroy(am);
    }

    // Verify concurrent inverted-order multi-resource tasks via aw_scheduler_submit_multi_ex.
    {
        MultiThreadFixture mf;
        aw_manager* mm = nullptr;
        CHECK(aw_manager_create(100, AW_EVICTION_MANUAL, &mm) == AW_OK);
        const aw_resource_spec sa{"a", {20, 0, 5}, multi_load_a, multi_destroy_noop, &mf};
        const aw_resource_spec sb{"b", {20, 0, 5}, multi_load_b, multi_destroy_noop, &mf};
        CHECK(aw_manager_register(mm, &sa) == AW_OK);
        CHECK(aw_manager_register(mm, &sb) == AW_OK);
        aw_scheduler* ms = nullptr;
        const aw_scheduler_options mopts{2, 64};
        CHECK(aw_scheduler_create(mm, &mopts, &ms) == AW_OK);

        const char* ab[] = {"a", "b"};
        const char* ba[] = {"b", "a"};
        std::vector<aw_task*> tasks;
        tasks.reserve(32);
        for (int i = 0; i < 32; ++i) {
            aw_task* task = nullptr;
            const auto st = aw_scheduler_submit_multi_ex(
                ms, (i % 2 == 0) ? ab : ba, 2, AW_PRIORITY_NORMAL,
                (i % 2 == 0) ? multi_check_ab : multi_check_ba, multi_thread_complete,
                multi_thread_ctx_destroy, &mf, &task);
            CHECK(st == AW_OK && task != nullptr);
            tasks.push_back(task);
        }
        for (aw_task* task : tasks) {
            aw_task_result res{};
            CHECK(aw_task_wait(task, 5000, &res) == AW_OK && res.status == AW_TASK_COMPLETED);
            aw_task_destroy(task);
        }
        CHECK(mf.completed.load() == 32 && mf.destroyed.load() == 32);
        aw_scheduler_destroy(ms);
        aw_manager_destroy(mm);
    }
}

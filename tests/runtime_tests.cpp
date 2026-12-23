#include <atomic>
#include <chrono>
#include <iostream>
#include <latch>
#include <limits>
#include <map>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>
#include <vector>

#include "alloc_warden/resource_manager.hpp"

namespace {
using namespace alloc_warden;

#define CHECK(expr)                                           \
    do {                                                      \
        if (!(expr)) {                                        \
            throw std::runtime_error("Check failed: " #expr); \
        }                                                     \
    } while (false)

struct FakeResource final : Resource {
    explicit FakeResource(int& live) : live_(live) {
        ++live_;
    }
    ~FakeResource() override {
        --live_;
    }
    int& live_;
};

ResourceSpec fake(std::string id, MemoryEstimate estimate, int& live, int& loads) {
    return {std::move(id), estimate, [&] {
                ++loads;
                return std::make_unique<FakeResource>(live);
            }};
}

void reservation() {
    MemoryGovernor governor(100);
    auto r = governor.try_reserve(80);
    CHECK(r && governor.snapshot().available == 20);
    CHECK(!governor.try_reserve(21));
    CHECK(!governor.set_budget(79));
    CHECK(r->shrink(30));
    CHECK(!r->shrink(31));
    CHECK(governor.set_budget(40));
    CHECK(governor.snapshot().reserved == 30);
    r.reset();
    CHECK(governor.snapshot().available == 40);
}

void overflow() {
    const auto max = std::numeric_limits<Bytes>::max();
    MemoryGovernor governor(max);
    auto r = governor.try_reserve(max);
    CHECK(r && !governor.try_reserve(1));
    CHECK(governor.try_reserve(0));
    r.reset();
    CHECK(governor.snapshot().reserved == 0);
    int live = 0, loads = 0;
    ResourceManager manager(max);
    CHECK(!manager.register_resource(fake("huge", {max, 1, 0}, live, loads)));
    CHECK(!manager.register_resource(fake("huge_work", {max, 0, 1}, live, loads)));
    CHECK(manager.register_resource(fake("exact", {max, 0, 0}, live, loads)));
    CHECK(manager.try_raise_memory_estimate("exact", {max, 1, 0}) == EstimateUpdateError::Overflow);
    CHECK(loads == 0 && manager.memory().reserved == 0);
}

void move() {
    MemoryGovernor governor(100);
    auto first = governor.try_reserve(20);
    auto second = governor.try_reserve(30);
    *first = std::move(*second);
    CHECK(governor.snapshot().reserved == 30);
    CHECK(second->bytes() == 0);
    second.reset();
    CHECK(governor.snapshot().reserved == 30);
    first.reset();
    CHECK(governor.snapshot().reserved == 0);
}

void lifetime() {
    std::optional<MemoryGovernor::Reservation> retained;
    {
        MemoryGovernor governor(100);
        retained = governor.try_reserve(100);
    }
    retained.reset();
    int live = 0, loads = 0;
    ResourceManager::Lease lease;
    {
        ResourceManager manager(100);
        CHECK(manager.register_resource(fake("a", {50, 10, 5}, live, loads)));
        auto result = manager.acquire("a");
        CHECK(result);
        lease = std::move(result.lease);
        CHECK(!result.lease);
    }
    CHECK(lease && live == 1);
    lease.reset();
    CHECK(live == 0);
}

void concurrency() {
    MemoryGovernor governor(4);
    std::atomic<int> ready{0}, successes{0};
    std::vector<std::jthread> workers;
    for (int i = 0; i < 16; ++i) {
        workers.emplace_back([&] {
            auto r = governor.try_reserve(1);
            if (r) {
                ++successes;
            }
            ++ready;
            while (ready.load() != 16) {
                std::this_thread::yield();
            }
        });
    }
    workers.clear();
    CHECK(successes == 4 && governor.snapshot().reserved == 0);
}

void lifecycle() {
    int live = 0, loads = 0;
    ResourceManager manager(100);
    CHECK(manager.register_resource(fake("a", {50, 30, 10}, live, loads)));
    CHECK(!manager.register_resource(fake("a", {50, 30, 10}, live, loads)));
    CHECK(!manager.register_resource({"", {}, {}}));
    CHECK(manager.state("a") == ResourceState::Unloaded);
    CHECK(!manager.state("missing"));
    CHECK(manager.acquire("missing").error == AcquireError::UnknownResource);
    {
        auto result = manager.acquire("a");
        CHECK(result && result.lease.get() != nullptr);
        CHECK(manager.memory().reserved == 60);
        CHECK(manager.state("a") == ResourceState::InUse);
    }
    CHECK(manager.memory().reserved == 50 && live == 1);
    CHECK(manager.state("a") == ResourceState::Ready);
    {
        auto result = manager.acquire("a");
        CHECK(result && loads == 1);
    }
    CHECK(manager.unload("a"));
    CHECK(manager.state("a") == ResourceState::Unloaded);
    CHECK(manager.memory().reserved == 0 && live == 0);
}

void busy() {
    int live = 0, loads = 0;
    ResourceManager manager(100);
    CHECK(manager.register_resource(fake("a", {30, 0, 10}, live, loads)));
    CHECK(manager.register_resource(fake("b", {30, 0, 10}, live, loads)));
    auto a = manager.acquire("a");
    auto b = manager.acquire("b");
    CHECK(a && b && manager.memory().reserved == 80);
    CHECK(manager.acquire("a").error == AcquireError::Busy);
    CHECK(!manager.unload("a") && manager.trim_idle() == 0);
    a.lease = std::move(b.lease);
    CHECK(manager.memory().reserved == 70);
    CHECK(manager.state("a") == ResourceState::Ready);
    CHECK(manager.trim_idle() == 1 && live == 1);
    a.lease.reset();
    CHECK(manager.trim_idle() == 1 && live == 0);
}

void budget() {
    int live = 0, loads = 0;
    ResourceManager manager(100);
    CHECK(manager.register_resource(fake("llm", {70, 25, 10}, live, loads)));
    CHECK(manager.register_resource(fake("translator", {25, 10, 5}, live, loads)));
    auto llm = manager.acquire("llm");
    CHECK(llm && manager.memory().reserved == 80);
    llm.lease.reset();
    CHECK(manager.acquire("translator").error == AcquireError::BudgetExceeded);
    CHECK(loads == 1 && manager.memory().reserved == 70);
    CHECK(manager.trim_idle() == 1);
    auto translator = manager.acquire("translator");
    CHECK(translator && loads == 2 && manager.memory().reserved == 30);
    CHECK(!manager.set_budget(29));
    translator.lease.reset();
    CHECK(manager.set_budget(25));
    CHECK(manager.acquire("translator").error == AcquireError::BudgetExceeded);
}

void failure() {
    ResourceManager manager(100);
    int calls = 0;
    CHECK(manager.register_resource({"bad", {40, 30, 20}, [&]() -> std::unique_ptr<Resource> {
                                         ++calls;
                                         if (calls == 1) {
                                             throw std::runtime_error("load failed");
                                         }
                                         return nullptr;
                                     }}));
    for (int i = 0; i < 2; ++i) {
        CHECK(manager.acquire("bad").error == AcquireError::LoadFailed);
        CHECK(manager.memory().reserved == 0);
        CHECK(manager.state("bad") == ResourceState::Unloaded);
    }
    CHECK(calls == 2);
}

void trim() {
    int live = 0, loads = 0;
    ResourceManager manager(100);
    CHECK(manager.register_resource(fake("a", {30, 0, 10}, live, loads)));
    CHECK(manager.register_resource(fake("b", {30, 0, 10}, live, loads)));
    auto a = manager.acquire("a");
    {
        auto b = manager.acquire("b");
        CHECK(b);
    }
    CHECK(manager.trim_idle() == 1 && live == 1);
    CHECK(manager.state("a") == ResourceState::InUse);
    CHECK(manager.memory().reserved == 40);
    a.lease.reset();
    CHECK(manager.trim_idle() == 1 && manager.trim_idle() == 0);
    CHECK(manager.memory().reserved == 0);
}
// A blocked factory must not block unrelated manager operations or admit a duplicate load.
void loading_transition() {
    std::latch entered(1), resume(1);
    std::atomic<int> loads{0};
    int live = 0, other_loads = 0;
    ResourceManager manager(100);
    CHECK(manager.register_resource({"slow", {60, 20, 10}, [&] {
                                         ++loads;
                                         entered.count_down();
                                         resume.wait();
                                         return std::make_unique<Resource>();
                                     }}));
    CHECK(manager.register_resource(fake("other", {30, 0, 0}, live, other_loads)));
    CHECK(manager.register_resource(
        {"small", {10, 0, 0}, [] { return std::make_unique<Resource>(); }}));
    ResourceManager::AcquireResult result{AcquireError::Busy, {}};
    std::jthread worker([&] { result = manager.acquire("slow"); });
    entered.wait();
    const auto state = manager.state("slow");
    const auto reserved = manager.memory().reserved;
    const auto duplicate = manager.acquire("slow").error;
    const auto denied = manager.acquire("other").error;
    auto small = manager.acquire("small");
    const bool small_ok = static_cast<bool>(small);
    small.lease.reset();
    const bool small_unloaded = manager.unload("small");
    const auto unloaded = manager.unload("slow");
    const auto trimmed = manager.trim_idle();
    resume.count_down();
    worker.join();
    CHECK(state == ResourceState::Loading && reserved == 80);
    CHECK(duplicate == AcquireError::Busy && denied == AcquireError::BudgetExceeded);
    CHECK(!unloaded && trimmed == 0 && other_loads == 0 && small_ok && small_unloaded);
    CHECK(result && loads == 1 && manager.memory().reserved == 70);
    result.lease.reset();
    CHECK(manager.state("slow") == ResourceState::Ready);
}

struct SlowDestructor final : Resource {
    SlowDestructor(std::latch& entered, std::latch& resume) : entered(entered), resume(resume) {}
    ~SlowDestructor() override {
        entered.count_down();
        resume.wait();
    }
    std::latch& entered;
    std::latch& resume;
};

void unloading_transition() {
    std::latch entered(1), resume(1);
    int live = 0, loads = 0;
    ResourceManager manager(100);
    CHECK(manager.register_resource(
        {"slow", {80, 0, 0}, [&] { return std::make_unique<SlowDestructor>(entered, resume); }}));
    CHECK(manager.register_resource(fake("other", {30, 0, 0}, live, loads)));
    auto initial = manager.acquire("slow");
    CHECK(initial);
    initial.lease.reset();
    bool unloaded = false;
    std::jthread worker([&] { unloaded = manager.unload("slow"); });
    entered.wait();
    const auto state = manager.state("slow");
    const auto reserved = manager.memory().reserved;
    const auto duplicate = manager.acquire("slow").error;
    const auto denied = manager.acquire("other").error;
    resume.count_down();
    worker.join();
    CHECK(state == ResourceState::Unloading && reserved == 80);
    CHECK(duplicate == AcquireError::Busy && denied == AcquireError::BudgetExceeded);
    CHECK(unloaded && manager.memory().reserved == 0 && loads == 0);
    auto other = manager.acquire("other");
    CHECK(other);
}

void lru_eviction() {
    int live = 0, loads = 0;
    ResourceManager manager(100, EvictionPolicy::LeastRecentlyUsed);
    CHECK(manager.register_resource(fake("a", {30, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("b", {30, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("c", {45, 10, 5}, live, loads)));
    CHECK(manager.acquire("a"));
    CHECK(manager.acquire("b"));
    // Touch a again so b is the oldest idle resource. Avoid timestamp ties.
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    CHECK(manager.acquire("a"));
    auto c = manager.acquire("c");
    CHECK(c && manager.state("b") == ResourceState::Unloaded);
    CHECK(manager.state("a") == ResourceState::Ready);
    CHECK(manager.memory().reserved == 80 && loads == 3 && live == 2);
}

void eviction_protection() {
    int live = 0, loads = 0;
    ResourceManager manager(100, EvictionPolicy::LeastRecentlyUsed);
    CHECK(manager.register_resource(fake("active", {50, 0, 10}, live, loads)));
    CHECK(manager.register_resource(fake("idle", {30, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("too_big", {60, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("fits", {35, 0, 0}, live, loads)));
    auto active = manager.acquire("active");
    CHECK(active && manager.acquire("idle"));
    CHECK(manager.acquire("too_big").error == AcquireError::BudgetExceeded);
    CHECK(manager.state("idle") == ResourceState::Ready && loads == 2);
    auto fits = manager.acquire("fits");
    CHECK(fits && manager.state("idle") == ResourceState::Unloaded);
    CHECK(manager.state("active") == ResourceState::InUse && manager.memory().reserved == 95);
}

void concurrent_acquire() {
    ResourceManager manager(100);
    std::atomic<int> loads{0}, successes{0};
    CHECK(manager.register_resource({"a", {40, 20, 10}, [&] {
                                         ++loads;
                                         return std::make_unique<Resource>();
                                     }}));
    constexpr int threads = 16;
    std::latch start(threads), finish(threads);
    std::vector<std::jthread> workers;
    for (int i = 0; i < threads; ++i) {
        workers.emplace_back([&] {
            start.arrive_and_wait();
            auto result = manager.acquire("a");
            if (result) {
                ++successes;
            }
            finish.arrive_and_wait();
        });
    }
    workers.clear();
    CHECK(successes == 1 && loads == 1);
    CHECK(manager.memory().reserved == 40 && manager.state("a") == ResourceState::Ready);
}

void cross_thread_lease() {
    int live = 0, loads = 0;
    ResourceManager manager(100);
    CHECK(manager.register_resource(fake("a", {40, 0, 20}, live, loads)));
    auto a = manager.acquire("a");
    CHECK(a);
    std::jthread worker([lease = std::move(a.lease)]() mutable { lease.reset(); });
    worker.join();
    CHECK(manager.state("a") == ResourceState::Ready && manager.memory().reserved == 40);
    auto again = manager.acquire("a");
    CHECK(again && loads == 1);
}

void concurrent_lifetime() {
    for (int i = 0; i < 100; ++i) {
        int live = 0, loads = 0;
        auto manager = std::make_unique<ResourceManager>(100);
        CHECK(manager->register_resource(fake("a", {40, 0, 20}, live, loads)));
        auto a = manager->acquire("a");
        CHECK(a);
        std::latch start(2);
        std::jthread worker([&start, lease = std::move(a.lease)]() mutable {
            start.arrive_and_wait();
            lease.reset();
        });
        start.arrive_and_wait();
        manager.reset();
        worker.join();
        CHECK(live == 0 && loads == 1);
    }
}

void multi_eviction() {
    int live = 0, loads = 0;
    ResourceManager manager(100, EvictionPolicy::LeastRecentlyUsed);
    CHECK(manager.register_resource(fake("a", {30, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("b", {30, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("c", {80, 10, 5}, live, loads)));
    CHECK(manager.acquire("a") && manager.acquire("b"));
    CHECK(manager.acquire("c"));
    CHECK(manager.state("a") == ResourceState::Unloaded);
    CHECK(manager.state("b") == ResourceState::Unloaded);
    CHECK(manager.memory().reserved == 80 && live == 1);
}

void concurrent_budget() {
    ResourceManager manager(100);
    std::latch start(2), loaded(2);
    std::atomic<int> successes{0};
    CHECK(
        manager.register_resource({"a", {60, 0, 20}, [] { return std::make_unique<Resource>(); }}));
    CHECK(
        manager.register_resource({"b", {60, 0, 20}, [] { return std::make_unique<Resource>(); }}));
    auto run = [&](const char* id) {
        start.arrive_and_wait();
        auto result = manager.acquire(id);
        if (result) {
            ++successes;
        }
        loaded.arrive_and_wait();
    };
    std::jthread a(run, "a"), b(run, "b");
    a.join();
    b.join();
    CHECK(successes == 1 && manager.memory().reserved == 60);
}

void lru_deterministic_order() {
    int live = 0, loads = 0;
    for (int iter = 0; iter < 50; ++iter) {
        ResourceManager manager(60, EvictionPolicy::LeastRecentlyUsed);
        // Lexicographically larger ID released first must always be evicted first, with no sleep.
        CHECK(manager.register_resource(fake("z_oldest", {30, 0, 0}, live, loads)));
        CHECK(manager.register_resource(fake("a_newer", {30, 0, 0}, live, loads)));
        CHECK(manager.register_resource(fake("m_incoming", {30, 0, 0}, live, loads)));
        CHECK(manager.acquire("z_oldest"));
        CHECK(manager.acquire("a_newer"));
        auto incoming = manager.acquire("m_incoming");
        CHECK(incoming);
        CHECK(manager.state("z_oldest") == ResourceState::Unloaded);
        CHECK(manager.state("a_newer") == ResourceState::Ready);
    }
    CHECK(live == 0);
}

void batch_eviction_atomic() {
    std::latch entered(1), resume(1);
    int live = 0, loads = 0;
    ResourceManager manager(100, EvictionPolicy::LeastRecentlyUsed);
    CHECK(manager.register_resource(
        {"a", {40, 0, 0}, [&] { return std::make_unique<SlowDestructor>(entered, resume); }}));
    CHECK(manager.register_resource(fake("b", {40, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("c", {15, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("big", {80, 0, 0}, live, loads)));
    CHECK(manager.acquire("a"));
    CHECK(manager.acquire("b"));
    CHECK(manager.acquire("c"));

    // Acquire "big" needs 80 (available = 5); must batch-mark both "a" and "b" as Unloading
    // in one critical section while keeping "c" untouched as Ready.
    ResourceManager::AcquireResult big_result{AcquireError::None, {}};
    std::jthread worker([&] { big_result = manager.acquire("big"); });
    entered.wait();
    const auto state_a = manager.state("a");
    const auto state_b = manager.state("b");
    const auto state_c = manager.state("c");
    resume.count_down();
    worker.join();
    CHECK(state_a == ResourceState::Unloading);
    CHECK(state_b == ResourceState::Unloading);
    CHECK(state_c == ResourceState::Ready);
    CHECK(big_result);
    CHECK(manager.state("a") == ResourceState::Unloaded);
    CHECK(manager.state("b") == ResourceState::Unloaded);
    CHECK(manager.state("c") == ResourceState::Ready);
}

void trim_idle_batch_atomic() {
    std::latch entered(1), resume(1);
    int live = 0, loads = 0;
    ResourceManager manager(200);
    CHECK(manager.register_resource(
        {"a", {40, 0, 0}, [&] { return std::make_unique<SlowDestructor>(entered, resume); }}));
    CHECK(manager.register_resource(fake("b", {40, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("c", {40, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("active", {40, 0, 0}, live, loads)));
    CHECK(manager.acquire("a"));
    CHECK(manager.acquire("b"));
    CHECK(manager.acquire("c"));
    auto active = manager.acquire("active");
    CHECK(active);

    const auto rev_before = manager.admission().revision;
    std::size_t trimmed = 0;
    std::jthread worker([&] { trimmed = manager.trim_idle(); });
    entered.wait();
    // All 3 idle resources must be marked Unloading together in one batch; active stays InUse.
    const auto state_a = manager.state("a");
    const auto state_b = manager.state("b");
    const auto state_c = manager.state("c");
    const auto state_active = manager.state("active");
    resume.count_down();
    worker.join();

    CHECK(trimmed == 3);
    CHECK(state_a == ResourceState::Unloading && state_b == ResourceState::Unloading &&
          state_c == ResourceState::Unloading && state_active == ResourceState::InUse);
    CHECK(manager.state("a") == ResourceState::Unloaded &&
          manager.state("b") == ResourceState::Unloaded &&
          manager.state("c") == ResourceState::Unloaded);
    // Batch trim bumps admission revision at most twice regardless of victim count.
    CHECK(manager.admission().revision == rev_before + 2);
}

void unregister_lifecycle() {
    int live = 0, loads = 0;
    ResourceManager manager(100);
    CHECK(manager.try_unregister("missing") == UnregisterError::UnknownResource);
    CHECK(!manager.unregister_resource("missing"));

    // Verify factory captures are destroyed outside the manager lock on unregister.
    struct ReentrantGuard {
        ResourceManager* mgr;
        bool* observed_unlocked;
        ~ReentrantGuard() {
            const auto snap = mgr->memory();
            *observed_unlocked = (snap.budget == 100 && snap.reserved == 0);
        }
    };
    bool destroyed_unlocked = false;
    auto guard = std::make_shared<ReentrantGuard>(ReentrantGuard{&manager, &destroyed_unlocked});
    std::weak_ptr<ReentrantGuard> weak_guard = guard;
    CHECK(manager.register_resource({"a", {40, 10, 5}, [guard = std::move(guard), &live, &loads] {
                                         (void)guard;
                                         ++loads;
                                         return std::make_unique<FakeResource>(live);
                                     }}));
    const auto rev_before = manager.admission().revision;
    CHECK(manager.try_unregister("a") == UnregisterError::None);
    CHECK(weak_guard.expired() && destroyed_unlocked);
    CHECK(manager.admission().revision == rev_before + 1);
    CHECK(!manager.state("a").has_value());
    CHECK(!manager.memory_estimate("a").has_value());
    CHECK(manager.acquire("a").error == AcquireError::UnknownResource);
    CHECK(manager.try_unregister("a") == UnregisterError::UnknownResource);

    // Re-registering the same ID works and rejects unregister while InUse or Ready.
    CHECK(manager.register_resource(fake("a", {30, 0, 10}, live, loads)));
    auto lease = manager.acquire("a");
    CHECK(lease && loads == 1 && live == 1);
    CHECK(manager.try_unregister("a") == UnregisterError::Busy);
    CHECK(!manager.unregister_resource("a"));
    lease.lease.reset();
    CHECK(manager.state("a") == ResourceState::Ready);
    CHECK(manager.try_unregister("a") == UnregisterError::Busy);
    CHECK(manager.unload("a") && live == 0);
    CHECK(manager.unregister_resource("a"));
    CHECK(!manager.state("a").has_value());

    // Registering again after unload+unregister uses the new estimate and factory.
    int live2 = 0, loads2 = 0;
    CHECK(manager.register_resource(fake("a", {20, 5, 5}, live2, loads2)));
    const auto est = manager.memory_estimate("a");
    CHECK(est && est->resident == 20 && est->initialization_extra == 5 && est->working_extra == 5);
    auto lease2 = manager.acquire("a");
    CHECK(lease2 && loads2 == 1 && live2 == 1 && manager.memory().reserved == 25);
    lease2.lease.reset();
    CHECK(manager.unload("a") && live2 == 0);
}

void unregister_transitions() {
    std::latch loading(1), loaded(1), unloading(1), unloaded(1);
    ResourceManager manager(100);
    CHECK(manager.register_resource({"a", {30, 10, 5}, [&] {
                                         loading.count_down();
                                         loaded.wait();
                                         return std::make_unique<SlowDestructor>(unloading,
                                                                                 unloaded);
                                     }}));
    ResourceManager::AcquireResult res{AcquireError::Busy, {}};
    std::jthread loader([&] { res = manager.acquire("a"); });
    loading.wait();
    const auto during_load = manager.try_unregister("a");
    loaded.count_down();
    loader.join();
    CHECK(res && during_load == UnregisterError::Busy);
    res.lease.reset();

    bool did_unload = false;
    std::jthread evictor([&] { did_unload = manager.unload("a"); });
    unloading.wait();
    const auto during_unload = manager.try_unregister("a");
    unloaded.count_down();
    evictor.join();
    CHECK(did_unload && during_unload == UnregisterError::Busy);
    CHECK(manager.try_unregister("a") == UnregisterError::None);
}

void unregister_during_eviction() {
    // Part 1: Target resource is unregistered while acquire() is unlocked inside evict_for().
    {
        std::latch entered(1), resume(1);
        int live = 0, loads = 0;
        ResourceManager manager(100, EvictionPolicy::LeastRecentlyUsed);
        CHECK(manager.register_resource({"victim", {60, 0, 0}, [&] {
                                             return std::make_unique<SlowDestructor>(entered,
                                                                                     resume);
                                         }}));
        CHECK(manager.register_resource(fake("target", {60, 0, 0}, live, loads)));
        CHECK(manager.acquire("victim"));

        ResourceManager::AcquireResult target_result{AcquireError::None, {}};
        std::jthread acquirer([&] { target_result = manager.acquire("target"); });
        entered.wait();
        // Victim is Unloading (Busy); target is Unloaded and can be unregistered concurrently.
        CHECK(manager.try_unregister("victim") == UnregisterError::Busy);
        CHECK(manager.try_unregister("target") == UnregisterError::None);
        resume.count_down();
        acquirer.join();

        CHECK(!target_result && target_result.error == AcquireError::UnknownResource);
        CHECK(loads == 0 && live == 0 && manager.memory().reserved == 0);
    }

    // Part 2: Target resource is unregistered and re-registered with a new cost/factory during
    // evict_for(). acquire() must observe the fresh slot and estimate.
    {
        std::latch entered(1), resume(1);
        int old_live = 0, old_loads = 0;
        int new_live = 0, new_loads = 0;
        ResourceManager manager(100, EvictionPolicy::LeastRecentlyUsed);
        CHECK(manager.register_resource({"victim", {60, 0, 0}, [&] {
                                             return std::make_unique<SlowDestructor>(entered,
                                                                                     resume);
                                         }}));
        CHECK(manager.register_resource(fake("target", {60, 0, 0}, old_live, old_loads)));
        CHECK(manager.acquire("victim"));

        ResourceManager::AcquireResult target_result{AcquireError::None, {}};
        std::jthread acquirer([&] { target_result = manager.acquire("target"); });
        entered.wait();
        CHECK(manager.try_unregister("target") == UnregisterError::None);
        CHECK(manager.register_resource(fake("target", {45, 0, 5}, new_live, new_loads)));
        resume.count_down();
        acquirer.join();

        CHECK(target_result && old_loads == 0 && new_loads == 1 && new_live == 1);
        CHECK(manager.memory().reserved == 50);
        target_result.lease.reset();
        CHECK(manager.unload("target") && new_live == 0);
    }
}

void set_estimate() {
    int live = 0, loads = 0;
    ResourceManager manager(100);
    CHECK(manager.try_set_memory_estimate("missing", {10, 0, 0}) ==
          EstimateUpdateError::UnknownResource);
    CHECK(!manager.set_memory_estimate("missing", {10, 0, 0}));

    CHECK(manager.register_resource(fake("a", {120, 20, 10}, live, loads)));
    CHECK(manager.acquire("a").error == AcquireError::BudgetExceeded);

    // Lowering the estimate makes the resource fit the budget and advances admission revision.
    const auto rev0 = manager.admission().revision;
    CHECK(manager.try_set_memory_estimate("a", {50, 10, 5}) == EstimateUpdateError::None);
    CHECK(manager.admission().revision == rev0 + 1);
    auto est = manager.memory_estimate("a");
    CHECK(est && est->resident == 50 && est->initialization_extra == 10 && est->working_extra == 5);

    // No-op update must not bump admission revision.
    CHECK(manager.set_memory_estimate("a", {50, 10, 5}));
    CHECK(manager.admission().revision == rev0 + 1);

    // Raising via set_memory_estimate also works.
    CHECK(manager.try_set_memory_estimate("a", {70, 5, 10}) == EstimateUpdateError::None);
    CHECK(manager.admission().revision == rev0 + 2);
    est = manager.memory_estimate("a");
    CHECK(est && est->resident == 70 && est->initialization_extra == 5 && est->working_extra == 10);

    // Overflow rejected without modifying existing estimate or revision.
    const auto max = std::numeric_limits<Bytes>::max();
    CHECK(manager.try_set_memory_estimate("a", {max, 1, 0}) == EstimateUpdateError::Overflow);
    CHECK(manager.try_set_memory_estimate("a", {max, 0, 1}) == EstimateUpdateError::Overflow);
    CHECK(manager.admission().revision == rev0 + 2);
    est = manager.memory_estimate("a");
    CHECK(est && est->resident == 70 && est->initialization_extra == 5 && est->working_extra == 10);

    // Busy when InUse or Ready.
    auto lease = manager.acquire("a");
    CHECK(lease && manager.memory().reserved == 80);
    CHECK(manager.try_set_memory_estimate("a", {10, 0, 0}) == EstimateUpdateError::Busy);
    lease.lease.reset();
    CHECK(manager.state("a") == ResourceState::Ready);
    CHECK(manager.try_set_memory_estimate("a", {10, 0, 0}) == EstimateUpdateError::Busy);
    CHECK(manager.unload("a"));

    // Lowering estimate never replenishes physical admission credit and invalidates stale rev.
    CHECK(manager.update_admission_limit(manager.admission().revision, 25));
    const auto before = manager.admission();
    CHECK(manager.try_set_memory_estimate("a", {20, 0, 0}) == EstimateUpdateError::None);
    CHECK(manager.admission().remaining == 25);
    CHECK(!manager.update_admission_limit(before.revision, 100));
    CHECK(manager.acquire("a"));
    CHECK(manager.admission().remaining == 5);
}

void set_estimate_transitions() {
    std::latch loading(1), loaded(1), unloading(1), unloaded(1);
    ResourceManager manager(100);
    CHECK(manager.register_resource({"a", {30, 10, 5}, [&] {
                                         loading.count_down();
                                         loaded.wait();
                                         return std::make_unique<SlowDestructor>(unloading,
                                                                                 unloaded);
                                     }}));
    ResourceManager::AcquireResult res{AcquireError::Busy, {}};
    std::jthread loader([&] { res = manager.acquire("a"); });
    loading.wait();
    const auto during_load = manager.try_set_memory_estimate("a", {20, 0, 0});
    loaded.count_down();
    loader.join();
    CHECK(res && during_load == EstimateUpdateError::Busy);
    res.lease.reset();

    bool did_unload = false;
    std::jthread evictor([&] { did_unload = manager.unload("a"); });
    unloading.wait();
    const auto during_unload = manager.try_set_memory_estimate("a", {20, 0, 0});
    unloaded.count_down();
    evictor.join();
    CHECK(did_unload && during_unload == EstimateUpdateError::Busy);
    CHECK(manager.try_set_memory_estimate("a", {20, 0, 0}) == EstimateUpdateError::None);
}

void manager_stats() {
    int live = 0, loads = 0;
    ResourceManager manager(100, EvictionPolicy::LeastRecentlyUsed);
    auto s = manager.stats();
    CHECK(s.acquire_hits == 0 && s.acquire_misses == 0 && s.loads_succeeded == 0 &&
          s.loads_failed == 0 && s.evictions_lru == 0 && s.evictions_manual == 0 &&
          s.evictions_trim == 0 && s.rejections_busy == 0 && s.rejections_budget == 0 &&
          s.rejections_pressure == 0 && s.rejections_unknown == 0);

    CHECK(manager.register_resource(fake("a", {50, 10, 10}, live, loads)));
    CHECK(manager.register_resource(fake("b", {50, 10, 10}, live, loads)));
    CHECK(manager.register_resource(fake("huge", {150, 0, 0}, live, loads)));
    CHECK(manager.register_resource(
        {"bad", {20, 0, 0}, []() -> std::unique_ptr<Resource> { return nullptr; }}));
    CHECK(manager.register_resource({"bad_throw", {20, 0, 0}, []() -> std::unique_ptr<Resource> {
                                         throw std::runtime_error("factory failed");
                                     }}));

    // Unknown rejection
    CHECK(manager.acquire("missing").error == AcquireError::UnknownResource);
    // Cold load miss + Busy rejection + Warm cache hit
    {
        auto lease = manager.acquire("a");
        CHECK(lease);
        CHECK(manager.acquire("a").error == AcquireError::Busy);
    }
    {
        auto lease = manager.acquire("a");
        CHECK(lease);
    }
    // Budget rejection (huge never fits)
    CHECK(manager.acquire("huge").error == AcquireError::BudgetExceeded);
    // Load failures: both nullptr return and throwing factory increment misses and loads_failed.
    CHECK(manager.acquire("bad").error == AcquireError::LoadFailed);
    CHECK(manager.acquire("bad_throw").error == AcquireError::LoadFailed);
    // LRU eviction: acquiring "b" evicts idle "a"
    {
        auto lease = manager.acquire("b");
        CHECK(lease);
    }
    // Manual unload on loaded "b", then idempotent unload on unloaded "b" (must not increment)
    CHECK(manager.unload("b"));
    CHECK(manager.unload("b"));
    // Trim idle: load "a" and trim it
    CHECK(manager.acquire("a"));
    CHECK(manager.trim_idle() == 1);
    CHECK(manager.trim_idle() == 0);
    // Memory pressure rejection
    CHECK(manager.update_admission_limit(manager.admission().revision, 0));
    CHECK(manager.acquire("a").error == AcquireError::MemoryPressure);

    s = manager.stats();
    CHECK(s.acquire_hits == 1);
    CHECK(s.loads_succeeded == 3);
    CHECK(s.loads_failed == 2);
    CHECK(s.acquire_misses == s.loads_succeeded + s.loads_failed);
    CHECK(s.evictions_lru == 1);
    CHECK(s.evictions_manual == 1);
    CHECK(s.evictions_trim == 1);
    CHECK(s.rejections_busy == 1);
    CHECK(s.rejections_budget == 1);
    CHECK(s.rejections_pressure == 1);
    CHECK(s.rejections_unknown == 1);
    CHECK(live == 0);
}

void cancellable_factory_lifecycle() {
    int live = 0, loads = 0;
    ResourceManager manager(100, EvictionPolicy::LeastRecentlyUsed);

    // Reject specs with neither factory nor cancellable_factory, or with both set.
    CHECK(!manager.register_resource({"none", {10, 0, 0}, {}, {}}));
    CHECK(
        !manager.register_resource({"both",
                                    {10, 0, 0},
                                    [] { return std::make_unique<Resource>(); },
                                    [](std::stop_token) { return std::make_unique<Resource>(); }}));

    // Normal acquire with empty stop_token calls cancellable_factory with stop_requested == false.
    bool saw_stop = true;
    CHECK(manager.register_resource(
        {.id = "basic", .memory = {40, 10, 5}, .cancellable_factory = [&](std::stop_token stop) {
             saw_stop = stop.stop_requested();
             ++loads;
             return std::make_unique<FakeResource>(live);
         }}));
    {
        auto res = manager.acquire("basic");
        CHECK(res && !saw_stop && loads == 1 && live == 1);
    }
    CHECK(manager.state("basic") == ResourceState::Ready);

    // Pre-cancelled token returns Cancelled without invoking factory, evicting, or using credit.
    CHECK(manager.register_resource(
        {.id = "other",
         .memory = {70, 0, 0},
         .cancellable_factory = [&](std::stop_token) -> std::unique_ptr<Resource> {
             ++loads;
             return std::make_unique<FakeResource>(live);
         }}));
    CHECK(manager.update_admission_limit(manager.admission().revision, 100));
    std::stop_source pre_stopped;
    pre_stopped.request_stop();
    const auto stats_before = manager.stats();
    auto pre_res = manager.acquire("other", pre_stopped.get_token());
    CHECK(!pre_res && pre_res.error == AcquireError::Cancelled);
    CHECK(loads == 1 && manager.state("basic") == ResourceState::Ready);
    CHECK(manager.admission().remaining == 100);
    const auto stats_after = manager.stats();
    CHECK(stats_after.acquire_misses == stats_before.acquire_misses &&
          stats_after.loads_failed == stats_before.loads_failed &&
          stats_after.evictions_lru == stats_before.evictions_lru);
    CHECK(manager.update_admission_limit(manager.admission().revision, std::nullopt));
    CHECK(manager.unload("basic") && live == 0);

    // Mid-load cancellation via std::stop_callback wakes factory and aborts cleanly to Unloaded.
    std::latch entered(1);
    std::latch stop_fired(1);
    std::atomic<int> abort_loads{0};
    CHECK(manager.register_resource(
        {.id = "abortable",
         .memory = {40, 20, 10},
         .cancellable_factory = [&](std::stop_token stop) -> std::unique_ptr<Resource> {
             abort_loads.fetch_add(1, std::memory_order_relaxed);
             std::stop_callback cb(stop, [&] { stop_fired.count_down(); });
             entered.count_down();
             stop_fired.wait();
             if (stop.stop_requested()) {
                 return nullptr;
             }
             return std::make_unique<FakeResource>(live);
         }}));
    std::stop_source mid_stop;
    ResourceManager::AcquireResult mid_res{AcquireError::None, {}};
    std::jthread loader([&] { mid_res = manager.acquire("abortable", mid_stop.get_token()); });
    entered.wait();
    CHECK(manager.state("abortable") == ResourceState::Loading);
    CHECK(manager.memory().reserved == 60);
    mid_stop.request_stop();
    loader.join();
    CHECK(!mid_res && mid_res.error == AcquireError::Cancelled);
    CHECK(abort_loads.load() == 1 && live == 0 && manager.memory().reserved == 0);
    CHECK(manager.state("abortable") == ResourceState::Unloaded);

    // Throwing after stop_requested() also reports Cancelled (not LoadFailed).
    std::latch throw_entered(1), throw_stop(1);
    CHECK(manager.register_resource(
        {.id = "throwing",
         .memory = {30, 10, 5},
         .cancellable_factory = [&](std::stop_token stop) -> std::unique_ptr<Resource> {
             std::stop_callback cb(stop, [&] { throw_stop.count_down(); });
             throw_entered.count_down();
             throw_stop.wait();
             throw std::runtime_error("aborted");
         }}));
    std::stop_source throw_src;
    ResourceManager::AcquireResult throw_res{AcquireError::None, {}};
    std::jthread throw_loader(
        [&] { throw_res = manager.acquire("throwing", throw_src.get_token()); });
    throw_entered.wait();
    throw_src.request_stop();
    throw_loader.join();
    CHECK(!throw_res && throw_res.error == AcquireError::Cancelled);
    CHECK(manager.state("throwing") == ResourceState::Unloaded && manager.memory().reserved == 0);

    // Factory returning a valid resource after stop_requested() retains it Ready.
    std::latch late_entered(1), late_release(1);
    CHECK(manager.register_resource(
        {.id = "late_finish", .memory = {30, 15, 10}, .cancellable_factory = [&](std::stop_token) {
             late_entered.count_down();
             late_release.wait();
             return std::make_unique<FakeResource>(live);
         }}));
    std::stop_source late_src;
    ResourceManager::AcquireResult late_res{AcquireError::None, {}};
    std::jthread late_loader(
        [&] { late_res = manager.acquire("late_finish", late_src.get_token()); });
    late_entered.wait();
    late_src.request_stop();
    late_release.count_down();
    late_loader.join();
    CHECK(!late_res && late_res.error == AcquireError::Cancelled);
    CHECK(live == 1 && manager.state("late_finish") == ResourceState::Ready);
    CHECK(manager.memory().reserved == 30);
    {
        auto warm = manager.acquire("late_finish");
        CHECK(warm && manager.memory().reserved == 40);
    }
    CHECK(manager.unload("late_finish") && live == 0);

    // Stop requested while evict_for() is unlocking aborts before invoking the target factory.
    std::latch evict_entered(1), evict_resume(1);
    std::atomic<int> target_loads{0};
    CHECK(manager.register_resource({"victim", {60, 0, 0}, [&] {
                                         return std::make_unique<SlowDestructor>(evict_entered,
                                                                                 evict_resume);
                                     }}));
    CHECK(manager.register_resource(
        {.id = "target", .memory = {60, 0, 0}, .cancellable_factory = [&](std::stop_token) {
             target_loads.fetch_add(1, std::memory_order_relaxed);
             return std::make_unique<FakeResource>(live);
         }}));
    CHECK(manager.acquire("victim"));
    std::stop_source evict_stop;
    ResourceManager::AcquireResult evict_res{AcquireError::None, {}};
    std::jthread evict_acquirer(
        [&] { evict_res = manager.acquire("target", evict_stop.get_token()); });
    evict_entered.wait();
    evict_stop.request_stop();
    evict_resume.count_down();
    evict_acquirer.join();
    CHECK(!evict_res && evict_res.error == AcquireError::Cancelled);
    CHECK(target_loads.load() == 0 && manager.memory().reserved == 0);

    const auto final_stats = manager.stats();
    CHECK(final_stats.acquire_misses == final_stats.loads_succeeded + final_stats.loads_failed);
    CHECK(final_stats.acquire_hits == 1);
}

void shared_lease_lifecycle() {
    int live = 0, loads = 0;
    ResourceManager manager(100, EvictionPolicy::LeastRecentlyUsed);
    CHECK(manager.register_resource(fake("weights", {40, 20, 10}, live, loads)));

    // Cold load via acquire_shared, followed by concurrent second and third shared leases.
    auto s1 = manager.acquire_shared("weights");
    CHECK(s1 && s1.lease.get() != nullptr && loads == 1 && live == 1);
    CHECK(manager.state("weights") == ResourceState::InUse);
    CHECK(manager.memory().reserved == 50);

    auto s2 = manager.acquire_shared("weights");
    CHECK(s2 && s2.lease.get() == s1.lease.get() && loads == 1);
    CHECK(manager.memory().reserved == 60);

    // Exclusive acquire, unload, unregister, trim_idle, and estimate updates are blocked.
    CHECK(manager.acquire("weights").error == AcquireError::Busy);
    CHECK(manager.try_unload("weights") == UnloadError::Busy);
    CHECK(manager.try_unregister("weights") == UnregisterError::Busy);
    CHECK(manager.try_set_memory_estimate("weights", {20, 0, 0}) == EstimateUpdateError::Busy);
    CHECK(manager.trim_idle() == 0);

    // Admission update accounts for all active shared leases (2 * working_extra = 20).
    const auto adm = manager.update_admission_limit(manager.admission().revision, 100);
    CHECK(adm && adm->remaining == 80);
    CHECK(manager.update_admission_limit(manager.admission().revision, std::nullopt));

    // Releasing one shared lease keeps resource InUse and drops working_extra by 10.
    s1.lease.reset();
    CHECK(manager.state("weights") == ResourceState::InUse);
    CHECK(manager.memory().reserved == 50);
    CHECK(manager.acquire("weights").error == AcquireError::Busy);

    // Releasing the last shared lease transitions to Ready and enables exclusive acquire.
    s2.lease.reset();
    CHECK(manager.state("weights") == ResourceState::Ready);
    CHECK(manager.memory().reserved == 40);

    // Exclusive lease blocks acquire_shared().
    {
        auto excl = manager.acquire("weights");
        CHECK(excl && manager.state("weights") == ResourceState::InUse);
        CHECK(manager.acquire_shared("weights").error == AcquireError::Busy);
    }
    CHECK(manager.state("weights") == ResourceState::Ready);
    CHECK(manager.unload("weights") && live == 0);

    // Pre-cancelled stop_token returns Cancelled without loading.
    std::stop_source stopped;
    stopped.request_stop();
    auto cancelled = manager.acquire_shared("weights", stopped.get_token());
    CHECK(!cancelled && cancelled.error == AcquireError::Cancelled && loads == 1);

    // Mid-load cancellation on acquire_shared aborts cleanly to Unloaded.
    std::latch sh_entered(1), sh_stop_fired(1);
    CHECK(manager.register_resource(
        {.id = "sh_abort",
         .memory = {30, 15, 5},
         .cancellable_factory = [&](std::stop_token stop) -> std::unique_ptr<Resource> {
             std::stop_callback cb(stop, [&] { sh_stop_fired.count_down(); });
             sh_entered.count_down();
             sh_stop_fired.wait();
             return stop.stop_requested() ? nullptr : std::make_unique<FakeResource>(live);
         }}));
    std::stop_source sh_abort_src;
    ResourceManager::SharedAcquireResult sh_abort_res{AcquireError::None, {}};
    std::jthread sh_loader(
        [&] { sh_abort_res = manager.acquire_shared("sh_abort", sh_abort_src.get_token()); });
    sh_entered.wait();
    CHECK(manager.state("sh_abort") == ResourceState::Loading);
    sh_abort_src.request_stop();
    sh_loader.join();
    CHECK(!sh_abort_res && sh_abort_res.error == AcquireError::Cancelled);
    CHECK(manager.state("sh_abort") == ResourceState::Unloaded && manager.memory().reserved == 0);

    // Late-stop on acquire_shared retains completed resource in Ready state without leaking.
    std::latch sh_late_entered(1), sh_late_release(1);
    CHECK(manager.register_resource(
        {.id = "sh_late", .memory = {30, 15, 5}, .cancellable_factory = [&](std::stop_token) {
             sh_late_entered.count_down();
             sh_late_release.wait();
             return std::make_unique<FakeResource>(live);
         }}));
    std::stop_source sh_late_src;
    ResourceManager::SharedAcquireResult sh_late_res{AcquireError::None, {}};
    std::jthread sh_late_loader(
        [&] { sh_late_res = manager.acquire_shared("sh_late", sh_late_src.get_token()); });
    sh_late_entered.wait();
    sh_late_src.request_stop();
    sh_late_release.count_down();
    sh_late_loader.join();
    CHECK(!sh_late_res && sh_late_res.error == AcquireError::Cancelled);
    CHECK(live == 1 && manager.state("sh_late") == ResourceState::Ready);
    CHECK(manager.memory().reserved == 30);
    CHECK(manager.unload("sh_late") && live == 0);

    // Multiple SharedLeases can safely outlive manager destruction concurrently.
    int outlive_live = 0, outlive_loads = 0;
    ResourceManager::SharedLease kept1;
    ResourceManager::SharedLease kept2;
    {
        ResourceManager temp(100);
        CHECK(temp.register_resource(fake("w", {30, 0, 5}, outlive_live, outlive_loads)));
        auto a = temp.acquire_shared("w");
        auto b = temp.acquire_shared("w");
        CHECK(a && b && outlive_live == 1);
        kept1 = std::move(a.lease);
        kept2 = std::move(b.lease);
    }
    CHECK(outlive_live == 1);
    std::latch release_gate(2);
    std::jthread t1([&] {
        release_gate.arrive_and_wait();
        kept1.reset();
    });
    std::jthread t2([&] {
        release_gate.arrive_and_wait();
        kept2.reset();
    });
    t1.join();
    t2.join();
    CHECK(outlive_live == 0 && outlive_loads == 1);
}

void pinning_and_eviction_weights() {
    int live = 0, loads = 0;
    ResourceManager manager(100, EvictionPolicy::LeastRecentlyUsed);

    CHECK(!manager.set_pinned("missing", true));
    CHECK(!manager.is_pinned("missing").has_value());
    CHECK(!manager.set_eviction_weight("missing", 5));
    CHECK(!manager.eviction_weight("missing").has_value());

    // Register with explicit ResourceSpec weight and pinned defaults/overrides.
    CHECK(manager.register_resource({.id = "pinned_base",
                                     .memory = {40, 0, 0},
                                     .factory =
                                         [&] {
                                             ++loads;
                                             return std::make_unique<FakeResource>(live);
                                         },
                                     .eviction_weight = 1,
                                     .pinned = true}));
    CHECK(manager.register_resource(fake("heavy_old", {30, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("light_new", {30, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("incoming", {30, 0, 0}, live, loads)));
    CHECK(manager.register_resource(fake("too_big", {70, 0, 0}, live, loads)));

    CHECK(manager.is_pinned("pinned_base") == true);
    CHECK(manager.is_pinned("heavy_old") == false);
    CHECK(manager.eviction_weight("heavy_old") == 1);

    CHECK(manager.set_eviction_weight("heavy_old", 10));
    CHECK(manager.set_eviction_weight("light_new", 0));
    CHECK(manager.eviction_weight("heavy_old") == 10);
    CHECK(manager.eviction_weight("light_new") == 0);

    // Load pinned_base (oldest), heavy_old (middle, weight 10), light_new (newest, weight 0).
    CHECK(manager.acquire("pinned_base"));
    CHECK(manager.acquire("heavy_old"));
    CHECK(manager.acquire("light_new"));
    CHECK(manager.memory().reserved == 100);

    // "too_big" needs 70, but only 60 is unpinned -> BudgetExceeded without evicting anything!
    CHECK(manager.acquire("too_big").error == AcquireError::BudgetExceeded);
    CHECK(manager.state("pinned_base") == ResourceState::Ready);
    CHECK(manager.state("heavy_old") == ResourceState::Ready);
    CHECK(manager.state("light_new") == ResourceState::Ready);

    // "incoming" needs 30 -> must evict "light_new" (weight 0) despite being newer than
    // "heavy_old" (weight 10) and "pinned_base" (pinned).
    CHECK(manager.acquire("incoming"));
    CHECK(manager.state("light_new") == ResourceState::Unloaded);
    CHECK(manager.state("heavy_old") == ResourceState::Ready);
    CHECK(manager.state("pinned_base") == ResourceState::Ready);

    // Equal weights fall back to deterministic LRU: lower heavy_old weight to 1 (same as
    // incoming), then acquire light_new -> evicts older heavy_old, keeping newer incoming.
    CHECK(manager.set_eviction_weight("heavy_old", 1));
    CHECK(manager.acquire("light_new"));
    CHECK(manager.state("heavy_old") == ResourceState::Unloaded);
    CHECK(manager.state("incoming") == ResourceState::Ready);
    CHECK(manager.state("pinned_base") == ResourceState::Ready);

    // trim_idle() evicts unpinned idle resources and preserves pinned_base.
    CHECK(manager.trim_idle() == 2);
    CHECK(manager.state("pinned_base") == ResourceState::Ready);
    CHECK(manager.memory().reserved == 40);

    // Explicit unload() still unloads an idle pinned resource while preserving pinned metadata.
    CHECK(manager.unload("pinned_base"));
    CHECK(manager.state("pinned_base") == ResourceState::Unloaded);
    CHECK(manager.is_pinned("pinned_base") == true);

    // Reload, unpin, and verify trim_idle() now reclaims it.
    CHECK(manager.acquire("pinned_base"));
    CHECK(manager.set_pinned("pinned_base", false));
    CHECK(manager.trim_idle() == 1);
    CHECK(live == 0 && manager.memory().reserved == 0);
}

}  // namespace

int main(int argc, char** argv) {
    const std::map<std::string, void (*)()> tests{
        {"reservation", reservation},
        {"overflow", overflow},
        {"move", move},
        {"lifetime", lifetime},
        {"concurrency", concurrency},
        {"lifecycle", lifecycle},
        {"busy", busy},
        {"budget", budget},
        {"failure", failure},
        {"trim", trim},
        {"loading_transition", loading_transition},
        {"unloading_transition", unloading_transition},
        {"lru_eviction", lru_eviction},
        {"eviction_protection", eviction_protection},
        {"concurrent_acquire", concurrent_acquire},
        {"cross_thread_lease", cross_thread_lease},
        {"concurrent_lifetime", concurrent_lifetime},
        {"multi_eviction", multi_eviction},
        {"concurrent_budget", concurrent_budget},
        {"lru_deterministic_order", lru_deterministic_order},
        {"batch_eviction_atomic", batch_eviction_atomic},
        {"trim_idle_batch_atomic", trim_idle_batch_atomic},
        {"unregister_lifecycle", unregister_lifecycle},
        {"unregister_transitions", unregister_transitions},
        {"unregister_during_eviction", unregister_during_eviction},
        {"set_estimate", set_estimate},
        {"set_estimate_transitions", set_estimate_transitions},
        {"manager_stats", manager_stats},
        {"cancellable_factory_lifecycle", cancellable_factory_lifecycle},
        {"shared_lease_lifecycle", shared_lease_lifecycle},
        {"pinning_and_eviction_weights", pinning_and_eviction_weights}};
    try {
        if (argc != 2 || !tests.contains(argv[1])) {
            return 2;
        }
        tests.at(argv[1])();
        std::cout << "PASS " << argv[1] << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}

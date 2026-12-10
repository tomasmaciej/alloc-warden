#include <atomic>
#include <chrono>
#include <iostream>
#include <latch>
#include <limits>
#include <map>
#include <stdexcept>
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
        {"trim_idle_batch_atomic", trim_idle_batch_atomic}};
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

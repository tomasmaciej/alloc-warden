#include <atomic>
#include <iostream>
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
    CHECK(manager.register_resource(fake("huge", {max, 1, 0}, live, loads)));
    CHECK(manager.acquire("huge").error == AcquireError::BudgetExceeded);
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
}  // namespace

int main(int argc, char** argv) {
    const std::map<std::string, void (*)()> tests{{"reservation", reservation},
                                                  {"overflow", overflow},
                                                  {"move", move},
                                                  {"lifetime", lifetime},
                                                  {"concurrency", concurrency},
                                                  {"lifecycle", lifecycle},
                                                  {"busy", busy},
                                                  {"budget", budget},
                                                  {"failure", failure},
                                                  {"trim", trim}};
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

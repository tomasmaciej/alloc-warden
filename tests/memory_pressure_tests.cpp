#include <atomic>
#include <functional>
#include <iostream>
#include <latch>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "alloc_warden/memory_pressure.hpp"
#include "alloc_warden/task_scheduler.hpp"

namespace {
using namespace alloc_warden;
using namespace std::chrono_literals;

#define CHECK(expr)                                           \
    do {                                                      \
        if (!(expr)) {                                        \
            throw std::runtime_error("Check failed: " #expr); \
        }                                                     \
    } while (false)

class MockProbe final : public MemoryProbe {
   public:
    std::optional<Bytes> available = 100;
    std::optional<Bytes> total = 1000;
    std::chrono::milliseconds age{0};
    std::function<void()> during_sample;

    MemoryObservation sample(MemoryDetail detail) const override {
        if (during_sample) {
            during_sample();
        }
        MemoryObservation result;
        result.device = {total, available};
        result.detail = detail;
        result.sampled_at = std::chrono::steady_clock::now() - age;
        return result;
    }
};

class TestResource final : public Resource {};

void add(ResourceManager& manager, std::string id, MemoryEstimate estimate) {
    CHECK(manager.register_resource(
        {std::move(id), estimate, [] { return std::make_unique<TestResource>(); }}));
}

MemoryPressureController controller(bool trim = true) {
    return MemoryPressureController({.safety_reserve = 20,
                                     .low_headroom = 30,
                                     .max_sample_age = 1000ms,
                                     .trim_on_critical = trim});
}

void pressure_disabled() {
    ResourceManager manager(100);
    add(manager, "a", {50, 0, 0});
    CHECK(!manager.admission().remaining);
    CHECK(manager.acquire("a"));
    CHECK(manager.update_admission_limit(manager.admission().revision, 0));
    CHECK(manager.acquire("a").error == AcquireError::MemoryPressure);
    CHECK(manager.update_admission_limit(manager.admission().revision, std::nullopt));
    CHECK(manager.acquire("a"));
}

void pressure_classification() {
    ResourceManager manager(1000);
    MockProbe probe;
    auto control = controller();
    auto result = control.refresh(manager, probe);
    CHECK(result.pressure == MemoryPressure::Normal && result.observed_headroom == 80);
    CHECK(result.applied && result.applied->remaining == 80);
    probe.available = 49;
    result = control.refresh(manager, probe);
    CHECK(result.pressure == MemoryPressure::Low && result.observed_headroom == 29);
    probe.available = 50;
    CHECK(control.refresh(manager, probe).pressure == MemoryPressure::Normal);
    probe.available = 20;
    result = control.refresh(manager, probe);
    CHECK(result.pressure == MemoryPressure::Critical && result.applied->remaining == 0);
    probe.available = 0;
    CHECK(control.refresh(manager, probe).pressure == MemoryPressure::Critical);
    CHECK(manager.memory().budget == 1000 && manager.memory().reserved == 0);
}

void pressure_unknown() {
    ResourceManager manager(100);
    add(manager, "a", {0, 0, 0});
    MockProbe probe;
    auto control = controller();
    probe.available.reset();
    auto result = control.refresh(manager, probe);
    CHECK(result.pressure == MemoryPressure::Unknown && result.applied->remaining == 0);
    CHECK(manager.acquire("a").error == AcquireError::MemoryPressure);
    probe.available = 1001;
    CHECK(control.refresh(manager, probe).pressure == MemoryPressure::Unknown);
    probe.available = 100;
    probe.age = 2000ms;
    CHECK(control.refresh(manager, probe).pressure == MemoryPressure::Unknown);
    probe.age = -1000ms;
    CHECK(control.refresh(manager, probe).pressure == MemoryPressure::Unknown);
    probe.age = 0ms;
    probe.total.reset();
    CHECK(control.refresh(manager, probe).pressure == MemoryPressure::Normal);
    CHECK(manager.acquire("a"));
}

void pressure_credit() {
    ResourceManager manager(1000);
    add(manager, "a", {40, 20, 10});
    add(manager, "b", {20, 0, 0});
    MockProbe probe;
    auto control = controller();
    CHECK(control.refresh(manager, probe).applied->remaining == 80);
    auto a = manager.acquire("a");
    CHECK(a && manager.admission().remaining == 20);
    CHECK(manager.memory().reserved == 50);
    a.lease.reset();
    CHECK(manager.admission().remaining == 20);
    CHECK(manager.acquire("a"));
    CHECK(manager.admission().remaining == 10);
    CHECK(manager.acquire("b").error == AcquireError::MemoryPressure);
    CHECK(manager.unload("a"));
    CHECK(manager.admission().remaining == 10);
    CHECK(control.refresh(manager, probe).applied->remaining == 80);
    CHECK(manager.acquire("b"));
}

void pressure_logical_budget() {
    ResourceManager manager(50, EvictionPolicy::LeastRecentlyUsed);
    add(manager, "a", {40, 0, 0});
    add(manager, "b", {40, 0, 0});
    add(manager, "c", {60, 0, 0});
    MockProbe probe;
    auto control = controller();
    CHECK(control.refresh(manager, probe).applied->remaining == 80);
    CHECK(manager.acquire("c").error == AcquireError::BudgetExceeded);
    CHECK(manager.admission().remaining == 80);
    CHECK(manager.acquire("a"));
    CHECK(manager.acquire("b"));
    CHECK(manager.state("a") == ResourceState::Unloaded);
    CHECK(manager.admission().remaining == 0);
    CHECK(manager.acquire("a").error == AcquireError::MemoryPressure);
    CHECK(manager.state("b") == ResourceState::Ready);
    CHECK(manager.memory().budget == 50);
}

void pressure_trim() {
    ResourceManager manager(1000);
    add(manager, "active", {100, 0, 10});
    add(manager, "idle", {100, 0, 0});
    auto active = manager.acquire("active");
    CHECK(active && manager.acquire("idle"));
    MockProbe probe;
    probe.available = 10;
    auto result = controller(false).refresh(manager, probe);
    CHECK(result.evicted == 0 && manager.state("idle") == ResourceState::Ready);
    result = controller().refresh(manager, probe);
    CHECK(result.evicted == 1 && manager.state("idle") == ResourceState::Unloaded);
    CHECK(manager.state("active") == ResourceState::InUse && active.lease.get());
    CHECK(manager.memory().reserved == 110 && manager.admission().remaining == 0);
    active.lease.reset();
    CHECK(manager.state("active") == ResourceState::Ready);
    CHECK(manager.acquire("active").error == AcquireError::MemoryPressure);
    probe.available = 100;
    CHECK(controller().refresh(manager, probe).applied->remaining == 80);
    CHECK(manager.acquire("active"));
}

void pressure_inflight() {
    ResourceManager manager(1000);
    add(manager, "a", {100, 0, 25});
    auto a = manager.acquire("a");
    CHECK(a);
    MockProbe probe;
    CHECK(controller().refresh(manager, probe).applied->remaining == 55);
    a.lease.reset();
    CHECK(manager.admission().remaining == 55);
    CHECK(controller().refresh(manager, probe).applied->remaining == 80);
    std::latch entered(1), proceed(1);
    CHECK(manager.register_resource({"loading", {30, 20, 10}, [&] {
                                         entered.count_down();
                                         proceed.wait();
                                         return std::make_unique<TestResource>();
                                     }}));
    std::jthread worker([&] { (void)manager.acquire("loading"); });
    entered.wait();
    const auto result = controller().refresh(manager, probe);
    proceed.count_down();
    worker.join();
    CHECK(result.applied && result.applied->remaining == 30);
    CHECK(manager.admission().remaining == 30);
}

void pressure_failed_factory() {
    ResourceManager manager(1000);
    CHECK(manager.register_resource({"bad", {30, 10, 0}, []() -> std::unique_ptr<Resource> {
                                         throw std::runtime_error("factory failure");
                                     }}));
    MockProbe probe;
    CHECK(controller().refresh(manager, probe).applied->remaining == 80);
    CHECK(manager.acquire("bad").error == AcquireError::LoadFailed);
    CHECK(manager.memory().reserved == 0 && manager.admission().remaining == 40);
    CHECK(manager.acquire("bad").error == AcquireError::LoadFailed);
    CHECK(manager.acquire("bad").error == AcquireError::MemoryPressure);
}

void pressure_sample_race() {
    ResourceManager manager(1000);
    add(manager, "a", {30, 0, 0});
    MockProbe probe;
    CHECK(controller().refresh(manager, probe).applied->remaining == 80);
    probe.during_sample = [&] { CHECK(manager.acquire("a")); };
    const auto result = controller().refresh(manager, probe);
    CHECK(!result.applied && manager.admission().remaining == 50);
    probe.during_sample = [&] {
        CHECK(manager.update_admission_limit(manager.admission().revision, 0));
    };
    CHECK(!controller().refresh(manager, probe).applied);
    CHECK(manager.admission().remaining == 0);
    probe.during_sample = {};
    CHECK(controller().refresh(manager, probe).applied);
    auto active = manager.acquire("a");
    CHECK(active);
    probe.during_sample = [&] { active.lease.reset(); };
    CHECK(!controller().refresh(manager, probe).applied);
}

void pressure_parallel() {
    ResourceManager manager(1000);
    for (int i = 0; i < 16; ++i) {
        add(manager, std::to_string(i), {10, 0, 0});
    }
    MockProbe probe;
    CHECK(controller().refresh(manager, probe).applied->remaining == 80);
    std::atomic<int> admitted{0}, refused{0};
    {
        std::vector<std::jthread> workers;
        for (int i = 0; i < 16; ++i) {
            workers.emplace_back([&, i] {
                auto result = manager.acquire(std::to_string(i));
                if (result) {
                    ++admitted;
                } else if (result.error == AcquireError::MemoryPressure) {
                    ++refused;
                }
            });
        }
    }
    CHECK(admitted == 8 && refused == 8);
    CHECK(manager.memory().reserved == 80 && manager.admission().remaining == 0);
}

void pressure_scheduler() {
    auto manager = std::make_shared<ResourceManager>(1000);
    add(*manager, "a", {100, 0, 0});
    MockProbe probe;
    CHECK(controller().refresh(*manager, probe).applied->remaining == 80);
    TaskScheduler scheduler(manager);
    std::atomic<bool> called{false};
    auto task = scheduler.submit("a", [&](Resource&, std::stop_token) { called = true; });
    const auto result = task.result().get();
    CHECK(result.status == TaskStatus::ResourceUnavailable);
    CHECK(result.acquire_error == AcquireError::MemoryPressure);
    CHECK(!called);
}

void pressure_limits() {
    const Bytes max_bytes = std::numeric_limits<Bytes>::max();
    ResourceManager manager(max_bytes - 1);
    CHECK(!manager.register_resource(
        {"overflow", {max_bytes, 1, 0}, [] { return std::make_unique<TestResource>(); }}));
    add(manager, "a", {max_bytes, 0, 0});
    MockProbe probe;
    probe.available = max_bytes;
    probe.total = probe.available;
    auto control = MemoryPressureController({.safety_reserve = 0, .low_headroom = max_bytes});
    CHECK(control.refresh(manager, probe).applied->remaining == probe.available);
    CHECK(manager.acquire("a").error == AcquireError::BudgetExceeded);
    CHECK(manager.admission().remaining == probe.available);
    bool threw = false;
    try {
        (void)MemoryPressureController({.max_sample_age = 0ms});
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
    probe.during_sample = [] { throw std::runtime_error("sample failed"); };
    const auto before = manager.admission();
    threw = false;
    try {
        (void)control.refresh(manager, probe);
    } catch (const std::runtime_error&) {
        threw = true;
    }
    CHECK(threw && manager.admission().revision != before.revision);
    CHECK(manager.admission().remaining == 0);
}

void pressure_extreme_timestamp() {
    struct FixedTimestampProbe final : MemoryProbe {
        std::chrono::steady_clock::time_point ts{};
        MemoryObservation sample(MemoryDetail detail) const override {
            MemoryObservation obs;
            obs.device = {1000, 500};
            obs.detail = detail;
            obs.sampled_at = ts;
            return obs;
        }
    };
    ResourceManager manager(1000);
    FixedTimestampProbe probe;
    probe.ts = std::chrono::steady_clock::time_point{std::chrono::steady_clock::duration::min()};
    const auto max_rep_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::duration::max());
    MemoryPressureController control(
        {.safety_reserve = 20, .low_headroom = 30, .max_sample_age = max_rep_ms});
    // Elapsed time from duration::min() to positive now exceeds duration::max() -> stale/Unknown.
    const auto result = control.refresh(manager, probe);
    CHECK(result.pressure == MemoryPressure::Unknown);
    CHECK(result.applied && result.applied->remaining == 0);
}

}  // namespace

int main(int argc, char** argv) {
    const std::map<std::string, void (*)()> tests{
        {"pressure_disabled", pressure_disabled},
        {"pressure_classification", pressure_classification},
        {"pressure_unknown", pressure_unknown},
        {"pressure_credit", pressure_credit},
        {"pressure_logical_budget", pressure_logical_budget},
        {"pressure_trim", pressure_trim},
        {"pressure_inflight", pressure_inflight},
        {"pressure_failed_factory", pressure_failed_factory},
        {"pressure_sample_race", pressure_sample_race},
        {"pressure_parallel", pressure_parallel},
        {"pressure_scheduler", pressure_scheduler},
        {"pressure_limits", pressure_limits},
        {"pressure_extreme_timestamp", pressure_extreme_timestamp},
    };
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

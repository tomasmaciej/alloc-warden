#include <array>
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

void pressure_hysteresis_transitions() {
    ResourceManager manager(1000);
    add(manager, "idle", {30, 0, 0});
    MockProbe probe;
    MemoryPressureController control({.safety_reserve = 20,
                                      .low_headroom = 30,
                                      .max_sample_age = 1000ms,
                                      .trim_on_critical = true,
                                      .hysteresis = 10});

    CHECK(control.last_pressure() == MemoryPressure::Unknown);

    // Initial Normal -> Low at raw headroom < 30 (available = 49).
    probe.available = 50;
    auto r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Normal && r.observed_headroom == 30);
    CHECK(control.last_pressure() == MemoryPressure::Normal);

    probe.available = 49;
    r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Low && r.observed_headroom == 29);

    // Oscillating above base low threshold (50..59) stays Low until >= 20 + 30 + 10 = 60.
    probe.available = 50;
    r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Low && r.observed_headroom == 30);
    probe.available = 59;
    r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Low && r.observed_headroom == 39);
    probe.available = 60;
    r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Normal && r.observed_headroom == 40);

    // Drop into Critical at available <= 20; load an idle resource first to verify trim.
    CHECK(manager.acquire("idle"));
    CHECK(manager.state("idle") == ResourceState::Ready);
    probe.available = 20;
    r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Critical && r.observed_headroom == 0);
    CHECK(r.evicted == 1 && manager.admission().remaining == 0);

    // Bouncing into (20, 30] remains Critical with gate closed (no oscillation).
    probe.available = 25;
    r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Critical && r.observed_headroom == 0);
    CHECK(manager.admission().remaining == 0);
    probe.available = 30;
    r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Critical && r.observed_headroom == 0);

    // Crossing safety_reserve + hysteresis (31) exits Critical into Low (headroom = 11 < 40).
    probe.available = 31;
    r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Low && r.observed_headroom == 11);
    CHECK(manager.admission().remaining == 11);

    // Direct recovery from Critical -> Normal requires headroom >= low_headroom + hysteresis (60).
    probe.available = 20;
    CHECK(control.refresh(manager, probe).pressure == MemoryPressure::Critical);
    probe.available = 59;
    r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Low && r.observed_headroom == 39);

    probe.available = 20;
    CHECK(control.refresh(manager, probe).pressure == MemoryPressure::Critical);
    probe.available = 60;
    r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Normal && r.observed_headroom == 40);
}

void pressure_hysteresis_edge_cases() {
    ResourceManager manager(1000);
    add(manager, "a", {10, 0, 0});
    MockProbe probe;

    // 1. Stale/Unknown and superseded refreshes must NOT clear hysteresis memory.
    MemoryPressureController control({.safety_reserve = 20,
                                      .low_headroom = 30,
                                      .max_sample_age = 1000ms,
                                      .trim_on_critical = false,
                                      .hysteresis = 15});
    probe.available = 20;
    CHECK(control.refresh(manager, probe).pressure == MemoryPressure::Critical);

    probe.age = 5000ms;  // Stale -> Unknown, gate closes, last_pressure stays Critical.
    auto r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Unknown && r.applied->remaining == 0);
    CHECK(control.last_pressure() == MemoryPressure::Critical);

    // Next valid sample inside Critical hysteresis band (20 + 15 = 35) stays Critical.
    probe.age = 0ms;
    probe.available = 35;
    r = control.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Critical && r.observed_headroom == 0);

    // Superseded refresh with high headroom must not advance last_pressure to Normal.
    probe.available = 500;
    probe.during_sample = [&] {
        CHECK(manager.update_admission_limit(manager.admission().revision, 0));
    };
    r = control.refresh(manager, probe);
    CHECK(!r.applied && control.last_pressure() == MemoryPressure::Critical);
    probe.during_sample = {};

    // Copy preserves hysteresis state.
    MemoryPressureController copy = control;
    probe.available = 35;
    CHECK(copy.refresh(manager, probe).pressure == MemoryPressure::Critical);

    // 2. low_headroom == 0 exits Critical straight to Normal once > safety_reserve + hysteresis.
    MemoryPressureController no_low({.safety_reserve = 20,
                                     .low_headroom = 0,
                                     .max_sample_age = 1000ms,
                                     .trim_on_critical = false,
                                     .hysteresis = 10});
    probe.available = 20;
    CHECK(no_low.refresh(manager, probe).pressure == MemoryPressure::Critical);
    probe.available = 30;
    CHECK(no_low.refresh(manager, probe).pressure == MemoryPressure::Critical);
    probe.available = 31;
    r = no_low.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Normal && r.observed_headroom == 11);

    // 3. Extreme hysteresis (UINT64_MAX) never overflows uint64_t arithmetic.
    const Bytes max_bytes = std::numeric_limits<Bytes>::max();
    MemoryPressureController extreme({.safety_reserve = 20,
                                      .low_headroom = 30,
                                      .max_sample_age = 1000ms,
                                      .trim_on_critical = false,
                                      .hysteresis = max_bytes});
    probe.total = max_bytes;
    probe.available = 20;
    CHECK(extreme.refresh(manager, probe).pressure == MemoryPressure::Critical);
    probe.available = max_bytes;
    r = extreme.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Critical && r.observed_headroom == 0);

    // Low with extreme hysteresis also cannot overflow when checking recovery to Normal.
    MemoryPressureController extreme_low({.safety_reserve = 20,
                                          .low_headroom = 30,
                                          .max_sample_age = 1000ms,
                                          .trim_on_critical = false,
                                          .hysteresis = max_bytes});
    probe.available = 40;
    CHECK(extreme_low.refresh(manager, probe).pressure == MemoryPressure::Low);
    probe.available = max_bytes;
    r = extreme_low.refresh(manager, probe);
    CHECK(r.applied && r.pressure == MemoryPressure::Low && r.observed_headroom == max_bytes - 20);
}

void pressure_hysteresis_concurrent_refresh() {
    struct AlternatingProbe final : MemoryProbe {
        mutable std::atomic<std::uint64_t> seq{0};
        MemoryObservation sample(MemoryDetail detail) const override {
            static constexpr std::array<Bytes, 4> kValues = {15, 25, 45, 80};
            const auto n = seq.fetch_add(1, std::memory_order_relaxed);
            MemoryObservation obs;
            obs.detail = detail;
            obs.device.total = 1000;
            obs.device.available = kValues[n % kValues.size()];
            obs.sampled_at = std::chrono::steady_clock::now();
            return obs;
        }
    };

    ResourceManager manager(1000);
    AlternatingProbe probe;
    MemoryPressureController control({.safety_reserve = 20,
                                      .low_headroom = 30,
                                      .max_sample_age = 5000ms,
                                      .trim_on_critical = false,
                                      .hysteresis = 10});

    std::atomic<int> applied_count{0};
    std::latch start(4);
    std::vector<std::jthread> workers;
    workers.reserve(4);
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&] {
            start.arrive_and_wait();
            for (int i = 0; i < 60; ++i) {
                const auto r = control.refresh(manager, probe);
                if (r.applied) {
                    applied_count.fetch_add(1, std::memory_order_relaxed);
                }
                const auto lp = control.last_pressure();
                CHECK(lp == MemoryPressure::Unknown || lp == MemoryPressure::Normal ||
                      lp == MemoryPressure::Low || lp == MemoryPressure::Critical);
            }
        });
    }
    workers.clear();
    CHECK(applied_count.load() > 0);
    CHECK(control.last_pressure() != MemoryPressure::Unknown);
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
        {"pressure_hysteresis_transitions", pressure_hysteresis_transitions},
        {"pressure_hysteresis_edge_cases", pressure_hysteresis_edge_cases},
        {"pressure_hysteresis_concurrent_refresh", pressure_hysteresis_concurrent_refresh},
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

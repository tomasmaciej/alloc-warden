#include <array>
#include <chrono>
#include <iostream>
#include <latch>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>

#include "alloc_warden/memory_calibration.hpp"
#include "alloc_warden/resource_manager.hpp"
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

MemoryObservation sample(Bytes pss, int time) {
    MemoryObservation observation;
    observation.process.proportional = pss;
    observation.process.resident = pss;
    observation.process.resident_source = ResidentMemorySource::SmapsRollup;
    observation.sampled_at =
        std::chrono::steady_clock::time_point{1s} + std::chrono::milliseconds(time);
    return observation;
}

struct Samples {
    MemoryObservation baseline = sample(200, 1);
    std::array<MemoryObservation, 2> loading{sample(1900, 2), sample(1300, 3)};
    MemoryObservation resident = sample(1600, 4);
    std::array<MemoryObservation, 2> working{sample(1800, 5), sample(1700, 6)};
    MemoryCalibrationRun run() const {
        return {baseline, loading, resident, working};
    }
};

void equal(MemoryEstimate actual, Bytes resident, Bytes initialization, Bytes working) {
    CHECK(actual.resident == resident);
    CHECK(actual.initialization_extra == initialization);
    CHECK(actual.working_extra == working);
}

class TestResource final : public Resource {};

void add(ResourceManager& manager, const std::string& id, MemoryEstimate estimate) {
    CHECK(
        manager.register_resource({id, estimate, [] { return std::make_unique<TestResource>(); }}));
}

void calibration_pss() {
    Samples s;
    s.loading[0].process.resident = 9999;
    s.working[0].process.peak_resident = 99999;
    const auto result = calibrate_memory(s.run(), {});
    CHECK(result.error == CalibrationError::None && result.observed && result.recommended);
    equal(*result.observed, 1400, 300, 200);
    equal(*result.recommended, 1680, 360, 240);
}

void calibration_rss() {
    Samples s;
    s.baseline.process.proportional.reset();
    const MemoryCalibrationOptions options{CalibrationMetric::Resident, 0};
    auto result = calibrate_memory(s.run(), {}, options);
    CHECK(result.recommended);
    equal(*result.recommended, 1400, 300, 200);
    s.loading[1].process.resident_source = ResidentMemorySource::ProcessStatus;
    CHECK(calibrate_memory(s.run(), {}, options).error == CalibrationError::InconsistentSource);
    s.loading[1].process.resident_source = ResidentMemorySource::SmapsRollup;
    s.working[1].process.resident.reset();
    CHECK(calibrate_memory(s.run(), {}, options).error == CalibrationError::MissingMetric);
}

void calibration_missing() {
    Samples s;
    auto run = s.run();
    run.loading = {};
    CHECK(calibrate_memory(run, {}).error == CalibrationError::MissingSamples);
    run = s.run();
    run.working = {};
    CHECK(calibrate_memory(run, {}).error == CalibrationError::MissingSamples);
    s.working[0].process.proportional.reset();
    auto result = calibrate_memory(s.run(), {});
    CHECK(result.error == CalibrationError::MissingMetric && !result.observed &&
          !result.recommended);
    CHECK(calibrate_memory(s.run(), {}, {static_cast<CalibrationMetric>(99), 0}).error ==
          CalibrationError::InvalidMetric);
}

void calibration_chronology() {
    Samples s;
    s.loading[1].sampled_at = s.baseline.sampled_at;
    CHECK(calibrate_memory(s.run(), {}).error == CalibrationError::InvalidChronology);
    s = Samples{};
    s.resident.sampled_at = s.working[1].sampled_at;
    CHECK(calibrate_memory(s.run(), {}).error == CalibrationError::InvalidChronology);
    s = Samples{};
    s.baseline.sampled_at = {};
    CHECK(calibrate_memory(s.run(), {}).error == CalibrationError::InvalidChronology);
}

void calibration_floors() {
    Samples s;
    auto result = calibrate_memory(s.run(), {2000, 10, 500});
    CHECK(result.recommended);
    equal(*result.recommended, 2000, 360, 500);
    s.baseline = sample(300, 1);
    s.loading = {sample(310, 2), sample(250, 3)};
    s.resident = sample(200, 4);
    s.working = {sample(180, 5), sample(190, 6)};
    result = calibrate_memory(s.run(), {20, 20, 20}, {CalibrationMetric::Proportional, 0});
    CHECK(result.recommended && result.observed);
    equal(*result.observed, 0, 10, 0);
    equal(*result.recommended, 20, 20, 20);
}

void calibration_rounding() {
    Samples s;
    s.baseline = sample(0, 1);
    s.loading = {sample(2, 2), sample(1, 3)};
    s.resident = sample(1, 4);
    s.working = {sample(2, 5), sample(1, 6)};
    auto result = calibrate_memory(s.run(), {}, {CalibrationMetric::Proportional, 1});
    CHECK(result.recommended);
    equal(*result.recommended, 2, 2, 2);
    result = calibrate_memory(s.run(), {}, {CalibrationMetric::Proportional, 0});
    CHECK(result.recommended);
    equal(*result.recommended, 1, 1, 1);
}

void calibration_overflow() {
    Samples s;
    const auto max = std::numeric_limits<Bytes>::max();
    s.baseline = sample(0, 1);
    s.loading = {sample(max, 2), sample(max, 3)};
    s.resident = sample(max, 4);
    s.working = {sample(max, 5), sample(max, 6)};
    auto result = calibrate_memory(s.run(), {});
    CHECK(result.error == CalibrationError::Overflow && result.observed && !result.recommended);
    result = calibrate_memory(s.run(), {}, {CalibrationMetric::Proportional, 0});
    CHECK(result.recommended);
    equal(*result.recommended, max, 0, 0);
    CHECK(calibrate_memory(s.run(), {0, 1, 0}, {CalibrationMetric::Proportional, 0}).error ==
          CalibrationError::Overflow);
    s.resident = sample(max / 2, 4);
    CHECK(calibrate_memory(
              s.run(), {},
              {CalibrationMetric::Proportional, std::numeric_limits<std::uint32_t>::max()})
              .error == CalibrationError::Overflow);
}

void calibration_manager() {
    ResourceManager manager(100);
    add(manager, "a", {30, 10, 5});
    CHECK(!manager.memory_estimate("missing"));
    CHECK(!manager.raise_memory_estimate("missing", {}));
    CHECK(manager.raise_memory_estimate("a", {60, 5, 20}));
    equal(*manager.memory_estimate("a"), 60, 10, 20);
    CHECK(manager.raise_memory_estimate("a", {1, 1, 1}));
    equal(*manager.memory_estimate("a"), 60, 10, 20);
    CHECK(!manager.raise_memory_estimate("a", {std::numeric_limits<Bytes>::max(), 0, 0}));
    auto lease = manager.acquire("a");
    CHECK(lease && manager.memory().reserved == 80);
    CHECK(!manager.raise_memory_estimate("a", {70, 0, 0}));
    lease.lease.reset();
    CHECK(manager.memory().reserved == 60);
    CHECK(!manager.raise_memory_estimate("a", {70, 0, 0}));
    CHECK(manager.unload("a"));
    CHECK(manager.raise_memory_estimate("a", {90, 0, 0}));
    CHECK(manager.acquire("a").error == AcquireError::BudgetExceeded);
    CHECK(manager.memory().reserved == 0);
}

class BlockingResource final : public Resource {
   public:
    BlockingResource(std::latch& entered, std::latch& release)
        : entered_(entered), release_(release) {}
    ~BlockingResource() override {
        entered_.count_down();
        release_.wait();
    }

   private:
    std::latch& entered_;
    std::latch& release_;
};

void calibration_transitions() {
    std::latch loading(1), loaded(1), unloading(1), unloaded(1);
    ResourceManager manager(100);
    CHECK(manager.register_resource({"a", {10, 10, 10}, [&] {
                                         loading.count_down();
                                         loaded.wait();
                                         return std::make_unique<BlockingResource>(unloading,
                                                                                   unloaded);
                                     }}));
    bool acquired = false;
    std::jthread worker([&] { acquired = static_cast<bool>(manager.acquire("a")); });
    loading.wait();
    const bool load_rejected = !manager.raise_memory_estimate("a", {30, 0, 0});
    loaded.count_down();
    worker.join();
    bool removed = false;
    std::jthread evictor([&] { removed = manager.unload("a"); });
    unloading.wait();
    const bool unload_rejected = !manager.raise_memory_estimate("a", {30, 0, 0});
    unloaded.count_down();
    evictor.join();
    CHECK(acquired && removed && load_rejected && unload_rejected);
    CHECK(manager.raise_memory_estimate("a", {30, 0, 0}));
}

void calibration_concurrent() {
    ResourceManager manager(1000);
    add(manager, "a", {1, 1, 1});
    std::array<std::jthread, 16> threads;
    std::array<bool, 16> ok{};
    for (std::size_t n = 0; n < threads.size(); ++n) {
        threads[n] = std::jthread(
            [&, n] { ok[n] = manager.raise_memory_estimate("a", {n + 10, 30 - n, n * 2}); });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    for (bool success : ok) {
        CHECK(success);
    }
    equal(*manager.memory_estimate("a"), 25, 30, 30);
}

void calibration_admission() {
    ResourceManager manager(1000);
    add(manager, "a", {10, 0, 0});
    CHECK(manager.update_admission_limit(manager.admission().revision, 50));
    const auto before = manager.admission();
    CHECK(manager.raise_memory_estimate("a", {60, 0, 0}));
    CHECK(manager.admission().remaining == 50);
    CHECK(!manager.update_admission_limit(before.revision, 100));
    CHECK(manager.acquire("a").error == AcquireError::MemoryPressure);
    CHECK(manager.memory().reserved == 0);
    CHECK(manager.update_admission_limit(manager.admission().revision, 100));
    CHECK(manager.acquire("a"));
    CHECK(manager.admission().remaining == 40);
}

void calibration_scheduler() {
    auto manager = std::make_shared<ResourceManager>(100);
    add(*manager, "a", {10, 0, 0});
    CHECK(manager->raise_memory_estimate("a", {110, 0, 0}));
    TaskScheduler scheduler(manager);
    auto task = scheduler.submit("a", [](Resource&, std::stop_token) {});
    const auto result = task.result().get();
    CHECK(result.status == TaskStatus::ResourceUnavailable);
    CHECK(result.acquire_error == AcquireError::BudgetExceeded);
}

}  // namespace

int main(int argc, char** argv) {
    const std::map<std::string, void (*)()> tests{
        {"calibration_pss", calibration_pss},
        {"calibration_rss", calibration_rss},
        {"calibration_missing", calibration_missing},
        {"calibration_chronology", calibration_chronology},
        {"calibration_floors", calibration_floors},
        {"calibration_rounding", calibration_rounding},
        {"calibration_overflow", calibration_overflow},
        {"calibration_manager", calibration_manager},
        {"calibration_transitions", calibration_transitions},
        {"calibration_concurrent", calibration_concurrent},
        {"calibration_admission", calibration_admission},
        {"calibration_scheduler", calibration_scheduler},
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

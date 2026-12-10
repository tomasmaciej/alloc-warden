#include <atomic>
#include <chrono>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "alloc_warden/apple_memory_probe.hpp"
#include "alloc_warden/memory_pressure.hpp"
#include "alloc_warden/resource_manager.hpp"

namespace {
using namespace alloc_warden;

#define CHECK(expr)                                           \
    do {                                                      \
        if (!(expr)) {                                        \
            throw std::runtime_error("Check failed: " #expr); \
        }                                                     \
    } while (false)

void apple_probe_basic() {
    auto probe = make_system_memory_probe();
    CHECK(probe != nullptr);
    const auto obs = probe->sample(MemoryDetail::Basic);
    CHECK(obs.detail == MemoryDetail::Basic);
    CHECK(obs.sampled_at != std::chrono::steady_clock::time_point{});
    CHECK(obs.process.resident.has_value() && *obs.process.resident > 0);
    CHECK(obs.process.proportional.has_value() && *obs.process.proportional > 0);
    CHECK(obs.process.resident_source == ResidentMemorySource::MachTaskInfo);
    CHECK(obs.device.total.has_value() && *obs.device.total > 0);
    CHECK(obs.device.available.has_value() && *obs.device.available <= *obs.device.total);
}

void apple_probe_detailed() {
    AppleMemoryProbe probe;
    const auto obs = probe.sample(MemoryDetail::Detailed);
    CHECK(obs.detail == MemoryDetail::Detailed);
    CHECK(obs.sampled_at != std::chrono::steady_clock::time_point{});
    CHECK(obs.process.resident.has_value() && *obs.process.resident > 0);
    CHECK(obs.process.proportional.has_value() && *obs.process.proportional > 0);
    CHECK(obs.process.resident_source == ResidentMemorySource::MachTaskInfo);
    CHECK(obs.device.total.has_value() && *obs.device.total > 0);
}

void apple_probe_pressure() {
    AppleMemoryProbe probe;
    ResourceManager manager(1024);
    MemoryPressureController controller({
        .safety_reserve = 1,
        .low_headroom = 1,
        .max_sample_age = std::chrono::milliseconds(5000),
        .trim_on_critical = true,
    });
    const auto result = controller.refresh(manager, probe);
    CHECK(result.applied.has_value());
    CHECK(result.pressure == MemoryPressure::Normal || result.pressure == MemoryPressure::Low ||
          result.pressure == MemoryPressure::Critical);
}

void apple_probe_concurrent() {
    AppleMemoryProbe probe;
    std::atomic<int> samples{0};
    std::vector<std::jthread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < 25; ++i) {
                const auto detail = (i % 2 == 0) ? MemoryDetail::Basic : MemoryDetail::Detailed;
                const auto obs = probe.sample(detail);
                CHECK(obs.sampled_at != std::chrono::steady_clock::time_point{});
                CHECK(obs.process.resident_source == ResidentMemorySource::MachTaskInfo);
                samples.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    threads.clear();
    CHECK(samples.load() == 100);
}

}  // namespace

int main(int argc, char** argv) {
    const std::map<std::string, void (*)()> tests{
        {"apple_probe_basic", apple_probe_basic},
        {"apple_probe_detailed", apple_probe_detailed},
        {"apple_probe_pressure", apple_probe_pressure},
        {"apple_probe_concurrent", apple_probe_concurrent},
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

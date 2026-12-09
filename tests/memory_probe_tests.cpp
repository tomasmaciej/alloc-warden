#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "alloc_warden/linux_memory_probe.hpp"

namespace {
using namespace alloc_warden;
namespace fs = std::filesystem;

#define CHECK(expr)                                           \
    do {                                                      \
        if (!(expr)) {                                        \
            throw std::runtime_error("Check failed: " #expr); \
        }                                                     \
    } while (false)

class ProcFixture {
   public:
    ProcFixture() {
        std::string pattern = (fs::temp_directory_path() / "alloc-warden-proc-XXXXXX").string();
        const auto* directory = ::mkdtemp(pattern.data());
        if (directory == nullptr) {
            throw std::runtime_error("Cannot create fixture directory");
        }
        root = directory;
        fs::create_directory(root / "self");
    }

    ~ProcFixture() {
        std::error_code error;
        fs::remove_all(root, error);
    }

    void write(const char* name, const std::string& content) const {
        std::ofstream out(root / name);
        out << content;
        out.close();
        CHECK(out.good());
    }

    fs::path root;
};

void memory_probe_basic() {
    ProcFixture fixture;
    fixture.write("self/status", "Name:\ttest\nVmRSS:\t1000 kB\nVmHWM: 1200 kB\nVmSwap: 0 kB\n");
    fixture.write("meminfo", "MemTotal: 8192 kB\nMemFree: 100 kB\nMemAvailable: 6000 kB\n");
    fixture.write("self/smaps_rollup", "Rss: 1100 kB\nPss: 900 kB\n");
    const LinuxMemoryProbe probe(fixture.root);
    const auto observation = probe.sample();
    CHECK(observation.detail == MemoryDetail::Basic);
    CHECK(observation.process.resident == 1000 * 1024);
    CHECK(observation.process.resident_source == ResidentMemorySource::ProcessStatus);
    CHECK(!observation.process.proportional);
    CHECK(observation.process.peak_resident == 1200 * 1024);
    CHECK(observation.process.swap == 0);
    CHECK(observation.device.total == 8192 * 1024);
    CHECK(observation.device.available == 6000 * 1024);
}

void memory_probe_detailed() {
    ProcFixture fixture;
    fixture.write("self/status", "VmRSS: 100 kB\nVmHWM: 200 kB\n");
    fixture.write("self/smaps_rollup",
                  "000-999 ---p 0 00:00 0 [rollup]\nRss: 125 kB\nPss: 90 kB\nPss_Anon: 70 kB\n");
    const auto observation = LinuxMemoryProbe(fixture.root).sample(MemoryDetail::Detailed);
    CHECK(observation.detail == MemoryDetail::Detailed);
    CHECK(observation.process.resident == 125 * 1024);
    CHECK(observation.process.proportional == 90 * 1024);
    CHECK(observation.process.peak_resident == 200 * 1024);
    CHECK(observation.process.resident_source == ResidentMemorySource::SmapsRollup);
}

void memory_probe_missing() {
    ProcFixture fixture;
    const auto observation = LinuxMemoryProbe(fixture.root).sample(MemoryDetail::Detailed);
    CHECK(!observation.process.resident && !observation.process.proportional);
    CHECK(!observation.process.peak_resident && !observation.process.swap);
    CHECK(!observation.device.total && !observation.device.available);
    CHECK(observation.process.resident_source == ResidentMemorySource::Unavailable);
}

void memory_probe_malformed() {
    ProcFixture fixture;
    fixture.write("self/status", "VmRSS: -10 kB\nVmHWM: 23 MB\nVmSwap: 1kB\n");
    fixture.write("self/smaps_rollup", "Rss: 12 kB garbage\nPss: text kB\n");
    fixture.write("meminfo", "MemTotal: 12.5 kB\nMemAvailable: 42 kB\t\r\n");
    const auto observation = LinuxMemoryProbe(fixture.root).sample(MemoryDetail::Detailed);
    CHECK(!observation.process.resident && !observation.process.proportional);
    CHECK(!observation.process.peak_resident && !observation.process.swap);
    CHECK(!observation.device.total && observation.device.available == 42 * 1024);
}

void memory_probe_overflow() {
    ProcFixture fixture;
    constexpr Bytes max = std::numeric_limits<Bytes>::max();
    fixture.write("self/status", "VmRSS: " + std::to_string(max / 1024 + 1) +
                                     " kB\nVmHWM: " + std::to_string(max / 1024) +
                                     " kB\nVmSwap: 18446744073709551616 kB\n");
    const auto observation = LinuxMemoryProbe(fixture.root).sample();
    CHECK(!observation.process.resident && !observation.process.swap);
    CHECK(observation.process.peak_resident == (max / 1024) * 1024);
}

void memory_probe_partial() {
    ProcFixture fixture;
    fixture.write("self/status", "VmRSS: 100 kB\n");
    fixture.write("meminfo", "MemTotal: 200 kB\nMemFree: 100 kB\n");
    const LinuxMemoryProbe probe(fixture.root);
    const auto first = probe.sample(MemoryDetail::Detailed);
    CHECK(first.process.resident == 100 * 1024);
    CHECK(first.process.resident_source == ResidentMemorySource::ProcessStatus);
    CHECK(!first.process.proportional && !first.device.available);
    fixture.write("self/smaps_rollup", "Rss: invalid\nPss: 80 kB\n");
    const auto second = probe.sample(MemoryDetail::Detailed);
    CHECK(second.process.resident == 100 * 1024);
    CHECK(second.process.proportional == 80 * 1024);
    CHECK(second.process.resident_source == ResidentMemorySource::ProcessStatus);
    fs::remove(fixture.root / "self/status");
    fixture.write("self/smaps_rollup", "Rss: 110 kB\n");
    const auto third = probe.sample(MemoryDetail::Detailed);
    CHECK(third.process.resident == 110 * 1024);
    CHECK(third.process.resident_source == ResidentMemorySource::SmapsRollup);
    CHECK(!third.process.proportional);
}

void memory_probe_live() {
    const auto probe = make_system_memory_probe();
    CHECK(probe);
    const auto before = std::chrono::steady_clock::now();
    const auto basic = probe->sample();
    const auto detailed = probe->sample(MemoryDetail::Detailed);
    CHECK(basic.sampled_at >= before && detailed.sampled_at >= basic.sampled_at);
    CHECK(basic.process.resident && *basic.process.resident > 0);
    CHECK(basic.device.total && *basic.device.total > 0);
    CHECK(!basic.process.proportional);
    const auto print = [](const char* label, std::optional<Bytes> bytes) {
        std::cout << label << ": ";
        if (bytes) {
            std::cout << *bytes / (1024.0 * 1024.0) << " MiB\n";
        } else {
            std::cout << "unavailable\n";
        }
    };
    print("Process RSS (basic)", basic.process.resident);
    print("Process RSS (detailed)", detailed.process.resident);
    print("Process PSS", detailed.process.proportional);
    print("Process peak RSS", detailed.process.peak_resident);
    print("Process swap", detailed.process.swap);
    print("System total", detailed.device.total);
    print("System available", detailed.device.available);
}

void memory_probe_budget_independence() {
    ProcFixture fixture;
    fixture.write("self/status", "VmRSS: 100 kB\n");
    MemoryGovernor governor(200);
    auto reservation = governor.try_reserve(50);
    CHECK(reservation);
    const auto observation = LinuxMemoryProbe(fixture.root).sample();
    CHECK(observation.process.resident == 100 * 1024);
    const auto budget = governor.snapshot();
    CHECK(budget.budget == 200 && budget.reserved == 50 && budget.available == 150);
}

void memory_probe_concurrent() {
    ProcFixture fixture;
    fixture.write("self/status", "VmRSS: 100 kB\n");
    fixture.write("self/smaps_rollup", "Rss: 120 kB\nPss: 80 kB\n");
    const LinuxMemoryProbe probe(fixture.root);
    std::atomic<bool> valid{true};
    {
        std::vector<std::jthread> threads;
        for (int i = 0; i < 8; ++i) {
            threads.emplace_back([&] {
                for (int j = 0; j < 20; ++j) {
                    const auto observation = probe.sample(MemoryDetail::Detailed);
                    if (observation.process.resident != 120 * 1024 ||
                        observation.process.proportional != 80 * 1024) {
                        valid = false;
                    }
                }
            });
        }
    }
    CHECK(valid);
}

}  // namespace

int main(int argc, char** argv) {
    const std::map<std::string, void (*)()> tests{
        {"memory_probe_basic", memory_probe_basic},
        {"memory_probe_detailed", memory_probe_detailed},
        {"memory_probe_missing", memory_probe_missing},
        {"memory_probe_malformed", memory_probe_malformed},
        {"memory_probe_overflow", memory_probe_overflow},
        {"memory_probe_partial", memory_probe_partial},
        {"memory_probe_live", memory_probe_live},
        {"memory_probe_budget_independence", memory_probe_budget_independence},
        {"memory_probe_concurrent", memory_probe_concurrent},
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

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "alloc_warden/linux_memory_probe.hpp"
#include "alloc_warden/memory_pressure.hpp"
#include "alloc_warden/resource_manager.hpp"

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
        base = directory;
        root = base / "proc";
        cgroup_root = base / "cgroup";
        fs::create_directories(root / "self");
        fs::create_directories(cgroup_root);
    }

    ~ProcFixture() {
        std::error_code error;
        fs::remove_all(base, error);
    }

    void write(const char* name, const std::string& content) const {
        const auto path = root / name;
        fs::create_directories(path.parent_path());
        std::ofstream out(path);
        out << content;
        out.close();
        CHECK(out.good());
    }

    void write_cgroup(const fs::path& rel_path, const std::string& content) const {
        const auto path = cgroup_root / rel_path;
        fs::create_directories(path.parent_path());
        std::ofstream out(path);
        out << content;
        out.close();
        CHECK(out.good());
    }

    fs::path base;
    fs::path root;
    fs::path cgroup_root;
};

constexpr Bytes MiB = 1024ULL * 1024ULL;
constexpr Bytes GiB = 1024ULL * MiB;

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
            std::cout << static_cast<double>(*bytes) / (1024.0 * 1024.0) << " MiB\n";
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
    fixture.write("meminfo", "MemTotal: 8388608 kB\nMemAvailable: 6291456 kB\n");
    fixture.write("self/cgroup", "0::/workers\n");
    fixture.write_cgroup("workers/memory.max", std::to_string(1 * GiB) + "\n");
    fixture.write_cgroup("workers/memory.current", std::to_string(256 * MiB) + "\n");
    const LinuxMemoryProbe probe(fixture.root, fixture.cgroup_root);
    std::atomic<bool> valid{true};
    {
        std::vector<std::jthread> threads;
        for (int i = 0; i < 8; ++i) {
            threads.emplace_back([&] {
                for (int j = 0; j < 20; ++j) {
                    const auto observation = probe.sample(MemoryDetail::Detailed);
                    if (observation.process.resident != 120 * 1024 ||
                        observation.process.proportional != 80 * 1024 ||
                        observation.device.total != 1 * GiB ||
                        observation.device.available != 768 * MiB) {
                        valid = false;
                    }
                }
            });
        }
    }
    CHECK(valid);
}

void memory_probe_cgroup_v2_limit() {
    ProcFixture fixture;
    fixture.write("meminfo", "MemTotal: 8388608 kB\nMemAvailable: 6291456 kB\n");
    fixture.write("self/cgroup", "0::/app\n");
    fixture.write_cgroup("app/memory.max", std::to_string(1 * GiB) + "\n");
    fixture.write_cgroup("app/memory.current", std::to_string(256 * MiB) + "\n");

    const LinuxMemoryProbe probe(fixture.root, fixture.cgroup_root);
    auto obs = probe.sample();
    CHECK(obs.device.total == 1 * GiB);
    CHECK(obs.device.available == 768 * MiB);

    // Host MemAvailable lower than cgroup headroom must still win conservatively.
    fixture.write("meminfo", "MemTotal: 8388608 kB\nMemAvailable: 131072 kB\n");
    obs = probe.sample();
    CHECK(obs.device.total == 1 * GiB);
    CHECK(obs.device.available == 128 * MiB);

    // Host MemTotal lower than cgroup memory.max must cap total and clamp available.
    fixture.write("meminfo", "MemTotal: 524288 kB\nMemAvailable: 500000 kB\n");
    obs = probe.sample();
    CHECK(obs.device.total == 512 * MiB);
    CHECK(obs.device.available == 500000 * 1024ULL);

    // Missing MemAvailable still yields cgroup headroom clamped by host MemTotal.
    fixture.write("meminfo", "MemTotal: 524288 kB\n");
    obs = probe.sample();
    CHECK(obs.device.total == 512 * MiB);
    CHECK(obs.device.available == 512 * MiB);
}

void memory_probe_cgroup_v2_unlimited() {
    ProcFixture fixture;
    fixture.write("meminfo", "MemTotal: 4194304 kB\nMemAvailable: 3145728 kB\n");
    fixture.write("self/cgroup", "0::/unlimited\n");
    fixture.write_cgroup("unlimited/memory.max", "max\n");
    fixture.write_cgroup("unlimited/memory.current", std::to_string(128 * MiB) + "\n");

    const auto obs = LinuxMemoryProbe(fixture.root, fixture.cgroup_root).sample();
    CHECK(obs.device.total == 4 * GiB);
    CHECK(obs.device.available == 3 * GiB);
}

void memory_probe_cgroup_v2_hierarchy() {
    ProcFixture fixture;
    fixture.write("meminfo", "MemTotal: 16777216 kB\nMemAvailable: 12582912 kB\n");
    fixture.write("self/cgroup", "0::/slice/pod/container\n");
    // Ancestor /slice has 4 GiB limit with 3500 MiB used -> 596 MiB remaining.
    fixture.write_cgroup("slice/memory.max", std::to_string(4 * GiB) + "\n");
    fixture.write_cgroup("slice/memory.current", std::to_string(3500 * MiB) + "\n");
    // Intermediate /slice/pod is unlimited.
    fixture.write_cgroup("slice/pod/memory.max", "max\n");
    fixture.write_cgroup("slice/pod/memory.current", std::to_string(1 * GiB) + "\n");
    // Leaf /slice/pod/container has tighter 2 GiB limit with 500 MiB used -> 1548 MiB remaining.
    fixture.write_cgroup("slice/pod/container/memory.max", std::to_string(2 * GiB) + "\n");
    fixture.write_cgroup("slice/pod/container/memory.current", std::to_string(500 * MiB) + "\n");

    const auto obs = LinuxMemoryProbe(fixture.root, fixture.cgroup_root).sample();
    CHECK(obs.device.total == 2 * GiB);
    CHECK(obs.device.available == (4 * GiB - 3500 * MiB));
}

void memory_probe_cgroup_v2_over_limit() {
    ProcFixture fixture;
    fixture.write("meminfo", "MemTotal: 8388608 kB\nMemAvailable: 6291456 kB\n");
    fixture.write("self/cgroup", "0::/tight\n");
    fixture.write_cgroup("tight/memory.max", std::to_string(512 * MiB) + "\n");
    fixture.write_cgroup("tight/memory.current", std::to_string(600 * MiB) + "\n");

    const LinuxMemoryProbe probe(fixture.root, fixture.cgroup_root);
    auto obs = probe.sample();
    CHECK(obs.device.total == 512 * MiB);
    CHECK(obs.device.available.has_value() && *obs.device.available == 0);

    // Zero limit must also clamp cleanly without underflow.
    fixture.write_cgroup("tight/memory.max", "0\n");
    fixture.write_cgroup("tight/memory.current", "0\n");
    obs = probe.sample();
    CHECK(obs.device.total.has_value() && *obs.device.total == 0);
    CHECK(obs.device.available.has_value() && *obs.device.available == 0);
}

void memory_probe_cgroup_v2_root_namespace() {
    ProcFixture fixture;
    fixture.write("meminfo", "MemTotal: 8388608 kB\nMemAvailable: 6291456 kB\n");
    fixture.write("self/cgroup", "0::/\r\n");
    fixture.write_cgroup("memory.max", std::to_string(2 * GiB) + "\n");
    fixture.write_cgroup("memory.current", std::to_string(512 * MiB) + "\n");

    const LinuxMemoryProbe probe(fixture.root, fixture.cgroup_root);
    auto obs = probe.sample();
    CHECK(obs.device.total == 2 * GiB);
    CHECK(obs.device.available == 1536 * MiB);

    // Repeated/trailing slashes normalize cleanly.
    fixture.write("self/cgroup", "0:://sub//\n");
    fixture.write_cgroup("sub/memory.max", std::to_string(1 * GiB) + "\n");
    fixture.write_cgroup("sub/memory.current", std::to_string(256 * MiB) + "\n");
    obs = probe.sample();
    CHECK(obs.device.total == 1 * GiB);
    CHECK(obs.device.available == 768 * MiB);
}

void memory_probe_cgroup_v2_malformed_and_missing() {
    ProcFixture fixture;
    fixture.write("meminfo", "MemTotal: 4194304 kB\nMemAvailable: 2097152 kB\n");
    fixture.write("self/cgroup", "0::/bad\n");
    const LinuxMemoryProbe probe(fixture.root, fixture.cgroup_root);

    // Malformed memory.max values are ignored, falling back to /proc/meminfo.
    for (const char* bad_max : {"abc\n", "-10\n", "1024 kB\n", "999999999999999999999999\n"}) {
        fixture.write_cgroup("bad/memory.max", bad_max);
        fixture.write_cgroup("bad/memory.current", "1024\n");
        const auto obs = probe.sample();
        CHECK(obs.device.total == 4 * GiB);
        CHECK(obs.device.available == 2 * GiB);
    }

    // Finite memory.max with missing or malformed memory.current fails closed on available.
    fixture.write_cgroup("bad/memory.max", std::to_string(512 * MiB) + "\n");
    fs::remove(fixture.cgroup_root / "bad/memory.current");
    auto obs = probe.sample();
    CHECK(obs.device.total == 512 * MiB);
    CHECK(!obs.device.available.has_value());

    fixture.write_cgroup("bad/memory.current", "corrupt\n");
    obs = probe.sample();
    CHECK(obs.device.total == 512 * MiB);
    CHECK(!obs.device.available.has_value());

    // Nonexistent cgroup directory falls back to /proc/meminfo.
    fixture.write("self/cgroup", "0::/missing_dir\n");
    obs = probe.sample();
    CHECK(obs.device.total == 4 * GiB);
    CHECK(obs.device.available == 2 * GiB);

    // Missing /proc/meminfo still populates device limits from valid cgroup v2.
    fs::remove(fixture.root / "meminfo");
    fixture.write("self/cgroup", "0::/only_cg\n");
    fixture.write_cgroup("only_cg/memory.max", std::to_string(512 * MiB) + "\n");
    fixture.write_cgroup("only_cg/memory.current", std::to_string(128 * MiB) + "\n");
    obs = probe.sample();
    CHECK(obs.device.total == 512 * MiB);
    CHECK(obs.device.available == 384 * MiB);
}

void memory_probe_cgroup_v2_path_traversal() {
    ProcFixture fixture;
    fixture.write("meminfo", "MemTotal: 4194304 kB\nMemAvailable: 3145728 kB\n");
    // Create a tempting directory outside cgroup_root with a tiny limit.
    const auto outside = fixture.base / "escaped";
    fs::create_directories(outside);
    {
        std::ofstream max_out(outside / "memory.max");
        max_out << "1024\n";
        std::ofstream cur_out(outside / "memory.current");
        cur_out << "512\n";
    }
    const LinuxMemoryProbe probe(fixture.root, fixture.cgroup_root);

    for (const char* bad_line :
         {"0::/../escaped\n", "0::/sub/../../escaped\n", "0::/./escaped\n", "0::relative\n"}) {
        fixture.write("self/cgroup", bad_line);
        const auto obs = probe.sample();
        CHECK(obs.device.total == 4 * GiB);
        CHECK(obs.device.available == 3 * GiB);
    }
}

void memory_probe_cgroup_v2_hybrid_lines() {
    ProcFixture fixture;
    fixture.write("meminfo", "MemTotal: 8388608 kB\nMemAvailable: 6291456 kB\n");
    fixture.write("self/cgroup",
                  "12:memory:/v1only\n11:cpu,cpuacct:/v1only\n0::/user.slice/app:1\n");
    fixture.write_cgroup("v1only/memory.max", "1024\n");
    fixture.write_cgroup("v1only/memory.current", "512\n");
    fixture.write_cgroup("user.slice/app:1/memory.max", std::to_string(2 * GiB) + "\n");
    fixture.write_cgroup("user.slice/app:1/memory.current", std::to_string(512 * MiB) + "\n");

    const LinuxMemoryProbe probe(fixture.root, fixture.cgroup_root);
    auto obs = probe.sample();
    CHECK(obs.device.total == 2 * GiB);
    CHECK(obs.device.available == 1536 * MiB);

    // Pure cgroup v1 (no 0:: line) falls back to /proc/meminfo.
    fixture.write("self/cgroup", "12:memory:/v1only\n11:cpu:/v1only\n");
    obs = probe.sample();
    CHECK(obs.device.total == 8 * GiB);
    CHECK(obs.device.available == 6 * GiB);
}

void memory_probe_cgroup_v2_pressure_integration() {
    ProcFixture fixture;
    // Host has plenty of RAM (16 GiB free), but container cgroup is nearly full.
    fixture.write("meminfo", "MemTotal: 16777216 kB\nMemAvailable: 16777216 kB\n");
    fixture.write("self/cgroup", "0::/ctr\n");
    fixture.write_cgroup("ctr/memory.max", std::to_string(512 * MiB) + "\n");
    fixture.write_cgroup("ctr/memory.current", std::to_string(480 * MiB) + "\n");

    const LinuxMemoryProbe probe(fixture.root, fixture.cgroup_root);
    ResourceManager manager(256 * MiB);
    CHECK(manager.register_resource(
        {"model", {64 * MiB, 0, 0}, [] { return std::make_unique<Resource>(); }}));
    {
        auto lease = manager.acquire("model");
        CHECK(lease);
    }
    CHECK(manager.state("model") == ResourceState::Ready);

    // Container has 32 MiB remaining <= 64 MiB safety_reserve -> Critical & trims idle resource.
    MemoryPressureController controller({
        .safety_reserve = 64 * MiB,
        .low_headroom = 64 * MiB,
        .max_sample_age = std::chrono::milliseconds(5000),
        .trim_on_critical = true,
    });
    auto result = controller.refresh(manager, probe);
    CHECK(result.applied.has_value());
    CHECK(result.pressure == MemoryPressure::Critical);
    CHECK(result.evicted == 1);
    CHECK(manager.state("model") == ResourceState::Unloaded);
    CHECK(manager.acquire("model").error == AcquireError::MemoryPressure);

    // Missing memory.current with finite memory.max fails closed as Unknown.
    fs::remove(fixture.cgroup_root / "ctr/memory.current");
    result = controller.refresh(manager, probe);
    CHECK(result.applied.has_value());
    CHECK(result.pressure == MemoryPressure::Unknown);
    CHECK(manager.acquire("model").error == AcquireError::MemoryPressure);
}

void memory_probe_cgroup_v2_disabled() {
    ProcFixture fixture;
    fixture.write("meminfo", "MemTotal: 8388608 kB\nMemAvailable: 6291456 kB\n");
    fixture.write("self/cgroup", "0::/ctr\n");
    fixture.write_cgroup("ctr/memory.max", std::to_string(256 * MiB) + "\n");
    fixture.write_cgroup("ctr/memory.current", std::to_string(128 * MiB) + "\n");

    const LinuxMemoryProbe probe(fixture.root, {});
    const auto obs = probe.sample();
    CHECK(obs.device.total == 8 * GiB);
    CHECK(obs.device.available == 6 * GiB);
}

void memory_probe_cgroup_v2_inactive_file() {
    ProcFixture fixture;
    // Host has 16 GiB free; container limit is 512 MiB with 480 MiB current, of which
    // 400 MiB is reclaimable inactive_file (e.g. mmap/page cache from model loading).
    fixture.write("meminfo", "MemTotal: 16777216 kB\nMemAvailable: 16777216 kB\n");
    fixture.write("self/cgroup", "0::/model_ctr\n");
    fixture.write_cgroup("model_ctr/memory.max", std::to_string(512 * MiB) + "\n");
    fixture.write_cgroup("model_ctr/memory.current", std::to_string(480 * MiB) + "\n");
    fixture.write_cgroup("model_ctr/memory.stat", "anon 83886080\nfile 419430400\ninactive_file " +
                                                      std::to_string(400 * MiB) +
                                                      "\nactive_file 0\n");

    const LinuxMemoryProbe probe(fixture.root, fixture.cgroup_root);
    auto obs = probe.sample();
    CHECK(obs.device.total == 512 * MiB);
    // Effective usage = 480 - 400 = 80 MiB -> available = 512 - 80 = 432 MiB.
    CHECK(obs.device.available == 432 * MiB);

    // Pressure controller must classify Normal (not false Critical) with 432 MiB available.
    ResourceManager manager(256 * MiB);
    MemoryPressureController controller({
        .safety_reserve = 64 * MiB,
        .low_headroom = 64 * MiB,
        .max_sample_age = std::chrono::milliseconds(5000),
        .trim_on_critical = true,
    });
    const auto res = controller.refresh(manager, probe);
    CHECK(res.applied.has_value() && res.pressure == MemoryPressure::Normal);
    CHECK(res.observed_headroom == 368 * MiB);

    // Transient kernel race where inactive_file > memory.current clamps effective usage to 0.
    fixture.write_cgroup("model_ctr/memory.stat",
                         "inactive_file " + std::to_string(600 * MiB) + "\n");
    obs = probe.sample();
    CHECK(obs.device.total == 512 * MiB);
    CHECK(obs.device.available == 512 * MiB);

    // Malformed inactive_file falls back conservatively to 0 reclaimable bytes.
    fixture.write_cgroup("model_ctr/memory.stat", "inactive_file not_a_number\n");
    obs = probe.sample();
    CHECK(obs.device.total == 512 * MiB);
    CHECK(obs.device.available == 32 * MiB);

    // Missing memory.current still fails closed even if memory.stat has inactive_file.
    fixture.write_cgroup("model_ctr/memory.stat",
                         "inactive_file " + std::to_string(400 * MiB) + "\n");
    fs::remove(fixture.cgroup_root / "model_ctr/memory.current");
    obs = probe.sample();
    CHECK(obs.device.total == 512 * MiB);
    CHECK(!obs.device.available.has_value());
}

void memory_probe_cgroup_v2_host_namespace_fallback() {
    ProcFixture fixture;
    // Simulate cgroupns=host: /proc/self/cgroup reports a host-side path that does not exist
    // under cgroup_root, while cgroup_root itself is mounted directly to the container cgroup.
    fixture.write("meminfo", "MemTotal: 16777216 kB\nMemAvailable: 12582912 kB\n");
    fixture.write("self/cgroup", "0::/system.slice/docker-abcdef123456.scope\n");
    fixture.write_cgroup("memory.max", std::to_string(1 * GiB) + "\n");
    fixture.write_cgroup("memory.current", std::to_string(512 * MiB) + "\n");
    fixture.write_cgroup("memory.stat", "inactive_file " + std::to_string(128 * MiB) + "\n");

    const LinuxMemoryProbe probe(fixture.root, fixture.cgroup_root);
    auto obs = probe.sample();
    CHECK(obs.device.total == 1 * GiB);
    // Effective usage = 512 - 128 = 384 MiB -> headroom = 640 MiB.
    CHECK(obs.device.available == 640 * MiB);

    // Path traversal must still be rejected without falling back to cgroup_root.
    fixture.write("self/cgroup", "0::/../escaped\n");
    obs = probe.sample();
    CHECK(obs.device.total == 16 * GiB);
    CHECK(obs.device.available == 12 * GiB);

    // Unlimited root memory.max falls back cleanly to /proc/meminfo.
    fixture.write("self/cgroup", "0::/system.slice/docker-abcdef123456.scope\n");
    fixture.write_cgroup("memory.max", "max\n");
    obs = probe.sample();
    CHECK(obs.device.total == 16 * GiB);
    CHECK(obs.device.available == 12 * GiB);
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
        {"memory_probe_cgroup_v2_limit", memory_probe_cgroup_v2_limit},
        {"memory_probe_cgroup_v2_unlimited", memory_probe_cgroup_v2_unlimited},
        {"memory_probe_cgroup_v2_hierarchy", memory_probe_cgroup_v2_hierarchy},
        {"memory_probe_cgroup_v2_over_limit", memory_probe_cgroup_v2_over_limit},
        {"memory_probe_cgroup_v2_root_namespace", memory_probe_cgroup_v2_root_namespace},
        {"memory_probe_cgroup_v2_malformed_and_missing",
         memory_probe_cgroup_v2_malformed_and_missing},
        {"memory_probe_cgroup_v2_path_traversal", memory_probe_cgroup_v2_path_traversal},
        {"memory_probe_cgroup_v2_hybrid_lines", memory_probe_cgroup_v2_hybrid_lines},
        {"memory_probe_cgroup_v2_pressure_integration",
         memory_probe_cgroup_v2_pressure_integration},
        {"memory_probe_cgroup_v2_disabled", memory_probe_cgroup_v2_disabled},
        {"memory_probe_cgroup_v2_inactive_file", memory_probe_cgroup_v2_inactive_file},
        {"memory_probe_cgroup_v2_host_namespace_fallback",
         memory_probe_cgroup_v2_host_namespace_fallback},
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

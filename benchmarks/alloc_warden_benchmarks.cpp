#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <latch>
#include <limits>
#include <memory>
#include <numeric>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "alloc_warden/alloc_warden.h"
#include "alloc_warden/memory_calibration.hpp"
#include "alloc_warden/memory_governor.hpp"
#include "alloc_warden/resource_manager.hpp"
#include "alloc_warden/task_scheduler.hpp"

namespace {
using namespace alloc_warden;
using Clock = std::chrono::steady_clock;

std::atomic<std::uint64_t> g_sink{0};

template <typename T>
void do_not_optimize(const T& value) noexcept {
    g_sink.fetch_xor(static_cast<std::uint64_t>(value), std::memory_order_relaxed);
}

struct BenchmarkConfig {
    std::size_t warmup_samples = 3;
    std::size_t samples = 15;
    double scale = 1.0;
    bool csv = false;
    std::string filter;
};

struct BenchmarkResult {
    std::string name;
    std::size_t ops_per_sample = 0;
    double min_ns = 0.0;
    double p50_ns = 0.0;
    double p95_ns = 0.0;
    double mean_ns = 0.0;
    double ops_per_sec = 0.0;
};

struct DummyResource final : Resource {
    std::uint64_t payload = 0xDEADBEEFULL;
};

std::size_t scaled_ops(std::size_t base_ops, double scale) {
    const auto scaled = static_cast<std::size_t>(static_cast<double>(base_ops) * scale);
    return std::max<std::size_t>(1, scaled);
}

template <typename Fn>
BenchmarkResult measure(std::string name, std::size_t ops_per_sample, const BenchmarkConfig& cfg,
                        Fn&& fn) {
    for (std::size_t w = 0; w < cfg.warmup_samples; ++w) {
        fn(ops_per_sample);
    }

    std::vector<double> ns_per_op;
    ns_per_op.reserve(cfg.samples);
    for (std::size_t s = 0; s < cfg.samples; ++s) {
        const auto t0 = Clock::now();
        fn(ops_per_sample);
        const auto t1 = Clock::now();
        const auto elapsed_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
        ns_per_op.push_back(static_cast<double>(elapsed_ns) / static_cast<double>(ops_per_sample));
    }

    std::sort(ns_per_op.begin(), ns_per_op.end());
    const double sum = std::accumulate(ns_per_op.begin(), ns_per_op.end(), 0.0);
    const double mean = sum / static_cast<double>(ns_per_op.size());
    const std::size_t p50_idx = ns_per_op.size() / 2;
    const std::size_t p95_idx = std::min(ns_per_op.size() - 1, (ns_per_op.size() * 95) / 100);
    const double p50 = ns_per_op[p50_idx];
    const double throughput = p50 > 0.0 ? (1e9 / p50) : 0.0;

    return {
        std::move(name),    ops_per_sample, ns_per_op.front(), p50,
        ns_per_op[p95_idx], mean,           throughput,
    };
}

BenchmarkResult bench_governor_reserve_release(const BenchmarkConfig& cfg) {
    MemoryGovernor governor(1024ULL * 1024ULL * 1024ULL);
    return measure("governor_reserve_release", scaled_ops(20000, cfg.scale), cfg,
                   [&](std::size_t ops) {
                       for (std::size_t i = 0; i < ops; ++i) {
                           auto r = governor.try_reserve(4096);
                           do_not_optimize(r ? r->bytes() : 0u);
                       }
                   });
}

BenchmarkResult bench_governor_contended_4t(const BenchmarkConfig& cfg) {
    MemoryGovernor governor(1024ULL * 1024ULL * 1024ULL);
    constexpr std::size_t kThreads = 4;
    const std::size_t per_thread = scaled_ops(4000, cfg.scale);
    return measure("governor_contended_4t", per_thread * kThreads, cfg, [&](std::size_t) {
        std::latch ready(kThreads);
        std::vector<std::jthread> threads;
        threads.reserve(kThreads);
        for (std::size_t t = 0; t < kThreads; ++t) {
            threads.emplace_back([&] {
                ready.arrive_and_wait();
                for (std::size_t i = 0; i < per_thread; ++i) {
                    auto r = governor.try_reserve(4096);
                    do_not_optimize(r ? r->bytes() : 0u);
                }
            });
        }
    });
}

BenchmarkResult bench_manager_acquire_hit(const BenchmarkConfig& cfg) {
    ResourceManager manager(64ULL * 1024ULL * 1024ULL);
    (void)manager.register_resource(
        {"model", {1024, 256, 128}, [] { return std::make_unique<DummyResource>(); }});
    // Warm load once so subsequent acquires hit Ready state.
    {
        auto warm = manager.acquire("model");
        if (!warm) {
            throw std::runtime_error("warm acquire failed");
        }
    }
    return measure("manager_acquire_hit", scaled_ops(10000, cfg.scale), cfg, [&](std::size_t ops) {
        for (std::size_t i = 0; i < ops; ++i) {
            auto res = manager.acquire("model");
            do_not_optimize(res.lease.get() != nullptr ? 1u : 0u);
        }
    });
}

BenchmarkResult bench_manager_acquire_lru_evict(const BenchmarkConfig& cfg) {
    // Budget fits exactly 2 resources; rotating across 4 forces LRU eviction every acquire.
    ResourceManager manager(256, EvictionPolicy::LeastRecentlyUsed);
    const std::vector<std::string> ids{"m0", "m1", "m2", "m3"};
    for (const auto& id : ids) {
        (void)manager.register_resource(
            {id, {96, 32, 16}, [] { return std::make_unique<DummyResource>(); }});
    }
    return measure("manager_acquire_lru_evict", scaled_ops(2000, cfg.scale), cfg,
                   [&](std::size_t ops) {
                       for (std::size_t i = 0; i < ops; ++i) {
                           auto res = manager.acquire(ids[i & 3u]);
                           do_not_optimize(res.lease.get() != nullptr ? 1u : 0u);
                       }
                   });
}

BenchmarkResult bench_manager_trim_idle_batch_32(const BenchmarkConfig& cfg) {
    constexpr std::size_t kCount = 32;
    ResourceManager manager(kCount * 256ULL, EvictionPolicy::LeastRecentlyUsed);
    std::vector<std::string> ids;
    ids.reserve(kCount);
    for (std::size_t i = 0; i < kCount; ++i) {
        std::string id = "r" + std::to_string(i);
        (void)manager.register_resource(
            {id, {128, 32, 16}, [] { return std::make_unique<DummyResource>(); }});
        ids.push_back(std::move(id));
    }
    // Each measured operation is one full 32-resource populate + batch trim cycle.
    return measure("manager_trim_idle_batch_32", scaled_ops(100, cfg.scale), cfg,
                   [&](std::size_t ops) {
                       for (std::size_t i = 0; i < ops; ++i) {
                           for (const auto& id : ids) {
                               auto res = manager.acquire(id);
                               do_not_optimize(res.lease.get() != nullptr ? 1u : 0u);
                           }
                           do_not_optimize(manager.trim_idle());
                       }
                   });
}

BenchmarkResult bench_scheduler_submit_noop_1w(const BenchmarkConfig& cfg) {
    auto manager = std::make_shared<ResourceManager>(64ULL * 1024ULL * 1024ULL);
    (void)manager->register_resource(
        {"m", {1024, 0, 128}, [] { return std::make_unique<DummyResource>(); }});
    (void)manager->acquire("m");
    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 1, .max_pending_tasks = 256});

    return measure("scheduler_submit_noop_1w", scaled_ops(1000, cfg.scale), cfg,
                   [&](std::size_t ops) {
                       for (std::size_t i = 0; i < ops; ++i) {
                           auto handle = scheduler.submit("m", [](Resource&, std::stop_token) {});
                           do_not_optimize(static_cast<int>(handle.result().get().status));
                       }
                   });
}

BenchmarkResult bench_scheduler_burst_1024_4w(const BenchmarkConfig& cfg) {
    constexpr std::size_t kResources = 8;
    auto manager = std::make_shared<ResourceManager>(64ULL * 1024ULL * 1024ULL);
    std::vector<std::string> ids;
    ids.reserve(kResources);
    for (std::size_t i = 0; i < kResources; ++i) {
        std::string id = "r" + std::to_string(i);
        (void)manager->register_resource(
            {id, {1024, 0, 128}, [] { return std::make_unique<DummyResource>(); }});
        (void)manager->acquire(id);
        ids.push_back(std::move(id));
    }
    const std::size_t burst = scaled_ops(1024, cfg.scale);
    const std::size_t max_pending = std::max<std::size_t>(burst, 64);
    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 4, .max_pending_tasks = max_pending});

    return measure("scheduler_burst_1024_4w", burst, cfg, [&](std::size_t ops) {
        std::vector<TaskScheduler::TaskHandle> handles;
        handles.reserve(ops);
        for (std::size_t i = 0; i < ops; ++i) {
            const auto prio = (i % 3 == 0)   ? TaskPriority::Low
                              : (i % 3 == 1) ? TaskPriority::Normal
                                             : TaskPriority::High;
            handles.push_back(scheduler.submit(
                ids[i & (kResources - 1)], [](Resource&, std::stop_token) {}, prio));
        }
        for (auto& h : handles) {
            do_not_optimize(static_cast<int>(h.result().get().status));
        }
    });
}

void* c_bench_load(void*) {
    return new std::uint64_t(0xBEEFu);
}

void c_bench_destroy(void*, void* resource) {
    delete static_cast<std::uint64_t*>(resource);
}

aw_status c_bench_execute(void*, void*, const aw_stop_token*) {
    return AW_OK;
}

void c_bench_complete(void* context, const aw_task_result*) {
    auto* remaining = static_cast<std::atomic<std::size_t>*>(context);
    remaining->fetch_sub(1, std::memory_order_release);
}

BenchmarkResult bench_c_api_acquire_hit(const BenchmarkConfig& cfg) {
    aw_manager* manager = nullptr;
    if (aw_manager_create(64ULL * 1024ULL * 1024ULL, AW_EVICTION_LRU, &manager) != AW_OK) {
        throw std::runtime_error("aw_manager_create failed");
    }
    const aw_resource_spec spec{"m", {1024, 256, 128}, c_bench_load, c_bench_destroy, nullptr};
    if (aw_manager_register(manager, &spec) != AW_OK) {
        aw_manager_destroy(manager);
        throw std::runtime_error("aw_manager_register failed");
    }
    aw_lease* warm = nullptr;
    if (aw_manager_acquire(manager, "m", &warm) != AW_OK) {
        aw_manager_destroy(manager);
        throw std::runtime_error("warm aw_manager_acquire failed");
    }
    aw_lease_destroy(warm);

    auto result =
        measure("c_api_acquire_hit", scaled_ops(10000, cfg.scale), cfg, [&](std::size_t ops) {
            for (std::size_t i = 0; i < ops; ++i) {
                aw_lease* lease = nullptr;
                const auto st = aw_manager_acquire(manager, "m", &lease);
                void* ptr = nullptr;
                if (st == AW_OK) {
                    (void)aw_lease_get(lease, &ptr);
                    do_not_optimize(ptr != nullptr ? 1u : 0u);
                    aw_lease_destroy(lease);
                }
            }
        });
    aw_manager_destroy(manager);
    return result;
}

BenchmarkResult bench_c_api_submit_ex_burst_512_4w(const BenchmarkConfig& cfg) {
    constexpr std::size_t kResources = 8;
    aw_manager* manager = nullptr;
    if (aw_manager_create(64ULL * 1024ULL * 1024ULL, AW_EVICTION_LRU, &manager) != AW_OK) {
        throw std::runtime_error("aw_manager_create failed");
    }
    std::vector<std::string> ids;
    ids.reserve(kResources);
    for (std::size_t i = 0; i < kResources; ++i) {
        std::string id = "c" + std::to_string(i);
        const aw_resource_spec spec{
            id.c_str(), {1024, 0, 128}, c_bench_load, c_bench_destroy, nullptr};
        (void)aw_manager_register(manager, &spec);
        aw_lease* warm = nullptr;
        if (aw_manager_acquire(manager, id.c_str(), &warm) == AW_OK) {
            aw_lease_destroy(warm);
        }
        ids.push_back(std::move(id));
    }
    const std::size_t burst = scaled_ops(512, cfg.scale);
    const auto max_pending = static_cast<std::uint32_t>(std::max<std::size_t>(burst, 64));
    const aw_scheduler_options opts{4u, max_pending};
    aw_scheduler* scheduler = nullptr;
    if (aw_scheduler_create(manager, &opts, &scheduler) != AW_OK) {
        aw_manager_destroy(manager);
        throw std::runtime_error("aw_scheduler_create failed");
    }

    auto result = measure("c_api_submit_ex_burst_512_4w", burst, cfg, [&](std::size_t ops) {
        std::atomic<std::size_t> remaining{ops};
        std::vector<aw_task*> tasks;
        tasks.reserve(ops);
        for (std::size_t i = 0; i < ops; ++i) {
            aw_task* task = nullptr;
            const auto st = aw_scheduler_submit_ex(
                scheduler, ids[i & (kResources - 1)].c_str(), static_cast<aw_task_priority>(i % 3),
                c_bench_execute, c_bench_complete, nullptr, &remaining, &task);
            if (st == AW_OK) {
                tasks.push_back(task);
            }
        }
        for (aw_task* task : tasks) {
            aw_task_result tr{};
            (void)aw_task_wait(task, std::numeric_limits<std::uint32_t>::max(), &tr);
            do_not_optimize(static_cast<int>(tr.status));
            aw_task_destroy(task);
        }
        do_not_optimize(remaining.load(std::memory_order_acquire));
    });

    aw_scheduler_destroy(scheduler);
    aw_manager_destroy(manager);
    return result;
}

BenchmarkResult bench_manager_acquire_shared_hit(const BenchmarkConfig& cfg) {
    ResourceManager manager(64ULL * 1024ULL * 1024ULL);
    (void)manager.register_resource(
        {"shared_weights", {1024, 256, 128}, [] { return std::make_unique<DummyResource>(); }});
    {
        auto warm = manager.acquire_shared("shared_weights");
        if (!warm) {
            throw std::runtime_error("warm acquire_shared failed");
        }
    }
    return measure("manager_acquire_shared_hit", scaled_ops(10000, cfg.scale), cfg,
                   [&](std::size_t ops) {
                       for (std::size_t i = 0; i < ops; ++i) {
                           auto res = manager.acquire_shared("shared_weights");
                           do_not_optimize(res.lease.get() != nullptr ? 1u : 0u);
                       }
                   });
}

BenchmarkResult bench_scheduler_multi_resource_pair_4w(const BenchmarkConfig& cfg) {
    constexpr std::size_t kResources = 8;
    auto manager = std::make_shared<ResourceManager>(64ULL * 1024ULL * 1024ULL);
    std::vector<std::string> ids;
    ids.reserve(kResources);
    for (std::size_t i = 0; i < kResources; ++i) {
        std::string id = "mr" + std::to_string(i);
        (void)manager->register_resource(
            {id, {1024, 0, 128}, [] { return std::make_unique<DummyResource>(); }});
        (void)manager->acquire(id);
        ids.push_back(std::move(id));
    }
    const std::size_t burst = scaled_ops(512, cfg.scale);
    const std::size_t max_pending = std::max<std::size_t>(burst, 64);
    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 4, .max_pending_tasks = max_pending});

    return measure("scheduler_multi_resource_pair_4w", burst, cfg, [&](std::size_t ops) {
        std::vector<TaskScheduler::TaskHandle> handles;
        handles.reserve(ops);
        for (std::size_t i = 0; i < ops; ++i) {
            const std::size_t a = (i * 2) & (kResources - 1);
            const std::size_t b = (a + 1) & (kResources - 1);
            handles.push_back(scheduler.submit(
                std::vector<std::string>{ids[a], ids[b]},
                [](std::span<Resource* const>, std::stop_token) {}, TaskPriority::Normal));
        }
        for (auto& h : handles) {
            do_not_optimize(static_cast<int>(h.result().get().status));
        }
    });
}

BenchmarkResult bench_scheduler_burst_1024_aging_4w(const BenchmarkConfig& cfg) {
    constexpr std::size_t kResources = 8;
    auto manager = std::make_shared<ResourceManager>(64ULL * 1024ULL * 1024ULL);
    std::vector<std::string> ids;
    ids.reserve(kResources);
    for (std::size_t i = 0; i < kResources; ++i) {
        std::string id = "ag" + std::to_string(i);
        (void)manager->register_resource(
            {id, {1024, 0, 128}, [] { return std::make_unique<DummyResource>(); }});
        (void)manager->acquire(id);
        ids.push_back(std::move(id));
    }
    const std::size_t burst = scaled_ops(1024, cfg.scale);
    const std::size_t max_pending = std::max<std::size_t>(burst, 64);
    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 4,
                                      .max_pending_tasks = max_pending,
                                      .aging_interval = std::chrono::milliseconds(50)});

    return measure("scheduler_burst_1024_aging_4w", burst, cfg, [&](std::size_t ops) {
        std::vector<TaskScheduler::TaskHandle> handles;
        handles.reserve(ops);
        for (std::size_t i = 0; i < ops; ++i) {
            const auto prio = (i % 3 == 0)   ? TaskPriority::Low
                              : (i % 3 == 1) ? TaskPriority::Normal
                                             : TaskPriority::High;
            handles.push_back(scheduler.submit(
                ids[i & (kResources - 1)], [](Resource&, std::stop_token) {}, prio));
        }
        for (auto& h : handles) {
            do_not_optimize(static_cast<int>(h.result().get().status));
        }
    });
}

BenchmarkResult bench_calibration_pss_16_samples(const BenchmarkConfig& cfg) {
    auto make_obs = [](int tick, Bytes pss) {
        MemoryObservation obs;
        obs.detail = MemoryDetail::Detailed;
        obs.process.proportional = pss;
        obs.process.resident_source = ResidentMemorySource::SmapsRollup;
        obs.sampled_at = Clock::time_point{std::chrono::milliseconds(tick)};
        return obs;
    };
    constexpr Bytes kMiB = Bytes{1024} * Bytes{1024};
    const MemoryObservation baseline = make_obs(1, Bytes{100} * kMiB);
    std::vector<MemoryObservation> loading;
    std::vector<MemoryObservation> working;
    for (int i = 0; i < 7; ++i) {
        const Bytes pss = (Bytes{400} + static_cast<Bytes>(i) * Bytes{32}) * kMiB;
        loading.push_back(make_obs(2 + i, pss));
    }
    const MemoryObservation resident = make_obs(10, Bytes{480} * kMiB);
    for (int i = 0; i < 7; ++i) {
        const Bytes pss = (Bytes{500} + static_cast<Bytes>(i) * Bytes{16}) * kMiB;
        working.push_back(make_obs(11 + i, pss));
    }
    const MemoryCalibrationRun run{baseline, loading, resident, working};
    const MemoryEstimate floor{64ULL * 1024ULL * 1024ULL, 0, 0};

    return measure("calibration_pss_16_samples", scaled_ops(20000, cfg.scale), cfg,
                   [&](std::size_t ops) {
                       for (std::size_t i = 0; i < ops; ++i) {
                           const auto res = calibrate_memory(run, floor);
                           do_not_optimize(res.recommended ? res.recommended->resident : 0u);
                       }
                   });
}

void print_table(const std::vector<BenchmarkResult>& results) {
    std::cout << std::left << std::setw(32) << "Benchmark" << std::right << std::setw(10)
              << "Ops/smpl" << std::setw(12) << "Min (ns)" << std::setw(12) << "p50 (ns)"
              << std::setw(12) << "p95 (ns)" << std::setw(12) << "Mean (ns)" << std::setw(16)
              << "Throughput/s" << '\n';
    std::cout << std::string(106, '-') << '\n';
    std::cout << std::fixed << std::setprecision(1);
    for (const auto& r : results) {
        std::cout << std::left << std::setw(32) << r.name << std::right << std::setw(10)
                  << r.ops_per_sample << std::setw(12) << r.min_ns << std::setw(12) << r.p50_ns
                  << std::setw(12) << r.p95_ns << std::setw(12) << r.mean_ns << std::setw(16)
                  << std::setprecision(0) << r.ops_per_sec << std::setprecision(1) << '\n';
    }
}

void print_csv(const std::vector<BenchmarkResult>& results) {
    std::cout << "benchmark,ops_per_sample,min_ns,p50_ns,p95_ns,mean_ns,ops_per_sec\n";
    std::cout << std::fixed << std::setprecision(2);
    for (const auto& r : results) {
        std::cout << r.name << ',' << r.ops_per_sample << ',' << r.min_ns << ',' << r.p50_ns << ','
                  << r.p95_ns << ',' << r.mean_ns << ',' << r.ops_per_sec << '\n';
    }
}

}  // namespace

int main(int argc, char** argv) {
    BenchmarkConfig cfg;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--quick") {
            cfg.warmup_samples = 1;
            cfg.samples = 3;
            cfg.scale = 0.05;
        } else if (arg == "--csv") {
            cfg.csv = true;
        } else if (arg == "--filter" && i + 1 < argc) {
            cfg.filter = argv[++i];
        } else if (arg == "--samples" && i + 1 < argc) {
            cfg.samples = std::max<std::size_t>(1, std::stoull(argv[++i]));
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: alloc_warden_benchmarks [--quick] [--csv] [--samples N] "
                         "[--filter SUBSTR]\n";
            return 0;
        } else {
            std::cerr << "Unknown argument: " << arg << '\n';
            return 2;
        }
    }

    using BenchFn = BenchmarkResult (*)(const BenchmarkConfig&);
    const std::vector<std::pair<std::string_view, BenchFn>> suite{
        {"governor_reserve_release", bench_governor_reserve_release},
        {"governor_contended_4t", bench_governor_contended_4t},
        {"manager_acquire_hit", bench_manager_acquire_hit},
        {"manager_acquire_lru_evict", bench_manager_acquire_lru_evict},
        {"manager_trim_idle_batch_32", bench_manager_trim_idle_batch_32},
        {"scheduler_submit_noop_1w", bench_scheduler_submit_noop_1w},
        {"scheduler_burst_1024_4w", bench_scheduler_burst_1024_4w},
        {"c_api_acquire_hit", bench_c_api_acquire_hit},
        {"c_api_submit_ex_burst_512_4w", bench_c_api_submit_ex_burst_512_4w},
        {"manager_acquire_shared_hit", bench_manager_acquire_shared_hit},
        {"scheduler_multi_resource_pair_4w", bench_scheduler_multi_resource_pair_4w},
        {"scheduler_burst_1024_aging_4w", bench_scheduler_burst_1024_aging_4w},
        {"calibration_pss_16_samples", bench_calibration_pss_16_samples},
    };

    try {
        std::vector<BenchmarkResult> results;
        for (const auto& [name, fn] : suite) {
            if (!cfg.filter.empty() && name.find(cfg.filter) == std::string_view::npos) {
                continue;
            }
            results.push_back(fn(cfg));
        }
        if (cfg.csv) {
            print_csv(results);
        } else {
            print_table(results);
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "Benchmark error: " << e.what() << '\n';
        return 1;
    }
}

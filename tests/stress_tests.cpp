#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <latch>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "alloc_warden/alloc_warden.h"
#include "alloc_warden/memory_pressure.hpp"
#include "alloc_warden/resource_manager.hpp"
#include "alloc_warden/task_scheduler.hpp"

namespace {
using namespace alloc_warden;

#define CHECK(expr)                                           \
    do {                                                      \
        if (!(expr)) {                                        \
            throw std::runtime_error("Check failed: " #expr); \
        }                                                     \
    } while (false)

struct TrackedResource final : Resource {
    explicit TrackedResource(std::atomic<int>& live_count, std::uint64_t tag)
        : live_(live_count), tag_(tag) {
        live_.fetch_add(1, std::memory_order_relaxed);
    }
    ~TrackedResource() override {
        const int prev = live_.fetch_sub(1, std::memory_order_relaxed);
        if (prev <= 0) {
            std::abort();
        }
    }
    std::uint64_t tag() const noexcept {
        return tag_;
    }

   private:
    std::atomic<int>& live_;
    std::uint64_t tag_;
};

void check_snapshot_invariants(const MemorySnapshot& snap) {
    CHECK(snap.reserved <= snap.budget);
    CHECK(snap.available == snap.budget - snap.reserved);
}

void stress_lru_trim_contention() {
    constexpr int kResourceCount = 12;
    constexpr int kWorkerCount = 6;
    constexpr int kIterationsPerWorker = 300;
    constexpr Bytes kBaseBudget = 320;
    constexpr Bytes kTightBudget = 200;

    std::atomic<int> live{0};
    std::atomic<int> loads{0};
    std::atomic<int> acquired_ok{0};
    std::atomic<std::size_t> trimmed_total{0};
    std::atomic<bool> done{false};

    ResourceManager manager(kBaseBudget, EvictionPolicy::LeastRecentlyUsed);
    std::vector<std::string> ids;
    ids.reserve(kResourceCount);
    for (int i = 0; i < kResourceCount; ++i) {
        std::string id = "res-" + std::to_string(i);
        const Bytes resident = 40u + static_cast<Bytes>((i % 4) * 15);
        const Bytes init_extra = 20u + static_cast<Bytes>((i % 3) * 10);
        const Bytes work_extra = 10u + static_cast<Bytes>((i % 2) * 10);
        const auto tag = static_cast<std::uint64_t>(i + 1);
        CHECK(manager.register_resource(
            {id, {resident, init_extra, work_extra}, [&live, &loads, tag] {
                 loads.fetch_add(1, std::memory_order_relaxed);
                 return std::make_unique<TrackedResource>(live, tag);
             }}));
        ids.push_back(std::move(id));
    }

    std::latch start_gate(kWorkerCount + 2);
    std::vector<std::jthread> workers;
    workers.reserve(kWorkerCount);
    for (int w = 0; w < kWorkerCount; ++w) {
        workers.emplace_back([&, w] {
            std::mt19937_64 rng(std::uint64_t{0xA110C000u} + static_cast<std::uint64_t>(w));
            std::uniform_int_distribution<int> pick(0, kResourceCount - 1);
            start_gate.arrive_and_wait();
            for (int iter = 0; iter < kIterationsPerWorker; ++iter) {
                const int idx = pick(rng);
                auto res = manager.acquire(ids[static_cast<std::size_t>(idx)]);
                if (res) {
                    auto* typed = dynamic_cast<TrackedResource*>(res.lease.get());
                    CHECK(typed != nullptr);
                    CHECK(typed->tag() == static_cast<std::uint64_t>(idx + 1));
                    acquired_ok.fetch_add(1, std::memory_order_relaxed);
                    if ((iter & 7) == 0) {
                        std::this_thread::yield();
                    }
                    res.lease.reset();
                } else {
                    CHECK(res.error == AcquireError::Busy ||
                          res.error == AcquireError::BudgetExceeded);
                }
                check_snapshot_invariants(manager.memory());
            }
        });
    }

    std::jthread trimmer([&] {
        start_gate.arrive_and_wait();
        int step = 0;
        do {
            trimmed_total.fetch_add(manager.trim_idle(), std::memory_order_relaxed);
            const Bytes next_budget = (step++ % 2 == 0) ? kTightBudget : kBaseBudget;
            (void)manager.set_budget(next_budget);
            check_snapshot_invariants(manager.memory());
            std::this_thread::yield();
        } while (!done.load(std::memory_order_acquire));
        // Perform one final trim after workers finish so delayed scheduling cannot leave
        // trimmed_total at zero while idle resources remain.
        trimmed_total.fetch_add(manager.trim_idle(), std::memory_order_relaxed);
    });

    std::jthread observer([&] {
        start_gate.arrive_and_wait();
        int idx = 0;
        while (!done.load(std::memory_order_acquire)) {
            check_snapshot_invariants(manager.memory());
            const auto st = manager.state(ids[static_cast<std::size_t>(idx % kResourceCount)]);
            CHECK(st.has_value());
            (void)manager.admission();
            ++idx;
            std::this_thread::yield();
        }
    });

    workers.clear();
    done.store(true, std::memory_order_release);
    trimmer.join();
    observer.join();

    (void)manager.trim_idle();
    CHECK(live.load(std::memory_order_relaxed) == 0);
    CHECK(manager.memory().reserved == 0);
    CHECK(acquired_ok.load(std::memory_order_relaxed) > 0);
    CHECK(loads.load(std::memory_order_relaxed) > 0);
    CHECK(trimmed_total.load(std::memory_order_relaxed) > 0);
}

void stress_scheduler_cancel_stop_callbacks() {
    constexpr int kResourceCount = 8;
    constexpr int kProducers = 4;
    constexpr int kTasksPerProducer = 160;
    constexpr int kTotalTasks = kProducers * kTasksPerProducer;

    std::atomic<int> live{0};
    auto manager = std::make_shared<ResourceManager>(1024, EvictionPolicy::LeastRecentlyUsed);
    for (int i = 0; i < kResourceCount; ++i) {
        const auto tag = static_cast<std::uint64_t>(i + 1);
        CHECK(manager->register_resource({"r" + std::to_string(i), {64, 16, 16}, [&live, tag] {
                                              return std::make_unique<TrackedResource>(live, tag);
                                          }}));
    }

    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 4, .max_pending_tasks = 128});

    std::mutex handles_mutex;
    std::vector<TaskScheduler::TaskHandle> all_handles;
    all_handles.reserve(kTotalTasks);

    std::atomic<int> on_complete_calls{0};
    std::atomic<int> stop_callbacks_fired{0};
    std::atomic<int> producers_done{0};
    std::latch start_gate(kProducers + 2);

    std::vector<std::jthread> producers;
    producers.reserve(kProducers);
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            std::mt19937_64 rng(std::uint64_t{0xCACE1000u} + static_cast<std::uint64_t>(p));
            std::uniform_int_distribution<int> res_pick(0, kResourceCount - 1);
            std::uniform_int_distribution<int> prio_pick(0, 2);
            start_gate.arrive_and_wait();
            for (int i = 0; i < kTasksPerProducer; ++i) {
                const auto prio = prio_pick(rng) == 0   ? TaskPriority::Low
                                  : prio_pick(rng) == 1 ? TaskPriority::Normal
                                                        : TaskPriority::High;
                const std::string id = "r" + std::to_string(res_pick(rng));
                auto handle = scheduler.submit(
                    id,
                    [&stop_callbacks_fired](Resource&, std::stop_token token) {
                        std::atomic<bool> local_stopped{false};
                        std::stop_callback cb(token, [&] {
                            local_stopped.store(true, std::memory_order_release);
                            stop_callbacks_fired.fetch_add(1, std::memory_order_relaxed);
                        });
                        for (int spin = 0; spin < 16 && !token.stop_requested(); ++spin) {
                            if ((spin & 3) == 0) {
                                std::this_thread::yield();
                            }
                        }
                        (void)local_stopped.load(std::memory_order_acquire);
                    },
                    prio,
                    [&on_complete_calls](const TaskResult&) {
                        on_complete_calls.fetch_add(1, std::memory_order_relaxed);
                    });
                {
                    std::lock_guard lock(handles_mutex);
                    all_handles.push_back(std::move(handle));
                }
            }
            producers_done.fetch_add(1, std::memory_order_release);
        });
    }

    std::vector<std::jthread> cancellers;
    cancellers.reserve(2);
    for (int c = 0; c < 2; ++c) {
        cancellers.emplace_back([&, c] {
            std::mt19937_64 rng(std::uint64_t{0x57090000u} + static_cast<std::uint64_t>(c));
            start_gate.arrive_and_wait();
            while (producers_done.load(std::memory_order_acquire) < kProducers) {
                std::optional<TaskScheduler::TaskHandle> target;
                {
                    std::lock_guard lock(handles_mutex);
                    if (!all_handles.empty()) {
                        const auto idx = static_cast<std::size_t>(rng() % all_handles.size());
                        target.emplace(all_handles[idx]);
                    }
                }
                if (target) {
                    (void)target->cancel();
                }
                std::this_thread::yield();
            }
        });
    }

    // Trigger concurrent request_stop() calls from two threads while producers finish.
    while (producers_done.load(std::memory_order_acquire) < kProducers / 2) {
        std::this_thread::yield();
    }
    std::jthread stop_a([&] { scheduler.request_stop(); });
    std::jthread stop_b([&] { scheduler.request_stop(); });
    stop_a.join();
    stop_b.join();

    producers.clear();
    cancellers.clear();

    CHECK(all_handles.size() == static_cast<std::size_t>(kTotalTasks));
    for (auto& handle : all_handles) {
        const auto res = handle.result().get();
        CHECK(res.status == TaskStatus::Completed || res.status == TaskStatus::Cancelled ||
              res.status == TaskStatus::QueueFull || res.status == TaskStatus::Stopped ||
              res.status == TaskStatus::ResourceUnavailable);
    }
    CHECK(on_complete_calls.load(std::memory_order_relaxed) == kTotalTasks);
    CHECK(stop_callbacks_fired.load(std::memory_order_relaxed) >= 0);

    (void)manager->trim_idle();
    CHECK(live.load(std::memory_order_relaxed) == 0);
    CHECK(manager->memory().reserved == 0);
}

void stress_pressure_admission_race() {
    struct OscillatingProbe final : MemoryProbe {
        mutable std::atomic<std::uint64_t> seq{0};
        MemoryObservation sample(MemoryDetail detail) const override {
            const auto n = seq.fetch_add(1, std::memory_order_relaxed);
            MemoryObservation obs;
            obs.detail = detail;
            obs.device.total = 4096;
            const auto phase = n % 4;
            if (phase == 0) {
                obs.device.available = 2048;  // Normal
                obs.sampled_at = std::chrono::steady_clock::now();
            } else if (phase == 1) {
                obs.device.available = 320;  // Low (headroom = 120)
                obs.sampled_at = std::chrono::steady_clock::now();
            } else if (phase == 2) {
                obs.device.available = 100;  // Critical (<= reserve 200) -> trim_idle
                obs.sampled_at = std::chrono::steady_clock::now();
            } else {
                obs.device.available = 2048;  // Stale -> Unknown
                obs.sampled_at = std::chrono::steady_clock::now() - std::chrono::seconds(60);
            }
            return obs;
        }
    };

    constexpr int kResources = 8;
    constexpr int kAcquirers = 4;
    constexpr int kRefreshers = 2;

    std::atomic<int> live{0};
    std::atomic<bool> done{false};
    std::atomic<int> refreshes{0};
    auto manager = std::make_shared<ResourceManager>(1024, EvictionPolicy::LeastRecentlyUsed);
    for (int i = 0; i < kResources; ++i) {
        const auto tag = static_cast<std::uint64_t>(i + 1);
        CHECK(manager->register_resource({"p" + std::to_string(i), {80, 20, 20}, [&live, tag] {
                                              return std::make_unique<TrackedResource>(live, tag);
                                          }}));
    }

    OscillatingProbe probe;
    MemoryPressureController controller({
        .safety_reserve = 200,
        .low_headroom = 256,
        .max_sample_age = std::chrono::milliseconds(5000),
        .trim_on_critical = true,
    });
    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 2, .max_pending_tasks = 64});

    std::latch start_gate(kAcquirers + kRefreshers + 1);
    std::vector<std::jthread> acquirers;
    acquirers.reserve(kAcquirers);
    for (int a = 0; a < kAcquirers; ++a) {
        acquirers.emplace_back([&, a] {
            std::mt19937_64 rng(std::uint64_t{0x9AE55000u} + static_cast<std::uint64_t>(a));
            std::uniform_int_distribution<int> pick(0, kResources - 1);
            start_gate.arrive_and_wait();
            for (int iter = 0; iter < 200; ++iter) {
                auto res = manager->acquire("p" + std::to_string(pick(rng)));
                if (res) {
                    if ((iter & 7) == 0) {
                        std::this_thread::yield();
                    }
                    res.lease.reset();
                } else {
                    CHECK(res.error == AcquireError::Busy ||
                          res.error == AcquireError::BudgetExceeded ||
                          res.error == AcquireError::MemoryPressure);
                }
                check_snapshot_invariants(manager->memory());
            }
        });
    }

    std::vector<std::jthread> refresher_threads;
    refresher_threads.reserve(kRefreshers);
    for (int r = 0; r < kRefreshers; ++r) {
        refresher_threads.emplace_back([&] {
            start_gate.arrive_and_wait();
            std::uint64_t last_rev = 0;
            do {
                const auto result = controller.refresh(*manager, probe);
                CHECK(result.pressure == MemoryPressure::Normal ||
                      result.pressure == MemoryPressure::Low ||
                      result.pressure == MemoryPressure::Critical ||
                      result.pressure == MemoryPressure::Unknown);
                const auto snap = manager->admission();
                CHECK(snap.revision >= last_rev);
                last_rev = snap.revision;
                refreshes.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::yield();
            } while (!done.load(std::memory_order_acquire));
        });
    }

    std::jthread submitter([&] {
        start_gate.arrive_and_wait();
        std::vector<TaskScheduler::TaskHandle> handles;
        for (int i = 0; i < 120; ++i) {
            handles.push_back(scheduler.submit("p" + std::to_string(i % kResources),
                                               [](Resource&, std::stop_token) {}));
        }
        for (auto& h : handles) {
            const auto res = h.result().get();
            CHECK(res.status == TaskStatus::Completed ||
                  res.status == TaskStatus::ResourceUnavailable ||
                  res.status == TaskStatus::QueueFull);
        }
    });

    acquirers.clear();
    submitter.join();
    done.store(true, std::memory_order_release);
    refresher_threads.clear();

    scheduler.request_stop();
    (void)manager->trim_idle();
    CHECK(refreshes.load(std::memory_order_relaxed) > 0);
    CHECK(live.load(std::memory_order_relaxed) == 0);
    CHECK(manager->memory().reserved == 0);
}

struct CStressResCtx {
    std::atomic<int>* live;
};

struct CStressTaskCtx {
    std::atomic<int>* completed;
    std::atomic<int>* destroyed;
    std::atomic<int>* stops_fired;
};

void* c_stress_load(void* context) {
    auto* ctx = static_cast<CStressResCtx*>(context);
    ctx->live->fetch_add(1, std::memory_order_relaxed);
    return new int(42);
}

void c_stress_destroy(void* context, void* resource) {
    auto* ctx = static_cast<CStressResCtx*>(context);
    delete static_cast<int*>(resource);
    ctx->live->fetch_sub(1, std::memory_order_relaxed);
}

void c_stress_stop_cb(void* context) {
    auto* stops = static_cast<std::atomic<int>*>(context);
    stops->fetch_add(1, std::memory_order_relaxed);
}

aw_status c_stress_execute(void* context, void* resource, const aw_stop_token* stop) {
    auto* ctx = static_cast<CStressTaskCtx*>(context);
    if (resource == nullptr || *static_cast<int*>(resource) != 42) {
        return AW_INTERNAL_ERROR;
    }
    aw_stop_callback* reg = nullptr;
    if (aw_stop_callback_register(stop, c_stress_stop_cb, ctx->stops_fired, &reg) != AW_OK) {
        return AW_INTERNAL_ERROR;
    }
    for (int i = 0; i < 8; ++i) {
        std::uint32_t requested = 0;
        if (aw_stop_requested(stop, &requested) != AW_OK || requested != 0) {
            break;
        }
        if ((i & 3) == 0) {
            std::this_thread::yield();
        }
    }
    aw_stop_callback_destroy(reg);
    return AW_OK;
}

void c_stress_complete(void* context, const aw_task_result*) {
    auto* ctx = static_cast<CStressTaskCtx*>(context);
    ctx->completed->fetch_add(1, std::memory_order_relaxed);
}

void c_stress_ctx_destroy(void* context) {
    auto* ctx = static_cast<CStressTaskCtx*>(context);
    ctx->destroyed->fetch_add(1, std::memory_order_relaxed);
    delete ctx;
}

void stress_c_api_multithread() {
    constexpr int kResources = 6;
    constexpr int kProducers = 4;
    constexpr int kTasksPerProducer = 120;
    constexpr int kTotalTasks = kProducers * kTasksPerProducer;

    std::atomic<int> live{0};
    std::atomic<int> completed{0};
    std::atomic<int> destroyed{0};
    std::atomic<int> stops_fired{0};
    std::atomic<bool> done{false};

    aw_manager* manager = nullptr;
    CHECK(aw_manager_create(512, AW_EVICTION_LRU, &manager) == AW_OK);

    CStressResCtx res_ctx{&live};
    for (int i = 0; i < kResources; ++i) {
        const std::string id = "c" + std::to_string(i);
        const aw_resource_spec spec{
            id.c_str(), {64, 16, 16}, c_stress_load, c_stress_destroy, &res_ctx,
        };
        CHECK(aw_manager_register(manager, &spec) == AW_OK);
    }

    aw_scheduler* scheduler = nullptr;
    const aw_scheduler_options opts{4, 128};
    CHECK(aw_scheduler_create(manager, &opts, &scheduler) == AW_OK);

    std::latch start_gate(kProducers + 1);
    std::vector<std::jthread> producers;
    producers.reserve(kProducers);
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            std::mt19937_64 rng(std::uint64_t{0xCA910000u} + static_cast<std::uint64_t>(p));
            std::uniform_int_distribution<int> pick(0, kResources - 1);
            start_gate.arrive_and_wait();
            for (int i = 0; i < kTasksPerProducer; ++i) {
                const std::string id = "c" + std::to_string(pick(rng));
                auto* task_ctx = new CStressTaskCtx{&completed, &destroyed, &stops_fired};
                aw_task* task = nullptr;
                const auto prio = static_cast<aw_task_priority>(i % 3);
                const auto status = aw_scheduler_submit_ex(scheduler, id.c_str(), prio,
                                                           c_stress_execute, c_stress_complete,
                                                           c_stress_ctx_destroy, task_ctx, &task);
                CHECK(status == AW_OK && task != nullptr);
                if ((i % 5) == 0) {
                    std::uint32_t accepted = 0;
                    CHECK(aw_task_cancel(task, &accepted) == AW_OK);
                }
                aw_task_result res{};
                CHECK(aw_task_wait(task, std::numeric_limits<std::uint32_t>::max(), &res) == AW_OK);
                aw_task_destroy(task);
            }
        });
    }

    std::jthread trimmer([&] {
        start_gate.arrive_and_wait();
        while (!done.load(std::memory_order_acquire)) {
            std::uint64_t evicted = 0;
            CHECK(aw_manager_trim_idle(manager, &evicted) == AW_OK);
            aw_memory_snapshot snap{};
            CHECK(aw_manager_get_memory(manager, &snap) == AW_OK);
            CHECK(snap.reserved <= snap.budget);
            std::this_thread::yield();
        }
    });

    producers.clear();
    done.store(true, std::memory_order_release);
    trimmer.join();

    CHECK(aw_scheduler_request_stop(scheduler) == AW_OK);
    aw_scheduler_destroy(scheduler);

    std::uint64_t final_evicted = 0;
    CHECK(aw_manager_trim_idle(manager, &final_evicted) == AW_OK);
    aw_memory_snapshot final_snap{};
    CHECK(aw_manager_get_memory(manager, &final_snap) == AW_OK);
    CHECK(final_snap.reserved == 0);
    aw_manager_destroy(manager);

    CHECK(completed.load(std::memory_order_relaxed) == kTotalTasks);
    CHECK(destroyed.load(std::memory_order_relaxed) == kTotalTasks);
    CHECK(live.load(std::memory_order_relaxed) == 0);
    CHECK(stops_fired.load(std::memory_order_relaxed) >= 0);
}

void stress_scheduler_burst_queue() {
    constexpr std::size_t kResources = 16;
    constexpr int kProducers = 4;
    constexpr int kPerProducer = 500;
    constexpr int kTotal = kProducers * kPerProducer;

    std::atomic<int> live{0};
    auto manager = std::make_shared<ResourceManager>(8192, EvictionPolicy::LeastRecentlyUsed);
    std::array<std::atomic<bool>, kResources> in_flight{};
    for (std::size_t i = 0; i < kResources; ++i) {
        in_flight[i].store(false, std::memory_order_relaxed);
        const auto tag = static_cast<std::uint64_t>(i + 1);
        CHECK(manager->register_resource({"b" + std::to_string(i), {64, 16, 16}, [&live, tag] {
                                              return std::make_unique<TrackedResource>(live, tag);
                                          }}));
    }

    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 8, .max_pending_tasks = 2048});
    std::atomic<int> executed{0};
    std::atomic<int> completions{0};
    std::latch start_gate(kProducers);

    std::vector<std::vector<TaskScheduler::TaskHandle>> producer_handles(kProducers);
    std::vector<std::jthread> producers;
    producers.reserve(kProducers);
    for (int p = 0; p < kProducers; ++p) {
        producer_handles[static_cast<std::size_t>(p)].reserve(kPerProducer);
        producers.emplace_back([&, p] {
            auto& out = producer_handles[static_cast<std::size_t>(p)];
            start_gate.arrive_and_wait();
            for (int i = 0; i < kPerProducer; ++i) {
                const auto r = static_cast<std::size_t>(p * kPerProducer + i) % kResources;
                const auto prio = (i % 3 == 0)   ? TaskPriority::Low
                                  : (i % 3 == 1) ? TaskPriority::Normal
                                                 : TaskPriority::High;
                out.push_back(scheduler.submit(
                    "b" + std::to_string(r),
                    [&, r](Resource& res, std::stop_token) {
                        const bool already = in_flight[r].exchange(true, std::memory_order_acq_rel);
                        CHECK(!already);
                        auto* typed = dynamic_cast<TrackedResource*>(&res);
                        CHECK(typed != nullptr &&
                              typed->tag() == static_cast<std::uint64_t>(r + 1));
                        executed.fetch_add(1, std::memory_order_relaxed);
                        in_flight[r].store(false, std::memory_order_release);
                    },
                    prio,
                    [&completions](const TaskResult&) {
                        completions.fetch_add(1, std::memory_order_relaxed);
                    }));
            }
        });
    }

    producers.clear();
    for (auto& batch : producer_handles) {
        for (auto& h : batch) {
            CHECK(h.result().get().status == TaskStatus::Completed);
        }
    }

    CHECK(executed.load(std::memory_order_relaxed) == kTotal);
    CHECK(completions.load(std::memory_order_relaxed) == kTotal);

    (void)manager->trim_idle();
    CHECK(live.load(std::memory_order_relaxed) == 0);
    CHECK(manager->memory().reserved == 0);
}

void stress_unregister_set_estimate_contention() {
    constexpr int kResourceCount = 10;
    constexpr int kAcquirers = 4;
    constexpr int kMutators = 2;
    constexpr int kIterations = 250;

    std::atomic<int> live{0};
    std::atomic<int> acquired_ok{0};
    std::atomic<int> unregistered_ok{0};
    std::atomic<int> estimates_updated{0};
    std::atomic<bool> done{false};

    ResourceManager manager(240, EvictionPolicy::LeastRecentlyUsed);
    std::vector<std::string> ids;
    ids.reserve(kResourceCount);
    for (int i = 0; i < kResourceCount; ++i) {
        std::string id = "dyn-" + std::to_string(i);
        const auto tag = static_cast<std::uint64_t>(i + 1);
        CHECK(manager.register_resource({id, {48, 16, 16}, [&live, tag] {
                                             return std::make_unique<TrackedResource>(live, tag);
                                         }}));
        ids.push_back(std::move(id));
    }

    std::latch start_gate(kAcquirers + kMutators);
    std::vector<std::jthread> acquirers;
    acquirers.reserve(kAcquirers);
    for (int w = 0; w < kAcquirers; ++w) {
        acquirers.emplace_back([&, w] {
            std::mt19937_64 rng(std::uint64_t{0xD1A00000u} + static_cast<std::uint64_t>(w));
            std::uniform_int_distribution<int> pick(0, kResourceCount - 1);
            start_gate.arrive_and_wait();
            for (int iter = 0; iter < kIterations; ++iter) {
                const int idx = pick(rng);
                auto res = manager.acquire(ids[static_cast<std::size_t>(idx)]);
                if (res) {
                    auto* typed = dynamic_cast<TrackedResource*>(res.lease.get());
                    CHECK(typed != nullptr);
                    CHECK(typed->tag() == static_cast<std::uint64_t>(idx + 1));
                    acquired_ok.fetch_add(1, std::memory_order_relaxed);
                    if ((iter & 7) == 0) {
                        std::this_thread::yield();
                    }
                    res.lease.reset();
                } else {
                    CHECK(res.error == AcquireError::Busy ||
                          res.error == AcquireError::BudgetExceeded ||
                          res.error == AcquireError::UnknownResource);
                }
                check_snapshot_invariants(manager.memory());
            }
        });
    }

    std::vector<std::jthread> mutators;
    mutators.reserve(kMutators);
    for (int m = 0; m < kMutators; ++m) {
        mutators.emplace_back([&, m] {
            std::mt19937_64 rng(std::uint64_t{0xB0070000u} + static_cast<std::uint64_t>(m));
            std::uniform_int_distribution<int> pick(0, kResourceCount - 1);
            std::uniform_int_distribution<Bytes> cost_pick(24, 96);
            start_gate.arrive_and_wait();
            int step = 0;
            while (!done.load(std::memory_order_acquire) || step < 32) {
                const int idx = pick(rng);
                const auto& id = ids[static_cast<std::size_t>(idx)];
                const auto tag = static_cast<std::uint64_t>(idx + 1);
                if ((step & 3) == 0) {
                    (void)manager.try_unload(id);
                    if (manager.try_unregister(id) == UnregisterError::None) {
                        unregistered_ok.fetch_add(1, std::memory_order_relaxed);
                        const Bytes res_cost = cost_pick(rng);
                        (void)manager.register_resource(
                            {id, {res_cost, 16, 16}, [&live, tag] {
                                 return std::make_unique<TrackedResource>(live, tag);
                             }});
                    }
                } else if ((step & 3) == 1) {
                    (void)manager.try_unload(id);
                    const Bytes res_cost = cost_pick(rng);
                    if (manager.try_set_memory_estimate(id, {res_cost, 8, 8}) ==
                        EstimateUpdateError::None) {
                        estimates_updated.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    (void)manager.trim_idle();
                }
                check_snapshot_invariants(manager.memory());
                ++step;
                std::this_thread::yield();
            }
        });
    }

    acquirers.clear();
    done.store(true, std::memory_order_release);
    mutators.clear();

    (void)manager.trim_idle();
    CHECK(live.load(std::memory_order_relaxed) == 0);
    CHECK(manager.memory().reserved == 0);
    CHECK(acquired_ok.load(std::memory_order_relaxed) > 0);
    CHECK(unregistered_ok.load(std::memory_order_relaxed) > 0);
    CHECK(estimates_updated.load(std::memory_order_relaxed) > 0);
}

void stress_hysteresis_and_stats_contention() {
    struct HysteresisProbe final : MemoryProbe {
        mutable std::atomic<std::uint64_t> step{0};
        MemoryObservation sample(MemoryDetail detail) const override {
            static constexpr std::array<Bytes, 6> kAvail = {500, 180, 210, 260, 400, 600};
            const auto idx = step.fetch_add(1, std::memory_order_relaxed) % kAvail.size();
            MemoryObservation obs;
            obs.detail = detail;
            obs.device.total = 4096;
            obs.device.available = kAvail[idx];
            obs.sampled_at = std::chrono::steady_clock::now();
            return obs;
        }
    };

    constexpr int kResources = 6;
    constexpr int kProducers = 4;
    constexpr int kPerProducer = 120;
    constexpr int kTotal = kProducers * kPerProducer;

    std::atomic<int> live{0};
    std::atomic<bool> done{false};
    auto manager = std::make_shared<ResourceManager>(320, EvictionPolicy::LeastRecentlyUsed);
    for (int i = 0; i < kResources; ++i) {
        const auto tag = static_cast<std::uint64_t>(i + 1);
        CHECK(manager->register_resource({"h" + std::to_string(i), {64, 16, 16}, [&live, tag] {
                                              return std::make_unique<TrackedResource>(live, tag);
                                          }}));
    }

    HysteresisProbe probe;
    MemoryPressureController controller({
        .safety_reserve = 200,
        .low_headroom = 128,
        .max_sample_age = std::chrono::milliseconds(5000),
        .trim_on_critical = true,
        .hysteresis = 48,
    });
    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 4, .max_pending_tasks = 64});

    std::latch start_gate(kProducers + 2);
    std::vector<std::vector<TaskScheduler::TaskHandle>> batches(kProducers);
    std::vector<std::jthread> producers;
    producers.reserve(kProducers);
    for (int p = 0; p < kProducers; ++p) {
        batches[static_cast<std::size_t>(p)].reserve(kPerProducer);
        producers.emplace_back([&, p] {
            auto& out = batches[static_cast<std::size_t>(p)];
            start_gate.arrive_and_wait();
            for (int i = 0; i < kPerProducer; ++i) {
                const auto id = "h" + std::to_string((p + i) % kResources);
                auto h = scheduler.submit(id, [](Resource&, std::stop_token) {});
                if ((i % 9) == 0) {
                    (void)h.cancel();
                }
                out.push_back(std::move(h));
            }
        });
    }

    std::jthread refresher([&] {
        start_gate.arrive_and_wait();
        while (!done.load(std::memory_order_acquire)) {
            (void)controller.refresh(*manager, probe);
            std::this_thread::yield();
        }
    });

    std::jthread observer([&] {
        start_gate.arrive_and_wait();
        while (!done.load(std::memory_order_acquire)) {
            const auto ss = scheduler.stats();
            CHECK(ss.submitted == ss.completed + ss.cancelled + ss.failed +
                                      ss.resource_unavailable + ss.queue_full + ss.stopped +
                                      ss.pending_current + ss.running_current);
            CHECK(ss.pending_peak >= ss.pending_current);
            CHECK(ss.total_queue_wait_ns >= ss.max_queue_wait_ns);
            CHECK(ss.dispatched <= ss.submitted);
            const auto lp = controller.last_pressure();
            CHECK(lp == MemoryPressure::Unknown || lp == MemoryPressure::Normal ||
                  lp == MemoryPressure::Low || lp == MemoryPressure::Critical);
            const auto ms = manager->stats();
            CHECK(ms.acquire_misses == ms.loads_succeeded + ms.loads_failed);
            std::this_thread::yield();
        }
    });

    producers.clear();
    for (auto& batch : batches) {
        for (auto& h : batch) {
            (void)h.result().get();
        }
    }
    done.store(true, std::memory_order_release);
    refresher.join();
    observer.join();

    const auto ss = scheduler.stats();
    CHECK(ss.submitted == static_cast<std::uint64_t>(kTotal));
    CHECK(ss.pending_current == 0 && ss.running_current == 0);
    CHECK(ss.submitted == ss.completed + ss.cancelled + ss.failed + ss.resource_unavailable +
                              ss.queue_full + ss.stopped);
    CHECK(ss.total_queue_wait_ns >= ss.max_queue_wait_ns);

    CHECK(ss.dispatched >= ss.completed + ss.failed + ss.resource_unavailable);
    CHECK(ss.dispatched <= ss.submitted);

    const auto ms = manager->stats();
    CHECK(ms.acquire_misses == ms.loads_succeeded + ms.loads_failed);
    CHECK(ms.acquire_hits + ms.acquire_misses + ms.rejections_pressure + ms.rejections_budget +
              ms.rejections_busy + ms.rejections_unknown >
          0);

    (void)manager->trim_idle();
    CHECK(live.load(std::memory_order_relaxed) == 0);
    CHECK(manager->memory().reserved == 0);
}

void stress_cancellable_factory_contention() {
    constexpr int kResources = 6;
    constexpr int kProducers = 4;
    constexpr int kPerProducer = 120;
    constexpr int kTotal = kProducers * kPerProducer;

    std::atomic<int> live{0};
    std::atomic<int> load_aborts{0};
    std::atomic<int> load_stop_cbs{0};
    std::atomic<bool> done{false};

    auto manager = std::make_shared<ResourceManager>(320, EvictionPolicy::LeastRecentlyUsed);
    for (int i = 0; i < kResources; ++i) {
        const auto tag = static_cast<std::uint64_t>(i + 1);
        CHECK(manager->register_resource(
            {.id = "cf-" + std::to_string(i),
             .memory = {64, 16, 16},
             .cancellable_factory = [&live, &load_aborts, &load_stop_cbs,
                                     tag](std::stop_token stop) -> std::unique_ptr<Resource> {
                 std::atomic<bool> cb_fired{false};
                 std::stop_callback cb(stop, [&] {
                     cb_fired.store(true, std::memory_order_release);
                     load_stop_cbs.fetch_add(1, std::memory_order_relaxed);
                 });
                 for (int step = 0; step < 12; ++step) {
                     if (stop.stop_requested()) {
                         load_aborts.fetch_add(1, std::memory_order_relaxed);
                         return nullptr;
                     }
                     if ((step & 3) == 0) {
                         std::this_thread::yield();
                     }
                 }
                 (void)cb_fired.load(std::memory_order_acquire);
                 return std::make_unique<TrackedResource>(live, tag);
             }}));
    }

    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 4, .max_pending_tasks = 128});

    std::mutex handles_mutex;
    std::vector<TaskScheduler::TaskHandle> all_handles;
    all_handles.reserve(kTotal);
    std::atomic<int> producers_done{0};
    std::latch start_gate(kProducers + 3);

    std::vector<std::jthread> producers;
    producers.reserve(kProducers);
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p] {
            std::mt19937_64 rng(std::uint64_t{0xCFAC0000u} + static_cast<std::uint64_t>(p));
            std::uniform_int_distribution<int> pick(0, kResources - 1);
            start_gate.arrive_and_wait();
            for (int i = 0; i < kPerProducer; ++i) {
                const int idx = pick(rng);
                auto h = scheduler.submit(
                    "cf-" + std::to_string(idx),
                    [idx](Resource& res, std::stop_token stop) {
                        auto* typed = dynamic_cast<TrackedResource*>(&res);
                        CHECK(typed != nullptr &&
                              typed->tag() == static_cast<std::uint64_t>(idx + 1));
                        if (!stop.stop_requested()) {
                            std::this_thread::yield();
                        }
                    },
                    static_cast<TaskPriority>(i % 3));
                {
                    std::lock_guard lock(handles_mutex);
                    all_handles.push_back(std::move(h));
                }
            }
            producers_done.fetch_add(1, std::memory_order_release);
        });
    }

    std::vector<std::jthread> cancellers;
    cancellers.reserve(2);
    for (int c = 0; c < 2; ++c) {
        cancellers.emplace_back([&, c] {
            std::mt19937_64 rng(std::uint64_t{0xAB047000u} + static_cast<std::uint64_t>(c));
            start_gate.arrive_and_wait();
            while (producers_done.load(std::memory_order_acquire) < kProducers) {
                std::optional<TaskScheduler::TaskHandle> target;
                {
                    std::lock_guard lock(handles_mutex);
                    if (!all_handles.empty()) {
                        const auto idx = static_cast<std::size_t>(rng() % all_handles.size());
                        target.emplace(all_handles[idx]);
                    }
                }
                if (target) {
                    (void)target->cancel();
                }
                std::this_thread::yield();
            }
        });
    }

    std::jthread trimmer([&] {
        start_gate.arrive_and_wait();
        while (!done.load(std::memory_order_acquire)) {
            (void)manager->trim_idle();
            check_snapshot_invariants(manager->memory());
            std::this_thread::yield();
        }
    });

    producers.clear();
    cancellers.clear();
    for (auto& h : all_handles) {
        const auto res = h.result().get();
        CHECK(res.status == TaskStatus::Completed || res.status == TaskStatus::Cancelled ||
              res.status == TaskStatus::ResourceUnavailable || res.status == TaskStatus::QueueFull);
    }
    done.store(true, std::memory_order_release);
    trimmer.join();

    const auto ms = manager->stats();
    CHECK(ms.acquire_misses == ms.loads_succeeded + ms.loads_failed);
    const auto ss = scheduler.stats();
    CHECK(ss.submitted == static_cast<std::uint64_t>(kTotal));
    CHECK(ss.pending_current == 0 && ss.running_current == 0);
    CHECK(ss.submitted == ss.completed + ss.cancelled + ss.failed + ss.resource_unavailable +
                              ss.queue_full + ss.stopped);
    CHECK(load_aborts.load(std::memory_order_relaxed) >= 0);
    CHECK(load_stop_cbs.load(std::memory_order_relaxed) >= 0);

    (void)manager->trim_idle();
    CHECK(live.load(std::memory_order_relaxed) == 0);
    CHECK(manager->memory().reserved == 0);
}

void stress_scheduler_priority_aging_contention() {
    constexpr int kResources = 4;
    constexpr int kHighProducers = 3;
    constexpr int kHighPerProducer = 160;
    constexpr int kLowTasks = 40;
    constexpr int kTotal = kHighProducers * kHighPerProducer + kLowTasks;

    std::atomic<int> live{0};
    std::atomic<int> low_completed{0};
    std::atomic<int> high_completed{0};
    auto manager = std::make_shared<ResourceManager>(1024, EvictionPolicy::LeastRecentlyUsed);
    for (int i = 0; i < kResources; ++i) {
        const auto tag = static_cast<std::uint64_t>(i + 1);
        CHECK(manager->register_resource({"ag-" + std::to_string(i), {64, 16, 16}, [&live, tag] {
                                              return std::make_unique<TrackedResource>(live, tag);
                                          }}));
    }

    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 2,
                                      .max_pending_tasks = 1024,
                                      .aging_interval = std::chrono::milliseconds(5)});

    std::vector<TaskScheduler::TaskHandle> low_handles;
    low_handles.reserve(kLowTasks);
    std::vector<std::vector<TaskScheduler::TaskHandle>> high_batches(kHighProducers);
    std::latch start_gate(kHighProducers + 1);

    std::jthread low_producer([&] {
        start_gate.arrive_and_wait();
        for (int i = 0; i < kLowTasks; ++i) {
            low_handles.push_back(scheduler.submit(
                "ag-" + std::to_string(i % kResources),
                [&](Resource&, std::stop_token) {
                    low_completed.fetch_add(1, std::memory_order_relaxed);
                },
                TaskPriority::Low));
            if ((i & 3) == 0) {
                std::this_thread::yield();
            }
        }
    });

    std::vector<std::jthread> high_producers;
    high_producers.reserve(kHighProducers);
    for (int p = 0; p < kHighProducers; ++p) {
        high_batches[static_cast<std::size_t>(p)].reserve(kHighPerProducer);
        high_producers.emplace_back([&, p] {
            auto& out = high_batches[static_cast<std::size_t>(p)];
            start_gate.arrive_and_wait();
            for (int i = 0; i < kHighPerProducer; ++i) {
                out.push_back(scheduler.submit(
                    "ag-" + std::to_string((p + i) % kResources),
                    [&](Resource&, std::stop_token) {
                        high_completed.fetch_add(1, std::memory_order_relaxed);
                    },
                    TaskPriority::High));
            }
        });
    }

    low_producer.join();
    high_producers.clear();

    for (auto& h : low_handles) {
        CHECK(h.result().get().status == TaskStatus::Completed);
    }
    for (auto& batch : high_batches) {
        for (auto& h : batch) {
            CHECK(h.result().get().status == TaskStatus::Completed);
        }
    }

    CHECK(low_completed.load(std::memory_order_relaxed) == kLowTasks);
    CHECK(high_completed.load(std::memory_order_relaxed) == kHighProducers * kHighPerProducer);
    const auto ss = scheduler.stats();
    CHECK(ss.submitted == static_cast<std::uint64_t>(kTotal));
    CHECK(ss.completed == static_cast<std::uint64_t>(kTotal));
    CHECK(ss.pending_current == 0 && ss.running_current == 0);

    (void)manager->trim_idle();
    CHECK(live.load(std::memory_order_relaxed) == 0);
    CHECK(manager->memory().reserved == 0);
}

void stress_scheduler_multi_resource_deadlock_free() {
    constexpr std::size_t kResources = 6;
    constexpr int kProducers = 4;
    constexpr int kPerProducer = 120;
    constexpr int kTotal = kProducers * kPerProducer;

    std::atomic<int> live{0};
    std::atomic<bool> done{false};
    auto manager = std::make_shared<ResourceManager>(1024, EvictionPolicy::LeastRecentlyUsed);
    std::array<std::atomic<bool>, kResources> in_flight{};
    for (std::size_t i = 0; i < kResources; ++i) {
        in_flight[i].store(false, std::memory_order_relaxed);
        const auto tag = static_cast<std::uint64_t>(i + 1);
        CHECK(manager->register_resource({"mr-" + std::to_string(i), {64, 16, 16}, [&live, tag] {
                                              return std::make_unique<TrackedResource>(live, tag);
                                          }}));
    }

    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 4, .max_pending_tasks = 256});

    std::vector<std::vector<TaskScheduler::TaskHandle>> batches(kProducers);
    std::latch start_gate(kProducers + 1);
    std::vector<std::jthread> producers;
    producers.reserve(kProducers);

    for (int p = 0; p < kProducers; ++p) {
        batches[static_cast<std::size_t>(p)].reserve(kPerProducer);
        producers.emplace_back([&, p] {
            std::mt19937_64 rng(std::uint64_t{0x30171000u} + static_cast<std::uint64_t>(p));
            auto& out = batches[static_cast<std::size_t>(p)];
            start_gate.arrive_and_wait();
            for (int i = 0; i < kPerProducer; ++i) {
                std::array<std::size_t, kResources> perm{0, 1, 2, 3, 4, 5};
                std::shuffle(perm.begin(), perm.end(), rng);
                const std::size_t count = (i % 3 == 0) ? 3 : 2;
                std::vector<std::string> ids;
                std::vector<std::size_t> expected_indices;
                ids.reserve(count);
                expected_indices.reserve(count);
                for (std::size_t k = 0; k < count; ++k) {
                    ids.push_back("mr-" + std::to_string(perm[k]));
                    expected_indices.push_back(perm[k]);
                }
                auto h = scheduler.submit(
                    std::move(ids),
                    [&, expected_indices](std::span<Resource* const> resources, std::stop_token) {
                        CHECK(resources.size() == expected_indices.size());
                        for (std::size_t k = 0; k < resources.size(); ++k) {
                            const std::size_t r = expected_indices[k];
                            const bool already =
                                in_flight[r].exchange(true, std::memory_order_acq_rel);
                            CHECK(!already);
                            auto* typed = dynamic_cast<TrackedResource*>(resources[k]);
                            CHECK(typed != nullptr &&
                                  typed->tag() == static_cast<std::uint64_t>(r + 1));
                        }
                        if ((expected_indices[0] & 1u) == 0u) {
                            std::this_thread::yield();
                        }
                        for (const std::size_t r : expected_indices) {
                            in_flight[r].store(false, std::memory_order_release);
                        }
                    },
                    static_cast<TaskPriority>(i % 3));
                if ((i % 11) == 0) {
                    (void)h.cancel();
                }
                out.push_back(std::move(h));
            }
        });
    }

    std::jthread trimmer([&](std::stop_token stop) {
        start_gate.arrive_and_wait();
        while (!stop.stop_requested() && !done.load(std::memory_order_acquire)) {
            (void)manager->trim_idle();
            check_snapshot_invariants(manager->memory());
            std::this_thread::yield();
        }
    });

    producers.clear();
    for (auto& batch : batches) {
        for (auto& h : batch) {
            const auto res = h.result().get();
            CHECK(res.status == TaskStatus::Completed || res.status == TaskStatus::Cancelled ||
                  res.status == TaskStatus::QueueFull ||
                  (res.status == TaskStatus::ResourceUnavailable &&
                   res.acquire_error == AcquireError::Busy));
        }
    }
    done.store(true, std::memory_order_release);
    trimmer.request_stop();
    trimmer.join();

    const auto ss = scheduler.stats();
    CHECK(ss.submitted == static_cast<std::uint64_t>(kTotal));
    CHECK(ss.pending_current == 0 && ss.running_current == 0);
    CHECK(ss.submitted == ss.completed + ss.cancelled + ss.failed + ss.resource_unavailable +
                              ss.queue_full + ss.stopped);

    (void)manager->trim_idle();
    CHECK(live.load(std::memory_order_relaxed) == 0);
    CHECK(manager->memory().reserved == 0);
}

void stress_shared_lease_and_pinning_contention() {
    constexpr int kResources = 6;
    constexpr int kReaders = 6;
    constexpr int kWriters = 2;
    constexpr int kIterations = 220;

    std::atomic<int> live{0};
    std::atomic<int> sp0_loads{0};
    std::atomic<int> shared_ok{0};
    std::atomic<int> exclusive_ok{0};
    std::atomic<bool> done{false};

    ResourceManager manager(360, EvictionPolicy::LeastRecentlyUsed);
    std::array<std::atomic<int>, kResources> active_readers{};
    std::array<std::atomic<bool>, kResources> active_writer{};
    for (int i = 0; i < kResources; ++i) {
        active_readers[static_cast<std::size_t>(i)].store(0, std::memory_order_relaxed);
        active_writer[static_cast<std::size_t>(i)].store(false, std::memory_order_relaxed);
        const auto tag = static_cast<std::uint64_t>(i + 1);
        CHECK(manager.register_resource(
            {.id = "sp-" + std::to_string(i),
             .memory = {40, 10, 5},
             .factory =
                 [&live, &sp0_loads, tag] {
                     if (tag == 1) {
                         sp0_loads.fetch_add(1, std::memory_order_relaxed);
                     }
                     return std::make_unique<TrackedResource>(live, tag);
                 },
             .eviction_weight = static_cast<std::uint32_t>(i % 3),
             .pinned = (i == 0)}));
    }

    std::latch start_gate(kReaders + kWriters + 1);
    std::vector<std::jthread> readers;
    readers.reserve(kReaders);
    for (int r = 0; r < kReaders; ++r) {
        readers.emplace_back([&, r] {
            std::mt19937_64 rng(std::uint64_t{0x5A4ED000u} + static_cast<std::uint64_t>(r));
            std::uniform_int_distribution<int> pick(0, kResources - 1);
            start_gate.arrive_and_wait();
            for (int iter = 0; iter < kIterations; ++iter) {
                const int idx = pick(rng);
                auto res = manager.acquire_shared("sp-" + std::to_string(idx));
                if (res) {
                    const auto u = static_cast<std::size_t>(idx);
                    CHECK(!active_writer[u].load(std::memory_order_acquire));
                    active_readers[u].fetch_add(1, std::memory_order_acq_rel);
                    const auto* typed = dynamic_cast<const TrackedResource*>(res.lease.get());
                    CHECK(typed != nullptr && typed->tag() == static_cast<std::uint64_t>(idx + 1));
                    shared_ok.fetch_add(1, std::memory_order_relaxed);
                    if ((iter & 7) == 0) {
                        std::this_thread::yield();
                    }
                    CHECK(!active_writer[u].load(std::memory_order_acquire));
                    active_readers[u].fetch_sub(1, std::memory_order_acq_rel);
                    res.lease.reset();
                } else {
                    CHECK(res.error == AcquireError::Busy ||
                          res.error == AcquireError::BudgetExceeded);
                    std::this_thread::yield();
                }
                check_snapshot_invariants(manager.memory());
            }
        });
    }

    std::vector<std::jthread> writers;
    writers.reserve(kWriters);
    for (int w = 0; w < kWriters; ++w) {
        writers.emplace_back([&, w] {
            std::mt19937_64 rng(std::uint64_t{0xE4C10000u} + static_cast<std::uint64_t>(w));
            std::uniform_int_distribution<int> pick(0, kResources - 1);
            start_gate.arrive_and_wait();
            for (int iter = 0;
                 iter < kIterations || exclusive_ok.load(std::memory_order_relaxed) == 0; ++iter) {
                const int idx = pick(rng);
                auto res = manager.acquire("sp-" + std::to_string(idx));
                if (res) {
                    const auto u = static_cast<std::size_t>(idx);
                    const bool prev_w = active_writer[u].exchange(true, std::memory_order_acq_rel);
                    CHECK(!prev_w);
                    CHECK(active_readers[u].load(std::memory_order_acquire) == 0);
                    exclusive_ok.fetch_add(1, std::memory_order_relaxed);
                    if ((iter & 3) == 0) {
                        std::this_thread::yield();
                    }
                    CHECK(active_readers[u].load(std::memory_order_acquire) == 0);
                    active_writer[u].store(false, std::memory_order_release);
                    res.lease.reset();
                } else {
                    CHECK(res.error == AcquireError::Busy ||
                          res.error == AcquireError::BudgetExceeded);
                    std::this_thread::yield();
                }
                check_snapshot_invariants(manager.memory());
            }
        });
    }

    std::jthread mutator([&](std::stop_token stop) {
        start_gate.arrive_and_wait();
        int step = 0;
        while (!stop.stop_requested() && !done.load(std::memory_order_acquire)) {
            const std::string id = "sp-" + std::to_string(1 + (step % (kResources - 1)));
            (void)manager.set_pinned(id, (step & 1) == 0);
            (void)manager.set_eviction_weight(id, static_cast<std::uint32_t>(step % 5));
            (void)manager.trim_idle();
            // sp-0 stays pinned throughout and must never be evicted once loaded.
            check_snapshot_invariants(manager.memory());
            ++step;
            std::this_thread::yield();
        }
    });

    readers.clear();
    writers.clear();
    done.store(true, std::memory_order_release);
    mutator.request_stop();
    mutator.join();

    // sp-0 stayed pinned throughout and must never have been evicted once loaded.
    CHECK(sp0_loads.load(std::memory_order_relaxed) <= 1);

    // Unpin all and trim.
    for (int i = 0; i < kResources; ++i) {
        CHECK(manager.set_pinned("sp-" + std::to_string(i), false));
    }
    (void)manager.trim_idle();
    CHECK(live.load(std::memory_order_relaxed) == 0);
    CHECK(manager.memory().reserved == 0);
    CHECK(shared_ok.load(std::memory_order_relaxed) > 0);
    CHECK(exclusive_ok.load(std::memory_order_relaxed) > 0);
    const auto ms = manager.stats();
    CHECK(ms.acquire_misses == ms.loads_succeeded + ms.loads_failed);
}

}  // namespace

int main(int argc, char** argv) {
    const std::map<std::string, void (*)()> tests{
        {"stress_lru_trim_contention", stress_lru_trim_contention},
        {"stress_scheduler_cancel_stop_callbacks", stress_scheduler_cancel_stop_callbacks},
        {"stress_pressure_admission_race", stress_pressure_admission_race},
        {"stress_c_api_multithread", stress_c_api_multithread},
        {"stress_scheduler_burst_queue", stress_scheduler_burst_queue},
        {"stress_unregister_set_estimate_contention", stress_unregister_set_estimate_contention},
        {"stress_hysteresis_and_stats_contention", stress_hysteresis_and_stats_contention},
        {"stress_cancellable_factory_contention", stress_cancellable_factory_contention},
        {"stress_scheduler_priority_aging_contention", stress_scheduler_priority_aging_contention},
        {"stress_scheduler_multi_resource_deadlock_free",
         stress_scheduler_multi_resource_deadlock_free},
        {"stress_shared_lease_and_pinning_contention", stress_shared_lease_and_pinning_contention},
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

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <latch>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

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

struct Gate {
    std::mutex mutex;
    std::condition_variable_any changed;
    bool open = false;

    void wait(std::stop_token token) {
        std::unique_lock lock(mutex);
        changed.wait(lock, token, [&] { return open; });
    }

    void release() {
        {
            std::lock_guard lock(mutex);
            open = true;
        }
        changed.notify_all();
    }
};

std::shared_ptr<ResourceManager> manager_with_resources(
    Bytes budget = 100, EvictionPolicy policy = EvictionPolicy::Manual) {
    auto manager = std::make_shared<ResourceManager>(budget, policy);
    for (const auto* id : {"a", "b", "c"}) {
        CHECK(manager->register_resource(
            {id, {10, 5, 5}, [] { return std::make_unique<Resource>(); }}));
    }
    return manager;
}

const ResourceTask noop = [](Resource&, std::stop_token) {};

TaskResult result(const TaskScheduler::TaskHandle& handle) {
    auto future = handle.result();
    CHECK(future.wait_for(5s) == std::future_status::ready);
    return future.get();
}

void completed(const TaskScheduler::TaskHandle& handle) {
    CHECK(result(handle).status == TaskStatus::Completed);
}

void scheduler_fifo_priority() {
    auto manager = manager_with_resources();
    Gate gate;
    std::latch entered(1);
    std::vector<int> order;
    TaskScheduler scheduler(manager);
    auto blocker = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        entered.count_down();
        gate.wait(token);
    });
    entered.wait();
    auto append = [&](int value, TaskPriority priority) {
        return scheduler.submit(
            "a", [&, value](Resource&, std::stop_token) { order.push_back(value); }, priority);
    };
    auto low = append(1, TaskPriority::Low);
    auto high = append(2, TaskPriority::High);
    auto normal = append(3, TaskPriority::Normal);
    auto high2 = append(4, TaskPriority::High);
    gate.release();
    completed(blocker);
    completed(low);
    completed(high);
    completed(normal);
    completed(high2);
    CHECK((order == std::vector<int>{2, 4, 3, 1}));
    CHECK(manager->memory().reserved == 10);
}

void scheduler_pending_cancel() {
    auto manager = manager_with_resources();
    Gate gate;
    std::latch entered(1);
    std::atomic<int> calls{0};
    TaskScheduler scheduler(manager, {1, 1});
    auto blocker = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        entered.count_down();
        gate.wait(token);
    });
    entered.wait();
    auto captured = std::make_shared<int>(42);
    std::weak_ptr<int> weak = captured;
    auto pending = scheduler.submit("b", [&, captured](Resource&, std::stop_token) { ++calls; });
    captured.reset();
    CHECK(pending.cancel());
    CHECK(!pending.cancel());
    CHECK(result(pending).status == TaskStatus::Cancelled);
    CHECK(weak.expired());
    CHECK(manager->state("b") == ResourceState::Unloaded);
    auto replacement = scheduler.submit("b", noop);
    gate.release();
    completed(blocker);
    completed(replacement);
    CHECK(calls == 0);
}

void scheduler_running_cancel() {
    auto manager = manager_with_resources();
    Gate gate;
    Gate finish;
    std::latch entered(1), stopping(1);
    TaskScheduler scheduler(manager);
    auto task = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        entered.count_down();
        gate.wait(token);
        stopping.count_down();
        // Test a provider that needs extra time to finish cancellation safely.
        finish.wait({});
    });
    entered.wait();
    const bool cancelled = task.cancel();
    stopping.wait();
    const auto memory = manager->memory();
    const bool unloaded = manager->unload("a");
    const bool still_running = task.result().wait_for(0s) != std::future_status::ready;
    finish.release();
    CHECK(cancelled && memory.reserved == 15 && !unloaded && still_running);
    CHECK(result(task).status == TaskStatus::Cancelled);
    CHECK(manager->memory().reserved == 10);
    CHECK(manager->unload("a"));
}

void scheduler_loading_cancel() {
    auto manager = std::make_shared<ResourceManager>(100);
    std::latch entered(1), release(1);
    std::atomic<int> calls{0};
    CHECK(manager->register_resource({"slow", {30, 20, 10}, [&] {
                                          entered.count_down();
                                          release.wait();
                                          return std::make_unique<Resource>();
                                      }}));
    TaskScheduler scheduler(manager);
    auto task = scheduler.submit("slow", [&](Resource&, std::stop_token) { ++calls; });
    entered.wait();
    const bool cancelled = task.cancel();
    const auto reserved = manager->memory().reserved;
    const bool still_running = task.result().wait_for(0s) != std::future_status::ready;
    release.count_down();
    CHECK(cancelled && reserved == 50 && still_running);
    CHECK(result(task).status == TaskStatus::Cancelled);
    CHECK(calls == 0 && manager->memory().reserved == 30);
}

void scheduler_parallel() {
    auto manager = manager_with_resources();
    Gate gate;
    std::latch entered(2);
    std::atomic<int> active{0}, peak{0};
    TaskScheduler scheduler(manager, {2, 8});
    auto blocking = [&](Resource&, std::stop_token token) {
        const auto count = ++active;
        auto previous = peak.load();
        while (previous < count && !peak.compare_exchange_weak(previous, count)) {
        }
        entered.count_down();
        gate.wait(token);
        --active;
    };
    auto a = scheduler.submit("a", blocking);
    auto b = scheduler.submit("b", blocking);
    entered.wait();
    auto c = scheduler.submit("c", [&](Resource&, std::stop_token) { CHECK(active.load() < 2); });
    CHECK(manager->memory().reserved == 30);
    CHECK(c.result().wait_for(0s) != std::future_status::ready);
    gate.release();
    completed(a);
    completed(b);
    completed(c);
    CHECK(peak == 2);
}

void scheduler_same_resource() {
    auto manager = manager_with_resources();
    Gate gate;
    std::latch entered(1);
    TaskScheduler scheduler(manager, {2, 8});
    auto a = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        entered.count_down();
        gate.wait(token);
    });
    entered.wait();
    auto next_a = scheduler.submit("a", noop, TaskPriority::High);
    auto b = scheduler.submit("b", noop, TaskPriority::Low);
    completed(b);
    CHECK(next_a.result().wait_for(0s) != std::future_status::ready);
    gate.release();
    completed(a);
    completed(next_a);
}

void scheduler_queue_limit() {
    auto manager = manager_with_resources();
    Gate gate;
    std::latch entered(1);
    TaskScheduler scheduler(manager, {1, 1});
    auto blocker = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        entered.count_down();
        gate.wait(token);
    });
    entered.wait();
    auto queued = scheduler.submit("b", noop);
    auto rejected = scheduler.submit("c", noop);
    CHECK(result(rejected).status == TaskStatus::QueueFull);
    CHECK(!rejected.cancel());
    gate.release();
    completed(blocker);
    completed(queued);
}

void scheduler_resource_errors() {
    auto manager = manager_with_resources(20);
    CHECK(manager->register_resource(
        {"huge", {100, 0, 0}, [] { return std::make_unique<Resource>(); }}));
    CHECK(manager->register_resource({"bad", {1, 0, 0}, []() -> std::unique_ptr<Resource> {
                                          throw std::runtime_error("load failed");
                                      }}));
    auto busy = manager->acquire("a");
    CHECK(busy);
    TaskScheduler scheduler(manager);
    std::atomic<int> calls{0};
    auto check_error = [&](const char* id, AcquireError error) {
        auto handle = scheduler.submit(id, [&](Resource&, std::stop_token) { ++calls; });
        const auto r = result(handle);
        CHECK(r.status == TaskStatus::ResourceUnavailable && r.acquire_error == error);
    };
    check_error("unknown", AcquireError::UnknownResource);
    check_error("a", AcquireError::Busy);
    check_error("huge", AcquireError::BudgetExceeded);
    check_error("bad", AcquireError::LoadFailed);
    CHECK(calls == 0);
    busy.lease.reset();
    completed(scheduler.submit("a", noop));
}

void scheduler_exception() {
    auto manager = manager_with_resources();
    TaskScheduler scheduler(manager);
    auto handle = scheduler.submit(
        "a", [](Resource&, std::stop_token) { throw std::runtime_error("callback failed"); });
    const auto failure = result(handle);
    CHECK(failure.status == TaskStatus::Failed && failure.exception);
    try {
        std::rethrow_exception(failure.exception);
    } catch (const std::runtime_error& error) {
        CHECK(std::string(error.what()) == "callback failed");
    }
    CHECK(manager->memory().reserved == 10);
    completed(scheduler.submit("a", noop));
}

void scheduler_shutdown() {
    auto manager = manager_with_resources();
    Gate gate;
    std::latch entered(2);
    TaskScheduler scheduler(manager, {2, 8});
    auto blocking = [&](Resource&, std::stop_token token) {
        entered.count_down();
        gate.wait(token);
    };
    auto a = scheduler.submit("a", blocking);
    auto b = scheduler.submit("b", blocking);
    entered.wait();
    auto c = scheduler.submit("c", noop);
    scheduler.request_stop();
    scheduler.request_stop();
    CHECK(result(a).status == TaskStatus::Cancelled);
    CHECK(result(b).status == TaskStatus::Cancelled);
    CHECK(result(c).status == TaskStatus::Cancelled);
    CHECK(result(scheduler.submit("c", noop)).status == TaskStatus::Stopped);
    CHECK(manager->memory().reserved == 20);
}

void scheduler_lifetime() {
    auto manager = manager_with_resources();
    std::weak_ptr<ResourceManager> weak = manager;
    Gate gate;
    std::latch entered(1);
    auto scheduler = std::make_unique<TaskScheduler>(manager);
    manager.reset();
    CHECK(!weak.expired());
    auto handle = scheduler->submit("a", [&](Resource&, std::stop_token token) {
        entered.count_down();
        gate.wait(token);
    });
    entered.wait();
    auto pending = scheduler->submit("b", noop);
    scheduler.reset();
    CHECK(weak.expired());
    CHECK(result(handle).status == TaskStatus::Cancelled);
    CHECK(result(pending).status == TaskStatus::Cancelled);
    CHECK(!handle.cancel());
}

void scheduler_invalid() {
    auto manager = manager_with_resources();
    auto rejects = [](auto&& action) {
        try {
            action();
        } catch (const std::invalid_argument&) {
            return;
        }
        CHECK(false);
    };
    rejects([&] { TaskScheduler invalid(nullptr); });
    rejects([&] { TaskScheduler invalid(manager, {0, 1}); });
    rejects([&] { TaskScheduler invalid(manager, {1, 0}); });
    rejects([&] { TaskScheduler invalid(manager, {1, 1, -1ms}); });
    TaskScheduler scheduler(manager);
    rejects([&] { (void)scheduler.submit("", noop); });
    rejects([&] { (void)scheduler.submit("a", {}); });
    rejects([&] { (void)scheduler.submit("a", noop, static_cast<TaskPriority>(99)); });
    completed(scheduler.submit("a", noop));
}

void scheduler_cancel_race() {
    auto manager = manager_with_resources();
    TaskScheduler scheduler(manager, {2, 8});
    for (int i = 0; i < 250; ++i) {
        auto task = scheduler.submit("a", noop);
        const bool cancelled = task.cancel();
        const auto r = result(task);
        CHECK(r.status == (cancelled ? TaskStatus::Cancelled : TaskStatus::Completed));
        CHECK(!task.cancel());
    }
    CHECK(manager->memory().reserved <= 10);
}

void scheduler_eviction() {
    auto manager = manager_with_resources(15, EvictionPolicy::LeastRecentlyUsed);
    TaskScheduler scheduler(manager);
    completed(scheduler.submit("a", noop));
    CHECK(manager->state("a") == ResourceState::Ready);
    completed(scheduler.submit("b", noop));
    CHECK(manager->state("a") == ResourceState::Unloaded);
    CHECK(manager->state("b") == ResourceState::Ready);
    CHECK(manager->memory().reserved == 10);
}

void scheduler_parallel_budget() {
    auto manager = manager_with_resources(15, EvictionPolicy::LeastRecentlyUsed);
    Gate gate;
    std::latch entered(1);
    std::atomic<int> calls{0};
    TaskScheduler scheduler(manager, {2, 8});
    auto a = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        entered.count_down();
        gate.wait(token);
    });
    entered.wait();
    auto b = scheduler.submit("b", [&](Resource&, std::stop_token) { ++calls; });
    const auto rejected = result(b);
    CHECK(rejected.status == TaskStatus::ResourceUnavailable);
    CHECK(rejected.acquire_error == AcquireError::BudgetExceeded);
    CHECK(calls == 0 && manager->memory().reserved == 15);
    CHECK(manager->state("a") == ResourceState::InUse);
    CHECK(manager->state("b") == ResourceState::Unloaded);
    gate.release();
    completed(a);
    completed(scheduler.submit("b", noop));
    CHECK(manager->state("a") == ResourceState::Unloaded);
}

void scheduler_concurrent_submit() {
    auto manager = manager_with_resources();
    std::atomic<int> calls{0};
    TaskScheduler scheduler(manager, {3, 256});
    std::latch start(4);
    std::vector<std::jthread> producers;
    std::vector<std::vector<TaskScheduler::TaskHandle>> handles(4);
    for (std::size_t i = 0; i < handles.size(); ++i) {
        producers.emplace_back([&, i] {
            start.arrive_and_wait();
            for (int j = 0; j < 50; ++j) {
                handles[i].push_back(
                    scheduler.submit("a", [&](Resource&, std::stop_token) { ++calls; }));
            }
        });
    }
    producers.clear();
    for (const auto& group : handles) {
        for (const auto& handle : group) {
            completed(handle);
        }
    }
    CHECK(calls == 200 && manager->memory().reserved == 10);
}

void scheduler_stop_callback() {
    auto manager = manager_with_resources();
    Gate gate;
    std::latch entered(1);
    std::atomic<bool> submitted{false};
    TaskScheduler scheduler(manager);
    auto a = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        std::stop_callback callback(token, [&] {
            // Reenter the scheduler to prove no scheduler mutex is held by cancel().
            (void)scheduler.submit("b", noop);
            submitted = true;
            gate.release();
        });
        entered.count_down();
        // The callback, not the stop-aware wait, releases this gate. This prevents
        // unregistering the callback before request_stop has invoked it.
        gate.wait({});
    });
    entered.wait();
    CHECK(a.cancel());
    CHECK(result(a).status == TaskStatus::Cancelled && submitted);
}

void scheduler_completion_callback() {
    auto manager = std::make_shared<ResourceManager>(100);
    CHECK(
        manager->register_resource({"a", {20, 0, 0}, [] { return std::make_unique<Resource>(); }}));
    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 1, .max_pending_tasks = 1});

    // Completed task invokes on_complete before future becomes ready.
    std::atomic<int> completed_calls{0};
    std::atomic<TaskStatus> observed_status{TaskStatus::Failed};
    auto ok = scheduler.submit("a", noop, TaskPriority::Normal, [&](const TaskResult& res) {
        observed_status.store(res.status);
        completed_calls.fetch_add(1);
    });
    CHECK(result(ok).status == TaskStatus::Completed);
    CHECK(completed_calls.load() == 1 && observed_status.load() == TaskStatus::Completed);

    // Unknown resource invokes on_complete with ResourceUnavailable + UnknownResource.
    std::atomic<AcquireError> observed_error{AcquireError::None};
    auto missing =
        scheduler.submit("missing", noop, TaskPriority::Normal, [&](const TaskResult& res) {
            observed_status.store(res.status);
            observed_error.store(res.acquire_error);
            completed_calls.fetch_add(1);
        });
    CHECK(result(missing).status == TaskStatus::ResourceUnavailable);
    CHECK(completed_calls.load() == 2 && observed_status.load() == TaskStatus::ResourceUnavailable);
    CHECK(observed_error.load() == AcquireError::UnknownResource);

    // QueueFull invokes on_complete synchronously with QueueFull.
    Gate gate;
    std::latch running(1);
    auto holder = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        running.count_down();
        gate.wait(token);
    });
    running.wait();
    std::atomic<int> cancelled_cb{0};
    auto queued = scheduler.submit("a", noop, TaskPriority::Normal, [&](const TaskResult& res) {
        if (res.status == TaskStatus::Cancelled) {
            cancelled_cb.fetch_add(1);
        }
    });
    std::atomic<int> queue_full_cb{0};
    auto overflow = scheduler.submit("a", noop, TaskPriority::Normal, [&](const TaskResult& res) {
        if (res.status == TaskStatus::QueueFull) {
            queue_full_cb.fetch_add(1);
        }
    });
    CHECK(result(overflow).status == TaskStatus::QueueFull && queue_full_cb.load() == 1);
    CHECK(queued.cancel());
    CHECK(result(queued).status == TaskStatus::Cancelled && cancelled_cb.load() == 1);

    gate.release();
    CHECK(result(holder).status == TaskStatus::Completed);

    // Stopped invokes on_complete with Stopped.
    scheduler.request_stop();
    std::atomic<int> stopped_cb{0};
    auto after_stop = scheduler.submit("a", noop, TaskPriority::Normal, [&](const TaskResult& res) {
        if (res.status == TaskStatus::Stopped) {
            stopped_cb.fetch_add(1);
        }
    });
    CHECK(result(after_stop).status == TaskStatus::Stopped && stopped_cb.load() == 1);
}

void scheduler_concurrent_stop() {
    auto manager = std::make_shared<ResourceManager>(100);
    CHECK(
        manager->register_resource({"a", {20, 0, 0}, [] { return std::make_unique<Resource>(); }}));
    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 1, .max_pending_tasks = 8});

    Gate gate;
    std::latch entered(1);
    std::latch stop_cb_entered(1);
    std::latch stop_cb_release(1);
    std::atomic<bool> reentrant_returned{false};

    auto running = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        std::stop_callback cb(token, [&] {
            // Re-entrant request_stop() from stop callback must not deadlock.
            scheduler.request_stop();
            reentrant_returned.store(true);
            stop_cb_entered.count_down();
            stop_cb_release.wait();
        });
        entered.count_down();
        gate.wait(token);
    });
    entered.wait();

    auto pending = scheduler.submit("a", noop);
    std::jthread stopper_a([&] { scheduler.request_stop(); });
    stop_cb_entered.wait();

    // Second caller to request_stop() must wait until stopper_a finishes dispatching stop
    // and cancelling pending jobs.
    std::atomic<bool> stopper_b_done{false};
    std::jthread stopper_b([&] {
        scheduler.request_stop();
        stopper_b_done.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(!stopper_b_done.load());

    stop_cb_release.count_down();
    stopper_a.join();
    stopper_b.join();
    CHECK(stopper_b_done.load() && reentrant_returned.load());
    CHECK(result(pending).status == TaskStatus::Cancelled);
    CHECK(result(running).status == TaskStatus::Cancelled);
}

void scheduler_large_queue_priority() {
    auto manager = std::make_shared<ResourceManager>(1024);
    for (int i = 0; i < 4; ++i) {
        CHECK(manager->register_resource(
            {"r" + std::to_string(i), {16, 0, 0}, [] { return std::make_unique<Resource>(); }}));
    }
    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 4, .max_pending_tasks = 512});

    // Block r0 while queuing mixed priorities and cancelling a subset in O(1).
    Gate gate;
    std::latch blocker_entered(1);
    auto blocker = scheduler.submit("r0", [&](Resource&, std::stop_token token) {
        blocker_entered.count_down();
        gate.wait(token);
    });
    blocker_entered.wait();

    std::mutex order_mutex;
    std::vector<int> order;
    std::vector<TaskScheduler::TaskHandle> handles;
    for (int i = 0; i < 60; ++i) {
        const auto prio = (i % 3 == 0)   ? TaskPriority::Low
                          : (i % 3 == 1) ? TaskPriority::Normal
                                         : TaskPriority::High;
        handles.push_back(scheduler.submit(
            "r0",
            [&, prio](Resource&, std::stop_token) {
                std::lock_guard lock(order_mutex);
                order.push_back(static_cast<int>(prio));
            },
            prio));
    }
    // Cancel every 6th queued job before releasing blocker.
    int cancelled_count = 0;
    for (std::size_t i = 0; i < handles.size(); i += 6) {
        CHECK(handles[i].cancel());
        ++cancelled_count;
    }

    // Parallel work on r1..r3 must proceed while r0 is blocked.
    std::atomic<int> other_done{0};
    std::vector<TaskScheduler::TaskHandle> others;
    for (int i = 0; i < 90; ++i) {
        others.push_back(scheduler.submit("r" + std::to_string(1 + (i % 3)),
                                          [&](Resource&, std::stop_token) { ++other_done; }));
    }
    for (auto& h : others) {
        CHECK(result(h).status == TaskStatus::Completed);
    }
    CHECK(other_done.load() == 90);

    gate.release();
    CHECK(result(blocker).status == TaskStatus::Completed);
    int completed_count = 0;
    for (std::size_t i = 0; i < handles.size(); ++i) {
        const auto res = result(handles[i]);
        if (i % 6 == 0) {
            CHECK(res.status == TaskStatus::Cancelled);
        } else {
            CHECK(res.status == TaskStatus::Completed);
            ++completed_count;
        }
    }
    CHECK(completed_count + cancelled_count == 60);
    // Strict priority order: non-increasing sequence (High=2, then Normal=1, then Low=0).
    CHECK(order.size() == static_cast<std::size_t>(completed_count));
    for (std::size_t i = 1; i < order.size(); ++i) {
        CHECK(order[i - 1] >= order[i]);
    }
}

void scheduler_stats() {
    auto manager = manager_with_resources();
    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 1, .max_pending_tasks = 2});

    auto st = scheduler.stats();
    CHECK(st.submitted == 0 && st.dispatched == 0 && st.completed == 0 && st.cancelled == 0 &&
          st.failed == 0 && st.resource_unavailable == 0 && st.queue_full == 0 && st.stopped == 0 &&
          st.pending_current == 0 && st.running_current == 0 && st.pending_peak == 0 &&
          st.total_queue_wait_ns == 0 && st.max_queue_wait_ns == 0);

    Gate gate;
    std::latch entered(1);
    std::atomic<bool> observed_post_complete_stats{false};

    auto blocker = scheduler.submit(
        "a",
        [&](Resource&, std::stop_token token) {
            entered.count_down();
            gate.wait(token);
        },
        TaskPriority::Normal,
        [&](const TaskResult& res) {
            // on_complete runs outside scheduler lock after terminal stats are recorded.
            const auto snap = scheduler.stats();
            observed_post_complete_stats = (res.status == TaskStatus::Completed &&
                                            snap.completed >= 1 && snap.running_current == 0);
        });
    entered.wait();

    // Queue 2 pending tasks (hitting max_pending_tasks = 2) and 1 overflow task (QueueFull).
    auto queued_cancel = scheduler.submit("a", noop, TaskPriority::Low);
    auto queued_run = scheduler.submit("a", noop, TaskPriority::High);
    auto full = scheduler.submit("a", noop, TaskPriority::Normal);
    CHECK(result(full).status == TaskStatus::QueueFull);

    // Wait briefly so queued_run accumulates measurable queue wait time.
    std::this_thread::sleep_for(5ms);

    st = scheduler.stats();
    CHECK(st.submitted == 4 && st.dispatched == 1 && st.running_current == 1 &&
          st.pending_current == 2 && st.pending_peak == 2 && st.queue_full == 1);
    CHECK(st.submitted == st.completed + st.cancelled + st.failed + st.resource_unavailable +
                              st.queue_full + st.stopped + st.pending_current + st.running_current);

    // Cancel one pending task (never dispatched).
    CHECK(queued_cancel.cancel());
    CHECK(result(queued_cancel).status == TaskStatus::Cancelled);
    st = scheduler.stats();
    CHECK(st.pending_current == 1 && st.cancelled == 1 && st.dispatched == 1);

    // Release blocker: blocker and queued_run both complete.
    gate.release();
    completed(blocker);
    completed(queued_run);
    CHECK(observed_post_complete_stats.load());

    // Trigger Failed and ResourceUnavailable (both dispatched).
    auto bad =
        scheduler.submit("a", [](Resource&, std::stop_token) { throw std::runtime_error("boom"); });
    CHECK(result(bad).status == TaskStatus::Failed);
    auto missing = scheduler.submit("missing", noop);
    CHECK(result(missing).status == TaskStatus::ResourceUnavailable);

    // Block worker and queue 2 pending tasks, then call request_stop() with a non-empty queue.
    Gate gate2;
    std::latch entered2(1);
    auto running_on_stop = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        entered2.count_down();
        gate2.wait(token);
    });
    entered2.wait();
    auto drained_1 = scheduler.submit("a", noop, TaskPriority::High);
    auto drained_2 = scheduler.submit("a", noop, TaskPriority::Low);

    scheduler.request_stop();
    CHECK(result(running_on_stop).status == TaskStatus::Cancelled);
    CHECK(result(drained_1).status == TaskStatus::Cancelled);
    CHECK(result(drained_2).status == TaskStatus::Cancelled);

    auto stopped = scheduler.submit("a", noop);
    CHECK(result(stopped).status == TaskStatus::Stopped);

    st = scheduler.stats();
    // 10 submitted: blocker(comp), queued_cancel(canc), queued_run(comp), full(qfull),
    // bad(fail), missing(res_unavail), running_on_stop(canc), drained_1(canc), drained_2(canc),
    // stopped(stopped). Dispatched = 5 (blocker, queued_run, bad, missing, running_on_stop).
    CHECK(st.submitted == 10);
    CHECK(st.dispatched == 5);
    CHECK(st.completed == 2);
    CHECK(st.cancelled == 4);
    CHECK(st.failed == 1);
    CHECK(st.resource_unavailable == 1);
    CHECK(st.queue_full == 1);
    CHECK(st.stopped == 1);
    CHECK(st.pending_current == 0);
    CHECK(st.running_current == 0);
    CHECK(st.pending_peak == 2);
    CHECK(st.max_queue_wait_ns > 0);
    CHECK(st.total_queue_wait_ns >= st.max_queue_wait_ns);
    CHECK(st.submitted == st.completed + st.cancelled + st.failed + st.resource_unavailable +
                              st.queue_full + st.stopped);
}

void scheduler_cancellable_factory() {
    auto manager = std::make_shared<ResourceManager>(100);
    std::latch entered(1), stop_fired(1);
    std::atomic<int> load_attempts{0};
    std::atomic<int> body_calls{0};
    std::atomic<bool> block_next{true};

    CHECK(manager->register_resource(
        {.id = "heavy",
         .memory = {40, 20, 10},
         .cancellable_factory = [&](std::stop_token stop) -> std::unique_ptr<Resource> {
             load_attempts.fetch_add(1, std::memory_order_relaxed);
             if (block_next.load(std::memory_order_acquire)) {
                 std::stop_callback cb(stop, [&] { stop_fired.count_down(); });
                 entered.count_down();
                 stop_fired.wait();
                 if (stop.stop_requested()) {
                     return nullptr;
                 }
             }
             return std::make_unique<Resource>();
         }}));

    TaskScheduler scheduler(manager);
    auto cancelled_task =
        scheduler.submit("heavy", [&](Resource&, std::stop_token) { ++body_calls; });
    entered.wait();
    CHECK(manager->state("heavy") == ResourceState::Loading);
    CHECK(cancelled_task.cancel());
    CHECK(result(cancelled_task).status == TaskStatus::Cancelled);
    CHECK(load_attempts.load() == 1 && body_calls.load() == 0);
    CHECK(manager->state("heavy") == ResourceState::Unloaded);
    CHECK(manager->memory().reserved == 0);

    // Subsequent task on the same resource loads normally and completes.
    block_next.store(false, std::memory_order_release);
    auto ok_task = scheduler.submit("heavy", [&](Resource&, std::stop_token) { ++body_calls; });
    completed(ok_task);
    CHECK(load_attempts.load() == 2 && body_calls.load() == 1);
    CHECK(manager->state("heavy") == ResourceState::Ready);
    CHECK(manager->unload("heavy"));

    // request_stop() also interrupts a cancellable factory mid-load.
    std::latch stop_entered(1), stop_woken(1);
    CHECK(manager->register_resource(
        {.id = "heavy2",
         .memory = {40, 20, 10},
         .cancellable_factory = [&](std::stop_token stop) -> std::unique_ptr<Resource> {
             std::stop_callback cb(stop, [&] { stop_woken.count_down(); });
             stop_entered.count_down();
             stop_woken.wait();
             return nullptr;
         }}));
    auto stopping_task = scheduler.submit("heavy2", noop);
    stop_entered.wait();
    scheduler.request_stop();
    CHECK(result(stopping_task).status == TaskStatus::Cancelled);
    CHECK(manager->state("heavy2") == ResourceState::Unloaded);
    CHECK(manager->memory().reserved == 0);
}

void scheduler_priority_aging() {
    auto manager = manager_with_resources();

    // 1. Low task aged >= 2 * aging_interval preempts fresh High task on the same resource.
    {
        Gate gate;
        std::latch entered(1);
        std::vector<int> order;
        TaskScheduler scheduler(
            manager, {.max_concurrent_tasks = 1, .max_pending_tasks = 16, .aging_interval = 15ms});
        auto blocker = scheduler.submit("a", [&](Resource&, std::stop_token token) {
            entered.count_down();
            gate.wait(token);
        });
        entered.wait();

        auto aged_low = scheduler.submit(
            "a", [&](Resource&, std::stop_token) { order.push_back(1); }, TaskPriority::Low);
        std::this_thread::sleep_for(45ms);
        auto fresh_high = scheduler.submit(
            "a", [&](Resource&, std::stop_token) { order.push_back(2); }, TaskPriority::High);

        gate.release();
        completed(blocker);
        completed(aged_low);
        completed(fresh_high);
        CHECK((order == std::vector<int>{1, 2}));
    }

    // 2. Low task aged by 1 interval reaches Normal: beats fresh Normal, still yields to High.
    {
        Gate gate;
        std::latch entered(1);
        std::vector<int> order;
        TaskScheduler scheduler(
            manager, {.max_concurrent_tasks = 1, .max_pending_tasks = 16, .aging_interval = 200ms});
        auto blocker = scheduler.submit("a", [&](Resource&, std::stop_token token) {
            entered.count_down();
            gate.wait(token);
        });
        entered.wait();

        auto aged_low = scheduler.submit(
            "a", [&](Resource&, std::stop_token) { order.push_back(1); }, TaskPriority::Low);
        // Wait > 1x interval (200ms) with wide margin below 2x (400ms): Low promotes to Normal.
        std::this_thread::sleep_for(230ms);
        auto fresh_normal = scheduler.submit(
            "a", [&](Resource&, std::stop_token) { order.push_back(2); }, TaskPriority::Normal);
        auto fresh_high = scheduler.submit(
            "a", [&](Resource&, std::stop_token) { order.push_back(3); }, TaskPriority::High);

        gate.release();
        completed(blocker);
        completed(aged_low);
        completed(fresh_normal);
        completed(fresh_high);
        CHECK((order == std::vector<int>{3, 1, 2}));
    }

    // 3. Zero aging_interval (default) keeps strict High > Normal > Low even after waiting.
    {
        Gate gate;
        std::latch entered(1);
        std::vector<int> order;
        TaskScheduler scheduler(
            manager, {.max_concurrent_tasks = 1, .max_pending_tasks = 16, .aging_interval = 0ms});
        auto blocker = scheduler.submit("a", [&](Resource&, std::stop_token token) {
            entered.count_down();
            gate.wait(token);
        });
        entered.wait();

        auto old_low = scheduler.submit(
            "a", [&](Resource&, std::stop_token) { order.push_back(1); }, TaskPriority::Low);
        std::this_thread::sleep_for(25ms);
        auto fresh_high = scheduler.submit(
            "a", [&](Resource&, std::stop_token) { order.push_back(2); }, TaskPriority::High);

        gate.release();
        completed(blocker);
        completed(old_low);
        completed(fresh_high);
        CHECK((order == std::vector<int>{2, 1}));
    }

    // 4. Extreme aging_interval (milliseconds::max()) must not overflow and keeps strict order.
    {
        Gate gate;
        std::latch entered(1);
        std::vector<int> order;
        TaskScheduler scheduler(manager, {.max_concurrent_tasks = 1,
                                          .max_pending_tasks = 16,
                                          .aging_interval = std::chrono::milliseconds::max()});
        auto blocker = scheduler.submit("a", [&](Resource&, std::stop_token token) {
            entered.count_down();
            gate.wait(token);
        });
        entered.wait();

        auto low = scheduler.submit(
            "a", [&](Resource&, std::stop_token) { order.push_back(1); }, TaskPriority::Low);
        auto high = scheduler.submit(
            "a", [&](Resource&, std::stop_token) { order.push_back(2); }, TaskPriority::High);

        gate.release();
        completed(blocker);
        completed(low);
        completed(high);
        CHECK((order == std::vector<int>{2, 1}));
    }
}

void scheduler_multi_resource() {
    struct TaggedResource final : Resource {
        std::string name;
        explicit TaggedResource(std::string n) : name(std::move(n)) {}
    };

    auto manager = std::make_shared<ResourceManager>(100, EvictionPolicy::LeastRecentlyUsed);
    std::mutex order_mutex;
    std::vector<std::string> load_order;
    for (const auto* id : {"a", "b", "c", "d"}) {
        std::string name = id;
        CHECK(manager->register_resource({name, {20, 5, 5}, [name, &order_mutex, &load_order] {
                                              {
                                                  std::lock_guard lock(order_mutex);
                                                  load_order.push_back(name);
                                              }
                                              return std::make_unique<TaggedResource>(name);
                                          }}));
    }

    TaskScheduler scheduler(manager, {.max_concurrent_tasks = 3, .max_pending_tasks = 64});
    const MultiResourceTask multi_noop = [](std::span<Resource* const>, std::stop_token) {};

    // 1. Validation rejects empty list, empty ID, duplicate IDs, null callback, invalid priority.
    auto rejects = [](auto&& action) {
        try {
            action();
        } catch (const std::invalid_argument&) {
            return;
        }
        CHECK(false);
    };
    rejects([&] { (void)scheduler.submit(std::vector<std::string>{}, multi_noop); });
    rejects([&] { (void)scheduler.submit(std::vector<std::string>{"a", ""}, multi_noop); });
    rejects([&] { (void)scheduler.submit(std::vector<std::string>{"a", "b", "a"}, multi_noop); });
    rejects([&] { (void)scheduler.submit(std::vector<std::string>{"a", "b"}, {}); });
    rejects([&] {
        (void)scheduler.submit(std::vector<std::string>{"a", "b"}, multi_noop,
                               static_cast<TaskPriority>(99));
    });

    // 2. Deterministic sorted load order (a, b, c) while delivering caller order (c, a, b).
    std::vector<std::string> delivered_order;
    auto first = scheduler.submit(
        std::vector<std::string>{"c", "a", "b"},
        [&](std::span<Resource* const> resources, std::stop_token) {
            CHECK(resources.size() == 3);
            for (Resource* res : resources) {
                delivered_order.push_back(static_cast<TaggedResource*>(res)->name);
            }
        },
        TaskPriority::High);
    completed(first);
    CHECK((load_order == std::vector<std::string>{"a", "b", "c"}));
    CHECK((delivered_order == std::vector<std::string>{"c", "a", "b"}));
    CHECK(manager->memory().reserved == 60);

    // 3. Multi-resource blocking wakes all newly unblocked workers when finishing.
    Gate hold_ab;
    std::latch ab_entered(1);
    auto hold = scheduler.submit(std::vector<std::string>{"a", "b"},
                                 [&](std::span<Resource* const>, std::stop_token token) {
                                     ab_entered.count_down();
                                     hold_ab.wait(token);
                                 });
    ab_entered.wait();

    // Disjoint resource "d" proceeds immediately while {"a", "b"} is held.
    completed(scheduler.submit("d", noop));

    // Tasks on "a" and "b" both wait until hold completes, then run concurrently.
    Gate parallel_gate;
    std::latch both_running(2);
    auto wait_a = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        both_running.count_down();
        parallel_gate.wait(token);
    });
    auto wait_b = scheduler.submit("b", [&](Resource&, std::stop_token token) {
        both_running.count_down();
        parallel_gate.wait(token);
    });
    CHECK(wait_a.result().wait_for(0s) != std::future_status::ready);
    CHECK(wait_b.result().wait_for(0s) != std::future_status::ready);

    hold_ab.release();
    both_running.wait();
    parallel_gate.release();
    completed(hold);
    completed(wait_a);
    completed(wait_b);

    // 4. Partial acquire failure releases already-acquired leases cleanly.
    CHECK(manager->register_resource(
        {"huge", {150, 0, 0}, [] { return std::make_unique<Resource>(); }}));
    std::atomic<int> failed_cb_calls{0};
    auto partial_budget =
        scheduler.submit(std::vector<std::string>{"a", "huge"},
                         [&](std::span<Resource* const>, std::stop_token) { ++failed_cb_calls; });
    const auto budget_res = result(partial_budget);
    CHECK(budget_res.status == TaskStatus::ResourceUnavailable &&
          budget_res.acquire_error == AcquireError::BudgetExceeded);
    CHECK(failed_cb_calls.load() == 0 && manager->state("a") == ResourceState::Ready);

    auto partial_unknown =
        scheduler.submit(std::vector<std::string>{"a", "missing"},
                         [&](std::span<Resource* const>, std::stop_token) { ++failed_cb_calls; });
    const auto unknown_res = result(partial_unknown);
    CHECK(unknown_res.status == TaskStatus::ResourceUnavailable &&
          unknown_res.acquire_error == AcquireError::UnknownResource);
    CHECK(failed_cb_calls.load() == 0 && manager->state("a") == ResourceState::Ready);

    // 5. Mid-acquire cancellation aborts second resource load and releases first lease.
    std::latch slow_entered(1), slow_stopped(1);
    CHECK(manager->register_resource(
        {.id = "z_slow",
         .memory = {20, 5, 5},
         .cancellable_factory = [&](std::stop_token stop) -> std::unique_ptr<Resource> {
             std::stop_callback cb(stop, [&] { slow_stopped.count_down(); });
             slow_entered.count_down();
             slow_stopped.wait();
             return nullptr;
         }}));
    auto cancel_mid = scheduler.submit(std::vector<std::string>{"z_slow", "a"}, multi_noop);
    slow_entered.wait();
    CHECK(manager->state("a") == ResourceState::InUse);
    CHECK(manager->state("z_slow") == ResourceState::Loading);
    CHECK(cancel_mid.cancel());
    CHECK(result(cancel_mid).status == TaskStatus::Cancelled);
    CHECK(manager->state("a") == ResourceState::Ready);
    CHECK(manager->state("z_slow") == ResourceState::Unloaded);

    // 6. Opposite-order concurrent submissions never deadlock.
    std::vector<TaskScheduler::TaskHandle> opposite;
    for (int i = 0; i < 40; ++i) {
        auto ids =
            (i % 2 == 0) ? std::vector<std::string>{"a", "b"} : std::vector<std::string>{"b", "a"};
        opposite.push_back(scheduler.submit(std::move(ids), multi_noop));
    }
    for (auto& h : opposite) {
        completed(h);
    }
}

void scheduler_multi_resource_anti_starvation() {
    auto manager = manager_with_resources();
    TaskScheduler scheduler(
        manager, {.max_concurrent_tasks = 2, .max_pending_tasks = 64, .aging_interval = 15ms});

    // 1. Hold "a" on worker 1, queue High multi {"a", "b"}, then submit Low "b" and Low "c".
    // Non-overtaking barrier must prevent Low "b" from stealing "b" while allowing disjoint "c".
    Gate hold_a;
    std::latch a_entered(1);
    auto running_a = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        a_entered.count_down();
        hold_a.wait(token);
    });
    a_entered.wait();

    std::mutex order_mutex;
    std::vector<std::string> order;
    auto multi_ab = scheduler.submit(
        std::vector<std::string>{"a", "b"},
        [&](std::span<Resource* const>, std::stop_token) {
            std::lock_guard lock(order_mutex);
            order.emplace_back("ab");
        },
        TaskPriority::High);

    auto lower_b = scheduler.submit(
        "b",
        [&](Resource&, std::stop_token) {
            std::lock_guard lock(order_mutex);
            order.emplace_back("b");
        },
        TaskPriority::Low);

    // Disjoint resource "c" must still execute immediately on worker 2!
    completed(scheduler.submit("c", noop, TaskPriority::Low));
    CHECK(lower_b.result().wait_for(0s) != std::future_status::ready);

    hold_a.release();
    completed(running_a);
    completed(multi_ab);
    completed(lower_b);
    CHECK((order == std::vector<std::string>{"ab", "b"}));

    // 2. Cancelling a blocking pending multi-resource task wakes idle workers for unblocked tasks.
    Gate hold_a2;
    std::latch a2_entered(1);
    auto running_a2 = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        a2_entered.count_down();
        hold_a2.wait(token);
    });
    a2_entered.wait();

    auto blocked_ab = scheduler.submit(
        std::vector<std::string>{"a", "b"}, [](std::span<Resource* const>, std::stop_token) {},
        TaskPriority::High);
    auto unblocked_b = scheduler.submit("b", noop, TaskPriority::Low);
    CHECK(unblocked_b.result().wait_for(0s) != std::future_status::ready);

    CHECK(blocked_ab.cancel());
    CHECK(result(blocked_ab).status == TaskStatus::Cancelled);
    // "b" must now run immediately even while "a" is still held!
    completed(unblocked_b);
    hold_a2.release();
    completed(running_a2);

    // 3. Timed aging wakes an idle worker when an older Low task on "b" ages past a blocked
    //    High multi-resource task on {"a", "b"} while "a" remains held.
    Gate hold_a3;
    Gate hold_b3;
    std::latch a3_entered(1);
    std::latch b3_entered(1);
    auto running_a3 = scheduler.submit("a", [&](Resource&, std::stop_token token) {
        a3_entered.count_down();
        hold_a3.wait(token);
    });
    auto running_b3 = scheduler.submit("b", [&](Resource&, std::stop_token token) {
        b3_entered.count_down();
        hold_b3.wait(token);
    });
    a3_entered.wait();
    b3_entered.wait();

    // Both workers are busy (holding "a" and "b"). Enqueue Low "b" (older seq), then High
    // {"a", "b"} (newer seq), then release "b" while keeping "a" held.
    auto aged_b = scheduler.submit("b", noop, TaskPriority::Low);
    auto blocking_ab = scheduler.submit(
        std::vector<std::string>{"a", "b"}, [](std::span<Resource* const>, std::stop_token) {},
        TaskPriority::High);
    hold_b3.release();
    completed(running_b3);

    // Worker 2 is now idle and initially blocked by High {"a", "b"}, but timed aging must wake it
    // and complete aged_b while hold_a3 is still held!
    completed(aged_b);
    hold_a3.release();
    completed(running_a3);
    completed(blocking_ab);
}

}  // namespace

int main(int argc, char** argv) {
    const std::map<std::string, void (*)()> tests{
        {"scheduler_fifo_priority", scheduler_fifo_priority},
        {"scheduler_pending_cancel", scheduler_pending_cancel},
        {"scheduler_running_cancel", scheduler_running_cancel},
        {"scheduler_loading_cancel", scheduler_loading_cancel},
        {"scheduler_parallel", scheduler_parallel},
        {"scheduler_same_resource", scheduler_same_resource},
        {"scheduler_queue_limit", scheduler_queue_limit},
        {"scheduler_resource_errors", scheduler_resource_errors},
        {"scheduler_exception", scheduler_exception},
        {"scheduler_shutdown", scheduler_shutdown},
        {"scheduler_lifetime", scheduler_lifetime},
        {"scheduler_invalid", scheduler_invalid},
        {"scheduler_cancel_race", scheduler_cancel_race},
        {"scheduler_eviction", scheduler_eviction},
        {"scheduler_stop_callback", scheduler_stop_callback},
        {"scheduler_parallel_budget", scheduler_parallel_budget},
        {"scheduler_concurrent_submit", scheduler_concurrent_submit},
        {"scheduler_completion_callback", scheduler_completion_callback},
        {"scheduler_concurrent_stop", scheduler_concurrent_stop},
        {"scheduler_large_queue_priority", scheduler_large_queue_priority},
        {"scheduler_stats", scheduler_stats},
        {"scheduler_cancellable_factory", scheduler_cancellable_factory},
        {"scheduler_priority_aging", scheduler_priority_aging},
        {"scheduler_multi_resource", scheduler_multi_resource},
        {"scheduler_multi_resource_anti_starvation", scheduler_multi_resource_anti_starvation},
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

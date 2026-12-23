#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#include "alloc_warden/resource_manager.hpp"

namespace alloc_warden {

enum class TaskPriority { Low, Normal, High };
enum class TaskStatus { Completed, Cancelled, ResourceUnavailable, Failed, QueueFull, Stopped };

struct TaskResult {
    TaskStatus status;
    AcquireError acquire_error = AcquireError::None;
    std::exception_ptr exception;
};

struct SchedulerOptions {
    std::size_t max_concurrent_tasks = 1;
    std::size_t max_pending_tasks = 64;
    // Optional anti-starvation priority aging interval. When positive, a pending task's
    // effective priority rises by one level (Low -> Normal -> High) per elapsed aging_interval.
    // Zero disables aging and preserves strict High > Normal > Low ordering.
    std::chrono::milliseconds aging_interval{0};
};

// Lifetime counters and live queue gauges captured atomically under the scheduler lock.
// Queue wait times measure enqueue-to-dispatch latency for tasks picked up by a worker.
struct TaskSchedulerStats {
    std::uint64_t submitted = 0;
    std::uint64_t dispatched = 0;
    std::uint64_t completed = 0;
    std::uint64_t cancelled = 0;
    std::uint64_t failed = 0;
    std::uint64_t resource_unavailable = 0;
    std::uint64_t queue_full = 0;
    std::uint64_t stopped = 0;
    std::uint64_t pending_current = 0;
    std::uint64_t running_current = 0;
    std::uint64_t pending_peak = 0;
    std::uint64_t total_queue_wait_ns = 0;
    std::uint64_t max_queue_wait_ns = 0;
};

// The borrowed resource is valid only for the synchronous callback. Do not retain it or
// start unjoined work using it. Cancellation is cooperative; the lease is held until return.
using ResourceTask = std::function<void(Resource&, std::stop_token)>;

// Multi-resource task variant. The borrowed span contains non-null Resource pointers in the
// exact caller-specified resource_ids order. All leases are held until the callback returns.
using MultiResourceTask = std::function<void(std::span<Resource* const>, std::stop_token)>;

// Invoked exactly once for every submitted task (including immediate QueueFull/Stopped
// rejections, where it runs synchronously on the submitting thread), outside the scheduler lock
// and after releasing the resource lease, right before the task future becomes ready.
// Must not throw, wait on this task, or destroy the scheduler.
using TaskCompletionCallback = std::function<void(const TaskResult&)>;

// Owns worker threads and shares ownership of the manager. Tasks for the same resource ID
// are serialized within this scheduler. External manager calls may still cause Busy.
// Priorities default to strict (High > Normal > Low); when aging_interval > 0, waiting
// Normal/Low tasks age upward one level per elapsed interval to prevent starvation. Equal
// effective priority is FIFO at dispatch, not completion. Higher-ranked blocked multi-resource
// tasks reserve their resource set against lower-ranked conflicting tasks (preventing
// multi-resource starvation) while allowing disjoint resources to execute concurrently.
// Do not block a worker waiting for another task on this scheduler or destroy it from a callback.
// Destruction must not race with member calls and waits for running callbacks/factories to return.
class TaskScheduler final {
    struct Job;
    struct State;

   public:
    class TaskHandle final {
       public:
        // Cancels queued work immediately or requests cooperative cancellation of running work.
        // Stop callbacks may run synchronously. A successful request wins over completion if
        // accepted before the result is committed. Never wait for this task from a stop callback.
        [[nodiscard]] bool cancel() const;
        [[nodiscard]] std::shared_future<TaskResult> result() const;

       private:
        friend class TaskScheduler;
        TaskHandle(const std::shared_ptr<State>& state, const std::shared_ptr<Job>& job,
                   std::shared_future<TaskResult> result);
        std::weak_ptr<State> state_;
        std::weak_ptr<Job> job_;
        std::shared_future<TaskResult> result_;
    };

    explicit TaskScheduler(std::shared_ptr<ResourceManager> manager, SchedulerOptions options = {});
    ~TaskScheduler();
    TaskScheduler(const TaskScheduler&) = delete;
    TaskScheduler& operator=(const TaskScheduler&) = delete;

    // Invalid IDs (empty), callbacks and options are programmer errors (invalid_argument).
    // QueueFull/Stopped are returned as ready results. The queue limit counts pending tasks only.
    // Resource admission errors are reported without automatic retries or priority preemption.
    [[nodiscard]] TaskHandle submit(std::string resource_id, ResourceTask task,
                                    TaskPriority priority = TaskPriority::Normal);
    [[nodiscard]] TaskHandle submit(std::string resource_id, ResourceTask task,
                                    TaskPriority priority, TaskCompletionCallback on_complete);
    // Atomically reserves and acquires all unique resource_ids in deterministic sorted order
    // (guaranteeing deadlock freedom), then invokes task with resources in caller-specified order.
    // Rejects empty lists, empty IDs, duplicate IDs, null callbacks, and invalid priorities.
    [[nodiscard]] TaskHandle submit(std::vector<std::string> resource_ids, MultiResourceTask task,
                                    TaskPriority priority = TaskPriority::Normal);
    [[nodiscard]] TaskHandle submit(std::vector<std::string> resource_ids, MultiResourceTask task,
                                    TaskPriority priority, TaskCompletionCallback on_complete);
    // Stops admission, cancels pending tasks and requests cancellation of running tasks.
    // Does not join workers; stop callbacks and queued capture destruction may run synchronously.
    // Concurrent callers wait until stop dispatch and pending cancellations finish.
    void request_stop();
    [[nodiscard]] TaskSchedulerStats stats() const;

   private:
    static void worker(const std::shared_ptr<State>& state);
    std::shared_ptr<State> state_;
    std::vector<std::jthread> workers_;
};

}  // namespace alloc_warden

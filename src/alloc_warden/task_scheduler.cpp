#include "alloc_warden/task_scheduler.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <iterator>
#include <limits>
#include <list>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace alloc_warden {

namespace {

constexpr std::size_t kPriorityCount = 3;

constexpr std::size_t priority_index(TaskPriority priority) noexcept {
    switch (priority) {
        case TaskPriority::Low:
            return 0;
        case TaskPriority::Normal:
            return 1;
        case TaskPriority::High:
            return 2;
    }
    return 1;
}

std::size_t effective_priority(std::size_t base_priority,
                               std::chrono::steady_clock::time_point enqueued_at,
                               std::chrono::steady_clock::time_point now,
                               std::chrono::milliseconds aging_interval) noexcept {
    if (aging_interval <= std::chrono::milliseconds::zero() ||
        base_priority >= kPriorityCount - 1 || now <= enqueued_at) {
        return base_priority;
    }
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(now - enqueued_at);
    if (elapsed_ms < aging_interval) {
        return base_priority;
    }
    const auto steps = elapsed_ms / aging_interval;
    const auto needed =
        static_cast<std::chrono::milliseconds::rep>(kPriorityCount - 1 - base_priority);
    if (steps >= needed) {
        return kPriorityCount - 1;
    }
    return base_priority + static_cast<std::size_t>(steps);
}

std::uint64_t elapsed_ns(std::chrono::steady_clock::time_point start,
                         std::chrono::steady_clock::time_point end) noexcept {
    if (end <= start) {
        return 0;
    }
    const auto delta = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start);
    return delta.count() > 0 ? static_cast<std::uint64_t>(delta.count()) : 0;
}

void record_terminal_status(TaskSchedulerStats& stats, TaskStatus status) noexcept {
    switch (status) {
        case TaskStatus::Completed:
            ++stats.completed;
            break;
        case TaskStatus::Cancelled:
            ++stats.cancelled;
            break;
        case TaskStatus::ResourceUnavailable:
            ++stats.resource_unavailable;
            break;
        case TaskStatus::Failed:
            ++stats.failed;
            break;
        case TaskStatus::QueueFull:
            ++stats.queue_full;
            break;
        case TaskStatus::Stopped:
            ++stats.stopped;
            break;
    }
}

}  // namespace

struct TaskScheduler::Job {
    enum class Phase { Pending, Running, Finished };
    using Queue = std::list<std::shared_ptr<Job>>;

    std::string resource_id;
    ResourceTask task;
    TaskCompletionCallback on_complete;
    TaskPriority priority;
    std::promise<TaskResult> promise;
    std::stop_source stop;
    Queue::iterator queue_pos{};
    std::chrono::steady_clock::time_point enqueued_at{};
    std::uint64_t enqueue_seq = 0;
    Phase phase = Phase::Pending;
    bool in_queue = false;
    bool cancellation_requested = false;
    bool stop_dispatched = false;

    Job(std::string id, ResourceTask callback, TaskCompletionCallback completion,
        TaskPriority task_priority)
        : resource_id(std::move(id)),
          task(std::move(callback)),
          on_complete(std::move(completion)),
          priority(task_priority) {}

    // Called exactly once, outside the scheduler lock, after the lease has been released.
    void finish(TaskResult result) {
        task = {};
        auto completion = std::move(on_complete);
        on_complete = {};
        if (completion) {
            try {
                completion(result);
            } catch (...) {
            }
            completion = {};
        }
        promise.set_value(std::move(result));
    }
};

struct TaskScheduler::State {
    using Queue = Job::Queue;
    struct NextJob {
        std::size_t priority = kPriorityCount;
        Queue::iterator it{};

        bool found() const noexcept {
            return priority < kPriorityCount;
        }
    };

    std::shared_ptr<ResourceManager> manager;
    const SchedulerOptions options;
    std::mutex mutex;
    std::condition_variable changed;
    std::condition_variable stop_cv;
    std::array<Queue, kPriorityCount> pending;
    std::size_t pending_count = 0;
    Queue running;
    // Views into Job::resource_id strings owned by running jobs (erased before removing from
    // running).
    std::unordered_set<std::string_view> busy_resources;
    std::uint64_t next_enqueue_seq = 0;
    TaskSchedulerStats stats{};
    bool closing = false;
    bool stop_completed = false;
    std::thread::id stop_thread_id{};

    State(std::shared_ptr<ResourceManager> resource_manager, SchedulerOptions config)
        : manager(std::move(resource_manager)), options(config) {
        busy_resources.reserve(config.max_concurrent_tasks);
    }

    // Requires mutex. Without aging, checks High -> Normal -> Low in FIFO order, skipping busy
    // resources in O(1). With aging enabled, inspects the earliest non-busy head of each priority
    // queue and picks the highest effective priority, breaking ties by oldest enqueue_seq.
    NextJob next() {
        if (options.aging_interval <= std::chrono::milliseconds::zero()) {
            for (std::size_t p = kPriorityCount; p-- > 0;) {
                auto& queue = pending[p];
                for (auto it = queue.begin(); it != queue.end(); ++it) {
                    if (!busy_resources.contains((*it)->resource_id)) {
                        return {p, it};
                    }
                }
            }
            return {};
        }

        const auto now = std::chrono::steady_clock::now();
        NextJob best{};
        std::size_t best_effective = 0;
        std::uint64_t best_seq = 0;
        for (std::size_t p = kPriorityCount; p-- > 0;) {
            auto& queue = pending[p];
            for (auto it = queue.begin(); it != queue.end(); ++it) {
                if (!busy_resources.contains((*it)->resource_id)) {
                    const auto eff =
                        effective_priority(p, (*it)->enqueued_at, now, options.aging_interval);
                    const auto seq = (*it)->enqueue_seq;
                    if (!best.found() || eff > best_effective ||
                        (eff == best_effective && seq < best_seq)) {
                        best = {p, it};
                        best_effective = eff;
                        best_seq = seq;
                    }
                    // Queue p is ordered by ascending enqueued_at / enqueue_seq, so later
                    // entries in the same queue cannot beat this candidate.
                    break;
                }
            }
        }
        return best;
    }
};

TaskScheduler::TaskHandle::TaskHandle(const std::shared_ptr<State>& state,
                                      const std::shared_ptr<Job>& job,
                                      std::shared_future<TaskResult> result)
    : state_(state), job_(job), result_(std::move(result)) {}

std::shared_future<TaskResult> TaskScheduler::TaskHandle::result() const {
    return result_;
}

bool TaskScheduler::TaskHandle::cancel() const {
    auto state = state_.lock();
    auto job = job_.lock();
    if (!state || !job) {
        return false;
    }
    bool pending = false;
    {
        std::lock_guard lock(state->mutex);
        if (job->phase == Job::Phase::Finished || job->cancellation_requested) {
            return false;
        }
        job->cancellation_requested = true;
        if (job->phase == Job::Phase::Pending) {
            if (job->in_queue) {
                state->pending[priority_index(job->priority)].erase(job->queue_pos);
                job->in_queue = false;
                --state->pending_count;
            }
            job->phase = Job::Phase::Finished;
            ++state->stats.cancelled;
            pending = true;
        } else {
            job->stop_dispatched = true;
        }
    }
    if (pending) {
        job->finish({TaskStatus::Cancelled, AcquireError::None, {}});
    } else {
        job->stop.request_stop();
    }
    return true;
}

TaskScheduler::TaskScheduler(std::shared_ptr<ResourceManager> manager, SchedulerOptions options) {
    if (!manager || options.max_concurrent_tasks == 0 || options.max_pending_tasks == 0 ||
        options.aging_interval < std::chrono::milliseconds::zero()) {
        throw std::invalid_argument(
            "TaskScheduler requires a manager, positive limits, and non-negative aging_interval");
    }
    state_ = std::make_shared<State>(std::move(manager), options);
    workers_.reserve(options.max_concurrent_tasks);
    try {
        for (std::size_t i = 0; i < options.max_concurrent_tasks; ++i) {
            workers_.emplace_back([state = state_] { worker(state); });
        }
    } catch (...) {
        request_stop();
        throw;
    }
}

TaskScheduler::~TaskScheduler() {
    request_stop();
    // jthread joins here, before the state/manager are destroyed.
    workers_.clear();
}

TaskScheduler::TaskHandle TaskScheduler::submit(std::string resource_id, ResourceTask task,
                                                TaskPriority priority) {
    return submit(std::move(resource_id), std::move(task), priority, {});
}

TaskScheduler::TaskHandle TaskScheduler::submit(std::string resource_id, ResourceTask task,
                                                TaskPriority priority,
                                                TaskCompletionCallback on_complete) {
    if (resource_id.empty() || !task ||
        (priority != TaskPriority::Low && priority != TaskPriority::Normal &&
         priority != TaskPriority::High)) {
        throw std::invalid_argument("Invalid resource task");
    }
    auto job = std::make_shared<Job>(std::move(resource_id), std::move(task),
                                     std::move(on_complete), priority);
    TaskHandle handle(state_, job, job->promise.get_future().share());
    TaskStatus rejected = TaskStatus::Completed;
    {
        std::lock_guard lock(state_->mutex);
        if (state_->closing) {
            rejected = TaskStatus::Stopped;
            ++state_->stats.submitted;
            ++state_->stats.stopped;
        } else if (state_->pending_count >= state_->options.max_pending_tasks) {
            rejected = TaskStatus::QueueFull;
            ++state_->stats.submitted;
            ++state_->stats.queue_full;
        } else {
            auto& queue = state_->pending[priority_index(priority)];
            const auto enqueued_at = std::chrono::steady_clock::now();
            // Allocate the list node before mutating counters so bad_alloc preserves invariants.
            queue.push_back(job);
            job->enqueued_at = enqueued_at;
            job->enqueue_seq = ++state_->next_enqueue_seq;
            job->queue_pos = std::prev(queue.end());
            job->in_queue = true;
            ++state_->pending_count;
            ++state_->stats.submitted;
            state_->stats.pending_peak = std::max(
                state_->stats.pending_peak, static_cast<std::uint64_t>(state_->pending_count));
        }
        if (rejected != TaskStatus::Completed) {
            job->phase = Job::Phase::Finished;
        }
    }
    if (rejected != TaskStatus::Completed) {
        job->finish({rejected, AcquireError::None, {}});
    } else {
        state_->changed.notify_one();
    }
    return handle;
}

void TaskScheduler::request_stop() {
    State::Queue pending;
    {
        std::unique_lock lock(state_->mutex);
        if (state_->closing) {
            if (state_->stop_thread_id == std::this_thread::get_id()) {
                return;
            }
            state_->stop_cv.wait(lock, [&] { return state_->stop_completed; });
            return;
        }
        state_->closing = true;
        state_->stop_thread_id = std::this_thread::get_id();
        for (std::size_t p = kPriorityCount; p-- > 0;) {
            pending.splice(pending.end(), state_->pending[p]);
        }
        state_->pending_count = 0;
        state_->stats.cancelled += static_cast<std::uint64_t>(pending.size());
        for (const auto& job : pending) {
            job->in_queue = false;
            job->phase = Job::Phase::Finished;
            job->cancellation_requested = true;
        }
        for (const auto& job : state_->running) {
            job->cancellation_requested = true;
        }
    }
    struct StopCompletionGuard {
        const std::shared_ptr<State>& state;
        ~StopCompletionGuard() {
            {
                std::lock_guard lock(state->mutex);
                state->stop_completed = true;
            }
            state->stop_cv.notify_all();
        }
    } completion_guard{state_};
    state_->changed.notify_all();
    // Dispatch without holding the scheduler lock: user stop callbacks may run inline.
    for (;;) {
        std::shared_ptr<Job> job;
        {
            std::lock_guard lock(state_->mutex);
            auto it = std::find_if(state_->running.begin(), state_->running.end(),
                                   [](const auto& item) { return !item->stop_dispatched; });
            if (it == state_->running.end()) {
                break;
            }
            job = *it;
            job->stop_dispatched = true;
        }
        job->stop.request_stop();
    }
    for (const auto& job : pending) {
        job->finish({TaskStatus::Cancelled, AcquireError::None, {}});
    }
}

void TaskScheduler::worker(const std::shared_ptr<State>& state) {
    for (;;) {
        std::shared_ptr<Job> job;
        {
            std::unique_lock lock(state->mutex);
            State::NextJob next;
            state->changed.wait(lock, [&] {
                if (state->closing) {
                    return true;
                }
                next = state->next();
                return next.found();
            });
            if (state->closing) {
                return;
            }
            job = *next.it;
            // Perform potentially allocating hash insert before mutating stats or queue state.
            state->busy_resources.insert(job->resource_id);
            const auto wait_ns = elapsed_ns(job->enqueued_at, std::chrono::steady_clock::now());
            if (wait_ns >
                std::numeric_limits<std::uint64_t>::max() - state->stats.total_queue_wait_ns) {
                state->stats.total_queue_wait_ns = std::numeric_limits<std::uint64_t>::max();
            } else {
                state->stats.total_queue_wait_ns += wait_ns;
            }
            state->stats.max_queue_wait_ns = std::max(state->stats.max_queue_wait_ns, wait_ns);
            ++state->stats.dispatched;
            state->running.splice(state->running.end(), state->pending[next.priority], next.it);
            --state->pending_count;
            job->queue_pos = next.it;
            job->phase = Job::Phase::Running;
        }
        TaskResult result{TaskStatus::Completed, AcquireError::None, {}};
        try {
            const auto token = job->stop.get_token();
            // A shutdown may mark a job before its stop callbacks have been dispatched.
            auto cancellation_requested = [&] {
                std::lock_guard lock(state->mutex);
                return job->cancellation_requested;
            };
            // Avoid starting expensive loading when a cancellation is already visible.
            if (!cancellation_requested()) {
                auto acquired = state->manager->acquire(job->resource_id, token);
                if (!acquired) {
                    result = {TaskStatus::ResourceUnavailable, acquired.error, {}};
                } else if (!cancellation_requested()) {
                    job->task(*acquired.lease.get(), token);
                }
                // Lease releases before publishing the result, including on exceptions.
            }
        } catch (...) {
            result = {TaskStatus::Failed, AcquireError::None, std::current_exception()};
        }
        bool has_pending = false;
        {
            std::lock_guard lock(state->mutex);
            if (job->cancellation_requested) {
                result = {TaskStatus::Cancelled, AcquireError::None, {}};
            }
            record_terminal_status(state->stats, result.status);
            job->phase = Job::Phase::Finished;
            state->busy_resources.erase(job->resource_id);
            if (job->in_queue) {
                state->running.erase(job->queue_pos);
                job->in_queue = false;
            }
            has_pending = state->pending_count > 0;
        }
        if (has_pending) {
            state->changed.notify_one();
        }
        job->finish(std::move(result));
    }
}

TaskSchedulerStats TaskScheduler::stats() const {
    std::lock_guard lock(state_->mutex);
    TaskSchedulerStats snapshot = state_->stats;
    snapshot.pending_current = static_cast<std::uint64_t>(state_->pending_count);
    snapshot.running_current = static_cast<std::uint64_t>(state_->running.size());
    return snapshot;
}

}  // namespace alloc_warden

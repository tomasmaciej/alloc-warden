#include "alloc_warden/task_scheduler.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <iterator>
#include <limits>
#include <list>
#include <mutex>
#include <numeric>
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

    // Resource IDs in caller order (never mutated after construction so busy_resources views stay
    // valid while the job is in State::running).
    std::vector<std::string> resource_ids;
    // Indices into resource_ids sorted lexicographically by ID for deadlock-free acquisition.
    std::vector<std::size_t> acquire_order;
    ResourceTask task;
    MultiResourceTask multi_task;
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
        : resource_ids{std::move(id)},
          acquire_order{0},
          task(std::move(callback)),
          on_complete(std::move(completion)),
          priority(task_priority) {}

    Job(std::vector<std::string> ids, std::vector<std::size_t> order, MultiResourceTask callback,
        TaskCompletionCallback completion, TaskPriority task_priority)
        : resource_ids(std::move(ids)),
          acquire_order(std::move(order)),
          multi_task(std::move(callback)),
          on_complete(std::move(completion)),
          priority(task_priority) {}

    // Called exactly once, outside the scheduler lock, after all leases have been released.
    void finish(TaskResult result) {
        task = {};
        multi_task = {};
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
    std::size_t multi_pending_count = 0;
    Queue running;
    // Views into Job::resource_ids strings owned by running jobs (erased before removing from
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

    bool all_resources_free(const Job& job) const noexcept {
        for (const auto& id : job.resource_ids) {
            if (busy_resources.contains(id)) {
                return false;
            }
        }
        return true;
    }

    static bool shares_resource(const Job& lhs, const Job& rhs) noexcept {
        for (const auto& a : lhs.resource_ids) {
            for (const auto& b : rhs.resource_ids) {
                if (a == b) {
                    return true;
                }
            }
        }
        return false;
    }

    // Zero-allocation check against higher-ranked blocked multi-resource jobs in the prefix
    // [pending[q].begin(), cursors[q]) already scanned in descending rank order.
    bool conflicts_with_skipped_multi(
        const Job& candidate,
        const std::array<Queue::iterator, kPriorityCount>& cursors) const noexcept {
        for (std::size_t q = 0; q < kPriorityCount; ++q) {
            for (auto it = pending[q].begin(); it != cursors[q]; ++it) {
                if ((*it)->resource_ids.size() > 1 && shares_resource(candidate, **it)) {
                    return true;
                }
            }
        }
        return false;
    }

    // Requires mutex. Walks pending queues in descending rank order (effective priority, then
    // oldest enqueue_seq). When no multi-resource jobs are pending, uses the fast single-pass
    // path. When multi-resource jobs are pending, higher-ranked blocked multi-resource jobs act
    // as a non-overtaking barrier for their conflicting resources so single-resource traffic
    // cannot starve them, while disjoint resources continue to dispatch concurrently.
    NextJob next() {
        const bool aging = options.aging_interval > std::chrono::milliseconds::zero();
        if (multi_pending_count == 0) {
            if (!aging) {
                for (std::size_t p = kPriorityCount; p-- > 0;) {
                    auto& queue = pending[p];
                    for (auto it = queue.begin(); it != queue.end(); ++it) {
                        if (all_resources_free(**it)) {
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
                    if (all_resources_free(**it)) {
                        const auto eff =
                            effective_priority(p, (*it)->enqueued_at, now, options.aging_interval);
                        const auto seq = (*it)->enqueue_seq;
                        if (!best.found() || eff > best_effective ||
                            (eff == best_effective && seq < best_seq)) {
                            best = {p, it};
                            best_effective = eff;
                            best_seq = seq;
                        }
                        break;
                    }
                }
            }
            return best;
        }

        const auto now =
            aging ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        std::array<Queue::iterator, kPriorityCount> cursors{pending[0].begin(), pending[1].begin(),
                                                            pending[2].begin()};
        bool saw_skipped_multi = false;

        for (;;) {
            std::size_t best_p = kPriorityCount;
            std::size_t best_eff = 0;
            std::uint64_t best_seq = 0;
            for (std::size_t p = kPriorityCount; p-- > 0;) {
                if (cursors[p] == pending[p].end()) {
                    continue;
                }
                const Job& cand = **cursors[p];
                const std::size_t eff =
                    aging ? effective_priority(p, cand.enqueued_at, now, options.aging_interval)
                          : p;
                const std::uint64_t seq = cand.enqueue_seq;
                if (best_p == kPriorityCount || eff > best_eff ||
                    (eff == best_eff && seq < best_seq)) {
                    best_p = p;
                    best_eff = eff;
                    best_seq = seq;
                }
            }
            if (best_p == kPriorityCount) {
                return {};
            }

            const auto cand_it = cursors[best_p];
            const Job& cand = **cand_it;
            if (all_resources_free(cand) &&
                (!saw_skipped_multi || !conflicts_with_skipped_multi(cand, cursors))) {
                return {best_p, cand_it};
            }
            if (cand.resource_ids.size() > 1) {
                saw_skipped_multi = true;
            }
            ++cursors[best_p];
        }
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
    bool notify_unblocked = false;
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
                if (job->resource_ids.size() > 1) {
                    --state->multi_pending_count;
                    notify_unblocked = state->pending_count > 0;
                }
            }
            job->phase = Job::Phase::Finished;
            ++state->stats.cancelled;
            pending = true;
        } else {
            job->stop_dispatched = true;
        }
    }
    if (notify_unblocked) {
        state->changed.notify_all();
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

TaskScheduler::TaskHandle TaskScheduler::submit(std::vector<std::string> resource_ids,
                                                MultiResourceTask task, TaskPriority priority) {
    return submit(std::move(resource_ids), std::move(task), priority, {});
}

TaskScheduler::TaskHandle TaskScheduler::submit(std::vector<std::string> resource_ids,
                                                MultiResourceTask task, TaskPriority priority,
                                                TaskCompletionCallback on_complete) {
    if (resource_ids.empty() || !task ||
        (priority != TaskPriority::Low && priority != TaskPriority::Normal &&
         priority != TaskPriority::High)) {
        throw std::invalid_argument("Invalid multi-resource task");
    }
    for (const auto& id : resource_ids) {
        if (id.empty()) {
            throw std::invalid_argument("Resource ID must not be empty");
        }
    }
    std::vector<std::size_t> order(resource_ids.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::sort(order.begin(), order.end(), [&](std::size_t lhs, std::size_t rhs) {
        return resource_ids[lhs] < resource_ids[rhs];
    });
    for (std::size_t i = 1; i < order.size(); ++i) {
        if (resource_ids[order[i - 1]] == resource_ids[order[i]]) {
            throw std::invalid_argument("Duplicate resource ID in multi-resource task");
        }
    }

    auto job = std::make_shared<Job>(std::move(resource_ids), std::move(order), std::move(task),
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
            queue.push_back(job);
            job->enqueued_at = enqueued_at;
            job->enqueue_seq = ++state_->next_enqueue_seq;
            job->queue_pos = std::prev(queue.end());
            job->in_queue = true;
            ++state_->pending_count;
            if (job->resource_ids.size() > 1) {
                ++state_->multi_pending_count;
            }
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
        state_->multi_pending_count = 0;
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
        std::exception_ptr dispatch_error;
        bool notify_after_dispatch_error = false;
        {
            std::unique_lock lock(state->mutex);
            State::NextJob next;
            const auto ready = [&] {
                if (state->closing) {
                    return true;
                }
                next = state->next();
                return next.found();
            };
            while (!ready()) {
                // When priority aging and a multi-resource barrier are both active, a lower-
                // priority job blocked behind a multi-resource barrier may age past it without
                // any external event; cap the wait duration to avoid clock addition overflow.
                if (state->options.aging_interval > std::chrono::milliseconds::zero() &&
                    state->multi_pending_count > 0 && state->pending_count > 0) {
                    constexpr auto kMaxWaitSlice = std::chrono::milliseconds(60000);
                    const auto wait_slice = std::min(state->options.aging_interval, kMaxWaitSlice);
                    (void)state->changed.wait_for(lock, wait_slice, ready);
                } else {
                    state->changed.wait(lock, ready);
                }
            }
            if (state->closing) {
                return;
            }
            job = *next.it;
            // Perform potentially allocating hash inserts before moving job to running.
            // On allocation failure (e.g. OOM under critical memory pressure), fail the job
            // cleanly instead of letting an exception escape std::jthread (std::terminate).
            std::size_t inserted = 0;
            try {
                for (const auto& id : job->resource_ids) {
                    state->busy_resources.insert(id);
                    ++inserted;
                }
            } catch (...) {
                for (std::size_t i = 0; i < inserted; ++i) {
                    state->busy_resources.erase(job->resource_ids[i]);
                }
                dispatch_error = std::current_exception();
                state->pending[next.priority].erase(next.it);
                job->in_queue = false;
                --state->pending_count;
                if (job->resource_ids.size() > 1) {
                    --state->multi_pending_count;
                }
                job->phase = Job::Phase::Finished;
                ++state->stats.dispatched;
                ++state->stats.failed;
                notify_after_dispatch_error = state->pending_count > 0;
            }
            if (!dispatch_error) {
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
                if (job->resource_ids.size() > 1) {
                    --state->multi_pending_count;
                }
                job->queue_pos = next.it;
                job->phase = Job::Phase::Running;
            }
        }
        if (dispatch_error) {
            if (notify_after_dispatch_error) {
                state->changed.notify_all();
            }
            job->finish({TaskStatus::Failed, AcquireError::None, std::move(dispatch_error)});
            continue;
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
                std::vector<ResourceManager::Lease> leases(job->resource_ids.size());
                bool all_acquired = true;
                for (const std::size_t idx : job->acquire_order) {
                    if (cancellation_requested()) {
                        all_acquired = false;
                        break;
                    }
                    auto acquired = state->manager->acquire(job->resource_ids[idx], token);
                    if (!acquired) {
                        if (acquired.error != AcquireError::Cancelled) {
                            result = {TaskStatus::ResourceUnavailable, acquired.error, {}};
                        }
                        all_acquired = false;
                        break;
                    }
                    leases[idx] = std::move(acquired.lease);
                }
                if (all_acquired && !cancellation_requested()) {
                    if (job->multi_task) {
                        std::vector<Resource*> resources;
                        resources.reserve(leases.size());
                        for (const auto& lease : leases) {
                            resources.push_back(lease.get());
                        }
                        job->multi_task(resources, token);
                    } else {
                        job->task(*leases[0].get(), token);
                    }
                }
                // All leases release before publishing the result, including on exceptions or
                // partial acquire failures.
            }
        } catch (...) {
            result = {TaskStatus::Failed, AcquireError::None, std::current_exception()};
        }
        std::size_t remaining_pending = 0;
        const bool multi_release = job->resource_ids.size() > 1;
        {
            std::lock_guard lock(state->mutex);
            if (job->cancellation_requested) {
                result = {TaskStatus::Cancelled, AcquireError::None, {}};
            }
            record_terminal_status(state->stats, result.status);
            job->phase = Job::Phase::Finished;
            for (const auto& id : job->resource_ids) {
                state->busy_resources.erase(id);
            }
            if (job->in_queue) {
                state->running.erase(job->queue_pos);
                job->in_queue = false;
            }
            remaining_pending = state->pending_count;
        }
        if (remaining_pending > 0) {
            // Releasing multiple resources may unblock several waiting workers simultaneously.
            if (multi_release && remaining_pending > 1) {
                state->changed.notify_all();
            } else {
                state->changed.notify_one();
            }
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

#include "alloc_warden/task_scheduler.hpp"

#include <algorithm>
#include <condition_variable>
#include <list>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace alloc_warden {

struct TaskScheduler::Job {
    enum class Phase { Pending, Running, Finished };

    std::string resource_id;
    ResourceTask task;
    TaskCompletionCallback on_complete;
    TaskPriority priority;
    std::promise<TaskResult> promise;
    std::stop_source stop;
    Phase phase = Phase::Pending;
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
    using Queue = std::list<std::shared_ptr<Job>>;
    std::shared_ptr<ResourceManager> manager;
    const SchedulerOptions options;
    std::mutex mutex;
    std::condition_variable changed;
    std::condition_variable stop_cv;
    Queue pending;
    Queue running;
    bool closing = false;
    bool stop_completed = false;
    std::thread::id stop_thread_id{};

    State(std::shared_ptr<ResourceManager> resource_manager, SchedulerOptions config)
        : manager(std::move(resource_manager)), options(config) {}

    // Requires mutex. List order is submission order; skip resources already in use by workers.
    Queue::iterator next() {
        auto best = pending.end();
        for (auto it = pending.begin(); it != pending.end(); ++it) {
            const auto& job = *it;
            const bool busy = std::any_of(running.begin(), running.end(), [&](const auto& other) {
                return other->resource_id == job->resource_id;
            });
            if (!busy && (best == pending.end() || job->priority > (*best)->priority)) {
                best = it;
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
            state->pending.remove(job);
            job->phase = Job::Phase::Finished;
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
    state->changed.notify_all();
    return true;
}

TaskScheduler::TaskScheduler(std::shared_ptr<ResourceManager> manager, SchedulerOptions options) {
    if (!manager || options.max_concurrent_tasks == 0 || options.max_pending_tasks == 0) {
        throw std::invalid_argument("TaskScheduler requires a manager and positive limits");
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
        } else if (state_->pending.size() >= state_->options.max_pending_tasks) {
            rejected = TaskStatus::QueueFull;
        } else {
            state_->pending.push_back(job);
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
        pending.splice(pending.end(), state_->pending);
        for (const auto& job : pending) {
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
            State::Queue::iterator it = state->pending.end();
            state->changed.wait(lock, [&] {
                if (state->closing) {
                    return true;
                }
                it = state->next();
                return it != state->pending.end();
            });
            if (state->closing) {
                return;
            }
            job = *it;
            state->running.splice(state->running.end(), state->pending, it);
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
                auto acquired = state->manager->acquire(job->resource_id);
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
        {
            std::lock_guard lock(state->mutex);
            if (job->cancellation_requested) {
                result = {TaskStatus::Cancelled, AcquireError::None, {}};
            }
            job->phase = Job::Phase::Finished;
            state->running.remove(job);
        }
        state->changed.notify_all();
        job->finish(std::move(result));
    }
}

}  // namespace alloc_warden

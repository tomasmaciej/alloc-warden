#include <chrono>
#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include "alloc_warden/resource_manager.hpp"
#include "alloc_warden/task_scheduler.hpp"

namespace {

struct SampleResource final : alloc_warden::Resource {
    int value;
    explicit SampleResource(int v) : value(v) {}
};

}  // namespace

int main() {
    auto manager = std::make_shared<alloc_warden::ResourceManager>(
        1024, alloc_warden::EvictionPolicy::LeastRecentlyUsed);
    if (manager->memory().budget != 1024) {
        return 1;
    }
    if (!manager->register_resource(
            {"sample", {128, 32, 16}, [] { return std::make_unique<SampleResource>(7); }})) {
        return 2;
    }
    if (!manager->register_resource(
            {.id = "cancellable",
             .memory = {128, 32, 16},
             .cancellable_factory =
                 [](std::stop_token) { return std::make_unique<SampleResource>(11); },
             .eviction_weight = 5,
             .pinned = true})) {
        return 3;
    }
    {
        auto sh1 = manager->acquire_shared("cancellable");
        auto sh2 = manager->acquire_shared("cancellable");
        if (!sh1 || !sh2 || sh1.lease.get() != sh2.lease.get()) {
            return 4;
        }
    }
    alloc_warden::TaskScheduler scheduler(manager,
                                          {.max_concurrent_tasks = 2,
                                           .max_pending_tasks = 16,
                                           .aging_interval = std::chrono::milliseconds(25)});
    int sum = 0;
    auto handle = scheduler.submit(
        std::vector<std::string>{"sample", "cancellable"},
        [&](std::span<alloc_warden::Resource* const> resources, std::stop_token) {
            for (auto* res : resources) {
                sum += static_cast<SampleResource*>(res)->value;
            }
        },
        alloc_warden::TaskPriority::High);
    if (handle.result().get().status != alloc_warden::TaskStatus::Completed || sum != 18) {
        return 5;
    }
    // Pinned "cancellable" survives trim_idle(); unpinned "sample" is evicted.
    return manager->trim_idle() == 1 ? 0 : 6;
}

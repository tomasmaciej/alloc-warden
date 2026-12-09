#include "alloc_warden/resource_manager.hpp"

#include <algorithm>
#include <utility>

namespace alloc_warden {

struct ResourceManager::Entry {
    // Reverse destruction order: destroy the resource before releasing resident accounting.
    MemoryGovernor::Reservation resident;
    std::unique_ptr<Resource> resource;
};

ResourceManager::ResourceManager(Bytes budget) : governor_(budget) {}
ResourceManager::~ResourceManager() = default;

bool ResourceManager::register_resource(ResourceSpec spec) {
    if (spec.id.empty() || !spec.factory || slots_.contains(spec.id)) {
        return false;
    }
    const auto id = spec.id;
    slots_.emplace(id, Slot{std::move(spec), nullptr});
    return true;
}

ResourceManager::AcquireResult ResourceManager::acquire(const std::string& id) {
    const auto it = slots_.find(id);
    if (it == slots_.end()) {
        return {AcquireError::UnknownResource, {}};
    }
    auto& slot = it->second;
    if (slot.loaded && slot.loaded.use_count() > 1) {
        return {AcquireError::Busy, {}};
    }
    const auto& cost = slot.spec.memory;
    if (slot.loaded) {
        auto working = governor_.try_reserve(cost.working_extra);
        if (!working) {
            return {AcquireError::BudgetExceeded, {}};
        }
        return {AcquireError::None, Lease(slot.loaded, std::move(*working))};
    }

    // Loading and execution are sequential. Reserve their maximum before loading.
    auto resident = governor_.try_reserve(cost.resident);
    if (!resident) {
        return {AcquireError::BudgetExceeded, {}};
    }
    auto transient = governor_.try_reserve(std::max(cost.initialization_extra, cost.working_extra));
    if (!transient) {
        return {AcquireError::BudgetExceeded, {}};
    }
    try {
        auto resource = slot.spec.factory();
        if (!resource) {
            return {AcquireError::LoadFailed, {}};
        }
        slot.loaded = std::make_shared<Entry>(Entry{std::move(*resident), std::move(resource)});
        // The resource is now ready; only working memory is needed until lease release.
        (void)transient->shrink(cost.working_extra);
        return {AcquireError::None, Lease(slot.loaded, std::move(*transient))};
    } catch (...) {
        // RAII rolls back every reservation. Failed factories may be retried.
        return {AcquireError::LoadFailed, {}};
    }
}

bool ResourceManager::unload(const std::string& id) {
    const auto it = slots_.find(id);
    if (it == slots_.end() || it->second.loaded.use_count() > 1) {
        return false;
    }
    it->second.loaded.reset();
    return true;
}

std::size_t ResourceManager::trim_idle() {
    std::size_t count = 0;
    for (auto& [id, slot] : slots_) {
        if (slot.loaded && slot.loaded.use_count() == 1) {
            slot.loaded.reset();
            ++count;
        }
    }
    return count;
}

std::optional<ResourceState> ResourceManager::state(const std::string& id) const {
    const auto it = slots_.find(id);
    if (it == slots_.end()) {
        return std::nullopt;
    }
    if (!it->second.loaded) {
        return ResourceState::Unloaded;
    }
    return it->second.loaded.use_count() > 1 ? ResourceState::InUse : ResourceState::Ready;
}

MemorySnapshot ResourceManager::memory() const {
    return governor_.snapshot();
}

bool ResourceManager::set_budget(Bytes budget) {
    return governor_.set_budget(budget);
}

ResourceManager::Lease::Lease(std::shared_ptr<Entry> entry,
                              MemoryGovernor::Reservation working) noexcept
    : working_(std::move(working)), entry_(std::move(entry)) {}

ResourceManager::Lease::Lease(Lease&& other) noexcept
    : working_(std::move(other.working_)), entry_(std::move(other.entry_)) {}

ResourceManager::Lease& ResourceManager::Lease::operator=(Lease&& other) noexcept {
    if (this != &other) {
        reset();
        working_ = std::move(other.working_);
        entry_ = std::move(other.entry_);
    }
    return *this;
}

ResourceManager::Lease::~Lease() {
    reset();
}

ResourceManager::Lease::operator bool() const noexcept {
    return static_cast<bool>(entry_);
}

Resource* ResourceManager::Lease::get() const noexcept {
    return entry_ ? entry_->resource.get() : nullptr;
}

void ResourceManager::Lease::reset() noexcept {
    entry_.reset();
    working_.reset();
}

ResourceManager::AcquireResult::operator bool() const noexcept {
    return error == AcquireError::None && static_cast<bool>(lease);
}

}  // namespace alloc_warden

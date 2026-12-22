#include "alloc_warden/resource_manager.hpp"

#include <algorithm>
#include <cassert>
#include <limits>
#include <utility>
#include <vector>

namespace alloc_warden {

struct ResourceManager::Entry {
    // Destroy the resource before releasing resident accounting.
    MemoryGovernor::Reservation resident;
    std::unique_ptr<Resource> resource;
    std::shared_ptr<std::mutex> mutex;
    std::shared_ptr<std::uint64_t> admission_revision;
    std::shared_ptr<std::uint64_t> lru_clock;
    bool leased = true;
    bool attached = true;
    std::uint64_t last_used_seq = 0;
};

ResourceManager::ResourceManager(Bytes budget, EvictionPolicy policy)
    : governor_(budget), policy_(policy) {}

ResourceManager::~ResourceManager() {
    // Outstanding leases can survive the manager. Destroy idle resources outside the lock.
    decltype(slots_) detached;
    {
        std::lock_guard lock(*mutex_);
        for (auto& [id, slot] : slots_) {
            if (slot.loaded) {
                slot.loaded->attached = false;
            }
        }
        detached.swap(slots_);
    }
}

bool ResourceManager::register_resource(ResourceSpec spec) {
    if (spec.id.empty() ||
        static_cast<bool>(spec.factory) == static_cast<bool>(spec.cancellable_factory)) {
        return false;
    }
    const auto& cost = spec.memory;
    if (std::max(cost.initialization_extra, cost.working_extra) >
        std::numeric_limits<Bytes>::max() - cost.resident) {
        return false;
    }
    std::lock_guard lock(*mutex_);
    if (slots_.contains(spec.id)) {
        return false;
    }
    const auto id = spec.id;
    slots_.emplace(id, Slot{std::move(spec), nullptr});
    return true;
}

UnregisterError ResourceManager::try_unregister(const std::string& id) {
    decltype(slots_)::node_type removed;
    {
        std::lock_guard lock(*mutex_);
        const auto it = slots_.find(id);
        if (it == slots_.end()) {
            return UnregisterError::UnknownResource;
        }
        auto& slot = it->second;
        if (slot.loaded || slot.transition != ResourceState::Unloaded) {
            return UnregisterError::Busy;
        }
        removed = slots_.extract(it);
        ++*admission_revision_;
    }
    // Destroy removed spec/factory captures outside the manager lock.
    return UnregisterError::None;
}

bool ResourceManager::unregister_resource(const std::string& id) {
    return try_unregister(id) == UnregisterError::None;
}

ResourceManager::AcquireResult ResourceManager::acquire(const std::string& id,
                                                        std::stop_token stop) {
    Lock lock(*mutex_);
    constexpr std::size_t kMaxEvictionRounds = 64;
    std::size_t eviction_rounds = 0;
    for (;;) {
        if (stop.stop_requested()) {
            return {AcquireError::Cancelled, {}};
        }
        // Re-lookup each iteration: evict_for() releases the lock, so another caller may
        // unregister, re-register, unload or update estimates for this ID in the meantime.
        const auto it = slots_.find(id);
        if (it == slots_.end()) {
            ++stats_.rejections_unknown;
            return {AcquireError::UnknownResource, {}};
        }
        auto& slot = it->second;
        const auto cost = slot.spec.memory;
        if (slot.transition != ResourceState::Unloaded || (slot.loaded && slot.loaded->leased)) {
            ++stats_.rejections_busy;
            return {AcquireError::Busy, {}};
        }
        const Bytes transient_cost = slot.loaded
                                         ? cost.working_extra
                                         : std::max(cost.initialization_extra, cost.working_extra);
        const Bytes resident_cost = slot.loaded ? 0 : cost.resident;
        if (transient_cost > std::numeric_limits<Bytes>::max() - resident_cost) {
            ++stats_.rejections_budget;
            return {AcquireError::BudgetExceeded, {}};
        }
        const Bytes required = resident_cost + transient_cost;
        if (admission_remaining_ &&
            (*admission_remaining_ == 0 || required > *admission_remaining_)) {
            ++stats_.rejections_pressure;
            return {AcquireError::MemoryPressure, {}};
        }
        if (required > governor_.snapshot().available) {
            if (policy_ != EvictionPolicy::LeastRecentlyUsed ||
                eviction_rounds >= kMaxEvictionRounds || !evict_for(required, slot, lock)) {
                ++stats_.rejections_budget;
                return {AcquireError::BudgetExceeded, {}};
            }
            ++eviction_rounds;
            // Another caller may have changed the requested slot during eviction.
            continue;
        }
        if (slot.loaded) {
            auto working = governor_.try_reserve(cost.working_extra);
            if (!working) {
                ++stats_.rejections_budget;
                return {AcquireError::BudgetExceeded, {}};
            }
            // Consume once, only after both admission checks and reservation succeed.
            if (admission_remaining_) {
                *admission_remaining_ -= required;
            }
            ++*admission_revision_;
            slot.loaded->leased = true;
            ++stats_.acquire_hits;
            return {AcquireError::None, Lease(slot.loaded, std::move(*working))};
        }

        // Reservations and lease releases acquire *mutex_; detached eviction releases run
        // outside *mutex_ under MemoryGovernor's own lock.
        auto resident = governor_.try_reserve(resident_cost);
        auto transient = resident ? governor_.try_reserve(transient_cost) : std::nullopt;
        if (!resident || !transient) {
            ++stats_.rejections_budget;
            return {AcquireError::BudgetExceeded, {}};
        }
        // Consume once, only after both admission checks and reservations succeed. Even a failed
        // factory may leave physical allocations behind, so credit is not refunded until refresh.
        if (admission_remaining_) {
            *admission_remaining_ -= required;
        }
        ++*admission_revision_;
        // Loading pins this std::map slot: unregister and estimate updates return Busy until done.
        slot.transition = ResourceState::Loading;
        lock.unlock();
        std::shared_ptr<Entry> entry;
        try {
            auto resource = slot.spec.cancellable_factory ? slot.spec.cancellable_factory(stop)
                                                          : slot.spec.factory();
            if (resource) {
                entry = std::make_shared<Entry>(Entry{std::move(*resident), std::move(resource),
                                                      mutex_, admission_revision_, lru_clock_});
            }
        } catch (...) {
            // Factory failures (including allocation failures) are retriable.
        }
        lock.lock();
        slot.transition = ResourceState::Unloaded;
        ++*admission_revision_;
        ++stats_.acquire_misses;
        if (!entry) {
            ++stats_.loads_failed;
            return {stop.stop_requested() ? AcquireError::Cancelled : AcquireError::LoadFailed, {}};
        }
        ++stats_.loads_succeeded;
        if (stop.stop_requested()) {
            entry->leased = false;
            entry->last_used_seq = ++*lru_clock_;
            slot.loaded = std::move(entry);
            return {AcquireError::Cancelled, {}};
        }
        slot.loaded = std::move(entry);
        const bool shrunk = transient->shrink(cost.working_extra);
        assert(shrunk);
        (void)shrunk;
        return {AcquireError::None, Lease(slot.loaded, std::move(*transient))};
    }
}

void ResourceManager::evict(Slot& slot, Lock& lock) {
    slot.transition = ResourceState::Unloading;
    ++*admission_revision_;
    auto entry = std::move(slot.loaded);
    entry->attached = false;
    lock.unlock();
    entry.reset();
    lock.lock();
    slot.transition = ResourceState::Unloaded;
    ++*admission_revision_;
}

bool ResourceManager::evict_for(Bytes required, const Slot& requested, Lock& lock) {
    const auto snapshot = governor_.snapshot();
    if (required > snapshot.budget) {
        return false;
    }
    if (snapshot.available >= required) {
        return true;
    }

    std::vector<Slot*> candidates;
    Bytes reclaimable = snapshot.available;
    for (auto& [id, slot] : slots_) {
        if (&slot == &requested || !slot.loaded || slot.loaded->leased ||
            slot.transition != ResourceState::Unloaded) {
            continue;
        }
        const Bytes resident_bytes = slot.loaded->resident.bytes();
        if (resident_bytes == 0) {
            continue;
        }
        // Sum is bounded by the budget: every idle resident has a live reservation.
        reclaimable += resident_bytes;
        candidates.push_back(&slot);
    }
    // Avoid evicting useful models when even all idle residents cannot satisfy the request.
    if (candidates.empty() || reclaimable < required) {
        return false;
    }

    // Strict total order via monotonic lru_clock_ sequence numbers.
    std::sort(candidates.begin(), candidates.end(), [](const Slot* lhs, const Slot* rhs) {
        return lhs->loaded->last_used_seq < rhs->loaded->last_used_seq;
    });

    Bytes projected = snapshot.available;
    std::size_t victim_count = 0;
    while (victim_count < candidates.size() && projected < required) {
        projected += candidates[victim_count]->loaded->resident.bytes();
        ++victim_count;
    }
    candidates.resize(victim_count);

    // Pre-allocate before mutating slot transitions so OOM leaves manager state untouched.
    std::vector<std::shared_ptr<Entry>> detached;
    detached.reserve(victim_count);
    for (Slot* victim : candidates) {
        victim->transition = ResourceState::Unloading;
        victim->loaded->attached = false;
        detached.push_back(std::move(victim->loaded));
    }
    stats_.evictions_lru += static_cast<std::uint64_t>(victim_count);
    ++*admission_revision_;

    lock.unlock();
    detached.clear();
    lock.lock();

    for (Slot* victim : candidates) {
        victim->transition = ResourceState::Unloaded;
    }
    ++*admission_revision_;
    return true;
}

UnloadError ResourceManager::try_unload(const std::string& id) {
    Lock lock(*mutex_);
    const auto it = slots_.find(id);
    if (it == slots_.end()) {
        return UnloadError::UnknownResource;
    }
    auto& slot = it->second;
    if (slot.transition != ResourceState::Unloaded || (slot.loaded && slot.loaded->leased)) {
        return UnloadError::Busy;
    }
    if (slot.loaded) {
        ++stats_.evictions_manual;
        evict(slot, lock);
    }
    return UnloadError::None;
}

bool ResourceManager::unload(const std::string& id) {
    return try_unload(id) == UnloadError::None;
}

std::optional<MemoryEstimate> ResourceManager::memory_estimate(const std::string& id) const {
    std::lock_guard lock(*mutex_);
    const auto it = slots_.find(id);
    if (it == slots_.end()) {
        return std::nullopt;
    }
    return it->second.spec.memory;
}

EstimateUpdateError ResourceManager::try_raise_memory_estimate(const std::string& id,
                                                               MemoryEstimate minimum) {
    std::lock_guard lock(*mutex_);
    const auto it = slots_.find(id);
    if (it == slots_.end()) {
        return EstimateUpdateError::UnknownResource;
    }
    auto& slot = it->second;
    if (slot.loaded || slot.transition != ResourceState::Unloaded) {
        return EstimateUpdateError::Busy;
    }
    auto& current = slot.spec.memory;
    const MemoryEstimate merged{
        std::max(current.resident, minimum.resident),
        std::max(current.initialization_extra, minimum.initialization_extra),
        std::max(current.working_extra, minimum.working_extra)};
    if (std::max(merged.initialization_extra, merged.working_extra) >
        std::numeric_limits<Bytes>::max() - merged.resident) {
        return EstimateUpdateError::Overflow;
    }
    if (merged.resident != current.resident ||
        merged.initialization_extra != current.initialization_extra ||
        merged.working_extra != current.working_extra) {
        current = merged;
        ++*admission_revision_;
    }
    return EstimateUpdateError::None;
}

bool ResourceManager::raise_memory_estimate(const std::string& id, MemoryEstimate minimum) {
    return try_raise_memory_estimate(id, minimum) == EstimateUpdateError::None;
}

EstimateUpdateError ResourceManager::try_set_memory_estimate(const std::string& id,
                                                             MemoryEstimate estimate) {
    std::lock_guard lock(*mutex_);
    const auto it = slots_.find(id);
    if (it == slots_.end()) {
        return EstimateUpdateError::UnknownResource;
    }
    auto& slot = it->second;
    if (slot.loaded || slot.transition != ResourceState::Unloaded) {
        return EstimateUpdateError::Busy;
    }
    if (std::max(estimate.initialization_extra, estimate.working_extra) >
        std::numeric_limits<Bytes>::max() - estimate.resident) {
        return EstimateUpdateError::Overflow;
    }
    auto& current = slot.spec.memory;
    if (estimate.resident != current.resident ||
        estimate.initialization_extra != current.initialization_extra ||
        estimate.working_extra != current.working_extra) {
        current = estimate;
        ++*admission_revision_;
    }
    return EstimateUpdateError::None;
}

bool ResourceManager::set_memory_estimate(const std::string& id, MemoryEstimate estimate) {
    return try_set_memory_estimate(id, estimate) == EstimateUpdateError::None;
}

std::size_t ResourceManager::trim_idle() {
    Lock lock(*mutex_);
    std::vector<Slot*> victims;
    for (auto& [id, slot] : slots_) {
        if (slot.loaded && !slot.loaded->leased && slot.transition == ResourceState::Unloaded) {
            victims.push_back(&slot);
        }
    }
    if (victims.empty()) {
        return 0;
    }

    // Pre-allocate before mutating slot transitions so OOM leaves manager state untouched.
    std::vector<std::shared_ptr<Entry>> detached;
    detached.reserve(victims.size());
    for (Slot* victim : victims) {
        victim->transition = ResourceState::Unloading;
        victim->loaded->attached = false;
        detached.push_back(std::move(victim->loaded));
    }
    stats_.evictions_trim += static_cast<std::uint64_t>(victims.size());
    ++*admission_revision_;

    lock.unlock();
    detached.clear();
    lock.lock();

    for (Slot* victim : victims) {
        victim->transition = ResourceState::Unloaded;
    }
    ++*admission_revision_;
    return victims.size();
}

std::optional<ResourceState> ResourceManager::state(const std::string& id) const {
    std::lock_guard lock(*mutex_);
    const auto it = slots_.find(id);
    if (it == slots_.end()) {
        return std::nullopt;
    }
    const auto& slot = it->second;
    if (slot.transition != ResourceState::Unloaded || !slot.loaded) {
        return slot.transition;
    }
    return slot.loaded->leased ? ResourceState::InUse : ResourceState::Ready;
}

MemorySnapshot ResourceManager::memory() const {
    std::lock_guard lock(*mutex_);
    return governor_.snapshot();
}

ResourceManagerStats ResourceManager::stats() const {
    std::lock_guard lock(*mutex_);
    return stats_;
}

bool ResourceManager::set_budget(Bytes budget) {
    std::lock_guard lock(*mutex_);
    return governor_.set_budget(budget);
}

AdmissionSnapshot ResourceManager::admission() const {
    std::lock_guard lock(*mutex_);
    return {admission_remaining_, *admission_revision_};
}

std::optional<AdmissionSnapshot> ResourceManager::update_admission_limit(
    std::uint64_t expected_revision, std::optional<Bytes> headroom) {
    std::lock_guard lock(*mutex_);
    if (expected_revision != *admission_revision_) {
        return std::nullopt;
    }
    if (headroom) {
        // A sample may precede allocations by a loading factory or an active callback.
        // Deduct their full potential remaining costs, even if some are already resident.
        for (const auto& [id, slot] : slots_) {
            const auto& cost = slot.spec.memory;
            const auto deduct = [&headroom](Bytes bytes) {
                *headroom -= std::min(*headroom, bytes);
            };
            if (slot.transition == ResourceState::Loading) {
                deduct(cost.resident);
                deduct(std::max(cost.initialization_extra, cost.working_extra));
            } else if (slot.loaded && slot.loaded->leased) {
                deduct(cost.working_extra);
            }
        }
    }
    admission_remaining_ = headroom;
    ++*admission_revision_;
    return AdmissionSnapshot{admission_remaining_, *admission_revision_};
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
    if (!entry_) {
        working_.reset();
        return;
    }
    // Keep the lock object alive even if the manager has already been destroyed.
    auto mutex = entry_->mutex;
    {
        std::lock_guard lock(*mutex);
        if (entry_->attached) {
            working_.reset();
            entry_->last_used_seq = ++*entry_->lru_clock;
            entry_->leased = false;
            ++*entry_->admission_revision;
            // The manager still owns the entry, so this cannot invoke native destruction.
            entry_.reset();
            return;
        }
    }
    // A detached entry is no longer accessible from the manager. Destroy outside its lock.
    entry_.reset();
    working_.reset();
}

ResourceManager::AcquireResult::operator bool() const noexcept {
    return error == AcquireError::None && static_cast<bool>(lease);
}

}  // namespace alloc_warden

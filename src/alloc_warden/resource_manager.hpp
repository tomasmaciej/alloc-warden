#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>

#include "alloc_warden/resource.hpp"

namespace alloc_warden {

enum class AcquireError {
    None,
    UnknownResource,
    Busy,
    BudgetExceeded,
    LoadFailed,
    MemoryPressure,
    Cancelled
};
enum class UnloadError { None, UnknownResource, Busy };
enum class UnregisterError { None, UnknownResource, Busy };
enum class EstimateUpdateError { None, UnknownResource, Busy, Overflow };

// Separate from the logical budget. No limit is installed by default.
struct AdmissionSnapshot {
    std::optional<Bytes> remaining;
    std::uint64_t revision;
};
enum class EvictionPolicy { Manual, LeastRecentlyUsed };

// Monotonic lifetime counters captured consistently under the manager lock.
struct ResourceManagerStats {
    std::uint64_t acquire_hits = 0;
    std::uint64_t acquire_misses = 0;
    std::uint64_t loads_succeeded = 0;
    std::uint64_t loads_failed = 0;
    std::uint64_t evictions_lru = 0;
    std::uint64_t evictions_manual = 0;
    std::uint64_t evictions_trim = 0;
    std::uint64_t rejections_busy = 0;
    std::uint64_t rejections_budget = 0;
    std::uint64_t rejections_pressure = 0;
    std::uint64_t rejections_unknown = 0;
};

// Operations are thread-safe while the manager is alive. Destruction requires that no manager
// calls are in flight. A lease can outlive the manager and can be moved to another thread.
// A single lease and the resource it borrows must not be used concurrently without synchronization.
class ResourceManager final {
    struct Entry;
    struct Slot {
        ResourceSpec spec;
        std::shared_ptr<Entry> loaded;
        ResourceState transition = ResourceState::Unloaded;
    };

   public:
    class Lease final {
       public:
        Lease() = default;
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        Lease(Lease&& other) noexcept;
        Lease& operator=(Lease&& other) noexcept;
        ~Lease();

        [[nodiscard]] explicit operator bool() const noexcept;
        // Borrowed pointer. Valid only while this lease is alive.
        [[nodiscard]] Resource* get() const noexcept;
        void reset() noexcept;

       private:
        friend class ResourceManager;
        Lease(std::shared_ptr<Entry> entry, MemoryGovernor::Reservation working) noexcept;
        std::optional<MemoryGovernor::Reservation> working_;
        std::shared_ptr<Entry> entry_;
    };

    struct AcquireResult {
        AcquireError error;
        Lease lease;
        [[nodiscard]] explicit operator bool() const noexcept;
    };

    explicit ResourceManager(Bytes budget, EvictionPolicy policy = EvictionPolicy::Manual);
    ~ResourceManager();
    ResourceManager(const ResourceManager&) = delete;
    ResourceManager& operator=(const ResourceManager&) = delete;

    // Rejects empty IDs, specs without exactly one factory (factory or cancellable_factory),
    // duplicate IDs and overflowing cold/working estimates.
    [[nodiscard]] bool register_resource(ResourceSpec spec);
    // Removes an unloaded resource from the catalog and advances admission revision.
    // Rejects unknown, loaded (Ready/InUse) or transitioning (Loading/Unloading) resources.
    // Any factory capture destruction runs outside the manager lock.
    [[nodiscard]] UnregisterError try_unregister(const std::string& id);
    [[nodiscard]] bool unregister_resource(const std::string& id);
    // Synchronous loading; returns Busy rather than waiting on an occupied/transitioning resource.
    // Batch LRU eviction avoids evicting idle entries when total reclaimable bytes are
    // insufficient at planning time; under concurrency, freed budget may be claimed by peers.
    // When stop is requested before loading starts, returns Cancelled without evicting or invoking
    // the factory. When stop is requested during loading, a cancellable_factory receives the token;
    // if the factory returns nullptr or throws, the resource stays Unloaded and Cancelled is
    // returned. If a resource finishes loading after stop is requested, it is retained in Ready
    // state (releasing transient extra memory) and Cancelled is returned.
    [[nodiscard]] AcquireResult acquire(const std::string& id, std::stop_token stop = {});
    [[nodiscard]] UnloadError try_unload(const std::string& id);
    [[nodiscard]] bool unload(const std::string& id);
    [[nodiscard]] std::optional<MemoryEstimate> memory_estimate(const std::string& id) const;
    // Explicit, monotonic update. Only unloaded resources can change their estimate.
    // Rejects unknown/busy resources and unrepresentable merged cold costs. Never changes
    // active reservations or replenishes physical admission credit.
    [[nodiscard]] EstimateUpdateError try_raise_memory_estimate(const std::string& id,
                                                                MemoryEstimate minimum);
    [[nodiscard]] bool raise_memory_estimate(const std::string& id, MemoryEstimate minimum);
    // Explicit bidirectional update (can raise or lower). Only unloaded resources can change
    // their estimate. Rejects unknown/busy resources and unrepresentable cold/working costs.
    // Never changes active reservations or replenishes physical admission credit.
    [[nodiscard]] EstimateUpdateError try_set_memory_estimate(const std::string& id,
                                                              MemoryEstimate estimate);
    [[nodiscard]] bool set_memory_estimate(const std::string& id, MemoryEstimate estimate);
    // Evicts idle entries; skips leased and transitioning resources.
    std::size_t trim_idle();
    [[nodiscard]] std::optional<ResourceState> state(const std::string& id) const;
    [[nodiscard]] MemorySnapshot memory() const;
    [[nodiscard]] ResourceManagerStats stats() const;
    [[nodiscard]] bool set_budget(Bytes budget);
    [[nodiscard]] AdmissionSnapshot admission() const;
    // Compare-and-update: rejects a sample if a lifecycle or limit change intervened.
    // Headroom is additional physical memory, before subtracting possible in-flight allocations.
    // nullopt explicitly disables the gate. A zero limit blocks even zero-cost requests.
    // Credits are not refunded on release, eviction or failure; refresh to replenish them.
    [[nodiscard]] std::optional<AdmissionSnapshot> update_admission_limit(
        std::uint64_t expected_revision, std::optional<Bytes> headroom);

   private:
    using Lock = std::unique_lock<std::mutex>;
    // Requires the manager lock; releases it around native destruction and reacquires it.
    void evict(Slot& slot, Lock& lock);
    [[nodiscard]] bool evict_for(Bytes required, const Slot& requested, Lock& lock);

    MemoryGovernor governor_;
    const EvictionPolicy policy_;
    // Shared with leases so that their release is synchronized even after manager destruction.
    std::shared_ptr<std::mutex> mutex_ = std::make_shared<std::mutex>();
    std::map<std::string, Slot> slots_;
    std::optional<Bytes> admission_remaining_;
    // Shared with leases; protected by mutex_, even when released on another thread.
    std::shared_ptr<std::uint64_t> admission_revision_ = std::make_shared<std::uint64_t>(0);
    std::shared_ptr<std::uint64_t> lru_clock_ = std::make_shared<std::uint64_t>(0);
    ResourceManagerStats stats_{};
};

}  // namespace alloc_warden

#pragma once

#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>

#include "alloc_warden/resource.hpp"

namespace alloc_warden {

enum class AcquireError { None, UnknownResource, Busy, BudgetExceeded, LoadFailed };

// Stage 1: the manager and its leases are confined to one owner thread.
// MemoryGovernor itself is thread-safe. No asynchronous work or callbacks may outlive a lease.
class ResourceManager final {
    struct Entry;
    struct Slot {
        ResourceSpec spec;
        std::shared_ptr<Entry> loaded;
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

    explicit ResourceManager(Bytes budget);
    ~ResourceManager();
    ResourceManager(const ResourceManager&) = delete;
    ResourceManager& operator=(const ResourceManager&) = delete;

    // Returns false for empty/duplicate IDs or an empty factory.
    [[nodiscard]] bool register_resource(ResourceSpec spec);
    [[nodiscard]] AcquireResult acquire(const std::string& id);
    // Returns false for unknown or currently leased resources.
    [[nodiscard]] bool unload(const std::string& id);
    // Explicit eviction of all idle loaded resources. Returns number unloaded.
    std::size_t trim_idle();
    [[nodiscard]] std::optional<ResourceState> state(const std::string& id) const;
    [[nodiscard]] MemorySnapshot memory() const;
    [[nodiscard]] bool set_budget(Bytes budget);

   private:
    MemoryGovernor governor_;
    std::map<std::string, Slot> slots_;
};

}  // namespace alloc_warden

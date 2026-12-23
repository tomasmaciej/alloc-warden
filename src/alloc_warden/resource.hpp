#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>

#include "alloc_warden/memory_governor.hpp"

namespace alloc_warden {

struct MemoryEstimate {
    Bytes resident;
    Bytes initialization_extra;
    Bytes working_extra;
};

// Implementations own their native handles via RAII. Destruction must be non-throwing.
class Resource {
   public:
    virtual ~Resource() = default;
};

// A factory returns a fully initialized resource or throws. It must clean up on failure.
// Factories for different resources may run concurrently. Factories and destructors must not
// re-enter the manager or retain ownership of the resource. Destruction may occur on any thread;
// thread-affine providers must marshal their native operations to their own executor.
using ResourceFactory = std::function<std::unique_ptr<Resource>()>;

// Cooperative cancellable factory variant. Receives a stop token that is signaled when the
// driving acquire/task is cancelled. On cancellation, clean up partial initialization and return
// nullptr (or throw). Any registered std::stop_callback must be destroyed before returning.
using CancellableResourceFactory = std::function<std::unique_ptr<Resource>(std::stop_token)>;

struct ResourceSpec {
    std::string id;
    MemoryEstimate memory;
    ResourceFactory factory = {};
    CancellableResourceFactory cancellable_factory = {};
    // Retention weight for LRU eviction (default 1). Lower weights are evicted before higher
    // weights; ties fall back to least-recently-used order.
    std::uint32_t eviction_weight = 1;
    // When true, the resource is protected from automatic LRU eviction and bulk trim_idle().
    bool pinned = false;
};

enum class ResourceState { Unloaded, Ready, InUse, Loading, Unloading };

}  // namespace alloc_warden

#pragma once

#include <functional>
#include <memory>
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

struct ResourceSpec {
    std::string id;
    MemoryEstimate memory;
    ResourceFactory factory;
};

enum class ResourceState { Unloaded, Ready, InUse, Loading, Unloading };

}  // namespace alloc_warden

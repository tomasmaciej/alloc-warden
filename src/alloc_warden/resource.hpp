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
// A factory must not re-enter the manager; it must not retain ownership of the resource.
using ResourceFactory = std::function<std::unique_ptr<Resource>()>;

struct ResourceSpec {
    std::string id;
    MemoryEstimate memory;
    ResourceFactory factory;
};

enum class ResourceState { Unloaded, Ready, InUse };

}  // namespace alloc_warden

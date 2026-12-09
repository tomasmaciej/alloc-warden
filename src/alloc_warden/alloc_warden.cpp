#include "alloc_warden/alloc_warden.h"

#include <algorithm>
#include <limits>
#include <memory>
#include <new>
#include <utility>

#include "alloc_warden/resource_manager.hpp"

namespace aw = alloc_warden;

struct aw_manager {
    aw::ResourceManager impl;
    aw_manager(uint64_t budget, aw::EvictionPolicy policy) : impl(budget, policy) {}
};

struct aw_lease {
    aw::ResourceManager::Lease impl;
};

namespace {

class CallbackResource final : public aw::Resource {
   public:
    CallbackResource(void* context, aw_resource_destroy_fn destroy)
        : context_(context), destroy_(destroy) {}
    ~CallbackResource() override {
        if (native_) {
            // Callbacks are required to be non-throwing. Defensively contain C++
            // exceptions from misbehaving C++ adapters even during destruction.
            try {
                destroy_(context_, native_);
            } catch (...) {
            }
        }
    }
    void* native_ = nullptr;

   private:
    void* context_;
    aw_resource_destroy_fn destroy_;
};

template <typename Function>
aw_status boundary(Function&& function) noexcept {
    try {
        return function();
    } catch (const std::bad_alloc&) {
        return AW_OUT_OF_MEMORY;
    } catch (...) {
        return AW_INTERNAL_ERROR;
    }
}

bool valid_id(const char* id) {
    return id && *id;
}

aw_status acquire_status(aw::AcquireError error) {
    switch (error) {
        case aw::AcquireError::None:
            return AW_OK;
        case aw::AcquireError::UnknownResource:
            return AW_UNKNOWN_RESOURCE;
        case aw::AcquireError::Busy:
            return AW_BUSY;
        case aw::AcquireError::BudgetExceeded:
            return AW_BUDGET_EXCEEDED;
        case aw::AcquireError::LoadFailed:
            return AW_LOAD_FAILED;
        case aw::AcquireError::MemoryPressure:
            return AW_MEMORY_PRESSURE;
    }
    return AW_INTERNAL_ERROR;
}

aw_status map_state(aw::ResourceState state, aw_resource_state& out) {
    switch (state) {
        case aw::ResourceState::Unloaded:
            out = AW_RESOURCE_UNLOADED;
            break;
        case aw::ResourceState::Ready:
            out = AW_RESOURCE_READY;
            break;
        case aw::ResourceState::InUse:
            out = AW_RESOURCE_IN_USE;
            break;
        case aw::ResourceState::Loading:
            out = AW_RESOURCE_LOADING;
            break;
        case aw::ResourceState::Unloading:
            out = AW_RESOURCE_UNLOADING;
            break;
        default:
            return AW_INTERNAL_ERROR;
    }
    return AW_OK;
}

}  // namespace

extern "C" {

uint32_t aw_abi_version(void) {
    return AW_ABI_VERSION;
}

aw_status aw_manager_create(uint64_t budget, aw_eviction_policy policy, aw_manager** out_manager) {
    if (!out_manager) {
        return AW_INVALID_ARGUMENT;
    }
    *out_manager = nullptr;
    if (policy != AW_EVICTION_MANUAL && policy != AW_EVICTION_LRU) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        *out_manager = new aw_manager(budget, policy == AW_EVICTION_MANUAL
                                                  ? aw::EvictionPolicy::Manual
                                                  : aw::EvictionPolicy::LeastRecentlyUsed);
        return AW_OK;
    });
}

void aw_manager_destroy(aw_manager* manager) {
    delete manager;
}

aw_status aw_manager_register(aw_manager* manager, const aw_resource_spec* spec) {
    if (!manager || !spec || !valid_id(spec->id) || !spec->load || !spec->destroy) {
        return AW_INVALID_ARGUMENT;
    }
    const auto cost = spec->memory;
    if (std::max(cost.initialization_extra, cost.working_extra) >
        std::numeric_limits<uint64_t>::max() - cost.resident) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        const auto load = spec->load;
        const auto destroy = spec->destroy;
        auto* context = spec->context;
        const bool registered = manager->impl.register_resource(
            {spec->id,
             {cost.resident, cost.initialization_extra, cost.working_extra},
             [load, destroy, context]() -> std::unique_ptr<aw::Resource> {
                 // Allocate the wrapper before transferring ownership of the native object.
                 auto resource = std::make_unique<CallbackResource>(context, destroy);
                 resource->native_ = load(context);
                 if (!resource->native_) {
                     return nullptr;
                 }
                 return resource;
             }});
        return registered ? AW_OK : AW_ALREADY_REGISTERED;
    });
}

aw_status aw_manager_acquire(aw_manager* manager, const char* id, aw_lease** out_lease) {
    if (!out_lease) {
        return AW_INVALID_ARGUMENT;
    }
    *out_lease = nullptr;
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        auto lease = std::make_unique<aw_lease>();
        auto result = manager->impl.acquire(id);
        if (!result) {
            return result.error == aw::AcquireError::None ? AW_INTERNAL_ERROR
                                                          : acquire_status(result.error);
        }
        lease->impl = std::move(result.lease);
        *out_lease = lease.release();
        return AW_OK;
    });
}

aw_status aw_manager_unload(aw_manager* manager, const char* id) {
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        if (!manager->impl.state(id)) {
            return AW_UNKNOWN_RESOURCE;
        }
        return manager->impl.unload(id) ? AW_OK : AW_BUSY;
    });
}

aw_status aw_manager_trim_idle(aw_manager* manager, uint64_t* out_count) {
    if (!out_count) {
        return AW_INVALID_ARGUMENT;
    }
    *out_count = 0;
    if (!manager) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        *out_count = manager->impl.trim_idle();
        return AW_OK;
    });
}

aw_status aw_manager_get_state(const aw_manager* manager, const char* id,
                               aw_resource_state* out_state) {
    if (!out_state) {
        return AW_INVALID_ARGUMENT;
    }
    *out_state = 0;
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        const auto state = manager->impl.state(id);
        return state ? map_state(*state, *out_state) : AW_UNKNOWN_RESOURCE;
    });
}

aw_status aw_manager_get_memory(const aw_manager* manager, aw_memory_snapshot* out_memory) {
    if (!out_memory) {
        return AW_INVALID_ARGUMENT;
    }
    *out_memory = {};
    if (!manager) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        const auto memory = manager->impl.memory();
        *out_memory = {memory.budget, memory.reserved, memory.available};
        return AW_OK;
    });
}

aw_status aw_manager_set_budget(aw_manager* manager, uint64_t budget) {
    if (!manager) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        return manager->impl.set_budget(budget) ? AW_OK : AW_BUDGET_EXCEEDED;
    });
}

aw_status aw_manager_get_estimate(const aw_manager* manager, const char* id,
                                  aw_memory_estimate* out_estimate) {
    if (!out_estimate) {
        return AW_INVALID_ARGUMENT;
    }
    *out_estimate = {};
    if (!manager || !valid_id(id)) {
        return AW_INVALID_ARGUMENT;
    }
    return boundary([&]() -> aw_status {
        const auto cost = manager->impl.memory_estimate(id);
        if (!cost) {
            return AW_UNKNOWN_RESOURCE;
        }
        *out_estimate = {cost->resident, cost->initialization_extra, cost->working_extra};
        return AW_OK;
    });
}

aw_status aw_lease_get(const aw_lease* lease, void** out_resource) {
    if (!out_resource) {
        return AW_INVALID_ARGUMENT;
    }
    *out_resource = nullptr;
    if (!lease) {
        return AW_INVALID_ARGUMENT;
    }
    auto* resource = static_cast<CallbackResource*>(lease->impl.get());
    if (!resource) {
        return AW_INTERNAL_ERROR;
    }
    *out_resource = resource->native_;
    return AW_OK;
}

void aw_lease_destroy(aw_lease* lease) {
    delete lease;
}

}  // extern "C"

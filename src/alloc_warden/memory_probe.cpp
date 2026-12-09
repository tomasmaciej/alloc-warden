#include "alloc_warden/memory_probe.hpp"

#ifdef ALLOC_WARDEN_HAS_LINUX_MEMORY_PROBE
#include "alloc_warden/linux_memory_probe.hpp"
#endif

namespace alloc_warden {

std::unique_ptr<MemoryProbe> make_system_memory_probe() {
#ifdef ALLOC_WARDEN_HAS_LINUX_MEMORY_PROBE
    return std::make_unique<LinuxMemoryProbe>();
#else
    return nullptr;
#endif
}

}  // namespace alloc_warden

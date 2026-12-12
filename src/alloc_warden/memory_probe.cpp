#include "alloc_warden/memory_probe.hpp"

#if defined(ALLOC_WARDEN_HAS_LINUX_MEMORY_PROBE) || defined(__linux__) || defined(__ANDROID__)
#include "alloc_warden/linux_memory_probe.hpp"
#elif defined(ALLOC_WARDEN_HAS_APPLE_MEMORY_PROBE) || defined(__APPLE__)
#include "alloc_warden/apple_memory_probe.hpp"
#elif defined(ALLOC_WARDEN_HAS_WINDOWS_MEMORY_PROBE) || defined(_WIN32)
#include "alloc_warden/windows_memory_probe.hpp"
#endif

namespace alloc_warden {

std::unique_ptr<MemoryProbe> make_system_memory_probe() {
#if defined(ALLOC_WARDEN_HAS_LINUX_MEMORY_PROBE) || defined(__linux__) || defined(__ANDROID__)
    return std::make_unique<LinuxMemoryProbe>();
#elif defined(ALLOC_WARDEN_HAS_APPLE_MEMORY_PROBE) || defined(__APPLE__)
    return std::make_unique<AppleMemoryProbe>();
#elif defined(ALLOC_WARDEN_HAS_WINDOWS_MEMORY_PROBE) || defined(_WIN32)
    return std::make_unique<WindowsMemoryProbe>();
#else
    return nullptr;
#endif
}

}  // namespace alloc_warden

#include <memory>

#include "alloc_warden/resource_manager.hpp"

namespace {

struct SampleResource final : alloc_warden::Resource {
    int value = 7;
};

}  // namespace

int main() {
    alloc_warden::ResourceManager manager(1024);
    if (manager.memory().budget != 1024) {
        return 1;
    }
    const bool registered = manager.register_resource(
        {"sample", {128, 32, 16}, [] { return std::make_unique<SampleResource>(); }});
    if (!registered) {
        return 2;
    }
    auto acquired = manager.acquire("sample");
    if (!acquired || acquired.lease.get() == nullptr) {
        return 3;
    }
    acquired.lease.reset();
    return manager.trim_idle() == 1 ? 0 : 4;
}

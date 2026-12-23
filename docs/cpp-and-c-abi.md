# C++20, C11 ABI & Benchmarks Guide

[Back to README](../README.md)

## Building with CMake

Requires CMake >= 3.22 and a C++20 compiler (Clang 16+, GCC 12+, AppleClang 15+, or MSVC 19.36+).

```bash
# Presets defined in CMakePresets.json: debug, release, sanitizers, tsan
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure

# Build shared C ABI library (liballoc_warden_c.so / .dylib / alloc_warden_c.dll) and install
cmake -S . -B build/shared -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DALLOC_WARDEN_BUILD_SHARED=ON -DALLOC_WARDEN_INSTALL=ON
cmake --build build/shared
cmake --install build/shared --prefix /usr/local
```

### CMake Options

| Option | Default | Description |
| :--- | :---: | :--- |
| `ALLOC_WARDEN_BUILD_SHARED` | `OFF` | Build `AllocWarden::CShared` (`liballoc_warden_c`, `SOVERSION 1`) exporting strictly `aw_*`. |
| `ALLOC_WARDEN_BUILD_TESTS` | Top-level `ON` | Build C, C++, stress, and (optional) host JNI test targets. |
| `ALLOC_WARDEN_BUILD_JNI_TESTS` | `ON` | Build desktop JVM JNI smoke tests when a JDK is found. |
| `ALLOC_WARDEN_BUILD_BENCHMARKS` | `OFF` | Build zero-dependency microbenchmarks (`alloc_warden_benchmarks`). |
| `ALLOC_WARDEN_INSTALL` | Top-level `ON` | Generate `install()`, `AllocWardenConfig.cmake`, `module.modulemap`, and relocatable `.pc` files. |
| `ALLOC_WARDEN_ENABLE_SANITIZERS` | `OFF` | Enable ASan + UBSan (mutually exclusive with TSan). |
| `ALLOC_WARDEN_ENABLE_TSAN` | `OFF` | Enable ThreadSanitizer. |

### Consuming an Installed Package

**CMake `find_package`:**

```cmake
find_package(AllocWarden 0.3 CONFIG REQUIRED)

# Static C++20 runtime
target_link_libraries(my_cpp_app PRIVATE AllocWarden::Runtime)

# Shared C11 ABI library (sets AW_SHARED automatically)
target_link_libraries(my_c_app PRIVATE AllocWarden::CShared)
```

**`pkg-config` (relocatable via `${pcfiledir}`):**

```bash
gcc -std=c11 main.c $(pkg-config --cflags --libs alloc_warden_c) -o app
```

---

## C++20 Example

```cpp
#include <iostream>
#include <memory>
#include <stop_token>

#include "alloc_warden/resource_manager.hpp"
#include "alloc_warden/task_scheduler.hpp"

struct ModelResource final : alloc_warden::Resource {
    std::string name;
    explicit ModelResource(std::string n) : name(std::move(n)) {}
};

int main() {
    auto manager = std::make_shared<alloc_warden::ResourceManager>(
        512ULL * 1024 * 1024, alloc_warden::EvictionPolicy::LeastRecentlyUsed);

    manager->register_resource({
        .id = "llm-4b",
        .memory = {.resident = 256ULL * 1024 * 1024,
                   .initialization_extra = 64ULL * 1024 * 1024,
                   .working_extra = 32ULL * 1024 * 1024},
        .factory = [] { return std::make_unique<ModelResource>("gemma-4b"); },
    });

    alloc_warden::TaskScheduler scheduler(
        manager, {.max_concurrent_tasks = 2, .max_pending_tasks = 32});

    auto task = scheduler.submit(
        "llm-4b",
        [](alloc_warden::Resource& res, std::stop_token stop) {
            auto& model = static_cast<ModelResource&>(res);
            if (!stop.stop_requested()) {
                std::cout << "Running inference on " << model.name << '\n';
            }
        },
        alloc_warden::TaskPriority::High);

    const auto result = task.result().get();
    return result.status == alloc_warden::TaskStatus::Completed ? 0 : 1;
}
```

---

## C11 ABI Example

```c
#include <stdio.h>
#include <stdlib.h>

#include "alloc_warden/alloc_warden.h"

static void* load_model(void* ctx) {
    (void)ctx;
    int* handle = (int*)malloc(sizeof(int));
    if (handle) *handle = 42;
    return handle;
}

static void destroy_model(void* ctx, void* resource) {
    (void)ctx;
    free(resource);
}

int main(void) {
    aw_manager* manager = NULL;
    if (aw_manager_create(512ULL * 1024 * 1024, AW_EVICTION_LRU, &manager) != AW_OK) {
        return 1;
    }
    aw_resource_spec spec = {
        "llm-4b",
        {256ULL * 1024 * 1024, 64ULL * 1024 * 1024, 32ULL * 1024 * 1024},
        load_model,
        destroy_model,
        NULL,
    };
    aw_manager_register(manager, &spec);

    aw_lease* lease = NULL;
    if (aw_manager_acquire(manager, "llm-4b", &lease) == AW_OK) {
        void* raw = NULL;
        aw_lease_get(lease, &raw);
        printf("Model handle value: %d\n", *(int*)raw);
        aw_lease_destroy(lease);
    }
    aw_manager_destroy(manager);
    return 0;
}
```

---

## Dynamic Catalog, Pressure Hysteresis & Telemetry (`v0.2.0`)

* **Unregister & bidirectional estimates:** Call `manager->unregister_resource("llm-4b")` (`aw_manager_unregister`) once a resource is `Unloaded` to remove it and destroy captured factory state outside the manager lock. Use `manager->set_memory_estimate(id, estimate)` (`aw_manager_set_estimate`) to raise or lower an unloaded resource's estimate.
* **Stateful hysteresis:** Create a long-lived `alloc_warden::MemoryPressureController` with `.hysteresis = 64ULL * 1024 * 1024` (or `aw_pressure_controller_create` in C11) and poll `refresh(*manager, probe)` / query `last_pressure()`.
* **Telemetry:** Inspect `manager->stats()` (`aw_manager_get_stats`) for cache hits/misses, load outcomes, LRU/manual/trim evictions, and rejection counts, and `scheduler.stats()` (`aw_scheduler_get_stats`) for `submitted`, `dispatched`, terminal counts, live queue gauges, and queue wait latency (`total_queue_wait_ns / dispatched`).

---

## Edge AI Patterns (`v0.3.0`)

* **Cancellable resource factories:** Provide `ResourceSpec::cancellable_factory` (`std::unique_ptr<Resource>(std::stop_token)`) in C++20 or `aw_manager_register_ex` (`aw_resource_spec_ex`) in C11. `TaskScheduler` automatically forwards each task's `stop_token` into `ResourceManager::acquire(id, stop)`, so cancelling a task or calling `request_stop()` interrupts long model loads cleanly. (Direct C11 `aw_manager_acquire` / `aw_manager_acquire_shared` pass a non-cancellable token; `AW_CANCELLED` is reserved for future direct-acquire cancellation and callback status codes.)
* **Anti-starvation priority aging:** Set `SchedulerOptions::aging_interval` (e.g., `50ms`) in C++20 or use `aw_scheduler_create_ex` (`aw_scheduler_options_ex::aging_interval_ms`) in C11 to promote waiting `Low` and `Normal` tasks upward one priority level per elapsed interval.
* **Deadlock-free multi-resource tasks:** Submit a list of unique IDs with `scheduler.submit(std::vector<std::string>{"base-llm", "lora-pl"}, ...)` (or `aw_scheduler_submit_multi_ex` in C11). Resources are reserved atomically and acquired in deterministic sorted order while being delivered to the callback in caller-specified order.
* **Shared read-only leases, pinning & eviction weights:** Use `manager->acquire_shared(id)` (`aw_manager_acquire_shared`) for concurrent read-only access to immutable weights while reserving per-reader `working_extra`. Protect critical models from automatic LRU eviction and `trim_idle()` with `set_pinned(id, true)` (`aw_manager_set_pinned`), and bias eviction order with `set_eviction_weight(id, weight)` (`aw_manager_set_eviction_weight`; lower weights are evicted first).

---

## Stress Tests, Microbenchmarks & Formatting

```bash
# Run multithreaded stress tests under ThreadSanitizer
cmake --preset tsan
cmake --build --preset tsan
ctest --preset tsan -L stress --output-on-failure

# Build and run microbenchmarks
cmake -S . -B build/benchmarks -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DALLOC_WARDEN_BUILD_BENCHMARKS=ON
cmake --build build/benchmarks
./build/benchmarks/alloc_warden_benchmarks          # table (min / p50 / p95 / mean / ops/s)
./build/benchmarks/alloc_warden_benchmarks --csv    # CSV output
./build/benchmarks/alloc_warden_benchmarks --quick  # fast smoke mode

# Code formatting (clang-format >= 16)
cmake --build --preset debug --target format
cmake --build --preset debug --target format-check
```

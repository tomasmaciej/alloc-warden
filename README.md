# AllocWarden

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/assets/logo-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="docs/assets/logo-light.svg">
    <img alt="AllocWarden" src="docs/assets/logo-dark.svg" width="700">
  </picture>
</p>

[![C++ Core & Shared C ABI](https://github.com/tomasmaciej/alloc-warden/actions/workflows/cpp.yml/badge.svg)](https://github.com/tomasmaciej/alloc-warden/actions/workflows/cpp.yml)
[![Android JNI, Kotlin & NDK](https://github.com/tomasmaciej/alloc-warden/actions/workflows/android.yml/badge.svg)](https://github.com/tomasmaciej/alloc-warden/actions/workflows/android.yml)
[![Cross-Platform (macOS & Windows)](https://github.com/tomasmaciej/alloc-warden/actions/workflows/cross-platform.yml/badge.svg)](https://github.com/tomasmaciej/alloc-warden/actions/workflows/cross-platform.yml)

**Zero-dependency C++20 logical memory governor, resource lifecycle manager, and priority task scheduler with a frozen C11 ABI v1 and first-class Kotlin/Android and Swift/Apple bindings.**

AllocWarden coordinates heavyweight native resources (on-device ML/LLM weights, LoRA adapters, KV caches, GPU pipelines) under strict memory budgets, weighted LRU eviction with pinning, shared read-only leases, cooperative load/task cancellation, and OS memory pressure.

## Core Modules

| Component | Summary |
| :--- | :--- |
| **`MemoryGovernor` & `ResourceManager`** | Thread-safe byte-budget accounting, exclusive `Lease` & shared read-only `SharedLease` lifecycles, cooperative cancellable factories (`std::stop_token`), resource pinning & eviction weights, dynamic `unregister_resource()`, LRU eviction outside locks, atomic batch `trim_idle()`, bidirectional estimate updates, and lifetime `stats()`. |
| **`TaskScheduler`** | Bounded worker pool (`High > Normal > Low` with optional anti-starvation priority aging), deadlock-free multi-resource tasks, $O(1)$ busy-resource lookup (with zero-allocation non-overtaking barriers for multi-resource tasks), cooperative `std::stop_token` / callback cancellation (including mid-load aborts), and queue-wait / outcome `stats()`. |
| **`MemoryProbe` & `MemoryPressureController`** | Native OS memory probes on Linux/Android (`/proc` + `cgroup v2`), Apple (Mach `task_info` + `os_proc_available_memory`), and Windows (`K32GetProcessMemoryInfo` + `GlobalMemoryStatusEx`), stateful pressure hysteresis, headroom admission throttling, and pure PSS/RSS calibration. |
| **C11 Shared ABI (`AW_ABI_VERSION = 1`)** | Fixed-width types, opaque handles, `SOVERSION 1`, and strict symbol isolation (50 `aw_*` symbols on ELF, Mach-O, and Windows DLL). |
| **Android / Kotlin & Apple / Swift** | Full feature-parity bindings with Coroutines / Swift Concurrency (`async/await`), multi-resource tasks, shared leases, pinning/weights, system trim controllers, R8/ProGuard rules, and SwiftPM support. |

## Quick Build & Test

Requires CMake >= 3.22 and a C++20 compiler (Clang 16+, GCC 12+, AppleClang 15+, or MSVC 19.36+).

```bash
# C++20 core & tests
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
```

```swift
// Swift Package Manager (iOS 16+, macOS 13+, tvOS 16+, watchOS 9+, visionOS 1+, Linux)
.package(url: "https://github.com/tomasmaciej/alloc-warden.git", from: "0.3.0")
```

## Documentation

| Guide | Contents |
| :--- | :--- |
| **[Architecture, Guarantees & Limitations](docs/architecture-and-guarantees.md)** | Component model, threading & lifetime contracts, callback rules, C ABI v1 guarantees, and `v0.3.0` platform notes. |
| **[C++20, C11 ABI & Benchmarks](docs/cpp-and-c-abi.md)** | C++20 and C11 usage examples, `v0.3.0` Edge AI patterns, CMake options, `find_package`, `pkg-config`, stress tests, and microbenchmarks. |
| **[Android & Kotlin Guide](docs/android.md)** | NDK integration (16 KB alignment), Gradle modules, Coroutines API, multi-resource & shared-lease APIs, `ComponentCallbacks2`, R8/ProGuard rules, and Android 14+ (API 34+) notes. |
| **[Apple & Swift Guide](docs/apple-swift.md)** | SwiftPM setup, `AppleMemoryProbe`, Swift Concurrency (`async/await`), multi-resource & shared-lease APIs, `AppleMemoryObserver`, and `swift test` / TSan verification. |
| **[Changelog](CHANGELOG.md)** | Release history and `v0.3.0` highlights. |

## License

Licensed under the [Apache License 2.0](LICENSE). See [NOTICE](NOTICE) for attribution notices.

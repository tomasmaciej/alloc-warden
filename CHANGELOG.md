# Changelog

All notable changes to **AllocWarden** will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [0.2.0] - 2026-12-13

Feature release expanding platform coverage (Windows `MemoryProbe`, Linux `cgroup v2`), dynamic resource catalog management, pressure hysteresis, and lightweight runtime telemetry across C++20, C11 ABI v1, Android/Kotlin, and Apple/Swift — while preserving full **C ABI v1** binary compatibility (`AW_ABI_VERSION = 1`, `SOVERSION 1`).

### Added

- **Platform Memory Probes (`WindowsMemoryProbe` & Linux `cgroup v2`):**
  - Implemented `WindowsMemoryProbe` backed by `K32GetProcessMemoryInfo` (`PSAPI_VERSION 2`, no extra `psapi.lib` dependency) and `GlobalMemoryStatusEx`, wired into `make_system_memory_probe()` and `aw_memory_probe_create()` on Windows.
  - Added `ResidentMemorySource::WindowsProcessMemory` / `AW_RESIDENT_WINDOWS_PROCESS_MEMORY` (`4`).
  - Added Linux `cgroup v2` hierarchy support to `LinuxMemoryProbe`: bounds `device.total` and `device.available` by effective `memory.max` / `memory.current` along the process hierarchy, excludes reclaimable `inactive_file` from `memory.stat` (with conservative fallback to `0`), fails closed when a finite limit has unreadable `memory.current`, rejects path traversal segments, and supports `cgroupns=host` fallback to `cgroup_root`.
- **Dynamic Resource Catalog (`ResourceManager`):**
  - Added `try_unregister()` / `unregister_resource()` removing unloaded resources via `std::map::extract()` and destroying captured factories outside the manager lock while advancing admission revision.
  - Added bidirectional `try_set_memory_estimate()` / `set_memory_estimate()` allowing unloaded resources to raise or lower estimates with overflow checks and admission revision updates on actual changes.
- **Memory Pressure Hysteresis & Lightweight Telemetry:**
  - Added overflow-safe `hysteresis` option and `last_pressure()` to `MemoryPressureController`, preserving hysteresis memory across `Unknown` or superseded refreshes and tying state updates to monotonic admission revisions under a lightweight mutex for thread-safe concurrent `refresh()`.
  - Added `ResourceManager::stats()` (`ResourceManagerStats`: 11 monotonic lifetime counters with `acquire_misses == loads_succeeded + loads_failed`).
  - Added `TaskScheduler::stats()` (`TaskSchedulerStats`: 13 fields including `dispatched`, live `pending_current` / `running_current`, `pending_peak`, and saturated `total_queue_wait_ns` / `max_queue_wait_ns`) with strong exception safety on allocation failures.
- **Additive C11 Shared ABI v1 (`40 aw_*` symbols, `SOVERSION 1`):**
  - Exported 8 new additive functions: `aw_manager_unregister`, `aw_manager_set_estimate`, `aw_manager_get_stats`, `aw_scheduler_get_stats`, `aw_pressure_controller_create`, `aw_pressure_controller_destroy`, `aw_pressure_controller_last_pressure`, and `aw_pressure_controller_refresh`.
  - Synchronized `alloc_warden_c.exports` (Mach-O) with ELF (`alloc_warden_c.version`) and Windows DLL exports (40 `aw_*` symbols total).
- **Android / Kotlin Bindings (`bindings/android/`, `0.2.0`):**
  - Added 8 new JNI native methods (41 exported JNI symbols total: `JNI_OnLoad`, `JNI_OnUnload`, and 39 `NativeBridge_*` entry points) and replaced vector storage in `JniManagerState` with an ID-keyed `std::unordered_map` so `unregister` releases JNI `GlobalRef`s outside the lock.
  - Added Kotlin `MemoryPressureController : AutoCloseable`, `AllocWarden.createPressureController()`, `ResourceManager.unregister()`, `setEstimate()`, `stats()`, `TaskScheduler.stats()`, `ResourceManagerStats`, `TaskSchedulerStats`, `PressureOptions.hysteresisBytes`, and `ResidentMemorySource.WINDOWS_PROCESS_MEMORY`.
  - Extended `AndroidMemoryTrimController` with an optional caller-owned `pressureController: MemoryPressureController?` parameter, fail-fast validation (`probe != null` when `pressureController != null`, and `hysteresisBytes == 0` when stateless), and `@JvmOverloads` constructors for Java interop.
  - Added fail-fast validation in stateless `ResourceManager.refreshPressure()` when `options.hysteresisBytes > 0`.
- **Apple / Swift Bindings (`Package.swift`, `bindings/swift/`):**
  - Added `ALLOC_WARDEN_HAS_WINDOWS_MEMORY_PROBE` define for `.windows` in `Package.swift`.
  - Added `MemoryPressureController`, `AllocWarden.createPressureController(options:)`, `ResourceManager.unregister(id:)`, `setEstimate(id:estimate:)`, `stats()`, `TaskScheduler.stats()`, `ResourceManagerStats`, `TaskSchedulerStats`, `PressureOptions.hysteresisBytes`, and `ResidentMemorySource.windowsProcessMemory`.
  - Updated `ResourceManagerRetention` to key closures by raw UTF-8 bytes (`[UInt8]`) for exact byte parity with C++ `std::string` (avoiding NFC/NFD collisions) while releasing removed/rejected captures outside locks via `withExtendedLifetime`.
  - Extended `AppleMemoryTrimController` with explicit `init(manager:probe:policy:pressureController:)`, lazy ARC-managed internal hysteresis for the 3-argument initializer, and `lastPressure()`.

### Fixed

- Re-lookup resource slots and cost estimates on each loop iteration in `ResourceManager::acquire()` after `evict_for()` unlocks, preventing stale-reference hazards under concurrent `unregister` or re-registration.
- Updated JNI `decode_observation()` upper bound to accept `AW_RESIDENT_WINDOWS_PROCESS_MEMORY` during calibration.
- Unified CMake `-fexperimental-library` detection for Clang/libc++ (`std::jthread` / `std::stop_token`), preserving existing `CMAKE_REQUIRED_FLAGS`, linking `Threads::Threads` in the probe, and propagating `target_link_options`.
- Expanded unit, C11 ABI layout/integration, multithreaded JNI/Swift contention, and TSan/ASan/UBSan stress test suites.

## [0.1.0] - 2026-12-11

Initial public release of AllocWarden, freezing **C ABI v1** (`AW_ABI_VERSION = 1`).

### Added

- **C++20 Core Runtime (`AllocWarden::Runtime`):**
  - `MemoryGovernor` with thread-safe logical byte-budget accounting, RAII `Reservation` handles, and reservation shrinking.
  - `ResourceManager` with exclusive `Lease` semantics, deterministic LRU eviction outside locks, batch `trim_idle()`, bounded eviction retry rounds, optimistic admission revisions, and monotonic cost estimate updates (`raise_memory_estimate` / `try_raise_memory_estimate`).
  - `TaskScheduler` with bounded queues, `O(1)` busy-resource lookup across per-priority queues (`High > Normal > Low`), cooperative cancellation via `std::stop_token`, and terminal completion callbacks.
  - `MemoryProbe` abstraction with `LinuxMemoryProbe` (`/proc/self/status`, `/proc/self/smaps_rollup`, `/proc/meminfo`) and `AppleMemoryProbe` (`task_info(TASK_VM_INFO)`, `sysctl(hw.memsize)`, `os_proc_available_memory`, `host_statistics64`).
  - `MemoryPressureController` for explicit pressure classification (`Normal`, `Low`, `Critical`, `Unknown`), headroom admission throttling, and optional critical idle trimming.
  - Pure `calibrate_memory()` estimator supporting PSS and RSS observation runs with safety-margin padding and overflow checks.
- **Frozen C11 Shared ABI (`AllocWarden::CShared`, `SOVERSION 1`):**
  - Fixed-width C11 header (`src/alloc_warden/alloc_warden.h`) exporting exactly 32 `aw_*` symbols.
  - Strict dynamic symbol isolation via ELF `--version-script` (`alloc_warden_c.version`), Mach-O `-exported_symbols_list` (`alloc_warden_c.exports`), and Windows `__declspec(dllexport/dllimport)`.
  - Input validation for `present <= 1`, `reserved == 0`, positive (`> 0`) monotonic calibration timestamps, and `AW_BUSY` vs `AW_ESTIMATE_REJECTED` separation.
  - CMake `install()`/`export()` (`AllocWardenConfig.cmake`), Clang `module.modulemap`, and relocatable `pkg-config` manifests (`alloc_warden.pc`, `alloc_warden_c.pc`).
- **Android / Kotlin Bindings (`bindings/android/`):**
  - Native JNI bridge (`bindings/android/CMakeLists.txt`, `alloc_warden_jni.cpp`) with daemon thread attachment, `std::shared_mutex` class caching, OOM-safe `destroy()` invocation, `INT64_MAX` estimate validation, embedded-NUL rejection, ELF symbol isolation (33 JNI symbols), and 16 KB ELF page-size alignment for Android 15+ (API 35).
  - Kotlin runtime (`io.github.tomasmaciej.allocwarden`) with lock-free atomic `NativeHandle`, non-blocking coroutine `TaskScheduler.execute()`, cooperative `StopToken`, and packaged ProGuard/R8 rules (`META-INF/proguard/alloc-warden.pro`).
  - Android lifecycle integration (`:android-integration`) providing `AndroidMemoryTrimController` and `AllocWardenComponentCallbacks` with unit tests.
- **Apple / Swift Bindings (`Package.swift`, `bindings/swift/`):**
  - SwiftPM package exposing `AllocWarden` and `CAllocWarden` for iOS 16+, macOS 13+, tvOS 16+, watchOS 9+, visionOS 1+, and Linux.
  - Full feature parity with Kotlin bindings using native `UInt64`, re-entrant-safe `NativeHandle`, UAF-free `StopToken` / `StopCallbackRegistration`, non-blocking `async/await` `TaskScheduler`, `AppleMemoryTrimController`, and `AppleMemoryObserver` (`DispatchSourceMemoryPressure` + `UIKit`).
- **Verification, Stress Testing & Multi-Platform CI:**
  - Multithreaded stress suite (`alloc_warden_stress_tests`) and zero-dependency microbenchmark suite (`alloc_warden_benchmarks`).
  - Standalone installed-package consumer test (`tests/package_consumer/`).
  - Split GitHub Actions workflows (`cpp.yml`, `android.yml`, `cross-platform.yml`) covering Clang/GCC, ASan+UBSan+LSan, TSan, ELF/Mach-O symbol audits, `pkg-config`, desktop JNI, Kotlin/Gradle, Android NDK (`arm64-v8a`, `armeabi-v7a`), macOS (`swift test` + TSan), and Windows MSVC.

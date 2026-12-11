# Changelog

All notable changes to **AllocWarden** will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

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

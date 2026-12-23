# Architecture, Guarantees & Limitations

[Back to README](../README.md)

## Component Architecture

| Component | Responsibility |
| :--- | :--- |
| **`MemoryGovernor`** | Thread-safe logical byte-budget accounting with RAII `Reservation` handles, atomic shrink, and overflow-checked arithmetic. |
| **`ResourceManager`** | Exclusive `Lease` and shared read-only `SharedLease` lifecycle management (`Unloaded`, `Loading`, `InUse`, `Ready`, `Unloading`), cooperative cancellable factories (`std::stop_token`), resource pinning & eviction weights, dynamic `unregister_resource()` (destroying captures outside the lock), deterministic weighted-LRU eviction outside the manager lock, atomic batch `trim_idle()`, monotonic (`raise_memory_estimate`) and bidirectional (`set_memory_estimate`) estimate updates, and lifetime `stats()`. |
| **`TaskScheduler`** | Bounded, priority-aware worker pool (`High > Normal > Low`, FIFO per level, with optional anti-starvation priority aging), deadlock-free multi-resource tasks (deterministic lexicographic acquisition), $O(1)$ busy-resource lookup (with zero-allocation non-overtaking barriers when multi-resource tasks are queued), exclusive per-resource leases, cooperative cancellation (`std::stop_token` / `aw_stop_callback`, propagated into cold loads), terminal completion callbacks, and atomic `stats()` (outcomes, `dispatched`, live gauges, queue wait latency). |
| **`MemoryProbe`** | Best-effort physical process & device memory sampling: `/proc` + `cgroup v2` (excluding reclaimable `inactive_file`, with `cgroupns=host` fallback) on Linux/Android, Mach `task_info` (`resident_size`, `phys_footprint`) + `os_proc_available_memory` / `host_statistics64` on Apple platforms, and `K32GetProcessMemoryInfo` + `GlobalMemoryStatusEx` on Windows. |
| **`MemoryPressureController`** | Explicit stateful pressure polling (`Normal`, `Low`, `Critical`, `Unknown`) with overflow-safe recovery hysteresis, monotonic revision tracking (`last_pressure()`), headroom throttling, and optional automatic idle trimming on critical pressure. |
| **Memory Calibration** | Pure, allocation-free calibration (`calibrate_memory`) computing observed and safety-padded `(resident, initialization_extra, working_extra)` estimates from PSS or RSS observation runs. |

---

## Threading & Lifetime Guarantees

* **Concurrent access:** All operations on a live `ResourceManager`, `TaskScheduler`, `MemoryProbe`, and `MemoryPressureController` are safe to call concurrently from multiple threads. A `ResourceLease` or `SharedResourceLease` may move across threads, but concurrent use and destruction of the same lease handle is forbidden.
* **Shared vs exclusive leases:** Multiple `SharedLease` / `SharedResourceLease` handles may coexist for the same loaded resource (each reserving `working_extra` bytes) while mutually excluding exclusive `acquire()`, `unload()`, `unregister()`, `trim_idle()`, and estimate mutations until the last shared lease is released.
* **Lock-free user callbacks:** Resource factories (`load` / cancellable `load`), destructors (`destroy`), LRU evictions, batch `trim_idle()`, stop callbacks, and task completion callbacks all execute **outside** internal mutexes.
* **Outliving semantics:** Active `ResourceLease`, `SharedResourceLease`, and `TaskScheduler` handles safely keep internal manager state (and registered JNI/Swift lifecycle boxes) alive even if `ResourceManager.close()` / `aw_manager_destroy()` is called earlier.
* **Callback contracts:**
  * Never destroy a `TaskScheduler` or wait on the current task from inside its own task callback, `on_complete`, or `stop_callback`.
  * `StopToken` handles are borrowed strictly for the dynamic extent of a task callback or cancellable `load` callback; accessing them afterwards fails deterministically (`IllegalStateException` in Kotlin, `AllocWardenError.stopTokenInvalidated` in Swift). Any registered stop callback must be destroyed before returning.
  * In Kotlin and Swift, `close()` is idempotent and waits for active calls to drain before invoking native destruction. In Swift, re-entrant `close()` from inside `load` or `destroy` safely defers native destruction until the outermost scope exits.

---

## C ABI v1 Stability

* All numeric constants, struct layouts, and 50 exported `aw_*` symbols in `src/alloc_warden/alloc_warden.h` maintain strict **C ABI v1** binary compatibility (`AW_ABI_VERSION == 1`, `SOVERSION 1`; `v0.2.0` added 8 and `v0.3.0` adds 10 strictly additive symbols and types without modifying existing ABI v1 layouts).
* Input `present` flags in `aw_optional_bytes` and `pinned` flags in `aw_manager_set_pinned` must be `0` or `1`, and all `reserved` fields must be `0`.
* Calibration timestamps (`sampled_at_ns`) must be positive monotonic nanosecond values (`> 0`).
* Shared libraries enforce strict dynamic symbol isolation:
  * **Linux / Android (ELF):** `-Wl,--version-script` (`src/alloc_warden/alloc_warden_c.version`, `bindings/android/native/alloc_warden_android.version`).
  * **macOS / Apple (Mach-O):** `-Wl,-exported_symbols_list` (`src/alloc_warden/alloc_warden_c.exports`).
  * **Windows (PE/DLL):** `__declspec(dllexport)` / `__declspec(dllimport)` via `AW_SHARED_BUILD` / `AW_SHARED`.

---

## Platform Notes & Known Limitations (`v0.3.0`)

* **Android 14+ (API 34+) `ComponentCallbacks2` deprecations:** Starting with Android 14, the system deprecated `TRIM_MEMORY_RUNNING_MODERATE`, `RUNNING_LOW`, `RUNNING_CRITICAL`, `MODERATE`, `COMPLETE`, and `onLowMemory()`, primarily delivering `TRIM_MEMORY_UI_HIDDEN` and `TRIM_MEMORY_BACKGROUND`. For foreground memory pressure on API 34+, pair `AllocWardenComponentCallbacks` with periodic `MemoryPressureController.refresh(manager, probe)` polling.
* **Linux containers & `cgroup v2`:** `LinuxMemoryProbe` automatically discovers and enforces `cgroup v2` memory limits along `/proc/self/cgroup` (subtracting reclaimable `inactive_file` from `memory.stat` and falling back to `cgroup_root` in `cgroupns=host` containers). Legacy `cgroup v1` hierarchies are not parsed and fall back to `/proc/meminfo`.
* **Windows `MemoryProbe`:** `WindowsMemoryProbe` reports process working set (`WorkingSetSize`, `PeakWorkingSetSize`) via `K32GetProcessMemoryInfo` and physical RAM via `GlobalMemoryStatusEx`. Process `proportional` (PSS) and `swap` remain unset (`PagefileUsage` represents commit charge rather than swapped pages).
* **Stateful `MemoryPressureController` affinity:** Use one `MemoryPressureController` per `ResourceManager` and do not reuse a controller (or its copy) with a different manager instance, as hysteresis state tracks that manager's monotonic admission revision.
* **Mobile trim controller hysteresis ownership:** On Android/JVM (`AndroidMemoryTrimController`), configuring `hysteresisBytes > 0` with a non-null `probe` requires passing an explicit caller-owned `MemoryPressureController` (fail-fast `IllegalArgumentException` otherwise, since `AndroidMemoryTrimController` is not `AutoCloseable`). On Apple/Swift (`AppleMemoryTrimController`), an explicit controller can be passed or, if omitted with `hysteresisBytes > 0`, an internal controller is created lazily and released deterministically via ARC `deinit`.
* **Task priority aging & multi-resource leases:** By default (`aging_interval = 0`), `TaskScheduler` enforces strict `High > Normal > Low` ordering; configure a positive `aging_interval` / `agingIntervalMs` to promote waiting `Normal` and `Low` tasks upward and prevent starvation. Higher-ranked blocked multi-resource tasks reserve their resource set against lower-ranked conflicting tasks (non-overtaking barrier) while allowing disjoint resources to execute concurrently. Scheduled tasks acquire exclusive leases; concurrent read-only sharing is accessed via `ResourceManager::acquire_shared()`.
* **Direct `acquire` cancellation & `AW_CANCELLED`:** In C++20, `ResourceManager::acquire(id, stop)` and `acquire_shared(id, stop)` accept an optional `std::stop_token`. In C11 ABI v1, Kotlin, and Swift, direct `acquire` / `acquireShared` pass a non-cancellable token; cooperative load cancellation is triggered when loading through `TaskScheduler` (via `cancel()`, `requestStop()`, or coroutine / Swift `Task` cancellation). `AW_CANCELLED` (`13`) is reserved for future direct-acquire cancellation APIs and callback status reporting. Cancelled cold loads that return `nullptr` or throw increment `loads_failed` to preserve `acquire_misses == loads_succeeded + loads_failed`.
* **Pinning & eviction weights:** Pinned resources are skipped by automatic LRU eviction and bulk `trim_idle()`, while explicit `unload(id)` still unloads idle pinned resources (preserving their pinned status for future loads). Over-pinning a large fraction of the budget can cause `BudgetExceeded` for incoming unpinned resources.
* **Single memory budget domain:** `MemoryGovernor` currently tracks a single unified byte budget (`Bytes`) without separating distinct host RAM and discrete device VRAM pools.
* **JNI `Long` / `Int` ranges:** JVM/Kotlin bindings represent byte counts as non-negative signed `Long` (`0..Long.MAX_VALUE`) and eviction weights as non-negative signed `Int` (`0..Int.MAX_VALUE`), while C++, C ABI, and Swift operate on unsigned `uint64_t` / `uint32_t`.

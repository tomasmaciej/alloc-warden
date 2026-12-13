# Architecture, Guarantees & Limitations

[Back to README](../README.md)

## Component Architecture

| Component | Responsibility |
| :--- | :--- |
| **`MemoryGovernor`** | Thread-safe logical byte-budget accounting with RAII `Reservation` handles, atomic shrink, and overflow-checked arithmetic. |
| **`ResourceManager`** | Exclusive `Lease`-based lifecycle management (`Unloaded`, `Loading`, `InUse`, `Ready`, `Unloading`), dynamic `unregister_resource()` (destroying captures outside the lock), deterministic LRU eviction outside the manager lock, atomic batch `trim_idle()`, monotonic (`raise_memory_estimate`) and bidirectional (`set_memory_estimate`) estimate updates, and lifetime `stats()`. |
| **`TaskScheduler`** | Bounded, priority-aware worker pool (`High > Normal > Low`, FIFO per level) with $O(1)$ busy-resource dispatch, exclusive per-resource leases, cooperative cancellation (`std::stop_token` / `aw_stop_callback`), terminal completion callbacks, and atomic `stats()` (outcomes, `dispatched`, live gauges, queue wait latency). |
| **`MemoryProbe`** | Best-effort physical process & device memory sampling: `/proc` + `cgroup v2` (excluding reclaimable `inactive_file`, with `cgroupns=host` fallback) on Linux/Android, Mach `task_info` (`resident_size`, `phys_footprint`) + `os_proc_available_memory` / `host_statistics64` on Apple platforms, and `K32GetProcessMemoryInfo` + `GlobalMemoryStatusEx` on Windows. |
| **`MemoryPressureController`** | Explicit stateful pressure polling (`Normal`, `Low`, `Critical`, `Unknown`) with overflow-safe recovery hysteresis, monotonic revision tracking (`last_pressure()`), headroom throttling, and optional automatic idle trimming on critical pressure. |
| **Memory Calibration** | Pure, allocation-free calibration (`calibrate_memory`) computing observed and safety-padded `(resident, initialization_extra, working_extra)` estimates from PSS or RSS observation runs. |

---

## Threading & Lifetime Guarantees

* **Concurrent access:** All operations on a live `ResourceManager`, `TaskScheduler`, `MemoryProbe`, and `MemoryPressureController` are safe to call concurrently from multiple threads. A `ResourceLease` may move across threads, but concurrent use and destruction of the same lease handle is forbidden.
* **Lock-free user callbacks:** Resource factories (`load`), destructors (`destroy`), LRU evictions, batch `trim_idle()`, stop callbacks, and task completion callbacks all execute **outside** internal mutexes.
* **Outliving semantics:** Active `ResourceLease` and `TaskScheduler` handles safely keep internal manager state (and registered JNI/Swift lifecycle boxes) alive even if `ResourceManager.close()` / `aw_manager_destroy()` is called earlier.
* **Callback contracts:**
  * Never destroy a `TaskScheduler` or wait on the current task from inside its own task callback, `on_complete`, or `stop_callback`.
  * `StopToken` handles are borrowed strictly for the dynamic extent of a task callback; accessing them afterwards fails deterministically (`IllegalStateException` in Kotlin, `AllocWardenError.stopTokenInvalidated` in Swift).
  * In Kotlin and Swift, `close()` is idempotent and waits for active calls to drain before invoking native destruction. In Swift, re-entrant `close()` from inside `load` or `destroy` safely defers native destruction until the outermost scope exits.

---

## C ABI v1 Stability

* All numeric constants, struct layouts, and 40 exported `aw_*` symbols in `src/alloc_warden/alloc_warden.h` maintain strict **C ABI v1** binary compatibility (`AW_ABI_VERSION == 1`, `SOVERSION 1`; `v0.2.0` adds 8 strictly additive symbols and new structs without modifying existing ABI v1 layouts).
* Input `present` flags in `aw_optional_bytes` must be `0` or `1`, and all `reserved` fields must be `0`.
* Calibration timestamps (`sampled_at_ns`) must be positive monotonic nanosecond values (`> 0`).
* Shared libraries enforce strict dynamic symbol isolation:
  * **Linux / Android (ELF):** `-Wl,--version-script` (`src/alloc_warden/alloc_warden_c.version`, `bindings/android/native/alloc_warden_android.version`).
  * **macOS / Apple (Mach-O):** `-Wl,-exported_symbols_list` (`src/alloc_warden/alloc_warden_c.exports`).
  * **Windows (PE/DLL):** `__declspec(dllexport)` / `__declspec(dllimport)` via `AW_SHARED_BUILD` / `AW_SHARED`.

---

## Platform Notes & Known Limitations (`v0.2.0`)

* **Android 14+ (API 34+) `ComponentCallbacks2` deprecations:** Starting with Android 14, the system deprecated `TRIM_MEMORY_RUNNING_MODERATE`, `RUNNING_LOW`, `RUNNING_CRITICAL`, `MODERATE`, `COMPLETE`, and `onLowMemory()`, primarily delivering `TRIM_MEMORY_UI_HIDDEN` and `TRIM_MEMORY_BACKGROUND`. For foreground memory pressure on API 34+, pair `AllocWardenComponentCallbacks` with periodic `MemoryPressureController.refresh(manager, probe)` polling.
* **Linux containers & `cgroup v2`:** `LinuxMemoryProbe` automatically discovers and enforces `cgroup v2` memory limits along `/proc/self/cgroup` (subtracting reclaimable `inactive_file` from `memory.stat` and falling back to `cgroup_root` in `cgroupns=host` containers). Legacy `cgroup v1` hierarchies are not parsed and fall back to `/proc/meminfo`.
* **Windows `MemoryProbe`:** `WindowsMemoryProbe` reports process working set (`WorkingSetSize`, `PeakWorkingSetSize`) via `K32GetProcessMemoryInfo` and physical RAM via `GlobalMemoryStatusEx`. Process `proportional` (PSS) and `swap` remain unset (`PagefileUsage` represents commit charge rather than swapped pages).
* **Stateful `MemoryPressureController` affinity:** Use one `MemoryPressureController` per `ResourceManager` and do not reuse a controller (or its copy) with a different manager instance, as hysteresis state tracks that manager's monotonic admission revision.
* **Mobile trim controller hysteresis ownership:** On Android/JVM (`AndroidMemoryTrimController`), configuring `hysteresisBytes > 0` with a non-null `probe` requires passing an explicit caller-owned `MemoryPressureController` (fail-fast `IllegalArgumentException` otherwise, since `AndroidMemoryTrimController` is not `AutoCloseable`). On Apple/Swift (`AppleMemoryTrimController`), an explicit controller can be passed or, if omitted with `hysteresisBytes > 0`, an internal controller is created lazily and released deterministically via ARC `deinit`.
* **Strict task priorities:** `TaskScheduler` enforces strict priority ordering (`High > Normal > Low`) without priority aging; continuous `High` submissions can delay `Low` tasks on the same resource.
* **JNI `Long` range:** JVM/Kotlin bindings represent byte counts as non-negative signed `Long` (`0..Long.MAX_VALUE`), while C++, C ABI, and Swift operate on full unsigned `uint64_t` / `UInt64`.

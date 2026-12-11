# Architecture, Guarantees & Limitations

[Back to README](../README.md)

## Component Architecture

| Component | Responsibility |
| :--- | :--- |
| **`MemoryGovernor`** | Thread-safe logical byte-budget accounting with RAII `Reservation` handles, atomic shrink, and overflow-checked arithmetic. |
| **`ResourceManager`** | Exclusive `Lease`-based lifecycle management (`Unloaded`, `Loading`, `InUse`, `Ready`, `Unloading`), deterministic LRU eviction outside the manager lock, atomic batch `trim_idle()`, and monotonic cost estimate calibration (`raise_estimate`). |
| **`TaskScheduler`** | Bounded, priority-aware worker pool (`High > Normal > Low`, FIFO per level) with $O(1)$ busy-resource dispatch, exclusive per-resource leases, cooperative cancellation (`std::stop_token` / `aw_stop_callback`), and terminal completion callbacks. |
| **`MemoryProbe`** | Best-effort physical process & device memory sampling: `/proc` (`VmRSS`, `VmHWM`, `VmSwap`, `smaps_rollup` PSS/RSS, `MemAvailable`) on Linux/Android, and Mach `task_info` (`resident_size`, `phys_footprint`) + `os_proc_available_memory` / `host_statistics64` on Apple platforms. |
| **`MemoryPressureController`** | Explicit pressure polling (`Normal`, `Low`, `Critical`, `Unknown`) with optimistic admission revision checks, headroom throttling, and automatic idle trimming on critical pressure. |
| **Memory Calibration** | Pure, allocation-free calibration (`calibrate_memory`) computing observed and safety-padded `(resident, initialization_extra, working_extra)` estimates from PSS or RSS observation runs. |

---

## Threading & Lifetime Guarantees

* **Concurrent access:** All operations on a live `ResourceManager`, `TaskScheduler`, and `MemoryProbe` are safe to call concurrently from multiple threads. A `ResourceLease` may move across threads, but concurrent use and destruction of the same lease handle is forbidden.
* **Lock-free user callbacks:** Resource factories (`load`), destructors (`destroy`), LRU evictions, batch `trim_idle()`, stop callbacks, and task completion callbacks all execute **outside** internal mutexes.
* **Outliving semantics:** Active `ResourceLease` and `TaskScheduler` handles safely keep internal manager state (and registered JNI/Swift lifecycle boxes) alive even if `ResourceManager.close()` / `aw_manager_destroy()` is called earlier.
* **Callback contracts:**
  * Never destroy a `TaskScheduler` or wait on the current task from inside its own task callback, `on_complete`, or `stop_callback`.
  * `StopToken` handles are borrowed strictly for the dynamic extent of a task callback; accessing them afterwards fails deterministically (`IllegalStateException` in Kotlin, `AllocWardenError.stopTokenInvalidated` in Swift).
  * In Kotlin and Swift, `close()` is idempotent and waits for active calls to drain before invoking native destruction. In Swift, re-entrant `close()` from inside `load` or `destroy` safely defers native destruction until the outermost scope exits.

---

## C ABI v1 Stability

* All numeric constants, struct layouts, and 32 exported `aw_*` symbols in `src/alloc_warden/alloc_warden.h` are frozen for ABI v1 (`AW_ABI_VERSION == 1`, `SOVERSION 1`).
* Input `present` flags in `aw_optional_bytes` must be `0` or `1`, and all `reserved` fields must be `0`.
* Calibration timestamps (`sampled_at_ns`) must be positive monotonic nanosecond values (`> 0`).
* Shared libraries enforce strict dynamic symbol isolation:
  * **Linux / Android (ELF):** `-Wl,--version-script` (`src/alloc_warden/alloc_warden_c.version`, `bindings/android/native/alloc_warden_android.version`).
  * **macOS / Apple (Mach-O):** `-Wl,-exported_symbols_list` (`src/alloc_warden/alloc_warden_c.exports`).
  * **Windows (PE/DLL):** `__declspec(dllexport)` / `__declspec(dllimport)` via `AW_SHARED_BUILD` / `AW_SHARED`.

---

## Platform Notes & Known Limitations (`v0.1.0`)

* **Android 14+ (API 34+) `ComponentCallbacks2` deprecations:** Starting with Android 14, the system deprecated `TRIM_MEMORY_RUNNING_MODERATE`, `RUNNING_LOW`, `RUNNING_CRITICAL`, `MODERATE`, `COMPLETE`, and `onLowMemory()`, primarily delivering `TRIM_MEMORY_UI_HIDDEN` and `TRIM_MEMORY_BACKGROUND`. For foreground memory pressure on API 34+, pair `AllocWardenComponentCallbacks` with periodic `manager.refreshPressure(probe)` polling.
* **Linux containers & cgroups:** `LinuxMemoryProbe` reads `/proc/self/status`, `/proc/self/smaps_rollup`, and `/proc/meminfo`. In container environments (Docker/Kubernetes/systemd memory slices), `device.total` and `device.available` reflect host memory rather than cgroup v1/v2 limits; cgroup-aware limits are planned for a future release.
* **Windows `MemoryProbe`:** `make_system_memory_probe()` / `aw_memory_probe_create()` returns `nullptr` / `AW_UNSUPPORTED` on Windows in `v0.1.0`. Logical budgeting, `ResourceManager`, `TaskScheduler`, calibration, and the shared C ABI DLL are fully supported and verified on Windows MSVC.
* **Static resource catalog:** `ResourceManager` does not provide `unregister_resource` in `v0.1.0`. Register a bounded, long-lived catalog of resources (e.g., models or pipelines) and avoid strongly capturing short-lived UI objects (`Activity`, `ViewController`) inside `load`/`destroy` closures.
* **Strict task priorities:** `TaskScheduler` enforces strict priority ordering (`High > Normal > Low`) without priority aging; continuous `High` submissions can delay `Low` tasks on the same resource.
* **JNI `Long` range:** JVM/Kotlin bindings represent byte counts as non-negative signed `Long` (`0..Long.MAX_VALUE`), while C++, C ABI, and Swift operate on full unsigned `uint64_t` / `UInt64`.

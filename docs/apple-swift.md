# Apple & Swift Guide

[Back to README](../README.md)

## Swift Package Manager Integration

`Package.swift` at the repository root exposes two library products:

* **`AllocWarden`** — idiomatic, `Sendable`-safe Swift API with full parity to the Kotlin/Android layer.
* **`CAllocWarden`** — low-level C11 ABI module (`src/module.modulemap` exposing `alloc_warden/alloc_warden.h`).

**Supported platforms:** iOS 16+, macOS 13+, tvOS 16+, watchOS 9+, visionOS 1+, and Linux (Swift 5.9+ / Swift 6; `CAllocWarden` also defines `ALLOC_WARDEN_HAS_WINDOWS_MEMORY_PROBE` on Windows).

```swift
dependencies: [
    .package(url: "https://github.com/tomasmaciej/alloc-warden.git", from: "0.3.0"),
],
targets: [
    .target(
        name: "MyApp",
        dependencies: [
            .product(name: "AllocWarden", package: "alloc-warden"),
        ]
    ),
]
```

---

## `AppleMemoryProbe`

On Apple platforms, `AllocWarden.createMemoryProbe()` uses `AppleMemoryProbe` (`ResidentMemorySource.machTaskInfo`):

* **Process memory:** `task_info(TASK_VM_INFO)` reports `resident_size`, `resident_size_peak`, and `phys_footprint` (mapped to `proportionalBytes` — Apple's authoritative dirty + compressed Jetsam metric).
* **Device memory:** `sysctlbyname("hw.memsize")` for `totalBytes`; `os_proc_available_memory()` on iOS/tvOS/watchOS/visionOS devices with automatic fallback to `host_statistics64(HOST_VM_INFO64)` on macOS and iOS Simulator.

---

## Swift Concurrency Usage (`async/await`)

```swift
import AllocWarden

let manager = try AllocWarden.createManager(budgetBytes: 512 * 1024 * 1024)
defer { manager.close() }

try manager.register(
    id: "llm-4b",
    estimate: try MemoryEstimate(
        residentBytes: 256 * 1024 * 1024,
        initializationExtraBytes: 64 * 1024 * 1024,
        workingExtraBytes: 32 * 1024 * 1024
    ),
    load: { try MyLlmEngine.load() },
    destroy: { engine in engine.close() }
)

let scheduler = try manager.createScheduler(
    options: try SchedulerOptions(maxConcurrentTasks: 2, maxPendingTasks: 32)
)
defer { scheduler.close() }

let outcome: TaskOutcome<String> = try await scheduler.execute(
    resourceID: "llm-4b",
    as: MyLlmEngine.self,
    priority: .high
) { engine, stopToken in
    let reg = try stopToken.registerCallback { engine.abortInference() }
    defer { reg.close() }
    return try engine.generate()
}

let generatedText = try outcome.get()
```

### Cancellation & Threading Notes

* `TaskScheduler.execute(...)` and `ScheduledTask.value()` suspend via `withCheckedContinuation` driven by native `on_complete` without blocking Swift's cooperative thread pool.
* Cancelling the enclosing Swift `Task` forwards cooperative cancellation to the native worker, waits for the resource lease to be released, and throws `CancellationError` from `execute(...)`.
* Avoid calling `ScheduledTask.awaitBlocking(timeoutMs:)` from the Swift Concurrency cooperative pool; prefer `await task.value()`.
* All byte quantities use native `UInt64`, matching `uint64_t` in the C ABI without signed-integer clamping.

### Edge AI Patterns (`v0.3.0`)

* **Cancellable loading:** Register heavyweight models with `try manager.registerCancellable(id:estimate:load:destroy:)` so `TaskScheduler` / `Task.cancel()` interrupts loading via `StopToken` (direct `acquire()` / `acquireShared()` pass a non-cancellable token).
* **Priority aging:** Configure `try SchedulerOptions(maxConcurrentTasks: 2, maxPendingTasks: 32, agingIntervalMs: 50)` to prevent `low`/`normal` starvation.
* **Multi-resource tasks:** Use `try await scheduler.executePair(firstResourceID:secondResourceID:as:and:)` (or `executeMulti` / `submitMulti`) for atomic, deadlock-free acquisition of paired resources (e.g., base model + LoRA adapter).
* **Shared read-only leases, pinning & eviction weights:** Use `try manager.acquireShared(id:as:)` / `withSharedLease` for concurrent read-only readers, `try manager.setPinned(id:pinned:)` to protect pinned models from LRU eviction and `trimIdle()`, and `try manager.setEvictionWeight(id:weight:)` to control eviction priority.

---

## Memory Pressure & App Lifecycle (`AppleMemoryObserver`)

```swift
import AllocWarden

let probe = try AllocWarden.createMemoryProbe()
defer { probe.close() }

let pressureOptions = try PressureOptions(
    safetyReserveBytes: 256 * 1024 * 1024,
    lowHeadroomBytes: 128 * 1024 * 1024,
    hysteresisBytes: 32 * 1024 * 1024
)
let pressureController = try AllocWarden.createPressureController(options: pressureOptions)
defer { pressureController.close() }

let controller = AppleMemoryTrimController(
    manager: manager,
    probe: probe,
    policy: AppleMemoryPolicy(
        trimIdleOnBackground: true,
        backgroundBudgetBytes: 128 * 1024 * 1024,
        pressureOptions: pressureOptions
    ),
    pressureController: pressureController
)
let observer = AppleMemoryObserver(
    controller: controller,
    onReport: { report in /* log report.totalEvictedCount */ },
    onError: { error in /* log error */ }
)

// Inspect runtime telemetry & last applied hysteresis state:
let mgrStats = try manager.stats()
let schedStats = try scheduler.stats()
let currentPressure = try controller.lastPressure()

// On shutdown (before closing pressureController, manager, and probe):
observer.closeAndDrain()
```

* You can also pass `policy.pressureOptions.hysteresisBytes > 0` to the 3-argument `AppleMemoryTrimController(manager:probe:policy:)` initializer; it lazily creates an internal `MemoryPressureController` released deterministically via ARC `deinit` and exposes `controller.lastPressure()`.
* Stateless `manager.refreshPressure(probe:options:)` rejects `options.hysteresisBytes > 0` with `AllocWardenError.invalidArgument`.
* Dynamic catalog updates are available via `try manager.unregister(id:)` (releasing captured Swift closures outside locks) and `try manager.setEstimate(id:estimate:)`.
* On all Apple platforms, `AppleMemoryObserver` listens to `DispatchSource.makeMemoryPressureSource` for `.warning` and `.critical` events on an internal serial queue.
* On UIKit platforms (`iOS`, `tvOS`, `visionOS`), it also observes `UIApplication.didEnterBackgroundNotification` and `UIApplication.willEnterForegroundNotification` (memory warnings are not double-subscribed).
* On `macOS` and `watchOS`, forward background/foreground transitions manually via `observer.post(.background)` and `observer.postForeground()`.

---

## Testing & ThreadSanitizer

```bash
swift test --parallel
swift test --sanitize=thread
```

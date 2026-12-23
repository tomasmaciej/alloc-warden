# Android & Kotlin Guide

[Back to README](../README.md)

## Modules

* **Native JNI bridge (`bindings/android/CMakeLists.txt`):** compiles `liballoc_warden_android.so` with strict ELF symbol visibility (51 JNI symbols via `alloc_warden_android.version`: `JNI_OnLoad`, `JNI_OnUnload`, and 49 `NativeBridge_*` entry points), `-Wconversion -Wsign-conversion -Wshadow`, and `-Wl,-z,max-page-size=16384` for Android 15+ (API 35) 16 KB page-size alignment.
* **Core Kotlin binding (`bindings/android/kotlin`, package `io.github.tomasmaciej.allocwarden`):** idiomatic wrappers over `NativeBridge`, lock-free atomic `NativeHandle`, cancellable factories (`registerCancellable()`), `SharedResourceLease` (`acquireShared()` / `useSharedLease()`), pinning & eviction weights (`setPinned()` / `setEvictionWeight()`), dynamic `unregister()` / `setEstimate()`, `ResourceManager.stats()` / `TaskScheduler.stats()`, coroutine-native `TaskScheduler` (with priority aging and multi-resource `submitMulti()` / `executeMulti()` / `executePair()`), `MemoryProbe`, stateful `MemoryPressureController`, `calibrateMemory`, and `AndroidMemoryTrimController`.
* **Android lifecycle adapter (`bindings/android/android-integration`):** `AllocWardenComponentCallbacks` implementing `ComponentCallbacks2` and offloading trim work off the Main Thread.

---

## Native NDK Integration

Point your Android Gradle module's `externalNativeBuild` at `bindings/android/CMakeLists.txt`:

```kotlin
android {
    defaultConfig {
        externalNativeBuild {
            cmake {
                abiFilters += listOf("arm64-v8a", "armeabi-v7a")
            }
        }
    }
    externalNativeBuild {
        cmake {
            path = file("path/to/alloc-warden/bindings/android/CMakeLists.txt")
        }
    }
}
```

When nested in an external Android project, `bindings/android/CMakeLists.txt` automatically disables `ALLOC_WARDEN_BUILD_TESTS`, `ALLOC_WARDEN_INSTALL`, and `ALLOC_WARDEN_BUILD_SHARED`.

---

## Kotlin Coroutines Usage

```kotlin
import io.github.tomasmaciej.allocwarden.*

AllocWarden.createManager(budgetBytes = 512L * 1024 * 1024).use { manager ->
    manager.register(
        id = "llm-4b",
        estimate = MemoryEstimate(
            residentBytes = 256L * 1024 * 1024,
            initializationExtraBytes = 64L * 1024 * 1024,
            workingExtraBytes = 32L * 1024 * 1024,
        ),
        load = { MyLlmEngine.load() },
        destroy = { engine -> engine.close() },
    )

    manager.createScheduler(SchedulerOptions(maxConcurrentTasks = 2, maxPendingTasks = 32))
        .use { scheduler ->
            val outcome = scheduler.execute<MyLlmEngine, String>(
                resourceId = "llm-4b",
                priority = TaskPriority.HIGH,
            ) { engine, stopToken ->
                engine.generate(stopCheck = { stopToken.isStopRequested })
            }
            if (outcome is TaskOutcome.Completed) {
                println(outcome.value)
            }
        }
}
```

* Cancelling the enclosing coroutine automatically invokes native `aw_task_cancel` (triggering any `StopToken.registerCallback` listeners) and throws `CancellationException`.
* `ScheduledTask.await()` suspends on a `CompletableDeferred` driven by the native `onComplete` callback without blocking `Dispatchers.IO`.
* **Edge AI patterns (`v0.3.0`):**
  * Use `manager.registerCancellable(id, estimate, load = { stop -> ... }, destroy = { ... })` so `TaskScheduler` / coroutine cancellation interrupts long model loads mid-initialization (direct `acquire()` / `acquireShared()` pass a non-cancellable token).
  * Pass `SchedulerOptions(maxConcurrentTasks = 2, maxPendingTasks = 32, agingIntervalMs = 50L)` to prevent `LOW`/`NORMAL` starvation under continuous `HIGH` traffic.
  * Use `scheduler.executePair<BaseLlm, LoraAdapter, String>("base-llm", "lora-pl") { llm, lora, stop -> ... }` (or `executeMulti` / `submitMulti`) for deadlock-free multi-resource pipelines.
  * Use `manager.acquireShared<Weights>("weights")` / `useSharedLease` for concurrent read-only access, `manager.setPinned("weights", true)` to shield critical weights from LRU/`trimIdle()`, and `manager.setEvictionWeight("weights", 10)` to bias eviction priority.

---

## `ComponentCallbacks2` & Android 14+ (API 34+)

```kotlin
import io.github.tomasmaciej.allocwarden.AllocWarden
import io.github.tomasmaciej.allocwarden.PressureOptions
import io.github.tomasmaciej.allocwarden.android.*

val probe = AllocWarden.createMemoryProbe()
val pressureOptions = PressureOptions(
    safetyReserveBytes = 256L * 1024 * 1024,
    lowHeadroomBytes = 128L * 1024 * 1024,
    hysteresisBytes = 32L * 1024 * 1024,
)
val pressureController = AllocWarden.createPressureController(pressureOptions)
val controller = AndroidMemoryTrimController(
    manager = manager,
    probe = probe,
    policy = TrimMemoryPolicy(
        trimOnUiHidden = true,
        backgroundBudgetBytes = 128L * 1024 * 1024,
        pressureOptions = pressureOptions,
    ),
    pressureController = pressureController,
)
val callbacks = AllocWardenComponentCallbacks(
    controller = controller,
    onReport = { report -> /* log evicted count / pressure */ },
    onError = { err -> /* log error */ },
)
application.registerComponentCallbacks(callbacks)
```

* When passing a `MemoryPressureController` to `AndroidMemoryTrimController`, `probe` must be non-null, `pressureController.options` takes precedence over `policy.pressureOptions`, and the caller owns `pressureController.close()`.
* Stateless `manager.refreshPressure(probe, options)` and `AndroidMemoryTrimController` (when `probe != null` and `pressureController == null`) fail fast with `IllegalArgumentException` if `hysteresisBytes > 0`.
* During teardown, unregister callbacks and call `callbacks.close(awaitTerminationMs = 5_000)` before closing `pressureController`, `probe`, and `manager`.

> **Android 14+ (API 34+) note:** Android 14 deprecated `TRIM_MEMORY_RUNNING_*`, `MODERATE`, `COMPLETE`, and `onLowMemory()`, delivering primarily `TRIM_MEMORY_UI_HIDDEN` and `TRIM_MEMORY_BACKGROUND`. For active foreground memory pressure protection on API 34+, schedule periodic `pressureController.refresh(manager, probe)` calls alongside `AllocWardenComponentCallbacks`.

---

## R8 / ProGuard Rules

* `alloc-warden-kotlin-*.jar` automatically embeds `META-INF/proguard/alloc-warden.pro`, preserving `NativeBridge` native methods and the JNI callback interfaces (`NativeResourceAdapter`, `NativeCancellableResourceAdapter`, `NativeTaskCallback`, `NativeMultiTaskCallback`, `NativeStopCallback`), as well as `META-INF/LICENSE` and `META-INF/NOTICE`.
* An identical copy is provided at `bindings/android/consumer-rules.pro` for Android Library (`com.android.library`) `consumerProguardFiles`.

---

## Running Host JVM Tests & Cross-Compiling NDK

```bash
# 1. Build desktop JNI shared library
cmake -S bindings/android -B build/android-host -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build/android-host

# 2. Run Kotlin + android-integration unit tests and build JARs
gradle -p bindings/android/kotlin clean test jar

# 3. Cross-compile for Android NDK (requires ANDROID_NDK_HOME)
for abi in arm64-v8a armeabi-v7a; do
    cmake -S bindings/android -B "build/android-$abi" -G Ninja \
      -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
      -DANDROID_ABI="$abi" -DANDROID_PLATFORM=android-24 -DCMAKE_BUILD_TYPE=Release
    cmake --build "build/android-$abi"
done
```

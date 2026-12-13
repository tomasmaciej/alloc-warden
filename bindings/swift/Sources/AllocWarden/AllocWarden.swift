import CAllocWarden
import Foundation

/// Best-effort system memory probe backed by Mach `task_info` / `os_proc_available_memory`
/// on Apple platforms and `/proc` on Linux/Android.
///
/// Calls to `sample(detail:)` are thread-safe. Calling `close()` is idempotent and waits for
/// any in-flight samples to finish before releasing the native probe.
public final class MemoryProbe: @unchecked Sendable {
    private let handle: NativeHandle

    internal init(handle: NativeHandle) {
        self.handle = handle
    }

    public var isClosed: Bool {
        handle.isClosed
    }

    public func sample(detail: MemoryDetail = .basic) throws -> MemoryObservation {
        var rawObs = aw_memory_observation()
        let status = try handle.use { probePtr in
            aw_memory_probe_sample(probePtr, detail.rawValue, &rawObs)
        }
        try checkStatus(status, operation: "sampleMemory")
        return try MemoryObservation(cValue: rawObs)
    }

    internal func withNativeHandle<R>(_ body: (OpaquePointer) throws -> R) throws -> R {
        try handle.use(body)
    }

    public func close() {
        handle.close()
    }
}

/// Stateful memory pressure controller supporting hysteresis across `refresh(manager:probe:)`
/// calls.
///
/// Use one controller instance per `ResourceManager` (do not reuse a controller across different
/// manager instances). Calls to `refresh(manager:probe:)` and `lastPressure()` on a live
/// controller are thread-safe. Calling `close()` is idempotent and waits for any in-flight
/// operations to finish before releasing the native controller; deallocation also closes it
/// deterministically.
public final class MemoryPressureController: @unchecked Sendable {
    private let handle: NativeHandle
    public let options: PressureOptions

    internal init(handle: NativeHandle, options: PressureOptions) {
        self.handle = handle
        self.options = options
    }

    public var isClosed: Bool {
        handle.isClosed
    }

    /// Returns the last applied non-`.unknown` pressure level, or `.unknown` before the first
    /// applied valid sample.
    public func lastPressure() throws -> MemoryPressure {
        var rawPressure: aw_memory_pressure = 0
        let status = try handle.use { controllerPtr in
            aw_pressure_controller_last_pressure(controllerPtr, &rawPressure)
        }
        try checkStatus(status, operation: "pressureControllerLastPressure")
        return try MemoryPressure.fromNative(rawPressure)
    }

    /// Polls `probe`, classifies memory pressure with configured hysteresis, updates `manager`
    /// admission headroom, and optionally trims idle resources on `.critical` pressure.
    public func refresh(
        manager: ResourceManager,
        probe: MemoryProbe
    ) throws -> PressureResult {
        var rawResult = aw_pressure_result()
        let status = try handle.use { controllerPtr in
            try manager.withNativeHandle { managerPtr in
                try probe.withNativeHandle { probePtr in
                    aw_pressure_controller_refresh(controllerPtr, managerPtr, probePtr, &rawResult)
                }
            }
        }
        try checkStatus(status, operation: "pressureControllerRefresh")
        return try PressureResult(cValue: rawResult)
    }

    public func close() {
        handle.close()
    }
}

/// Top-level factory and calibration namespace for AllocWarden.
public enum AllocWarden {
    /// Compiled C ABI version (`AW_ABI_VERSION`).
    public static var abiVersion: UInt32 {
        aw_abi_version()
    }

    /// Creates a new logical-memory `ResourceManager` with the given budget in bytes.
    public static func createManager(
        budgetBytes: UInt64,
        policy: EvictionPolicy = .leastRecentlyUsed
    ) throws -> ResourceManager {
        var rawManager: OpaquePointer?
        let status = aw_manager_create(budgetBytes, policy.rawValue, &rawManager)
        try checkStatus(status, operation: "createManager")
        guard let ptr = rawManager else {
            throw AllocWardenError.status(.internalError, operation: "createManager")
        }
        let retention = ResourceManagerRetention()
        let handle = NativeHandle(rawHandle: ptr, name: "ResourceManager") { raw in
            aw_manager_destroy(raw)
            // Keep registered lifecycle boxes alive until after aw_manager_destroy completes.
            withExtendedLifetime(retention) {}
        }
        return ResourceManager(handle: handle, retention: retention)
    }

    /// Creates a platform-native `MemoryProbe`, or throws `.status(.unsupported, ...)` on
    /// platforms without a system memory probe backend.
    public static func createMemoryProbe() throws -> MemoryProbe {
        var rawProbe: OpaquePointer?
        let status = aw_memory_probe_create(&rawProbe)
        try checkStatus(status, operation: "createMemoryProbe")
        guard let ptr = rawProbe else {
            throw AllocWardenError.status(.internalError, operation: "createMemoryProbe")
        }
        let handle = NativeHandle(rawHandle: ptr, name: "MemoryProbe") { raw in
            aw_memory_probe_destroy(raw)
        }
        return MemoryProbe(handle: handle)
    }

    /// Creates a stateful `MemoryPressureController` supporting hysteresis across refreshes.
    public static func createPressureController(
        options: PressureOptions = .default
    ) throws -> MemoryPressureController {
        var cOptions = options.controllerCValue
        var rawController: OpaquePointer?
        let status = aw_pressure_controller_create(&cOptions, &rawController)
        try checkStatus(status, operation: "createPressureController")
        guard let ptr = rawController else {
            throw AllocWardenError.status(.internalError, operation: "createPressureController")
        }
        let handle = NativeHandle(rawHandle: ptr, name: "MemoryPressureController") { raw in
            aw_pressure_controller_destroy(raw)
        }
        return MemoryPressureController(handle: handle, options: options)
    }

    /// Derives observed and safety-padded `MemoryEstimate` values from sampled observations.
    public static func calibrateMemory(
        run: CalibrationRun,
        floor: MemoryEstimate = .zero,
        options: CalibrationOptions = .default
    ) throws -> CalibrationResult {
        let cLoading = run.loading.map(\.cValue)
        let cWorking = run.working.map(\.cValue)
        var cOptions = options.cValue
        var cResult = aw_calibration_result()

        let status: aw_status = cLoading.withUnsafeBufferPointer { loadBuf in
            cWorking.withUnsafeBufferPointer { workBuf in
                var cRun = aw_calibration_run()
                cRun.baseline = run.baseline.cValue
                cRun.loading = loadBuf.isEmpty ? nil : loadBuf.baseAddress
                cRun.loading_count = UInt64(loadBuf.count)
                cRun.resident = run.resident.cValue
                cRun.working = workBuf.isEmpty ? nil : workBuf.baseAddress
                cRun.working_count = UInt64(workBuf.count)
                return aw_calibrate_memory(&cRun, floor.cValue, &cOptions, &cResult)
            }
        }
        try checkStatus(status, operation: "calibrateMemory")
        return try CalibrationResult(cValue: cResult)
    }
}

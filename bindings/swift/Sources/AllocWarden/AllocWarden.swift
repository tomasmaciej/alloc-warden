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

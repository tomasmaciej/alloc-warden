import CAllocWarden
import Foundation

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
        return MemoryObservation(cValue: rawObs)
    }

    internal func withNativeHandle<R>(_ body: (OpaquePointer) throws -> R) throws -> R {
        try handle.use(body)
    }

    public func close() {
        handle.close()
    }
}

public enum AllocWarden {
    public static var abiVersion: UInt32 {
        aw_abi_version()
    }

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
                var cRun = aw_calibration_run(
                    baseline: run.baseline.cValue,
                    loading: loadBuf.baseAddress,
                    loading_count: UInt64(loadBuf.count),
                    resident: run.resident.cValue,
                    working: workBuf.baseAddress,
                    working_count: UInt64(workBuf.count)
                )
                return aw_calibrate_memory(&cRun, floor.cValue, &cOptions, &cResult)
            }
        }
        try checkStatus(status, operation: "calibrateMemory")
        return try CalibrationResult(cValue: cResult)
    }
}

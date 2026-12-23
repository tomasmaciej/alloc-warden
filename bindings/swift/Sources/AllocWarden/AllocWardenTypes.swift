import CAllocWarden
import Foundation

/// Status codes mirroring `aw_status` in `alloc_warden.h` (C ABI v1).
public enum AllocWardenStatus: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case ok = 0
    case invalidArgument = 1
    case unknownResource = 2
    case busy = 3
    case budgetExceeded = 4
    case loadFailed = 5
    case memoryPressure = 6
    case alreadyRegistered = 7
    case outOfMemory = 8
    case internalError = 9
    case timeout = 10
    case unsupported = 11
    case estimateRejected = 12
    case cancelled = 13

    public static func fromCode(_ code: Int32) -> AllocWardenStatus {
        AllocWardenStatus(rawValue: code) ?? .internalError
    }
}

/// Errors thrown by AllocWarden operations.
public enum AllocWardenError: Error, LocalizedError, Sendable, Equatable, CustomStringConvertible {
    /// A native C ABI call returned a non-`ok` status code.
    case status(AllocWardenStatus, operation: String)
    /// An operation was attempted on a handle that has already been closed.
    case handleClosed(String)
    /// A `StopToken` was accessed outside the dynamic extent of its task or cancellable load callback.
    case stopTokenInvalidated
    /// Caller supplied an invalid argument.
    case invalidArgument(String)
    /// A registered resource was acquired or executed with an incompatible Swift type.
    case typeMismatch(expected: String, actual: String)

    /// Creates a `.status` error while rejecting `.ok`.
    public static func nativeStatus(
        _ status: AllocWardenStatus,
        operation: String
    ) throws -> AllocWardenError {
        guard status != .ok else {
            throw AllocWardenError.invalidArgument(
                "AllocWardenError.status requires a non-OK status"
            )
        }
        return .status(status, operation: operation)
    }

    public var status: AllocWardenStatus? {
        if case let .status(code, _) = self {
            return code
        }
        return nil
    }

    public var description: String {
        switch self {
        case let .status(status, operation):
            return "\(operation) failed with \(status) (\(status.rawValue))"
        case let .handleClosed(name):
            return "\(name) has been closed"
        case .stopTokenInvalidated:
            return "StopToken is only valid during task or cancellable load callback execution"
        case let .invalidArgument(message):
            return "Invalid argument: \(message)"
        case let .typeMismatch(expected, actual):
            return "Resource type mismatch: expected \(expected), got \(actual)"
        }
    }

    public var errorDescription: String? {
        description
    }
}

internal func checkStatus(_ rawCode: aw_status, operation: String) throws {
    if rawCode == Int32(AW_OK) {
        return
    }
    let mapped = AllocWardenStatus.fromCode(rawCode)
    let safeStatus = mapped == .ok ? .internalError : mapped
    throw AllocWardenError.status(safeStatus, operation: operation)
}

internal func validateResourceID(_ id: String) throws {
    if id.isEmpty {
        throw AllocWardenError.invalidArgument("Resource ID must not be empty")
    }
    if id.utf8.contains(0) {
        throw AllocWardenError.invalidArgument("Resource ID must not contain embedded NUL bytes")
    }
}

internal func decodeOptionalBytes(
    _ value: aw_optional_bytes,
    operation: String
) throws -> UInt64? {
    guard value.present <= 1 else {
        throw AllocWardenError.status(.internalError, operation: operation)
    }
    return value.present == 1 ? value.value : nil
}

internal func optionalBytesToC(_ value: UInt64?) -> aw_optional_bytes {
    var raw = aw_optional_bytes()
    if let value {
        raw.value = value
        raw.present = 1
    } else {
        raw.value = 0
        raw.present = 0
    }
    raw.reserved = 0
    return raw
}

/// Eviction strategy used by `ResourceManager` when logical memory budget is tight.
public enum EvictionPolicy: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case manual = 0
    case leastRecentlyUsed = 1
}

/// Lifecycle state of a registered resource.
public enum ResourceState: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case unloaded = 0
    case ready = 1
    case inUse = 2
    case loading = 3
    case unloading = 4

    internal static func fromNative(_ value: Int32) throws -> ResourceState {
        guard let state = ResourceState(rawValue: value) else {
            throw AllocWardenError.status(.internalError, operation: "decodeResourceState")
        }
        return state
    }
}

/// Sampling granularity requested from `MemoryProbe`.
public enum MemoryDetail: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case basic = 0
    case detailed = 1

    internal static func fromNative(_ value: Int32) throws -> MemoryDetail {
        guard let detail = MemoryDetail(rawValue: value) else {
            throw AllocWardenError.status(.internalError, operation: "decodeMemoryDetail")
        }
        return detail
    }
}

/// Operating-system source backing a process resident memory reading.
public enum ResidentMemorySource: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case unavailable = 0
    case processStatus = 1
    case smapsRollup = 2
    case machTaskInfo = 3
    case windowsProcessMemory = 4

    internal static func fromNative(_ value: Int32) throws -> ResidentMemorySource {
        guard let source = ResidentMemorySource(rawValue: value) else {
            throw AllocWardenError.status(.internalError, operation: "decodeResidentMemorySource")
        }
        return source
    }
}

/// Coarse memory pressure classification computed from a `MemoryProbe` sample.
public enum MemoryPressure: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case unknown = 0
    case normal = 1
    case low = 2
    case critical = 3

    internal static func fromNative(_ value: Int32) throws -> MemoryPressure {
        guard let pressure = MemoryPressure(rawValue: value) else {
            throw AllocWardenError.status(.internalError, operation: "decodeMemoryPressure")
        }
        return pressure
    }
}

/// Task dispatch priority (`high > normal > low`, FIFO within each level; optional priority aging via `SchedulerOptions.agingIntervalMs`).
public enum TaskPriority: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case low = 0
    case normal = 1
    case high = 2
}

/// Terminal execution state of a scheduled task.
public enum TaskStatus: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case completed = 0
    case cancelled = 1
    case resourceUnavailable = 2
    case failed = 3
    case queueFull = 4
    case stopped = 5

    internal static func fromNative(_ value: Int32) throws -> TaskStatus {
        guard let status = TaskStatus(rawValue: value) else {
            throw AllocWardenError.status(.internalError, operation: "decodeTaskStatus")
        }
        return status
    }
}

/// Metric series used by `AllocWarden.calibrateMemory`.
public enum CalibrationMetric: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case pss = 0
    case rss = 1
}

/// Outcome code returned inside `CalibrationResult`.
public enum CalibrationError: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case ok = 0
    case missingSamples = 1
    case missingMetric = 2
    case inconsistentSource = 3
    case invalidChronology = 4
    case overflow = 5
    case invalidMetric = 6

    internal static func fromNative(_ value: Int32) throws -> CalibrationError {
        guard let error = CalibrationError(rawValue: value) else {
            throw AllocWardenError.status(.internalError, operation: "decodeCalibrationError")
        }
        return error
    }
}

/// Logical memory footprint estimate (in bytes) for a resource.
public struct MemoryEstimate: Sendable, Equatable, Hashable {
    public let residentBytes: UInt64
    public let initializationExtraBytes: UInt64
    public let workingExtraBytes: UInt64

    public static let zero = MemoryEstimate(
        uncheckedResident: 0,
        initializationExtra: 0,
        workingExtra: 0
    )

    public init(
        residentBytes: UInt64,
        initializationExtraBytes: UInt64 = 0,
        workingExtraBytes: UInt64 = 0
    ) throws {
        let maxExtra = max(initializationExtraBytes, workingExtraBytes)
        if maxExtra > UInt64.max - residentBytes {
            throw AllocWardenError.invalidArgument(
                "MemoryEstimate sum (resident + max(init, working)) overflows UInt64"
            )
        }
        self.residentBytes = residentBytes
        self.initializationExtraBytes = initializationExtraBytes
        self.workingExtraBytes = workingExtraBytes
    }

    internal init(
        uncheckedResident: UInt64,
        initializationExtra: UInt64,
        workingExtra: UInt64
    ) {
        self.residentBytes = uncheckedResident
        self.initializationExtraBytes = initializationExtra
        self.workingExtraBytes = workingExtra
    }

    internal init(cValue: aw_memory_estimate) throws {
        let maxExtra = max(cValue.initialization_extra, cValue.working_extra)
        if maxExtra > UInt64.max - cValue.resident {
            throw AllocWardenError.status(.internalError, operation: "decodeMemoryEstimate")
        }
        self.residentBytes = cValue.resident
        self.initializationExtraBytes = cValue.initialization_extra
        self.workingExtraBytes = cValue.working_extra
    }

    internal var cValue: aw_memory_estimate {
        var raw = aw_memory_estimate()
        raw.resident = residentBytes
        raw.initialization_extra = initializationExtraBytes
        raw.working_extra = workingExtraBytes
        return raw
    }
}

/// Point-in-time logical memory accounting snapshot of a `ResourceManager`.
public struct MemorySnapshot: Sendable, Equatable, Hashable {
    public let budgetBytes: UInt64
    public let reservedBytes: UInt64
    public let availableBytes: UInt64

    public init(budgetBytes: UInt64, reservedBytes: UInt64, availableBytes: UInt64) {
        self.budgetBytes = budgetBytes
        self.reservedBytes = reservedBytes
        self.availableBytes = availableBytes
    }

    internal init(cValue: aw_memory_snapshot) {
        self.budgetBytes = cValue.budget
        self.reservedBytes = cValue.reserved
        self.availableBytes = cValue.available
    }
}

/// Admission headroom and optimistic-concurrency revision of a `ResourceManager`.
public struct AdmissionSnapshot: Sendable, Equatable, Hashable {
    public let remainingBytes: UInt64?
    public let revision: UInt64

    public init(remainingBytes: UInt64?, revision: UInt64) {
        self.remainingBytes = remainingBytes
        self.revision = revision
    }

    internal init(cValue: aw_admission_snapshot) throws {
        self.remainingBytes = try decodeOptionalBytes(
            cValue.remaining,
            operation: "decodeAdmissionSnapshot"
        )
        self.revision = cValue.revision
    }
}

/// Best-effort process and device memory measurement from `MemoryProbe`.
public struct MemoryObservation: Sendable, Equatable, Hashable {
    public let sampledAtNs: Int64
    public let residentBytes: UInt64?
    public let proportionalBytes: UInt64?
    public let peakResidentBytes: UInt64?
    public let swapBytes: UInt64?
    public let totalBytes: UInt64?
    public let availableBytes: UInt64?
    public let residentSource: ResidentMemorySource
    public let detail: MemoryDetail

    public init(
        sampledAtNs: Int64,
        residentBytes: UInt64? = nil,
        proportionalBytes: UInt64? = nil,
        peakResidentBytes: UInt64? = nil,
        swapBytes: UInt64? = nil,
        totalBytes: UInt64? = nil,
        availableBytes: UInt64? = nil,
        residentSource: ResidentMemorySource = .unavailable,
        detail: MemoryDetail = .basic
    ) {
        self.sampledAtNs = sampledAtNs
        self.residentBytes = residentBytes
        self.proportionalBytes = proportionalBytes
        self.peakResidentBytes = peakResidentBytes
        self.swapBytes = swapBytes
        self.totalBytes = totalBytes
        self.availableBytes = availableBytes
        self.residentSource = residentSource
        self.detail = detail
    }

    internal init(cValue: aw_memory_observation) throws {
        self.sampledAtNs = cValue.sampled_at_ns
        self.residentBytes = try decodeOptionalBytes(cValue.resident, operation: "decodeObservation")
        self.proportionalBytes = try decodeOptionalBytes(
            cValue.proportional,
            operation: "decodeObservation"
        )
        self.peakResidentBytes = try decodeOptionalBytes(
            cValue.peak_resident,
            operation: "decodeObservation"
        )
        self.swapBytes = try decodeOptionalBytes(cValue.swap, operation: "decodeObservation")
        self.totalBytes = try decodeOptionalBytes(cValue.total, operation: "decodeObservation")
        self.availableBytes = try decodeOptionalBytes(
            cValue.available,
            operation: "decodeObservation"
        )
        self.residentSource = try ResidentMemorySource.fromNative(cValue.resident_source)
        self.detail = try MemoryDetail.fromNative(cValue.detail)
    }

    internal var cValue: aw_memory_observation {
        var raw = aw_memory_observation()
        raw.resident = optionalBytesToC(residentBytes)
        raw.proportional = optionalBytesToC(proportionalBytes)
        raw.peak_resident = optionalBytesToC(peakResidentBytes)
        raw.swap = optionalBytesToC(swapBytes)
        raw.total = optionalBytesToC(totalBytes)
        raw.available = optionalBytesToC(availableBytes)
        raw.resident_source = residentSource.rawValue
        raw.detail = detail.rawValue
        raw.sampled_at_ns = sampledAtNs
        return raw
    }
}

/// Configuration for `ResourceManager.refreshPressure(probe:options:)` and
/// `AllocWarden.createPressureController(options:)`.
public struct PressureOptions: Sendable, Equatable, Hashable {
    public let safetyReserveBytes: UInt64
    public let lowHeadroomBytes: UInt64
    public let maxSampleAgeMs: UInt32
    public let trimOnCritical: Bool
    public let hysteresisBytes: UInt64

    public static let `default` = PressureOptions(
        uncheckedSafetyReserveBytes: 256 * 1024 * 1024,
        lowHeadroomBytes: 128 * 1024 * 1024,
        maxSampleAgeMs: 5_000,
        trimOnCritical: true,
        hysteresisBytes: 0
    )

    public init(
        safetyReserveBytes: UInt64 = 256 * 1024 * 1024,
        lowHeadroomBytes: UInt64 = 128 * 1024 * 1024,
        maxSampleAgeMs: UInt32 = 5_000,
        trimOnCritical: Bool = true,
        hysteresisBytes: UInt64 = 0
    ) throws {
        guard maxSampleAgeMs > 0 else {
            throw AllocWardenError.invalidArgument("maxSampleAgeMs must be positive")
        }
        self.safetyReserveBytes = safetyReserveBytes
        self.lowHeadroomBytes = lowHeadroomBytes
        self.maxSampleAgeMs = maxSampleAgeMs
        self.trimOnCritical = trimOnCritical
        self.hysteresisBytes = hysteresisBytes
    }

    internal init(
        uncheckedSafetyReserveBytes: UInt64,
        lowHeadroomBytes: UInt64,
        maxSampleAgeMs: UInt32,
        trimOnCritical: Bool,
        hysteresisBytes: UInt64 = 0
    ) {
        self.safetyReserveBytes = uncheckedSafetyReserveBytes
        self.lowHeadroomBytes = lowHeadroomBytes
        self.maxSampleAgeMs = maxSampleAgeMs
        self.trimOnCritical = trimOnCritical
        self.hysteresisBytes = hysteresisBytes
    }

    internal var cValue: aw_pressure_options {
        var raw = aw_pressure_options()
        raw.safety_reserve = safetyReserveBytes
        raw.low_headroom = lowHeadroomBytes
        raw.max_sample_age_ms = maxSampleAgeMs
        raw.trim_on_critical = trimOnCritical ? 1 : 0
        return raw
    }

    internal var controllerCValue: aw_pressure_controller_options {
        var raw = aw_pressure_controller_options()
        raw.safety_reserve = safetyReserveBytes
        raw.low_headroom = lowHeadroomBytes
        raw.hysteresis = hysteresisBytes
        raw.max_sample_age_ms = maxSampleAgeMs
        raw.trim_on_critical = trimOnCritical ? 1 : 0
        return raw
    }
}

/// Result of refreshing physical memory pressure against a `ResourceManager`.
public struct PressureResult: Sendable, Equatable, Hashable {
    public let pressure: MemoryPressure
    public let observedHeadroomBytes: UInt64
    public let applied: Bool
    public let admission: AdmissionSnapshot?
    public let evictedCount: UInt64
    public let observation: MemoryObservation

    public init(
        pressure: MemoryPressure,
        observedHeadroomBytes: UInt64,
        applied: Bool,
        admission: AdmissionSnapshot?,
        evictedCount: UInt64,
        observation: MemoryObservation
    ) {
        self.pressure = pressure
        self.observedHeadroomBytes = observedHeadroomBytes
        self.applied = applied
        self.admission = admission
        self.evictedCount = evictedCount
        self.observation = observation
    }

    internal init(cValue: aw_pressure_result) throws {
        guard cValue.applied <= 1 else {
            throw AllocWardenError.status(.internalError, operation: "decodePressureResult")
        }
        self.observation = try MemoryObservation(cValue: cValue.observation)
        self.pressure = try MemoryPressure.fromNative(cValue.pressure)
        self.applied = cValue.applied == 1
        self.observedHeadroomBytes = cValue.observed_headroom
        self.admission = cValue.applied == 1
            ? try AdmissionSnapshot(cValue: cValue.admission)
            : nil
        self.evictedCount = cValue.evicted
    }
}

/// Worker concurrency, bounded pending queue, and optional priority aging configuration
/// for `TaskScheduler`.
public struct SchedulerOptions: Sendable, Equatable, Hashable {
    public let maxConcurrentTasks: UInt32
    public let maxPendingTasks: UInt32
    public let agingIntervalMs: UInt64

    public static let `default` = SchedulerOptions(
        uncheckedMaxConcurrent: 1,
        maxPending: 64,
        agingIntervalMs: 0
    )

    public init(
        maxConcurrentTasks: UInt32 = 1,
        maxPendingTasks: UInt32 = 64,
        agingIntervalMs: UInt64 = 0
    ) throws {
        guard maxConcurrentTasks > 0, maxPendingTasks > 0 else {
            throw AllocWardenError.invalidArgument(
                "maxConcurrentTasks and maxPendingTasks must be positive"
            )
        }
        guard agingIntervalMs <= UInt64(Int64.max) else {
            throw AllocWardenError.invalidArgument(
                "agingIntervalMs exceeds maximum representable duration"
            )
        }
        self.maxConcurrentTasks = maxConcurrentTasks
        self.maxPendingTasks = maxPendingTasks
        self.agingIntervalMs = agingIntervalMs
    }

    internal init(
        uncheckedMaxConcurrent: UInt32,
        maxPending: UInt32,
        agingIntervalMs: UInt64 = 0
    ) {
        self.maxConcurrentTasks = uncheckedMaxConcurrent
        self.maxPendingTasks = maxPending
        self.agingIntervalMs = agingIntervalMs
    }

    internal var cValue: aw_scheduler_options {
        var raw = aw_scheduler_options()
        raw.max_concurrent_tasks = maxConcurrentTasks
        raw.max_pending_tasks = maxPendingTasks
        return raw
    }

    internal var cExValue: aw_scheduler_options_ex {
        var raw = aw_scheduler_options_ex()
        raw.max_concurrent_tasks = maxConcurrentTasks
        raw.max_pending_tasks = maxPendingTasks
        raw.aging_interval_ms = agingIntervalMs
        return raw
    }
}

/// Lifetime resource manager counters captured consistently under the manager lock.
public struct ResourceManagerStats: Sendable, Equatable, Hashable {
    public let acquireHits: UInt64
    public let acquireMisses: UInt64
    public let loadsSucceeded: UInt64
    public let loadsFailed: UInt64
    public let evictionsLRU: UInt64
    public let evictionsManual: UInt64
    public let evictionsTrim: UInt64
    public let rejectionsBusy: UInt64
    public let rejectionsBudget: UInt64
    public let rejectionsPressure: UInt64
    public let rejectionsUnknown: UInt64

    public init(
        acquireHits: UInt64,
        acquireMisses: UInt64,
        loadsSucceeded: UInt64,
        loadsFailed: UInt64,
        evictionsLRU: UInt64,
        evictionsManual: UInt64,
        evictionsTrim: UInt64,
        rejectionsBusy: UInt64,
        rejectionsBudget: UInt64,
        rejectionsPressure: UInt64,
        rejectionsUnknown: UInt64
    ) {
        self.acquireHits = acquireHits
        self.acquireMisses = acquireMisses
        self.loadsSucceeded = loadsSucceeded
        self.loadsFailed = loadsFailed
        self.evictionsLRU = evictionsLRU
        self.evictionsManual = evictionsManual
        self.evictionsTrim = evictionsTrim
        self.rejectionsBusy = rejectionsBusy
        self.rejectionsBudget = rejectionsBudget
        self.rejectionsPressure = rejectionsPressure
        self.rejectionsUnknown = rejectionsUnknown
    }

    internal init(cValue: aw_manager_stats) {
        self.acquireHits = cValue.acquire_hits
        self.acquireMisses = cValue.acquire_misses
        self.loadsSucceeded = cValue.loads_succeeded
        self.loadsFailed = cValue.loads_failed
        self.evictionsLRU = cValue.evictions_lru
        self.evictionsManual = cValue.evictions_manual
        self.evictionsTrim = cValue.evictions_trim
        self.rejectionsBusy = cValue.rejections_busy
        self.rejectionsBudget = cValue.rejections_budget
        self.rejectionsPressure = cValue.rejections_pressure
        self.rejectionsUnknown = cValue.rejections_unknown
    }
}

/// Lifetime scheduler counters and live queue gauges captured atomically.
public struct TaskSchedulerStats: Sendable, Equatable, Hashable {
    public let submitted: UInt64
    public let dispatched: UInt64
    public let completed: UInt64
    public let cancelled: UInt64
    public let failed: UInt64
    public let resourceUnavailable: UInt64
    public let queueFull: UInt64
    public let stopped: UInt64
    public let pendingCurrent: UInt64
    public let runningCurrent: UInt64
    public let pendingPeak: UInt64
    public let totalQueueWaitNs: UInt64
    public let maxQueueWaitNs: UInt64

    public init(
        submitted: UInt64,
        dispatched: UInt64,
        completed: UInt64,
        cancelled: UInt64,
        failed: UInt64,
        resourceUnavailable: UInt64,
        queueFull: UInt64,
        stopped: UInt64,
        pendingCurrent: UInt64,
        runningCurrent: UInt64,
        pendingPeak: UInt64,
        totalQueueWaitNs: UInt64,
        maxQueueWaitNs: UInt64
    ) {
        self.submitted = submitted
        self.dispatched = dispatched
        self.completed = completed
        self.cancelled = cancelled
        self.failed = failed
        self.resourceUnavailable = resourceUnavailable
        self.queueFull = queueFull
        self.stopped = stopped
        self.pendingCurrent = pendingCurrent
        self.runningCurrent = runningCurrent
        self.pendingPeak = pendingPeak
        self.totalQueueWaitNs = totalQueueWaitNs
        self.maxQueueWaitNs = maxQueueWaitNs
    }

    internal init(cValue: aw_scheduler_stats) {
        self.submitted = cValue.submitted
        self.dispatched = cValue.dispatched
        self.completed = cValue.completed
        self.cancelled = cValue.cancelled
        self.failed = cValue.failed
        self.resourceUnavailable = cValue.resource_unavailable
        self.queueFull = cValue.queue_full
        self.stopped = cValue.stopped
        self.pendingCurrent = cValue.pending_current
        self.runningCurrent = cValue.running_current
        self.pendingPeak = cValue.pending_peak
        self.totalQueueWaitNs = cValue.total_queue_wait_ns
        self.maxQueueWaitNs = cValue.max_queue_wait_ns
    }
}

/// Options controlling `AllocWarden.calibrateMemory`.
public struct CalibrationOptions: Sendable, Equatable, Hashable {
    public let metric: CalibrationMetric
    public let safetyMarginPercent: UInt32

    public static let `default` = CalibrationOptions(metric: .pss, safetyMarginPercent: 20)

    public init(metric: CalibrationMetric = .pss, safetyMarginPercent: UInt32 = 20) {
        self.metric = metric
        self.safetyMarginPercent = safetyMarginPercent
    }

    internal var cValue: aw_calibration_options {
        var raw = aw_calibration_options()
        raw.metric = metric.rawValue
        raw.safety_margin_percent = safetyMarginPercent
        return raw
    }
}

/// Ordered sequence of memory observations collected across a resource lifecycle run.
public struct CalibrationRun: Sendable, Equatable, Hashable {
    public let baseline: MemoryObservation
    public let loading: [MemoryObservation]
    public let resident: MemoryObservation
    public let working: [MemoryObservation]

    public init(
        baseline: MemoryObservation,
        loading: [MemoryObservation],
        resident: MemoryObservation,
        working: [MemoryObservation]
    ) {
        self.baseline = baseline
        self.loading = loading
        self.resident = resident
        self.working = working
    }
}

/// Observed and safety-padded memory estimates produced by `AllocWarden.calibrateMemory`.
public struct CalibrationResult: Sendable, Equatable, Hashable {
    public let error: CalibrationError
    public let observed: MemoryEstimate?
    public let recommended: MemoryEstimate?

    public init(
        error: CalibrationError,
        observed: MemoryEstimate?,
        recommended: MemoryEstimate?
    ) {
        self.error = error
        self.observed = observed
        self.recommended = recommended
    }

    internal init(cValue: aw_calibration_result) throws {
        guard cValue.has_observed <= 1, cValue.has_recommended <= 1 else {
            throw AllocWardenError.status(.internalError, operation: "decodeCalibrationResult")
        }
        self.error = try CalibrationError.fromNative(cValue.error)
        self.observed = cValue.has_observed == 1
            ? try MemoryEstimate(cValue: cValue.observed)
            : nil
        self.recommended = cValue.has_recommended == 1
            ? try MemoryEstimate(cValue: cValue.recommended)
            : nil
    }
}

/// Terminal outcome of a task submitted to `TaskScheduler`.
public enum TaskOutcome<R: Sendable>: Sendable {
    case completed(R)
    case cancelled
    case resourceUnavailable(AllocWardenStatus)
    case failed(status: AllocWardenStatus, cause: (any Error)?)
    case queueFull
    case stopped

    /// Returns the completed value if `.completed`, or `nil` otherwise.
    public var value: R? {
        if case let .completed(result) = self {
            return result
        }
        return nil
    }

    /// Unwraps `.completed(value)` or throws a corresponding error.
    public func get() throws -> R {
        switch self {
        case let .completed(result):
            return result
        case .cancelled:
            throw CancellationError()
        case let .resourceUnavailable(status):
            throw AllocWardenError.status(
                status == .ok ? .internalError : status,
                operation: "taskResourceAcquire"
            )
        case let .failed(status, cause):
            if let cause {
                throw cause
            }
            throw AllocWardenError.status(
                status == .ok ? .internalError : status,
                operation: "taskExecution"
            )
        case .queueFull:
            throw AllocWardenError.status(.busy, operation: "taskQueueFull")
        case .stopped:
            throw AllocWardenError.handleClosed("TaskScheduler")
        }
    }
}

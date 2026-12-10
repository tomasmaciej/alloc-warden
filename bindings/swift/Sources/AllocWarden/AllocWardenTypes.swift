import CAllocWarden
import Foundation

public enum AllocWardenStatus: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case ok = 0
    case invalidArgument = 1
    case alreadyRegistered = 2
    case notFound = 3
    case busy = 4
    case budgetExceeded = 5
    case loadFailed = 6
    case outOfMemory = 7
    case internalError = 8
    case timeout = 9
    case unsupported = 10
    case memoryPressure = 11
    case estimateRejected = 12

    public static func fromCode(_ code: Int32) -> AllocWardenStatus {
        AllocWardenStatus(rawValue: code) ?? .internalError
    }
}

public enum AllocWardenError: Error, Sendable, Equatable, CustomStringConvertible {
    case status(AllocWardenStatus, operation: String)
    case handleClosed(String)
    case invalidArgument(String)
    case typeMismatch(expected: String, actual: String)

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
        case let .invalidArgument(message):
            return "Invalid argument: \(message)"
        case let .typeMismatch(expected, actual):
            return "Resource type mismatch: expected \(expected), got \(actual)"
        }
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

public enum EvictionPolicy: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case manual = 0
    case leastRecentlyUsed = 1
}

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

public enum MemoryDetail: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case basic = 0
    case detailed = 1

    internal static func fromNative(_ value: Int32) -> MemoryDetail {
        MemoryDetail(rawValue: value) ?? .basic
    }
}

public enum ResidentMemorySource: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case unavailable = 0
    case processStatus = 1
    case smapsRollup = 2
    case machTaskInfo = 3

    internal static func fromNative(_ value: Int32) -> ResidentMemorySource {
        ResidentMemorySource(rawValue: value) ?? .unavailable
    }
}

public enum MemoryPressure: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case unknown = 0
    case normal = 1
    case low = 2
    case critical = 3

    internal static func fromNative(_ value: Int32) -> MemoryPressure {
        MemoryPressure(rawValue: value) ?? .unknown
    }
}

public enum TaskPriority: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case low = 0
    case normal = 1
    case high = 2
}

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

public enum CalibrationMetric: Int32, CaseIterable, Sendable, Equatable, Hashable {
    case pss = 0
    case rss = 1
}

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
        try self.init(
            residentBytes: cValue.resident,
            initializationExtraBytes: cValue.initialization_extra,
            workingExtraBytes: cValue.working_extra
        )
    }

    internal var cValue: aw_memory_estimate {
        aw_memory_estimate(
            resident: residentBytes,
            initialization_extra: initializationExtraBytes,
            working_extra: workingExtraBytes
        )
    }
}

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

public struct AdmissionSnapshot: Sendable, Equatable, Hashable {
    public let remainingBytes: UInt64?
    public let revision: UInt64

    public init(remainingBytes: UInt64?, revision: UInt64) {
        self.remainingBytes = remainingBytes
        self.revision = revision
    }

    internal init(cValue: aw_admission_snapshot) {
        self.remainingBytes = cValue.remaining.present != 0 ? cValue.remaining.value : nil
        self.revision = cValue.revision
    }
}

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

    internal init(cValue: aw_memory_observation) {
        self.sampledAtNs = cValue.sampled_at_ns
        self.residentBytes = cValue.resident.present != 0 ? cValue.resident.value : nil
        self.proportionalBytes = cValue.proportional.present != 0 ? cValue.proportional.value : nil
        self.peakResidentBytes = cValue.peak_resident.present != 0 ? cValue.peak_resident.value : nil
        self.swapBytes = cValue.swap.present != 0 ? cValue.swap.value : nil
        self.totalBytes = cValue.total.present != 0 ? cValue.total.value : nil
        self.availableBytes = cValue.available.present != 0 ? cValue.available.value : nil
        self.residentSource = ResidentMemorySource.fromNative(cValue.resident_source)
        self.detail = MemoryDetail.fromNative(cValue.detail)
    }

    internal var cValue: aw_memory_observation {
        aw_memory_observation(
            resident: optionalBytesToC(residentBytes),
            proportional: optionalBytesToC(proportionalBytes),
            peak_resident: optionalBytesToC(peakResidentBytes),
            swap: optionalBytesToC(swapBytes),
            total: optionalBytesToC(totalBytes),
            available: optionalBytesToC(availableBytes),
            resident_source: residentSource.rawValue,
            detail: detail.rawValue,
            sampled_at_ns: sampledAtNs
        )
    }
}

internal func optionalBytesToC(_ value: UInt64?) -> aw_optional_bytes {
    if let value {
        return aw_optional_bytes(value: value, present: 1, reserved: 0)
    }
    return aw_optional_bytes(value: 0, present: 0, reserved: 0)
}

public struct PressureOptions: Sendable, Equatable, Hashable {
    public let safetyReserveBytes: UInt64
    public let lowHeadroomBytes: UInt64
    public let maxSampleAgeMs: UInt32
    public let trimOnCritical: Bool

    public static let `default` = PressureOptions(
        uncheckedSafetyReserveBytes: 256 * 1024 * 1024,
        lowHeadroomBytes: 128 * 1024 * 1024,
        maxSampleAgeMs: 5_000,
        trimOnCritical: true
    )

    public init(
        safetyReserveBytes: UInt64 = 256 * 1024 * 1024,
        lowHeadroomBytes: UInt64 = 128 * 1024 * 1024,
        maxSampleAgeMs: UInt32 = 5_000,
        trimOnCritical: Bool = true
    ) throws {
        guard maxSampleAgeMs > 0 else {
            throw AllocWardenError.invalidArgument("maxSampleAgeMs must be positive")
        }
        self.safetyReserveBytes = safetyReserveBytes
        self.lowHeadroomBytes = lowHeadroomBytes
        self.maxSampleAgeMs = maxSampleAgeMs
        self.trimOnCritical = trimOnCritical
    }

    internal init(
        uncheckedSafetyReserveBytes: UInt64,
        lowHeadroomBytes: UInt64,
        maxSampleAgeMs: UInt32,
        trimOnCritical: Bool
    ) {
        self.safetyReserveBytes = uncheckedSafetyReserveBytes
        self.lowHeadroomBytes = lowHeadroomBytes
        self.maxSampleAgeMs = maxSampleAgeMs
        self.trimOnCritical = trimOnCritical
    }

    internal var cValue: aw_pressure_options {
        aw_pressure_options(
            safety_reserve: safetyReserveBytes,
            low_headroom: lowHeadroomBytes,
            max_sample_age_ms: maxSampleAgeMs,
            trim_on_critical: trimOnCritical ? 1 : 0
        )
    }
}

public struct PressureResult: Sendable, Equatable, Hashable {
    public let pressure: MemoryPressure
    public let observedHeadroomBytes: UInt64
    public let applied: Bool
    public let admission: AdmissionSnapshot?
    public let evictedCount: UInt64
    public let observation: MemoryObservation

    internal init(cValue: aw_pressure_result) {
        self.observation = MemoryObservation(cValue: cValue.observation)
        self.pressure = MemoryPressure.fromNative(cValue.pressure)
        self.applied = cValue.applied != 0
        self.observedHeadroomBytes = cValue.observed_headroom
        self.admission = cValue.applied != 0 ? AdmissionSnapshot(cValue: cValue.admission) : nil
        self.evictedCount = cValue.evicted
    }
}

public struct SchedulerOptions: Sendable, Equatable, Hashable {
    public let maxConcurrentTasks: UInt32
    public let maxPendingTasks: UInt32

    public static let `default` = SchedulerOptions(uncheckedMaxConcurrent: 1, maxPending: 64)

    public init(maxConcurrentTasks: UInt32 = 1, maxPendingTasks: UInt32 = 64) throws {
        guard maxConcurrentTasks > 0, maxPendingTasks > 0 else {
            throw AllocWardenError.invalidArgument(
                "maxConcurrentTasks and maxPendingTasks must be positive"
            )
        }
        self.maxConcurrentTasks = maxConcurrentTasks
        self.maxPendingTasks = maxPendingTasks
    }

    internal init(uncheckedMaxConcurrent: UInt32, maxPending: UInt32) {
        self.maxConcurrentTasks = uncheckedMaxConcurrent
        self.maxPendingTasks = maxPending
    }

    internal var cValue: aw_scheduler_options {
        aw_scheduler_options(
            max_concurrent_tasks: maxConcurrentTasks,
            max_pending_tasks: maxPendingTasks
        )
    }
}

public struct CalibrationOptions: Sendable, Equatable, Hashable {
    public let metric: CalibrationMetric
    public let safetyMarginPercent: UInt32

    public static let `default` = CalibrationOptions(metric: .pss, safetyMarginPercent: 20)

    public init(metric: CalibrationMetric = .pss, safetyMarginPercent: UInt32 = 20) {
        self.metric = metric
        self.safetyMarginPercent = safetyMarginPercent
    }

    internal var cValue: aw_calibration_options {
        aw_calibration_options(
            metric: metric.rawValue,
            safety_margin_percent: safetyMarginPercent
        )
    }
}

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

public struct CalibrationResult: Sendable, Equatable, Hashable {
    public let error: CalibrationError
    public let observed: MemoryEstimate?
    public let recommended: MemoryEstimate?

    internal init(cValue: aw_calibration_result) throws {
        self.error = try CalibrationError.fromNative(cValue.error)
        self.observed = cValue.has_observed != 0
            ? try MemoryEstimate(cValue: cValue.observed)
            : nil
        self.recommended = cValue.has_recommended != 0
            ? try MemoryEstimate(cValue: cValue.recommended)
            : nil
    }
}

public enum TaskOutcome<R: Sendable>: Sendable {
    case completed(R)
    case cancelled
    case resourceUnavailable(AllocWardenStatus)
    case failed(status: AllocWardenStatus, cause: (any Error)?)
    case queueFull
    case stopped
}

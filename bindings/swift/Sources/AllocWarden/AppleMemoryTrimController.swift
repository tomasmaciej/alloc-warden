import Foundation

public enum AppleMemoryEvent: Sendable, Equatable, Hashable {
    case warning
    case critical
    case background
}

public struct AppleMemoryPolicy: Sendable, Equatable, Hashable {
    public let refreshPressureOnWarning: Bool
    public let refreshPressureOnCritical: Bool
    public let refreshPressureOnBackground: Bool
    public let trimIdleOnWarning: Bool
    public let trimIdleOnCritical: Bool
    public let trimIdleOnBackground: Bool
    public let backgroundBudgetBytes: UInt64?
    public let pressureOptions: PressureOptions

    public static let `default` = AppleMemoryPolicy()

    public init(
        refreshPressureOnWarning: Bool = true,
        refreshPressureOnCritical: Bool = true,
        refreshPressureOnBackground: Bool = true,
        trimIdleOnWarning: Bool = true,
        trimIdleOnCritical: Bool = true,
        trimIdleOnBackground: Bool = true,
        backgroundBudgetBytes: UInt64? = nil,
        pressureOptions: PressureOptions = .default
    ) {
        self.refreshPressureOnWarning = refreshPressureOnWarning
        self.refreshPressureOnCritical = refreshPressureOnCritical
        self.refreshPressureOnBackground = refreshPressureOnBackground
        self.trimIdleOnWarning = trimIdleOnWarning
        self.trimIdleOnCritical = trimIdleOnCritical
        self.trimIdleOnBackground = trimIdleOnBackground
        self.backgroundBudgetBytes = backgroundBudgetBytes
        self.pressureOptions = pressureOptions
    }
}

public struct AppleMemoryReport: Sendable, Equatable, Hashable {
    public let event: AppleMemoryEvent
    public let pressureResult: PressureResult?
    public let idleEvictedCount: UInt64
    public let budgetAdjusted: Bool

    public var totalEvictedCount: UInt64 {
        (pressureResult?.evictedCount ?? 0) + idleEvictedCount
    }
}

public final class AppleMemoryTrimController: @unchecked Sendable {
    private let manager: ResourceManager
    private let probe: MemoryProbe?
    private let policy: AppleMemoryPolicy
    private let stateLock = NSLock()
    private var foregroundBudgetBytes: UInt64?
    private var isBackgrounded: Bool = false

    public init(
        manager: ResourceManager,
        probe: MemoryProbe? = nil,
        policy: AppleMemoryPolicy = .default
    ) {
        self.manager = manager
        self.probe = probe
        self.policy = policy
    }

    @discardableResult
    public func onMemoryEvent(_ event: AppleMemoryEvent) throws -> AppleMemoryReport {
        let shouldRefresh: Bool
        let shouldTrimConfig: Bool
        let shouldAdjustBudget: Bool

        switch event {
        case .warning:
            shouldRefresh = policy.refreshPressureOnWarning
            shouldTrimConfig = policy.trimIdleOnWarning
            shouldAdjustBudget = false
        case .critical:
            shouldRefresh = policy.refreshPressureOnCritical
            shouldTrimConfig = policy.trimIdleOnCritical
            shouldAdjustBudget = false
        case .background:
            shouldRefresh = policy.refreshPressureOnBackground
            shouldTrimConfig = policy.trimIdleOnBackground
            shouldAdjustBudget = true
        }

        let pressureResult: PressureResult?
        if let activeProbe = probe, shouldRefresh {
            pressureResult = try manager.refreshPressure(
                probe: activeProbe,
                options: policy.pressureOptions
            )
        } else {
            pressureResult = nil
        }

        let alreadyTrimmedByPressure =
            (pressureResult?.applied == true) &&
            (pressureResult?.pressure == .critical) &&
            policy.pressureOptions.trimOnCritical

        let idleEvicted: UInt64
        if shouldTrimConfig && !alreadyTrimmedByPressure {
            idleEvicted = try manager.trimIdle()
        } else {
            idleEvicted = 0
        }

        let budgetAdjusted = shouldAdjustBudget ? try applyBackgroundBudgetIfConfigured() : false

        return AppleMemoryReport(
            event: event,
            pressureResult: pressureResult,
            idleEvictedCount: idleEvicted,
            budgetAdjusted: budgetAdjusted
        )
    }

    @discardableResult
    public func onMemoryWarning() throws -> AppleMemoryReport {
        try onMemoryEvent(.warning)
    }

    @discardableResult
    public func onMemoryCritical() throws -> AppleMemoryReport {
        try onMemoryEvent(.critical)
    }

    @discardableResult
    public func onAppBackgrounded() throws -> AppleMemoryReport {
        try onMemoryEvent(.background)
    }

    @discardableResult
    public func onAppForegrounded() throws -> Bool {
        stateLock.lock()
        defer { stateLock.unlock() }

        guard let saved = foregroundBudgetBytes else {
            return false
        }
        let currentBudget = try manager.memory().budgetBytes
        if currentBudget >= saved {
            isBackgrounded = false
            foregroundBudgetBytes = nil
            return false
        }
        do {
            try manager.setBudget(saved)
            isBackgrounded = false
            foregroundBudgetBytes = nil
            return true
        } catch let error as AllocWardenError where error.status == .budgetExceeded {
            return false
        }
    }

    private func applyBackgroundBudgetIfConfigured() throws -> Bool {
        guard let targetBudget = policy.backgroundBudgetBytes else {
            return false
        }
        stateLock.lock()
        defer { stateLock.unlock() }

        let currentBudget = try manager.memory().budgetBytes
        if targetBudget >= currentBudget {
            return false
        }
        let previousBudget = isBackgrounded ? foregroundBudgetBytes : currentBudget
        do {
            try manager.setBudget(targetBudget)
            if !isBackgrounded {
                foregroundBudgetBytes = previousBudget
                isBackgrounded = true
            }
            return true
        } catch let error as AllocWardenError where error.status == .budgetExceeded {
            return false
        }
    }
}

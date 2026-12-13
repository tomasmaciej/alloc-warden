import Foundation

/// High-level memory lifecycle events handled by `AppleMemoryTrimController`.
public enum AppleMemoryEvent: CaseIterable, Sendable, Equatable, Hashable {
    case warning
    case critical
    case background
}

/// Policy configuring how `AppleMemoryTrimController` reacts to memory and lifecycle events.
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

/// Diagnostic summary returned after processing an `AppleMemoryEvent`.
public struct AppleMemoryReport: Sendable, Equatable, Hashable {
    public let event: AppleMemoryEvent
    public let pressureResult: PressureResult?
    public let idleEvictedCount: UInt64
    public let budgetAdjusted: Bool

    public init(
        event: AppleMemoryEvent,
        pressureResult: PressureResult?,
        idleEvictedCount: UInt64,
        budgetAdjusted: Bool
    ) {
        self.event = event
        self.pressureResult = pressureResult
        self.idleEvictedCount = idleEvictedCount
        self.budgetAdjusted = budgetAdjusted
    }

    public var totalEvictedCount: UInt64 {
        let (sum, overflow) = (pressureResult?.evictedCount ?? 0)
            .addingReportingOverflow(idleEvictedCount)
        return overflow ? UInt64.max : sum
    }
}

/// Coordinates memory pressure refreshes, idle evictions, and background/foreground budget
/// transitions for a `ResourceManager` on Apple platforms.
///
/// When created with an explicit `pressureController` (via
/// `init(manager:probe:policy:pressureController:)`):
/// - `pressureController.options` (including `trimOnCritical` and `hysteresisBytes`) take
///   precedence over `policy.pressureOptions`.
/// - Lifecycle ownership of `pressureController` remains with the caller (this controller does
///   not close it).
///
/// When created without an explicit `pressureController` and `probe != nil`:
/// - If `policy.pressureOptions.hysteresisBytes > 0`, an internal `MemoryPressureController` is
///   created lazily on first refresh and released deterministically on `deinit`.
/// - Otherwise, stateless `manager.refreshPressure(probe:options:)` is used.
public final class AppleMemoryTrimController: @unchecked Sendable {
    private let manager: ResourceManager
    private let probe: MemoryProbe?
    private let policy: AppleMemoryPolicy
    private let externalPressureController: MemoryPressureController?
    private let stateLock = NSLock()
    private var ownedPressureController: MemoryPressureController?
    private var foregroundBudgetBytes: UInt64?
    private var isBackgrounded: Bool = false
    private var transitionEpoch: UInt64 = 0

    public init(
        manager: ResourceManager,
        probe: MemoryProbe? = nil,
        policy: AppleMemoryPolicy = .default
    ) {
        self.manager = manager
        self.probe = probe
        self.policy = policy
        self.externalPressureController = nil
    }

    public init(
        manager: ResourceManager,
        probe: MemoryProbe,
        policy: AppleMemoryPolicy = .default,
        pressureController: MemoryPressureController
    ) {
        self.manager = manager
        self.probe = probe
        self.policy = policy
        self.externalPressureController = pressureController
    }

    @discardableResult
    public func onMemoryEvent(_ event: AppleMemoryEvent) throws -> AppleMemoryReport {
        let shouldRefresh: Bool
        let shouldTrimConfig: Bool
        let backgroundEpoch: UInt64?

        switch event {
        case .warning:
            shouldRefresh = policy.refreshPressureOnWarning
            shouldTrimConfig = policy.trimIdleOnWarning
            backgroundEpoch = nil
        case .critical:
            shouldRefresh = policy.refreshPressureOnCritical
            shouldTrimConfig = policy.trimIdleOnCritical
            backgroundEpoch = nil
        case .background:
            shouldRefresh = policy.refreshPressureOnBackground
            shouldTrimConfig = policy.trimIdleOnBackground
            stateLock.lock()
            transitionEpoch &+= 1
            backgroundEpoch = transitionEpoch
            stateLock.unlock()
        }

        let activeController: MemoryPressureController?
        let pressureResult: PressureResult?
        if let activeProbe = probe, shouldRefresh {
            activeController = try resolvePressureController()
            if let ctrl = activeController {
                pressureResult = try ctrl.refresh(manager: manager, probe: activeProbe)
            } else {
                pressureResult = try manager.refreshPressure(
                    probe: activeProbe,
                    options: policy.pressureOptions
                )
            }
        } else {
            activeController = nil
            pressureResult = nil
        }

        let effectiveTrimOnCritical =
            activeController?.options.trimOnCritical ?? policy.pressureOptions.trimOnCritical
        let alreadyTrimmedByPressure =
            (pressureResult?.applied == true) &&
            (pressureResult?.pressure == .critical) &&
            effectiveTrimOnCritical

        let idleEvicted: UInt64
        if shouldTrimConfig && !alreadyTrimmedByPressure {
            idleEvicted = try manager.trimIdle()
        } else {
            idleEvicted = 0
        }

        let budgetAdjusted: Bool
        if let bgEpoch = backgroundEpoch {
            budgetAdjusted = try applyBackgroundBudgetIfConfigured(expectedEpoch: bgEpoch)
        } else {
            budgetAdjusted = false
        }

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

    /// Returns the last applied non-`.unknown` pressure level from the active stateful
    /// `MemoryPressureController` (explicit or lazily created), or `.unknown` if stateless
    /// or not yet refreshed.
    public func lastPressure() throws -> MemoryPressure {
        if let external = externalPressureController {
            return try external.lastPressure()
        }
        stateLock.lock()
        let owned = ownedPressureController
        stateLock.unlock()
        guard let owned else {
            return .unknown
        }
        return try owned.lastPressure()
    }

    /// Restores the saved foreground budget if the app previously lowered it on backgrounding.
    ///
    /// Invalidates any in-flight background transition so a stale background trim cannot
    /// subsequently lower the budget after returning to the foreground.
    @discardableResult
    public func onAppForegrounded() throws -> Bool {
        // manager.memory() and manager.setBudget() never invoke user callbacks (setBudget never
        // evicts), so holding stateLock across check-then-act is deadlock-free and atomic.
        stateLock.lock()
        defer { stateLock.unlock() }

        transitionEpoch &+= 1

        guard let saved = foregroundBudgetBytes else {
            isBackgrounded = false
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

    private func resolvePressureController() throws -> MemoryPressureController? {
        if let external = externalPressureController {
            return external
        }
        guard policy.pressureOptions.hysteresisBytes > 0 else {
            return nil
        }
        stateLock.lock()
        if let existing = ownedPressureController {
            stateLock.unlock()
            return existing
        }
        stateLock.unlock()

        let created = try AllocWarden.createPressureController(options: policy.pressureOptions)
        stateLock.lock()
        if let existing = ownedPressureController {
            stateLock.unlock()
            created.close()
            return existing
        }
        ownedPressureController = created
        stateLock.unlock()
        return created
    }

    private func applyBackgroundBudgetIfConfigured(expectedEpoch: UInt64) throws -> Bool {
        guard let targetBudget = policy.backgroundBudgetBytes else {
            return false
        }
        stateLock.lock()
        defer { stateLock.unlock() }

        // If onAppForegrounded() (or a newer background transition) ran while trimming, skip.
        guard transitionEpoch == expectedEpoch else {
            return false
        }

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

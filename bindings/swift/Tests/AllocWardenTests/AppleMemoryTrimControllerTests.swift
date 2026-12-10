import Dispatch
import Foundation
import XCTest

@testable import AllocWarden

private final class AtomicIntBox: @unchecked Sendable {
    private let lock = NSLock()
    private var value: Int = 0

    func increment() {
        lock.lock()
        value += 1
        lock.unlock()
    }

    var current: Int {
        lock.lock()
        let v = value
        lock.unlock()
        return v
    }
}

private final class AtomicValueBox<T>: @unchecked Sendable {
    private let lock = NSLock()
    private var value: T

    init(_ value: T) {
        self.value = value
    }

    func set(_ newValue: T) {
        lock.lock()
        value = newValue
        lock.unlock()
    }

    func get() -> T {
        lock.lock()
        let v = value
        lock.unlock()
        return v
    }
}

final class AppleMemoryTrimControllerTests: XCTestCase {
    func testBackgroundAndForegroundTransitionsAdjustAndRestoreBudget() throws {
        let manager = try AllocWarden.createManager(budgetBytes: 32 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "model",
            estimate: try MemoryEstimate(residentBytes: 4 * 1024 * 1024),
            load: { "weights" },
            destroy: { _ in }
        )
        try manager.withLease(id: "model", as: String.self) { _ in }

        let controller = AppleMemoryTrimController(
            manager: manager,
            probe: nil,
            policy: AppleMemoryPolicy(
                trimIdleOnBackground: true,
                backgroundBudgetBytes: 8 * 1024 * 1024
            )
        )

        let report = try controller.onAppBackgrounded()
        XCTAssertEqual(report.event, .background)
        XCTAssertEqual(report.idleEvictedCount, 1)
        XCTAssertEqual(report.totalEvictedCount, 1)
        XCTAssertTrue(report.budgetAdjusted)
        XCTAssertEqual(try manager.memory().budgetBytes, 8 * 1024 * 1024)
        XCTAssertEqual(try manager.state(id: "model"), .unloaded)

        XCTAssertTrue(try controller.onAppForegrounded())
        XCTAssertEqual(try manager.memory().budgetBytes, 32 * 1024 * 1024)
        XCTAssertFalse(try controller.onAppForegrounded())
    }

    func testBackgroundDoesNotRaiseBudgetAndForegroundClearsStaleState() throws {
        // Case 1: backgroundBudgetBytes > current budget must NOT raise budget.
        let m1 = try AllocWarden.createManager(budgetBytes: 8 * 1024 * 1024)
        defer { m1.close() }
        let c1 = AppleMemoryTrimController(
            manager: m1,
            probe: nil,
            policy: AppleMemoryPolicy(backgroundBudgetBytes: 16 * 1024 * 1024)
        )
        let r1 = try c1.onAppBackgrounded()
        XCTAssertFalse(r1.budgetAdjusted)
        XCTAssertEqual(try m1.memory().budgetBytes, 8 * 1024 * 1024)
        XCTAssertFalse(try c1.onAppForegrounded())

        // Case 2: externally raised budget clears background state cleanly without lowering.
        let m2 = try AllocWarden.createManager(budgetBytes: 32 * 1024 * 1024)
        defer { m2.close() }
        let c2 = AppleMemoryTrimController(
            manager: m2,
            probe: nil,
            policy: AppleMemoryPolicy(backgroundBudgetBytes: 8 * 1024 * 1024)
        )
        XCTAssertTrue(try c2.onAppBackgrounded().budgetAdjusted)
        XCTAssertEqual(try m2.memory().budgetBytes, 8 * 1024 * 1024)

        try m2.setBudget(64 * 1024 * 1024)
        XCTAssertFalse(try c2.onAppForegrounded())
        XCTAssertEqual(try m2.memory().budgetBytes, 64 * 1024 * 1024)

        XCTAssertTrue(try c2.onAppBackgrounded().budgetAdjusted)
        XCTAssertTrue(try c2.onAppForegrounded())
        XCTAssertEqual(try m2.memory().budgetBytes, 64 * 1024 * 1024)
    }

    func testCriticalPressureWithTrimOnCriticalAvoidsDoubleTrim() throws {
        let manager = try AllocWarden.createManager(budgetBytes: 32 * 1024 * 1024)
        defer { manager.close() }
        let probe = try AllocWarden.createMemoryProbe()
        defer { probe.close() }

        try manager.register(
            id: "a",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { "a" },
            destroy: { _ in }
        )
        try manager.withLease(id: "a", as: String.self) { _ in }

        let controller = AppleMemoryTrimController(
            manager: manager,
            probe: probe,
            policy: AppleMemoryPolicy(
                refreshPressureOnCritical: true,
                trimIdleOnCritical: true,
                pressureOptions: try PressureOptions(
                    safetyReserveBytes: UInt64.max,
                    lowHeadroomBytes: 0,
                    maxSampleAgeMs: 5_000,
                    trimOnCritical: true
                )
            )
        )

        let report = try controller.onMemoryCritical()
        XCTAssertEqual(report.pressureResult?.pressure, .critical)
        XCTAssertEqual(report.pressureResult?.evictedCount, 1)
        XCTAssertEqual(report.idleEvictedCount, 0)
        XCTAssertEqual(report.totalEvictedCount, 1)
    }

    func testAppleMemoryObserverOffloadsAndIgnoresLateEventsAfterClose() throws {
        let manager = try AllocWarden.createManager(budgetBytes: 32 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "m",
            estimate: try MemoryEstimate(residentBytes: 4 * 1024 * 1024),
            load: { "weights" },
            destroy: { _ in }
        )
        try manager.withLease(id: "m", as: String.self) { _ in }

        let controller = AppleMemoryTrimController(
            manager: manager,
            probe: nil,
            policy: AppleMemoryPolicy(backgroundBudgetBytes: 8 * 1024 * 1024)
        )

        let done = DispatchSemaphore(value: 0)
        let reportBox = AtomicValueBox<AppleMemoryReport?>(nil)
        let reportCount = AtomicIntBox()
        let errorCount = AtomicIntBox()

        let observer = AppleMemoryObserver(
            controller: controller,
            observeSystemEvents: false,
            onReport: { report in
                reportBox.set(report)
                reportCount.increment()
                done.signal()
            },
            onError: { _ in
                errorCount.increment()
                done.signal()
            }
        )

        observer.post(.background)
        XCTAssertEqual(done.wait(timeout: .now() + 5), .success)
        observer.closeAndDrain()

        XCTAssertEqual(errorCount.current, 0)
        XCTAssertEqual(reportCount.current, 1)
        XCTAssertEqual(reportBox.get()?.event, .background)
        XCTAssertEqual(reportBox.get()?.idleEvictedCount, 1)
        XCTAssertTrue(reportBox.get()?.budgetAdjusted == true)

        // Late events after close() must be ignored silently.
        observer.post(.warning)
        observer.post(.critical)
        observer.postForeground()
        observer.closeAndDrain()
        XCTAssertEqual(reportCount.current, 1)
        XCTAssertEqual(errorCount.current, 0)
    }
}

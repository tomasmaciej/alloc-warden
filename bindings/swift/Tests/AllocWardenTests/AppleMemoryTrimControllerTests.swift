import Dispatch
import Foundation
import XCTest

@testable import AllocWarden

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

    func testFailedBackgroundBudgetDoesNotCorruptForegroundRestoreState() throws {
        let manager = try AllocWarden.createManager(budgetBytes: 32 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "pinned",
            estimate: try MemoryEstimate(residentBytes: 16 * 1024 * 1024),
            load: { "pinned-weights" }
        )

        let controller = AppleMemoryTrimController(
            manager: manager,
            probe: nil,
            policy: AppleMemoryPolicy(backgroundBudgetBytes: 8 * 1024 * 1024)
        )

        // Hold an active lease exceeding backgroundBudgetBytes so setBudget throws .budgetExceeded.
        let lease = try manager.acquire(id: "pinned", as: String.self)
        let bgReport = try controller.onAppBackgrounded()
        XCTAssertFalse(bgReport.budgetAdjusted)
        XCTAssertEqual(try manager.memory().budgetBytes, 32 * 1024 * 1024)
        lease.close()

        // Adjust budget manually; onAppForegrounded() must NOT revert to stale saved budget.
        try manager.setBudget(24 * 1024 * 1024)
        XCTAssertFalse(try controller.onAppForegrounded())
        XCTAssertEqual(try manager.memory().budgetBytes, 24 * 1024 * 1024)
    }

    func testBackgroundDoesNotRaiseBudgetAndForegroundClearsStaleState() throws {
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

    func testConcurrentBackgroundAndForegroundTransitionsPreserveConsistentBudget() throws {
        let foregroundBudget: UInt64 = 32 * 1024 * 1024
        let backgroundBudget: UInt64 = 8 * 1024 * 1024

        let manager = try AllocWarden.createManager(budgetBytes: foregroundBudget)
        defer { manager.close() }
        let trimEntered = DispatchSemaphore(value: 0)
        let allowTrimFinish = DispatchSemaphore(value: 0)
        defer { allowTrimFinish.signal() }

        try manager.register(
            id: "slow-evict",
            estimate: try MemoryEstimate(residentBytes: 4 * 1024 * 1024),
            load: { "weights" },
            destroy: { _ in
                trimEntered.signal()
                _ = allowTrimFinish.wait(timeout: .now() + 5)
            }
        )
        try manager.withLease(id: "slow-evict", as: String.self) { _ in }

        let controller = AppleMemoryTrimController(
            manager: manager,
            probe: nil,
            policy: AppleMemoryPolicy(
                trimIdleOnBackground: true,
                backgroundBudgetBytes: backgroundBudget
            )
        )

        // Start background transition; while trimIdle() is in flight, foreground arrives.
        let bgDone = DispatchSemaphore(value: 0)
        let bgReportBox = LockedBox<AppleMemoryReport?>(nil)
        DispatchQueue.global(qos: .userInitiated).async {
            bgReportBox.set(try? controller.onAppBackgrounded())
            bgDone.signal()
        }

        XCTAssertEqual(trimEntered.wait(timeout: .now() + 5), .success)
        // App returns to foreground before background trim completes.
        XCTAssertFalse(try controller.onAppForegrounded())
        allowTrimFinish.signal()

        XCTAssertEqual(bgDone.wait(timeout: .now() + 5), .success)
        // Epoch guard must prevent the stale background transition from lowering foreground budget!
        XCTAssertEqual(bgReportBox.get()?.budgetAdjusted, false)
        XCTAssertEqual(try manager.memory().budgetBytes, foregroundBudget)

        // Rapid concurrent BG/FG oscillation must always leave budget valid and restorable.
        let invalidBudgetSeen = LockedFlag(false)
        let group = DispatchGroup()
        for t in 0..<2 {
            group.enter()
            DispatchQueue.global(qos: .userInitiated).async {
                defer { group.leave() }
                for _ in 0..<100 {
                    if t == 0 {
                        _ = try? controller.onAppBackgrounded()
                    } else {
                        _ = try? controller.onAppForegrounded()
                    }
                    if let snap = try? manager.memory(),
                       snap.budgetBytes != foregroundBudget && snap.budgetBytes != backgroundBudget
                    {
                        invalidBudgetSeen.set(true)
                    }
                }
            }
        }
        XCTAssertEqual(group.wait(timeout: .now() + 10), .success)
        XCTAssertFalse(invalidBudgetSeen.current)
        _ = try controller.onAppForegrounded()
        XCTAssertEqual(try manager.memory().budgetBytes, foregroundBudget)
    }

    func testCriticalPressureWithTrimOnCriticalAvoidsDoubleTrimAndSaturatesEvictedCount() throws {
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

        // Saturating addition in AppleMemoryReport.totalEvictedCount (HIGH-04) + public init (MED-06)
        let syntheticPressure = PressureResult(
            pressure: .critical,
            observedHeadroomBytes: 0,
            applied: true,
            admission: nil,
            evictedCount: UInt64.max - 1,
            observation: MemoryObservation(sampledAtNs: 1)
        )
        let saturated = AppleMemoryReport(
            event: .critical,
            pressureResult: syntheticPressure,
            idleEvictedCount: 10,
            budgetAdjusted: false
        )
        XCTAssertEqual(saturated.totalEvictedCount, UInt64.max)
        XCTAssertEqual(AppleMemoryEvent.allCases.count, 3)
    }

    func testAppleMemoryObserverOffloadsAndIgnoresLateEventsAndErrorsAfterClose() throws {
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
        let reportBox = LockedBox<AppleMemoryReport?>(nil)
        let reportCount = LockedCounter()
        let errorCount = LockedCounter()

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

        // Close manager too; late events must never invoke onReport or onError.
        manager.close()
        observer.post(.warning)
        observer.post(.critical)
        observer.postForeground()
        observer.closeAndDrain()
        XCTAssertEqual(reportCount.current, 1)
        XCTAssertEqual(errorCount.current, 0)

        // Mask decoder rejects empty mask (HIGH-03).
        XCTAssertNil(AppleMemoryObserver.decodeMemoryPressureMask(isCritical: false, isWarning: false))
        XCTAssertEqual(
            AppleMemoryObserver.decodeMemoryPressureMask(isCritical: false, isWarning: true),
            .warning
        )
        XCTAssertEqual(
            AppleMemoryObserver.decodeMemoryPressureMask(isCritical: true, isWarning: true),
            .critical
        )
    }

    func testAppleMemoryObserverCloseAndDrainFromCallbackAndConcurrentQueue() throws {
        let manager = try AllocWarden.createManager(budgetBytes: 32 * 1024 * 1024)
        defer { manager.close() }
        let controller = AppleMemoryTrimController(manager: manager, probe: nil)

        // 1. Re-entrant closeAndDrain() from inside onReport must NOT deadlock.
        let observerBox = LockedBox<AppleMemoryObserver?>(nil)
        let callbackFinished = DispatchSemaphore(value: 0)
        let observer1 = AppleMemoryObserver(
            controller: controller,
            queue: DispatchQueue.global(qos: .utility),
            observeSystemEvents: false,
            onReport: { _ in
                observerBox.get()?.closeAndDrain()
                callbackFinished.signal()
            }
        )
        defer { observerBox.set(nil) }
        observerBox.set(observer1)
        observer1.post(.warning)
        XCTAssertEqual(callbackFinished.wait(timeout: .now() + 5), .success)
        observer1.closeAndDrain()
        XCTAssertTrue(observer1.isClosed)

        // 2. Concurrent target queue: closeAndDrain() waits for all enqueued work to finish.
        let workStarted = DispatchSemaphore(value: 0)
        let allowWorkEnd = DispatchSemaphore(value: 0)
        defer { allowWorkEnd.signal() }
        let workCompleted = LockedFlag(false)
        let observer2 = AppleMemoryObserver(
            controller: controller,
            queue: DispatchQueue.global(qos: .userInitiated),
            observeSystemEvents: false,
            onReport: { _ in
                workStarted.signal()
                _ = allowWorkEnd.wait(timeout: .now() + 5)
                workCompleted.set(true)
            }
        )
        observer2.post(.warning)
        XCTAssertEqual(workStarted.wait(timeout: .now() + 5), .success)

        let drainReturned = DispatchSemaphore(value: 0)
        let drainedAfterWork = LockedFlag(false)
        DispatchQueue.global(qos: .userInitiated).async {
            observer2.closeAndDrain()
            drainedAfterWork.set(workCompleted.current)
            drainReturned.signal()
        }
        let deadline = Date().addingTimeInterval(5)
        while !observer2.isClosed && Date() < deadline {
            Thread.sleep(forTimeInterval: 0.001)
        }
        XCTAssertTrue(observer2.isClosed)
        allowWorkEnd.signal()
        XCTAssertEqual(drainReturned.wait(timeout: .now() + 5), .success)
        XCTAssertTrue(workCompleted.current)
        XCTAssertTrue(drainedAfterWork.current)
    }

    func testTrimControllerStatefulPressureControllerPrecedenceAndLazyHysteresis() throws {
        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        let probe = try AllocWarden.createMemoryProbe()
        defer { probe.close() }

        // 1. Explicit MemoryPressureController handles both warning and background events.
        let opts = try PressureOptions(
            safetyReserveBytes: 1024 * 1024,
            lowHeadroomBytes: 1024 * 1024,
            maxSampleAgeMs: 5_000,
            trimOnCritical: true,
            hysteresisBytes: 512 * 1024
        )
        let externalCtrl = try AllocWarden.createPressureController(options: opts)
        defer { externalCtrl.close() }

        do {
            let trimCtrl = AppleMemoryTrimController(
                manager: manager,
                probe: probe,
                policy: AppleMemoryPolicy(pressureOptions: opts),
                pressureController: externalCtrl
            )
            let warnReport = try trimCtrl.onMemoryWarning()
            let warnPressure = try XCTUnwrap(warnReport.pressureResult)
            XCTAssertTrue(warnPressure.applied)
            XCTAssertEqual(warnPressure.pressure, try externalCtrl.lastPressure())
            XCTAssertEqual(try trimCtrl.lastPressure(), warnPressure.pressure)

            let bgReport = try trimCtrl.onAppBackgrounded()
            let bgPressure = try XCTUnwrap(bgReport.pressureResult)
            XCTAssertTrue(bgPressure.applied)
            XCTAssertEqual(bgPressure.pressure, try externalCtrl.lastPressure())
        }
        // Deallocating AppleMemoryTrimController must NOT close caller-owned externalCtrl.
        XCTAssertFalse(externalCtrl.isClosed)
        XCTAssertNotEqual(try externalCtrl.lastPressure(), .unknown)

        // 2. Precedence: external pressureController.options.trimOnCritical = false overrides
        // policy.pressureOptions.trimOnCritical = true so trimIdle() still runs.
        try manager.register(
            id: "idle-res",
            estimate: try MemoryEstimate(residentBytes: 1024 * 1024),
            load: { "payload" },
            destroy: { _ in }
        )
        try manager.withLease(id: "idle-res", as: String.self) { _ in }
        XCTAssertEqual(try manager.state(id: "idle-res"), .ready)

        let noTrimOpts = try PressureOptions(
            safetyReserveBytes: UInt64.max,
            lowHeadroomBytes: 0,
            maxSampleAgeMs: 5_000,
            trimOnCritical: false,
            hysteresisBytes: 512 * 1024
        )
        let noTrimCtrl = try AllocWarden.createPressureController(options: noTrimOpts)
        defer { noTrimCtrl.close() }

        let precedenceCtrl = AppleMemoryTrimController(
            manager: manager,
            probe: probe,
            policy: AppleMemoryPolicy(
                trimIdleOnWarning: true,
                pressureOptions: try PressureOptions(trimOnCritical: true)
            ),
            pressureController: noTrimCtrl
        )
        let critReport = try precedenceCtrl.onMemoryWarning()
        let critPressure = try XCTUnwrap(critReport.pressureResult)
        XCTAssertTrue(critPressure.applied)
        XCTAssertEqual(critPressure.pressure, .critical)
        XCTAssertEqual(critPressure.evictedCount, 0)
        XCTAssertEqual(critReport.idleEvictedCount, 1)
        XCTAssertEqual(try manager.state(id: "idle-res"), .unloaded)

        // 3. 3-argument init with policy.pressureOptions.hysteresisBytes > 0 lazily creates and
        // reuses an internal MemoryPressureController safely across concurrent calls.
        let lazyHystPolicy = AppleMemoryPolicy(
            trimIdleOnWarning: false,
            trimIdleOnBackground: false,
            pressureOptions: opts
        )
        let lazyCtrl = AppleMemoryTrimController(
            manager: manager,
            probe: probe,
            policy: lazyHystPolicy
        )
        let errors = LockedArray<String>()
        let group = DispatchGroup()
        for _ in 0..<4 {
            group.enter()
            DispatchQueue.global(qos: .userInitiated).async {
                defer { group.leave() }
                for _ in 0..<10 {
                    do {
                        let r = try lazyCtrl.onMemoryWarning()
                        if r.pressureResult == nil {
                            errors.append("Expected non-nil pressureResult")
                        }
                    } catch {
                        errors.append("Unexpected lazy hysteresis error: \(error)")
                    }
                }
            }
        }
        XCTAssertEqual(group.wait(timeout: .now() + 10), .success)
        XCTAssertTrue(errors.snapshot.isEmpty, "Lazy hysteresis errors: \(errors.snapshot)")

        // Verify onAppBackgrounded() also works on the lazy hysteresis path and exposes lastPressure().
        let lazyBgReport = try lazyCtrl.onAppBackgrounded()
        let lazyBgPressure = try XCTUnwrap(lazyBgReport.pressureResult)
        XCTAssertTrue(lazyBgPressure.applied)
        XCTAssertEqual(try lazyCtrl.lastPressure(), lazyBgPressure.pressure)

        // Unrefreshed / stateless AppleMemoryTrimController reports .unknown.
        let freshCtrl = AppleMemoryTrimController(
            manager: manager,
            probe: probe,
            policy: lazyHystPolicy
        )
        XCTAssertEqual(try freshCtrl.lastPressure(), .unknown)
    }
}

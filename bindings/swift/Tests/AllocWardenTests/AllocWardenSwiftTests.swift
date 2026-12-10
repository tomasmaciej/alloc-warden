import CAllocWarden
import Dispatch
import Foundation
import XCTest

@testable import AllocWarden

private final class DummyModel: @unchecked Sendable {
    let name: String
    init(_ name: String) {
        self.name = name
    }
}

private final class AtomicCounter: @unchecked Sendable {
    private let lock = NSLock()
    private var value: Int = 0

    @discardableResult
    func increment() -> Int {
        lock.lock()
        value += 1
        let current = value
        lock.unlock()
        return current
    }

    var current: Int {
        lock.lock()
        let current = value
        lock.unlock()
        return current
    }
}

final class AllocWardenSwiftTests: XCTestCase {
    private func pssObservation(
        sampledAtNs: Int64,
        pssBytes: UInt64
    ) -> MemoryObservation {
        MemoryObservation(
            sampledAtNs: sampledAtNs,
            proportionalBytes: pssBytes,
            residentSource: .smapsRollup,
            detail: .detailed
        )
    }

    func testAbiConstantsAndMemoryProbeWork() throws {
        XCTAssertEqual(AllocWarden.abiVersion, UInt32(AW_ABI_VERSION))
        XCTAssertEqual(AllocWardenStatus.ok.rawValue, Int32(AW_OK))
        XCTAssertEqual(AllocWardenStatus.invalidArgument.rawValue, Int32(AW_INVALID_ARGUMENT))
        XCTAssertEqual(AllocWardenStatus.busy.rawValue, Int32(AW_BUSY))
        XCTAssertEqual(AllocWardenStatus.budgetExceeded.rawValue, Int32(AW_BUDGET_EXCEEDED))
        XCTAssertEqual(AllocWardenStatus.memoryPressure.rawValue, Int32(AW_MEMORY_PRESSURE))
        XCTAssertEqual(AllocWardenStatus.estimateRejected.rawValue, Int32(AW_ESTIMATE_REJECTED))
        XCTAssertEqual(ResidentMemorySource.machTaskInfo.rawValue, Int32(AW_RESIDENT_MACH_TASK_INFO))

        let probe = try AllocWarden.createMemoryProbe()
        defer { probe.close() }

        let basic = try probe.sample(detail: .basic)
        XCTAssertGreaterThan(basic.sampledAtNs, 0)
        XCTAssertEqual(basic.detail, .basic)
        XCTAssertNotNil(basic.residentBytes)
        XCTAssertGreaterThan(basic.residentBytes ?? 0, 0)
        XCTAssertNotNil(basic.totalBytes)
        XCTAssertGreaterThan(basic.totalBytes ?? 0, 0)

        let detailed = try probe.sample(detail: .detailed)
        XCTAssertGreaterThan(detailed.sampledAtNs, 0)
        XCTAssertEqual(detailed.detail, .detailed)
        #if os(macOS) || os(iOS) || os(tvOS) || os(watchOS)
        XCTAssertEqual(detailed.residentSource, .machTaskInfo)
        XCTAssertNotNil(detailed.proportionalBytes)
        #endif
    }

    func testHandlesAreIdempotentOnCloseAndRejectUseAfterClose() throws {
        let probe = try AllocWarden.createMemoryProbe()
        XCTAssertFalse(probe.isClosed)
        probe.close()
        probe.close()
        XCTAssertTrue(probe.isClosed)
        XCTAssertThrowsError(try probe.sample()) { error in
            guard case .handleClosed = error as? AllocWardenError else {
                XCTFail("Expected .handleClosed, got \(error)")
                return
            }
        }

        let manager = try AllocWarden.createManager(budgetBytes: 1024 * 1024)
        manager.close()
        manager.close()
        XCTAssertTrue(manager.isClosed)
        XCTAssertThrowsError(try manager.memory()) { error in
            guard case .handleClosed = error as? AllocWardenError else {
                XCTFail("Expected .handleClosed, got \(error)")
                return
            }
        }
    }

    func testResourceLifecycleBudgetEstimatesAndLeaseCachingWork() throws {
        let loads = AtomicCounter()
        let destroys = AtomicCounter()

        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }

        let initialEstimate = try MemoryEstimate(
            residentBytes: 4 * 1024 * 1024,
            initializationExtraBytes: 1 * 1024 * 1024,
            workingExtraBytes: 512 * 1024
        )
        try manager.register(
            id: "model-a",
            estimate: initialEstimate,
            load: {
                let n = loads.increment()
                return DummyModel("v\(n)")
            },
            destroy: { _ in
                destroys.increment()
            }
        )

        XCTAssertEqual(try manager.state(id: "model-a"), .unloaded)
        XCTAssertEqual(try manager.estimate(id: "model-a"), initialEstimate)

        let name: String = try manager.withLease(id: "model-a", as: DummyModel.self) { model in
            XCTAssertEqual(try manager.state(id: "model-a"), .inUse)
            return model.name
        }
        XCTAssertEqual(name, "v1")
        XCTAssertEqual(loads.current, 1)
        XCTAssertEqual(try manager.state(id: "model-a"), .ready)

        // Second acquire hits Ready cache and lease.get() returns identical object.
        let lease = try manager.acquire(id: "model-a", as: DummyModel.self)
        let first = try lease.get()
        let second = try lease.get()
        XCTAssertTrue(first === second)
        lease.close()
        XCTAssertEqual(loads.current, 1)

        try manager.unload(id: "model-a")
        XCTAssertEqual(try manager.state(id: "model-a"), .unloaded)
        XCTAssertEqual(destroys.current, 1)

        try manager.raiseEstimate(
            id: "model-a",
            minimum: try MemoryEstimate(residentBytes: 5 * 1024 * 1024)
        )
        XCTAssertEqual(try manager.estimate(id: "model-a").residentBytes, 5 * 1024 * 1024)

        try manager.setBudget(24 * 1024 * 1024)
        let snap = try manager.memory()
        XCTAssertEqual(snap.budgetBytes, 24 * 1024 * 1024)
        XCTAssertEqual(snap.reservedBytes, 0)
        XCTAssertEqual(snap.availableBytes, 24 * 1024 * 1024)
    }

    func testTypeMismatchOnAcquireDoesNotLeakLease() throws {
        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }

        try manager.register(
            id: "typed",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { DummyModel("ok") },
            destroy: { _ in }
        )

        XCTAssertThrowsError(try manager.acquire(id: "typed", as: String.self)) { error in
            guard case .typeMismatch = error as? AllocWardenError else {
                XCTFail("Expected .typeMismatch, got \(error)")
                return
            }
        }
        XCTAssertEqual(try manager.state(id: "typed"), .ready)
        XCTAssertEqual(try manager.trimIdle(), 1)
        XCTAssertEqual(try manager.state(id: "typed"), .unloaded)
    }

    func testLoadFailureMapsToLoadFailedStatus() throws {
        struct BoomError: Error {}

        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }

        try manager.register(
            id: "broken",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { () throws -> DummyModel in throw BoomError() },
            destroy: { _ in }
        )

        XCTAssertThrowsError(try manager.acquire(id: "broken", as: DummyModel.self)) { error in
            XCTAssertEqual((error as? AllocWardenError)?.status, .loadFailed)
        }
    }

    func testMemoryEstimateRejectsOverflowAndNativeStatusRejectsOk() throws {
        XCTAssertThrowsError(
            try MemoryEstimate(residentBytes: UInt64.max - 10, initializationExtraBytes: 20)
        ) { error in
            guard case .invalidArgument = error as? AllocWardenError else {
                XCTFail("Expected .invalidArgument, got \(error)")
                return
            }
        }

        XCTAssertThrowsError(try AllocWardenError.nativeStatus(.ok, operation: "test")) { error in
            guard case .invalidArgument = error as? AllocWardenError else {
                XCTFail("Expected .invalidArgument, got \(error)")
                return
            }
        }
    }

    func testRaiseEstimateEnforcesBusyOverflowAndRejectsEmbeddedNul() throws {
        let manager = try AllocWarden.createManager(budgetBytes: UInt64.max)
        defer { manager.close() }

        let sixTenths = (UInt64.max / 10) * 6
        let fiveTenths = (UInt64.max / 10) * 5
        try manager.register(
            id: "large",
            estimate: try MemoryEstimate(residentBytes: sixTenths),
            load: { DummyModel("large") },
            destroy: { _ in }
        )

        XCTAssertThrowsError(
            try manager.raiseEstimate(
                id: "large",
                minimum: try MemoryEstimate(residentBytes: 0, initializationExtraBytes: fiveTenths)
            )
        ) { error in
            XCTAssertEqual((error as? AllocWardenError)?.status, .estimateRejected)
        }

        try manager.register(
            id: "small",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { DummyModel("small") },
            destroy: { _ in }
        )
        try manager.withLease(id: "small", as: DummyModel.self) { _ in
            XCTAssertThrowsError(
                try manager.raiseEstimate(
                    id: "small",
                    minimum: try MemoryEstimate(residentBytes: 2048)
                )
            ) { error in
                XCTAssertEqual((error as? AllocWardenError)?.status, .busy)
            }
        }

        XCTAssertThrowsError(
            try manager.register(
                id: "bad\0id",
                estimate: try MemoryEstimate(residentBytes: 64),
                load: { DummyModel("bad") },
                destroy: { _ in }
            )
        ) { error in
            guard case .invalidArgument = error as? AllocWardenError else {
                XCTFail("Expected .invalidArgument, got \(error)")
                return
            }
        }
    }

    func testPressureRefreshAndAdmissionUpdateWork() throws {
        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        let probe = try AllocWarden.createMemoryProbe()
        defer { probe.close() }

        let before = try manager.admission()
        XCTAssertNil(before.remainingBytes)

        let updated = try manager.updateAdmission(
            expectedRevision: before.revision,
            headroomBytes: 8 * 1024 * 1024
        )
        XCTAssertEqual(updated.remainingBytes, 8 * 1024 * 1024)
        XCTAssertGreaterThan(updated.revision, before.revision)

        let pressure = try manager.refreshPressure(
            probe: probe,
            options: try PressureOptions(
                safetyReserveBytes: 64 * 1024 * 1024,
                lowHeadroomBytes: 32 * 1024 * 1024,
                maxSampleAgeMs: 5_000,
                trimOnCritical: true
            )
        )
        XCTAssertTrue(pressure.applied)
        XCTAssertNotNil(pressure.admission)
    }

    func testCalibrateMemoryComputesObservedRecommendedAndOverflow() throws {
        let run = CalibrationRun(
            baseline: pssObservation(sampledAtNs: 10, pssBytes: 100),
            loading: [pssObservation(sampledAtNs: 20, pssBytes: 420)],
            resident: pssObservation(sampledAtNs: 30, pssBytes: 300),
            working: [pssObservation(sampledAtNs: 40, pssBytes: 350)]
        )
        let result = try AllocWarden.calibrateMemory(
            run: run,
            floor: try MemoryEstimate(residentBytes: 150),
            options: CalibrationOptions(metric: .pss, safetyMarginPercent: 20)
        )
        XCTAssertEqual(result.error, .ok)
        XCTAssertEqual(
            result.observed,
            try MemoryEstimate(
                residentBytes: 200,
                initializationExtraBytes: 120,
                workingExtraBytes: 50
            )
        )
        XCTAssertEqual(
            result.recommended,
            try MemoryEstimate(
                residentBytes: 240,
                initializationExtraBytes: 144,
                workingExtraBytes: 60
            )
        )

        let missing = try AllocWarden.calibrateMemory(
            run: CalibrationRun(
                baseline: run.baseline,
                loading: [],
                resident: run.resident,
                working: run.working
            )
        )
        XCTAssertEqual(missing.error, .missingSamples)
        XCTAssertNil(missing.recommended)

        let nineTenths = (UInt64.max / 10) * 9
        let overflowRun = CalibrationRun(
            baseline: pssObservation(sampledAtNs: 10, pssBytes: 0),
            loading: [pssObservation(sampledAtNs: 20, pssBytes: nineTenths)],
            resident: pssObservation(sampledAtNs: 30, pssBytes: nineTenths),
            working: [pssObservation(sampledAtNs: 40, pssBytes: nineTenths)]
        )
        let overflow = try AllocWarden.calibrateMemory(
            run: overflowRun,
            options: CalibrationOptions(metric: .pss, safetyMarginPercent: 20)
        )
        XCTAssertEqual(overflow.error, .overflow)
        XCTAssertNotNil(overflow.observed)
        XCTAssertNil(overflow.recommended)
    }

    func testLeaseCanOutliveManagerCloseSafely() throws {
        let destroys = AtomicCounter()
        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        try manager.register(
            id: "surviving",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { DummyModel("live") },
            destroy: { _ in destroys.increment() }
        )

        let lease = try manager.acquire(id: "surviving", as: DummyModel.self)
        manager.close()
        XCTAssertTrue(manager.isClosed)
        XCTAssertEqual(try lease.get().name, "live")
        XCTAssertEqual(destroys.current, 0)
        lease.close()
        XCTAssertEqual(destroys.current, 1)
    }

    func testConcurrentCloseDuringActiveCallsIsSafe() throws {
        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        try manager.register(
            id: "shared",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { DummyModel("x") },
            destroy: { _ in }
        )

        let group = DispatchGroup()
        let queue = DispatchQueue.global(qos: .userInitiated)
        for _ in 0..<4 {
            group.enter()
            queue.async {
                defer { group.leave() }
                for _ in 0..<200 {
                    do {
                        _ = try manager.memory()
                    } catch let error as AllocWardenError {
                        if case .handleClosed = error {
                            break
                        }
                    } catch {
                        break
                    }
                }
            }
        }
        Thread.sleep(forTimeInterval: 0.002)
        manager.close()
        XCTAssertEqual(group.wait(timeout: .now() + 5), .success)
        XCTAssertTrue(manager.isClosed)
    }
}

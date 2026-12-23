import CAllocWarden
import Dispatch
import Foundation
import XCTest

@testable import AllocWarden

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

    func testFullCAbiEnumParityMatrix() {
        XCTAssertEqual(AllocWarden.abiVersion, UInt32(AW_ABI_VERSION))

        // All 14 AllocWardenStatus codes
        XCTAssertEqual(AllocWardenStatus.allCases.count, 14)
        XCTAssertEqual(AllocWardenStatus.ok.rawValue, Int32(AW_OK))
        XCTAssertEqual(AllocWardenStatus.invalidArgument.rawValue, Int32(AW_INVALID_ARGUMENT))
        XCTAssertEqual(AllocWardenStatus.unknownResource.rawValue, Int32(AW_UNKNOWN_RESOURCE))
        XCTAssertEqual(AllocWardenStatus.busy.rawValue, Int32(AW_BUSY))
        XCTAssertEqual(AllocWardenStatus.budgetExceeded.rawValue, Int32(AW_BUDGET_EXCEEDED))
        XCTAssertEqual(AllocWardenStatus.loadFailed.rawValue, Int32(AW_LOAD_FAILED))
        XCTAssertEqual(AllocWardenStatus.memoryPressure.rawValue, Int32(AW_MEMORY_PRESSURE))
        XCTAssertEqual(AllocWardenStatus.alreadyRegistered.rawValue, Int32(AW_ALREADY_REGISTERED))
        XCTAssertEqual(AllocWardenStatus.outOfMemory.rawValue, Int32(AW_OUT_OF_MEMORY))
        XCTAssertEqual(AllocWardenStatus.internalError.rawValue, Int32(AW_INTERNAL_ERROR))
        XCTAssertEqual(AllocWardenStatus.timeout.rawValue, Int32(AW_TIMEOUT))
        XCTAssertEqual(AllocWardenStatus.unsupported.rawValue, Int32(AW_UNSUPPORTED))
        XCTAssertEqual(AllocWardenStatus.estimateRejected.rawValue, Int32(AW_ESTIMATE_REJECTED))
        XCTAssertEqual(AllocWardenStatus.cancelled.rawValue, Int32(AW_CANCELLED))

        // EvictionPolicy
        XCTAssertEqual(EvictionPolicy.manual.rawValue, Int32(AW_EVICTION_MANUAL))
        XCTAssertEqual(EvictionPolicy.leastRecentlyUsed.rawValue, Int32(AW_EVICTION_LRU))

        // ResourceState
        XCTAssertEqual(ResourceState.unloaded.rawValue, Int32(AW_RESOURCE_UNLOADED))
        XCTAssertEqual(ResourceState.ready.rawValue, Int32(AW_RESOURCE_READY))
        XCTAssertEqual(ResourceState.inUse.rawValue, Int32(AW_RESOURCE_IN_USE))
        XCTAssertEqual(ResourceState.loading.rawValue, Int32(AW_RESOURCE_LOADING))
        XCTAssertEqual(ResourceState.unloading.rawValue, Int32(AW_RESOURCE_UNLOADING))

        // MemoryDetail
        XCTAssertEqual(MemoryDetail.basic.rawValue, Int32(AW_MEMORY_BASIC))
        XCTAssertEqual(MemoryDetail.detailed.rawValue, Int32(AW_MEMORY_DETAILED))

        // ResidentMemorySource
        XCTAssertEqual(ResidentMemorySource.allCases.count, 5)
        XCTAssertEqual(ResidentMemorySource.unavailable.rawValue, Int32(AW_RESIDENT_UNAVAILABLE))
        XCTAssertEqual(
            ResidentMemorySource.processStatus.rawValue,
            Int32(AW_RESIDENT_PROCESS_STATUS)
        )
        XCTAssertEqual(ResidentMemorySource.smapsRollup.rawValue, Int32(AW_RESIDENT_SMAPS_ROLLUP))
        XCTAssertEqual(ResidentMemorySource.machTaskInfo.rawValue, Int32(AW_RESIDENT_MACH_TASK_INFO))
        XCTAssertEqual(
            ResidentMemorySource.windowsProcessMemory.rawValue,
            Int32(AW_RESIDENT_WINDOWS_PROCESS_MEMORY)
        )

        // MemoryPressure
        XCTAssertEqual(MemoryPressure.unknown.rawValue, Int32(AW_PRESSURE_UNKNOWN))
        XCTAssertEqual(MemoryPressure.normal.rawValue, Int32(AW_PRESSURE_NORMAL))
        XCTAssertEqual(MemoryPressure.low.rawValue, Int32(AW_PRESSURE_LOW))
        XCTAssertEqual(MemoryPressure.critical.rawValue, Int32(AW_PRESSURE_CRITICAL))

        // TaskPriority
        XCTAssertEqual(TaskPriority.low.rawValue, Int32(AW_PRIORITY_LOW))
        XCTAssertEqual(TaskPriority.normal.rawValue, Int32(AW_PRIORITY_NORMAL))
        XCTAssertEqual(TaskPriority.high.rawValue, Int32(AW_PRIORITY_HIGH))

        // TaskStatus
        XCTAssertEqual(TaskStatus.completed.rawValue, Int32(AW_TASK_COMPLETED))
        XCTAssertEqual(TaskStatus.cancelled.rawValue, Int32(AW_TASK_CANCELLED))
        XCTAssertEqual(
            TaskStatus.resourceUnavailable.rawValue,
            Int32(AW_TASK_RESOURCE_UNAVAILABLE)
        )
        XCTAssertEqual(TaskStatus.failed.rawValue, Int32(AW_TASK_FAILED))
        XCTAssertEqual(TaskStatus.queueFull.rawValue, Int32(AW_TASK_QUEUE_FULL))
        XCTAssertEqual(TaskStatus.stopped.rawValue, Int32(AW_TASK_STOPPED))

        // CalibrationMetric & CalibrationError
        XCTAssertEqual(CalibrationMetric.pss.rawValue, Int32(AW_CALIBRATION_PSS))
        XCTAssertEqual(CalibrationMetric.rss.rawValue, Int32(AW_CALIBRATION_RSS))
        XCTAssertEqual(CalibrationError.ok.rawValue, Int32(AW_CALIBRATION_OK))
        XCTAssertEqual(
            CalibrationError.missingSamples.rawValue,
            Int32(AW_CALIBRATION_MISSING_SAMPLES)
        )
        XCTAssertEqual(
            CalibrationError.missingMetric.rawValue,
            Int32(AW_CALIBRATION_MISSING_METRIC)
        )
        XCTAssertEqual(
            CalibrationError.inconsistentSource.rawValue,
            Int32(AW_CALIBRATION_INCONSISTENT_SOURCE)
        )
        XCTAssertEqual(
            CalibrationError.invalidChronology.rawValue,
            Int32(AW_CALIBRATION_INVALID_CHRONOLOGY)
        )
        XCTAssertEqual(CalibrationError.overflow.rawValue, Int32(AW_CALIBRATION_OVERFLOW))
        XCTAssertEqual(
            CalibrationError.invalidMetric.rawValue,
            Int32(AW_CALIBRATION_INVALID_METRIC)
        )
    }

    func testMemoryProbeSamplesBasicAndDetailed() throws {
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
        #if os(macOS) || os(iOS) || os(tvOS) || os(watchOS) || os(visionOS)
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
        let loads = LockedCounter()
        let destroys = LockedCounter()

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

    func testEvictionPolicyManualVsLruOnBudgetExceeded() throws {
        let manual = try AllocWarden.createManager(budgetBytes: 2048, policy: .manual)
        defer { manual.close() }
        try manual.register(
            id: "a",
            estimate: try MemoryEstimate(residentBytes: 1500),
            load: { DummyModel("a") }
        )
        try manual.register(
            id: "b",
            estimate: try MemoryEstimate(residentBytes: 1500),
            load: { DummyModel("b") }
        )
        try manual.withLease(id: "a", as: DummyModel.self) { _ in }
        XCTAssertEqual(try manual.state(id: "a"), .ready)
        XCTAssertThrowsError(try manual.acquire(id: "b", as: DummyModel.self)) { error in
            XCTAssertEqual((error as? AllocWardenError)?.status, .budgetExceeded)
        }
        XCTAssertEqual(try manual.state(id: "a"), .ready)

        let lru = try AllocWarden.createManager(budgetBytes: 2048, policy: .leastRecentlyUsed)
        defer { lru.close() }
        try lru.register(
            id: "a",
            estimate: try MemoryEstimate(residentBytes: 1500),
            load: { DummyModel("a") }
        )
        try lru.register(
            id: "b",
            estimate: try MemoryEstimate(residentBytes: 1500),
            load: { DummyModel("b") }
        )
        try lru.withLease(id: "a", as: DummyModel.self) { _ in }
        try lru.withLease(id: "b", as: DummyModel.self) { model in
            XCTAssertEqual(model.name, "b")
        }
        XCTAssertEqual(try lru.state(id: "a"), .unloaded)
        XCTAssertEqual(try lru.state(id: "b"), .ready)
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

    func testInputValidationBoundariesAndLocalizedError() throws {
        XCTAssertThrowsError(
            try MemoryEstimate(residentBytes: UInt64.max - 10, initializationExtraBytes: 20)
        ) { error in
            guard case .invalidArgument = error as? AllocWardenError else {
                XCTFail("Expected .invalidArgument, got \(error)")
                return
            }
            XCTAssertTrue(error.localizedDescription.contains("overflows"))
        }
        XCTAssertThrowsError(
            try MemoryEstimate(residentBytes: UInt64.max - 10, workingExtraBytes: 20)
        )
        XCTAssertThrowsError(try PressureOptions(maxSampleAgeMs: 0))
        XCTAssertThrowsError(try SchedulerOptions(maxConcurrentTasks: 0, maxPendingTasks: 8))
        XCTAssertThrowsError(try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 0))
        XCTAssertThrowsError(
            try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 8, agingIntervalMs: UInt64.max)
        )
        XCTAssertThrowsError(try AllocWardenError.nativeStatus(.ok, operation: "test"))

        let stopErr = AllocWardenError.stopTokenInvalidated
        XCTAssertEqual(
            stopErr.localizedDescription,
            "StopToken is only valid during task or cancellable load callback execution"
        )

        let manager = try AllocWarden.createManager(budgetBytes: 1024)
        defer { manager.close() }
        XCTAssertThrowsError(
            try manager.register(
                id: "",
                estimate: try MemoryEstimate(residentBytes: 64),
                load: { DummyModel("empty") }
            )
        ) { error in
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

    func testCalibrateMemoryComputesObservedRecommendedAndSumOverflow() throws {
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

        // Empty loading array (exercises nil baseAddress handling).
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

        // Component padding overflow.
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

        // Sum overflow: resident + init_extra > UInt64.max even with 0% margin and valid floor.
        let sixTenths = (UInt64.max / 10) * 6
        let fiveTenths = (UInt64.max / 10) * 5
        let sumOverflowRun = CalibrationRun(
            baseline: pssObservation(sampledAtNs: 10, pssBytes: 0),
            loading: [pssObservation(sampledAtNs: 20, pssBytes: sixTenths)],
            resident: pssObservation(sampledAtNs: 30, pssBytes: sixTenths),
            working: [pssObservation(sampledAtNs: 40, pssBytes: sixTenths)]
        )
        let sumOverflow = try AllocWarden.calibrateMemory(
            run: sumOverflowRun,
            floor: try MemoryEstimate(residentBytes: 0, initializationExtraBytes: fiveTenths),
            options: CalibrationOptions(metric: .pss, safetyMarginPercent: 0)
        )
        XCTAssertEqual(sumOverflow.error, .overflow)
        XCTAssertNil(sumOverflow.recommended)
    }

    func testLeaseCanOutliveManagerCloseAndDeinitReleasesBeforeDestroy() throws {
        let destroys = LockedCounter()
        let deinitCount = LockedCounter()
        let leaseSeenClosedInDestroy = LockedFlag(false)

        final class TrackedObj: @unchecked Sendable {
            let deinitCount: LockedCounter
            init(_ deinitCount: LockedCounter) {
                self.deinitCount = deinitCount
            }
            deinit {
                deinitCount.increment()
            }
        }

        // Case 1: Dropping lease without calling close() triggers deinit and frees TrackedObj.
        weak var weakObj: TrackedObj?
        do {
            let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
            try manager.register(
                id: "surviving",
                estimate: try MemoryEstimate(residentBytes: 1024),
                load: { TrackedObj(deinitCount) },
                destroy: { _ in destroys.increment() }
            )
            let lease = try manager.acquire(id: "surviving", as: TrackedObj.self)
            manager.close()
            XCTAssertTrue(manager.isClosed)
            weakObj = try lease.get()
            XCTAssertNotNil(weakObj)
            XCTAssertEqual(destroys.current, 0)
            // Intentionally drop lease without explicit close() to exercise ResourceLease.deinit.
        }
        XCTAssertEqual(destroys.current, 1)
        XCTAssertEqual(deinitCount.current, 1)
        XCTAssertNil(weakObj)

        // Case 2: Explicit lease.close() clears cache and marks lease closed before destroy runs.
        let leaseBox = LockedBox<ResourceLease<TrackedObj>?>(nil)
        let manager2 = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        try manager2.register(
            id: "explicit-close",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { TrackedObj(deinitCount) },
            destroy: { _ in
                if let l = leaseBox.get(), l.isClosed {
                    leaseSeenClosedInDestroy.set(true)
                }
                destroys.increment()
            }
        )
        let lease2 = try manager2.acquire(id: "explicit-close", as: TrackedObj.self)
        leaseBox.set(lease2)
        manager2.close()
        lease2.close()
        leaseBox.set(nil)
        XCTAssertTrue(leaseSeenClosedInDestroy.current)
        XCTAssertEqual(destroys.current, 2)
        XCTAssertEqual(deinitCount.current, 2)
    }

    func testConcurrentCloseDuringActiveCallsIsSafe() throws {
        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        try manager.register(
            id: "shared",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { DummyModel("x") },
            destroy: { _ in }
        )

        let workersStarted = DispatchSemaphore(value: 0)
        let group = DispatchGroup()
        let queue = DispatchQueue.global(qos: .userInitiated)
        for _ in 0..<4 {
            group.enter()
            queue.async {
                defer { group.leave() }
                workersStarted.signal()
                for _ in 0..<250 {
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
        for _ in 0..<4 {
            XCTAssertEqual(workersStarted.wait(timeout: .now() + 5), .success)
        }
        manager.close()
        XCTAssertEqual(group.wait(timeout: .now() + 5), .success)
        XCTAssertTrue(manager.isClosed)
    }

    func testNativeHandleConcurrentCloseWaitsForDestroyCompletion() throws {
        let destroyEntered = DispatchSemaphore(value: 0)
        let allowDestroyExit = DispatchSemaphore(value: 0)
        defer { allowDestroyExit.signal() }
        let destroyFinished = LockedFlag(false)
        let secondCloseReturnedAfterDestroy = LockedFlag(false)

        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        try manager.register(
            id: "slow",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { DummyModel("slow") },
            destroy: { _ in
                destroyEntered.signal()
                _ = allowDestroyExit.wait(timeout: .now() + 5)
                destroyFinished.set(true)
            }
        )
        try manager.withLease(id: "slow", as: DummyModel.self) { _ in }

        let group = DispatchGroup()
        group.enter()
        DispatchQueue.global(qos: .userInitiated).async {
            defer { group.leave() }
            manager.close()
        }

        XCTAssertEqual(destroyEntered.wait(timeout: .now() + 5), .success)

        let secondCloserStarted = DispatchSemaphore(value: 0)
        group.enter()
        DispatchQueue.global(qos: .userInitiated).async {
            defer { group.leave() }
            secondCloserStarted.signal()
            manager.close()
            secondCloseReturnedAfterDestroy.set(destroyFinished.current)
        }

        XCTAssertEqual(secondCloserStarted.wait(timeout: .now() + 5), .success)
        Thread.sleep(forTimeInterval: 0.02)
        allowDestroyExit.signal()

        XCTAssertEqual(group.wait(timeout: .now() + 5), .success)
        XCTAssertTrue(destroyFinished.current)
        XCTAssertTrue(secondCloseReturnedAfterDestroy.current)
    }

    func testReentrantCloseFromLoadAndDestroyDoesNotDeadlock() throws {
        // Case 1: re-entrant close() inside load()
        let manager1Box = LockedBox<ResourceManager?>(nil)
        defer { manager1Box.set(nil) }
        let destroyCount1 = LockedCounter()
        let m1 = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        manager1Box.set(m1)
        try m1.register(
            id: "reentrant-load",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: {
                manager1Box.get()?.close()
                return DummyModel("loaded")
            },
            destroy: { _ in destroyCount1.increment() }
        )
        let lease = try m1.acquire(id: "reentrant-load", as: DummyModel.self)
        XCTAssertTrue(m1.isClosed)
        lease.close()
        XCTAssertEqual(destroyCount1.current, 1)

        // Case 2: re-entrant close() inside destroy() during unload()
        let manager2Box = LockedBox<ResourceManager?>(nil)
        defer { manager2Box.set(nil) }
        let destroyCount2 = LockedCounter()
        let m2 = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        manager2Box.set(m2)
        try m2.register(
            id: "reentrant-destroy",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { DummyModel("x") },
            destroy: { _ in
                destroyCount2.increment()
                manager2Box.get()?.close()
            }
        )
        try m2.withLease(id: "reentrant-destroy", as: DummyModel.self) { _ in }
        try m2.unload(id: "reentrant-destroy")
        XCTAssertTrue(m2.isClosed)
        XCTAssertEqual(destroyCount2.current, 1)
    }

    func testUnregisterSetEstimateAndManagerStatsEndToEnd() throws {
        final class ReentrantCaptureGuard: @unchecked Sendable {
            private let manager: ResourceManager
            private let observedUnlocked: LockedFlag
            private let deinitCounter: LockedCounter

            init(
                manager: ResourceManager,
                observedUnlocked: LockedFlag,
                deinitCounter: LockedCounter
            ) {
                self.manager = manager
                self.observedUnlocked = observedUnlocked
                self.deinitCounter = deinitCounter
            }

            deinit {
                if let snap = try? manager.memory(), snap.budgetBytes == 4 * 1024 * 1024 {
                    observedUnlocked.set(true)
                }
                deinitCounter.increment()
            }
        }

        struct TestFailure: Error {}

        let destroys = LockedCounter()
        let captureDeinits = LockedCounter()
        let observedUnlocked = LockedFlag()

        let manager = try AllocWarden.createManager(
            budgetBytes: 4 * 1024 * 1024,
            policy: .leastRecentlyUsed
        )
        defer { manager.close() }

        do {
            let guardObj = ReentrantCaptureGuard(
                manager: manager,
                observedUnlocked: observedUnlocked,
                deinitCounter: captureDeinits
            )
            try manager.register(
                id: "model",
                estimate: try MemoryEstimate(
                    residentBytes: 2 * 1024 * 1024,
                    workingExtraBytes: 512 * 1024
                ),
                load: {
                    _ = guardObj
                    return DummyModel("v1")
                },
                destroy: { _ in destroys.increment() }
            )
        }
        try manager.register(
            id: "other",
            estimate: try MemoryEstimate(
                residentBytes: 3 * 1024 * 1024,
                workingExtraBytes: 512 * 1024
            ),
            load: { DummyModel("other") },
            destroy: { _ in destroys.increment() }
        )
        try manager.register(
            id: "huge",
            estimate: try MemoryEstimate(residentBytes: 5 * 1024 * 1024),
            load: { DummyModel("huge") },
            destroy: { _ in }
        )
        try manager.register(
            id: "bad",
            estimate: try MemoryEstimate(residentBytes: 64 * 1024),
            load: { () throws -> DummyModel in throw TestFailure() },
            destroy: { _ in }
        )

        // setEstimate lowers and raises unloaded resources.
        let lowered = try MemoryEstimate(
            residentBytes: 1024 * 1024,
            initializationExtraBytes: 128 * 1024,
            workingExtraBytes: 64 * 1024
        )
        try manager.setEstimate(id: "model", estimate: lowered)
        XCTAssertEqual(try manager.estimate(id: "model"), lowered)

        let raised = try MemoryEstimate(
            residentBytes: 1536 * 1024,
            initializationExtraBytes: 256 * 1024,
            workingExtraBytes: 128 * 1024
        )
        try manager.setEstimate(id: "model", estimate: raised)
        XCTAssertEqual(try manager.estimate(id: "model"), raised)

        // Restore lowered estimate so subsequent LRU eviction math (1 MiB + 3.5 MiB > 4 MiB) holds.
        try manager.setEstimate(id: "model", estimate: lowered)
        XCTAssertEqual(try manager.estimate(id: "model"), lowered)

        // First acquire (cold load miss), busy checks while inUse, then warm hit.
        try manager.withLease(id: "model", as: DummyModel.self) { model in
            XCTAssertEqual(model.name, "v1")
            XCTAssertThrowsError(try manager.acquire(id: "model", as: DummyModel.self)) { err in
                XCTAssertEqual((err as? AllocWardenError)?.status, .busy)
            }
            XCTAssertThrowsError(try manager.unregister(id: "model")) { err in
                XCTAssertEqual((err as? AllocWardenError)?.status, .busy)
            }
            XCTAssertThrowsError(
                try manager.setEstimate(
                    id: "model",
                    estimate: try MemoryEstimate(residentBytes: 512 * 1024)
                )
            ) { err in
                XCTAssertEqual((err as? AllocWardenError)?.status, .busy)
            }
        }
        try manager.withLease(id: "model", as: DummyModel.self) { model in
            XCTAssertEqual(model.name, "v1")
        }

        // Ready (idle) resource rejects unregister and setEstimate with .busy.
        XCTAssertThrowsError(try manager.unregister(id: "model")) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .busy)
        }
        XCTAssertThrowsError(
            try manager.setEstimate(
                id: "model",
                estimate: try MemoryEstimate(residentBytes: 512 * 1024)
            )
        ) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .busy)
        }

        // Trigger budgetExceeded, loadFailed, and unknownResource rejections.
        XCTAssertThrowsError(try manager.acquire(id: "huge", as: DummyModel.self)) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .budgetExceeded)
        }
        XCTAssertThrowsError(try manager.acquire(id: "bad", as: DummyModel.self)) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .loadFailed)
        }
        XCTAssertThrowsError(try manager.acquire(id: "missing", as: DummyModel.self)) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .unknownResource)
        }

        // Acquiring "other" (3.5 MiB) evicts idle "model" (1 MiB) via LRU.
        try manager.withLease(id: "other", as: DummyModel.self) { model in
            XCTAssertEqual(model.name, "other")
        }
        XCTAssertEqual(destroys.current, 1)

        // Manual unload of "other" + unregister of unloaded "model" releases captured closures
        // outside manager locks.
        try manager.unload(id: "other")
        XCTAssertEqual(destroys.current, 2)

        XCTAssertEqual(captureDeinits.current, 0)
        try manager.unregister(id: "model")
        XCTAssertEqual(captureDeinits.current, 1)
        XCTAssertTrue(observedUnlocked.current)
        XCTAssertThrowsError(try manager.state(id: "model")) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .unknownResource)
        }

        // Re-registering "model" works with new estimate & factory; trimIdle evicts it.
        try manager.register(
            id: "model",
            estimate: try MemoryEstimate(residentBytes: 512 * 1024),
            load: { DummyModel("v2") },
            destroy: { _ in destroys.increment() }
        )
        try manager.withLease(id: "model", as: DummyModel.self) { model in
            XCTAssertEqual(model.name, "v2")
        }
        XCTAssertEqual(try manager.trimIdle(), 1)
        XCTAssertEqual(destroys.current, 3)

        // Trigger memoryPressure rejection.
        let adm = try manager.admission()
        _ = try manager.updateAdmission(expectedRevision: adm.revision, headroomBytes: 0)
        XCTAssertThrowsError(try manager.acquire(id: "model", as: DummyModel.self)) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .memoryPressure)
        }

        // Verify all 11 ResourceManagerStats counters.
        let stats = try manager.stats()
        XCTAssertEqual(stats.acquireHits, 1)
        XCTAssertEqual(stats.loadsSucceeded, 3)
        XCTAssertEqual(stats.loadsFailed, 1)
        XCTAssertEqual(stats.acquireMisses, stats.loadsSucceeded + stats.loadsFailed)
        XCTAssertEqual(stats.evictionsLRU, 1)
        XCTAssertEqual(stats.evictionsManual, 1)
        XCTAssertEqual(stats.evictionsTrim, 1)
        XCTAssertEqual(stats.rejectionsBusy, 1)
        XCTAssertEqual(stats.rejectionsBudget, 1)
        XCTAssertEqual(stats.rejectionsPressure, 1)
        XCTAssertEqual(stats.rejectionsUnknown, 1)

        // Validation errors for unregister and setEstimate.
        XCTAssertThrowsError(try manager.unregister(id: "")) { err in
            if case .invalidArgument = err as? AllocWardenError {} else {
                XCTFail("Expected .invalidArgument, got \(err)")
            }
        }
        XCTAssertThrowsError(try manager.unregister(id: "bad\0id")) { err in
            if case .invalidArgument = err as? AllocWardenError {} else {
                XCTFail("Expected .invalidArgument, got \(err)")
            }
        }
        XCTAssertThrowsError(try manager.unregister(id: "missing")) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .unknownResource)
        }
        XCTAssertThrowsError(
            try manager.setEstimate(id: "", estimate: try MemoryEstimate(residentBytes: 64))
        ) { err in
            if case .invalidArgument = err as? AllocWardenError {} else {
                XCTFail("Expected .invalidArgument, got \(err)")
            }
        }
        XCTAssertThrowsError(
            try manager.setEstimate(id: "bad\0id", estimate: try MemoryEstimate(residentBytes: 64))
        ) { err in
            if case .invalidArgument = err as? AllocWardenError {} else {
                XCTFail("Expected .invalidArgument, got \(err)")
            }
        }
        XCTAssertThrowsError(
            try manager.setEstimate(id: "missing", estimate: try MemoryEstimate(residentBytes: 64))
        ) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .unknownResource)
        }

        // Calibration with ResidentMemorySource.windowsProcessMemory.
        func winRss(_ ts: Int64, _ rss: UInt64) -> MemoryObservation {
            MemoryObservation(
                sampledAtNs: ts,
                residentBytes: rss,
                residentSource: .windowsProcessMemory,
                detail: .basic
            )
        }
        let cal = try AllocWarden.calibrateMemory(
            run: CalibrationRun(
                baseline: winRss(10, 100),
                loading: [winRss(20, 250)],
                resident: winRss(30, 200),
                working: [winRss(40, 230)]
            ),
            options: CalibrationOptions(metric: .rss, safetyMarginPercent: 0)
        )
        XCTAssertEqual(cal.error, .ok)
        XCTAssertEqual(
            cal.recommended,
            try MemoryEstimate(residentBytes: 100, initializationExtraBytes: 50, workingExtraBytes: 30)
        )

        // Failed register (.alreadyRegistered) also releases captured closures outside locks.
        let failCaptureDeinits = LockedCounter()
        let failObservedUnlocked = LockedFlag()
        do {
            let dupGuard = ReentrantCaptureGuard(
                manager: manager,
                observedUnlocked: failObservedUnlocked,
                deinitCounter: failCaptureDeinits
            )
            XCTAssertThrowsError(
                try manager.register(
                    id: "model",
                    estimate: try MemoryEstimate(residentBytes: 64 * 1024),
                    load: {
                        _ = dupGuard
                        return DummyModel("dup")
                    },
                    destroy: { _ in }
                )
            ) { err in
                XCTAssertEqual((err as? AllocWardenError)?.status, .alreadyRegistered)
            }
        }
        XCTAssertEqual(failCaptureDeinits.current, 1)
        XCTAssertTrue(failObservedUnlocked.current)

        // Unicode NFC vs NFD IDs have distinct UTF-8 bytes and must stay distinct in retention.
        let nfcID = "caf\u{00E9}"
        let nfdID = "cafe\u{0301}"
        XCTAssertEqual(nfcID, nfdID)
        XCTAssertNotEqual(Array(nfcID.utf8), Array(nfdID.utf8))
        try manager.register(
            id: nfcID,
            estimate: try MemoryEstimate(residentBytes: 64),
            load: { DummyModel("nfc") },
            destroy: { _ in }
        )
        try manager.register(
            id: nfdID,
            estimate: try MemoryEstimate(residentBytes: 64),
            load: { DummyModel("nfd") },
            destroy: { _ in }
        )
        try manager.unregister(id: nfcID)
        XCTAssertThrowsError(try manager.state(id: nfcID)) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .unknownResource)
        }
        XCTAssertEqual(try manager.state(id: nfdID), .unloaded)
        try manager.unregister(id: nfdID)

        // Closed manager rejects unregister, setEstimate, and stats with .handleClosed.
        manager.close()
        XCTAssertThrowsError(try manager.unregister(id: "model")) { err in
            if case .handleClosed = err as? AllocWardenError {} else {
                XCTFail("Expected .handleClosed, got \(err)")
            }
        }
        XCTAssertThrowsError(
            try manager.setEstimate(id: "model", estimate: try MemoryEstimate(residentBytes: 64))
        ) { err in
            if case .handleClosed = err as? AllocWardenError {} else {
                XCTFail("Expected .handleClosed, got \(err)")
            }
        }
        XCTAssertThrowsError(try manager.stats()) { err in
            if case .handleClosed = err as? AllocWardenError {} else {
                XCTFail("Expected .handleClosed, got \(err)")
            }
        }
    }

    func testMemoryPressureControllerLifecycleAndStatelessHysteresisGuard() throws {
        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        let probe = try AllocWarden.createMemoryProbe()
        defer { probe.close() }

        // PressureOptions validation rejects maxSampleAgeMs == 0 even when hysteresisBytes > 0.
        XCTAssertThrowsError(
            try PressureOptions(maxSampleAgeMs: 0, hysteresisBytes: 1024)
        ) { err in
            if case .invalidArgument = err as? AllocWardenError {} else {
                XCTFail("Expected .invalidArgument, got \(err)")
            }
        }

        // Stateless manager.refreshPressure must reject hysteresisBytes > 0.
        let hystOpts = try PressureOptions(
            safetyReserveBytes: 1024 * 1024,
            lowHeadroomBytes: 1024 * 1024,
            maxSampleAgeMs: 5_000,
            trimOnCritical: false,
            hysteresisBytes: 512 * 1024
        )
        XCTAssertThrowsError(try manager.refreshPressure(probe: probe, options: hystOpts)) { err in
            if case .invalidArgument = err as? AllocWardenError {} else {
                XCTFail("Expected .invalidArgument, got \(err)")
            }
        }

        // Stateful controller tracks lastPressure and closes idempotently.
        let controller = try AllocWarden.createPressureController(options: hystOpts)
        XCTAssertFalse(controller.isClosed)
        XCTAssertEqual(controller.options, hystOpts)
        XCTAssertEqual(try controller.lastPressure(), .unknown)

        let res = try controller.refresh(manager: manager, probe: probe)
        XCTAssertTrue(res.applied)
        XCTAssertEqual(try controller.lastPressure(), res.pressure)

        controller.close()
        controller.close()
        XCTAssertTrue(controller.isClosed)
        XCTAssertThrowsError(try controller.lastPressure()) { err in
            if case .handleClosed = err as? AllocWardenError {} else {
                XCTFail("Expected .handleClosed, got \(err)")
            }
        }
        XCTAssertThrowsError(try controller.refresh(manager: manager, probe: probe)) { err in
            if case .handleClosed = err as? AllocWardenError {} else {
                XCTFail("Expected .handleClosed, got \(err)")
            }
        }

        // Closed manager or closed probe passed to live controller throws .handleClosed.
        let liveCtrl = try AllocWarden.createPressureController()
        defer { liveCtrl.close() }

        let closedManager = try AllocWarden.createManager(budgetBytes: 8 * 1024 * 1024)
        closedManager.close()
        XCTAssertThrowsError(try liveCtrl.refresh(manager: closedManager, probe: probe)) { err in
            if case .handleClosed = err as? AllocWardenError {} else {
                XCTFail("Expected .handleClosed, got \(err)")
            }
        }

        let closedProbe = try AllocWarden.createMemoryProbe()
        closedProbe.close()
        XCTAssertThrowsError(try liveCtrl.refresh(manager: manager, probe: closedProbe)) { err in
            if case .handleClosed = err as? AllocWardenError {} else {
                XCTFail("Expected .handleClosed, got \(err)")
            }
        }
    }

    func testConcurrentRegisterUnregisterAcquireAndSetEstimate() throws {
        let resourceCount = 6
        let workerCount = 6
        let iterations = 80
        let liveCount = LockedCounter()
        let errors = LockedArray<String>()

        let manager = try AllocWarden.createManager(
            budgetBytes: 256 * 1024,
            policy: .leastRecentlyUsed
        )
        defer { manager.close() }

        for i in 0..<resourceCount {
            let id = "res-\(i)"
            try manager.register(
                id: id,
                estimate: try MemoryEstimate(residentBytes: 32 * 1024, workingExtraBytes: 8 * 1024),
                load: {
                    liveCount.increment()
                    return DummyModel(id)
                },
                destroy: { _ in liveCount.decrement() }
            )
        }

        let startGate = DispatchSemaphore(value: 0)
        let group = DispatchGroup()
        for worker in 0..<workerCount {
            group.enter()
            DispatchQueue.global(qos: .userInitiated).async {
                defer { group.leave() }
                _ = startGate.wait(timeout: .now() + 5)
                for iter in 0..<iterations {
                    let id = "res-\((worker + iter) % resourceCount)"
                    switch iter % 4 {
                    case 0, 1:
                        do {
                            try manager.withLease(id: id, as: DummyModel.self) { model in
                                if model.name != id {
                                    errors.append("Expected \(id), got \(model.name)")
                                }
                            }
                        } catch let err as AllocWardenError
                            where err.status == .busy || err.status == .budgetExceeded
                                || err.status == .unknownResource
                        {
                            break
                        } catch {
                            errors.append("Unexpected withLease error: \(error)")
                        }
                    case 2:
                        do {
                            try manager.unload(id: id)
                        } catch let err as AllocWardenError
                            where err.status == .busy || err.status == .unknownResource
                        {
                            break
                        } catch {
                            errors.append("Unexpected unload error: \(error)")
                        }
                        var unregistered = false
                        do {
                            try manager.unregister(id: id)
                            unregistered = true
                        } catch let err as AllocWardenError
                            where err.status == .busy || err.status == .unknownResource
                        {
                            unregistered = false
                        } catch {
                            errors.append("Unexpected unregister error: \(error)")
                        }
                        if unregistered {
                            do {
                                let est = try MemoryEstimate(
                                    residentBytes: 24 * 1024,
                                    workingExtraBytes: 8 * 1024
                                )
                                try manager.register(
                                    id: id,
                                    estimate: est,
                                    load: {
                                        liveCount.increment()
                                        return DummyModel(id)
                                    },
                                    destroy: { _ in liveCount.decrement() }
                                )
                            } catch let err as AllocWardenError
                                where err.status == .alreadyRegistered
                            {
                                break
                            } catch {
                                errors.append("Unexpected re-register error: \(error)")
                            }
                        }
                    default:
                        do {
                            try manager.unload(id: id)
                        } catch let err as AllocWardenError
                            where err.status == .busy || err.status == .unknownResource
                        {
                            break
                        } catch {
                            errors.append("Unexpected unload error: \(error)")
                        }
                        do {
                            let newRes = UInt64(16 + (iter % 3) * 8) * 1024
                            let est = try MemoryEstimate(
                                residentBytes: newRes,
                                workingExtraBytes: 8 * 1024
                            )
                            try manager.setEstimate(id: id, estimate: est)
                        } catch let err as AllocWardenError
                            where err.status == .busy || err.status == .unknownResource
                        {
                            break
                        } catch {
                            errors.append("Unexpected setEstimate error: \(error)")
                        }
                        do {
                            let s = try manager.stats()
                            if s.acquireMisses != s.loadsSucceeded + s.loadsFailed {
                                errors.append("Stats invariant violated: \(s)")
                            }
                        } catch {
                            errors.append("Unexpected stats error: \(error)")
                        }
                    }
                }
            }
        }

        for _ in 0..<workerCount {
            startGate.signal()
        }
        XCTAssertEqual(group.wait(timeout: .now() + 15), .success, "Concurrent workers timed out")
        XCTAssertTrue(errors.snapshot.isEmpty, "Concurrent errors: \(errors.snapshot)")

        _ = try manager.trimIdle()
        XCTAssertEqual(liveCount.current, 0)
    }

    func testRegisterCancellableValidationNilReturnAndUnregister() throws {
        let destroys = LockedCounter()
        let leakedToken = LockedBox<StopToken?>(nil)

        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }

        XCTAssertThrowsError(
            try manager.registerCancellable(
                id: "",
                estimate: try MemoryEstimate(residentBytes: 64),
                load: { _ in DummyModel("empty") }
            )
        ) { err in
            if case .invalidArgument = err as? AllocWardenError {} else {
                XCTFail("Expected .invalidArgument, got \(err)")
            }
        }
        XCTAssertThrowsError(
            try manager.registerCancellable(
                id: "bad\0id",
                estimate: try MemoryEstimate(residentBytes: 64),
                load: { _ in DummyModel("bad") }
            )
        ) { err in
            if case .invalidArgument = err as? AllocWardenError {} else {
                XCTFail("Expected .invalidArgument, got \(err)")
            }
        }

        try manager.registerCancellable(
            id: "cancellable",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { stop in
                leakedToken.set(stop)
                XCTAssertFalse(try stop.isStopRequested)
                return DummyModel("ok")
            },
            destroy: { _ in destroys.increment() }
        )
        XCTAssertThrowsError(
            try manager.registerCancellable(
                id: "cancellable",
                estimate: try MemoryEstimate(residentBytes: 1024),
                load: { _ in DummyModel("dup") }
            )
        ) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .alreadyRegistered)
        }

        try manager.withLease(id: "cancellable", as: DummyModel.self) { model in
            XCTAssertEqual(model.name, "ok")
        }
        if let token = leakedToken.get() {
            XCTAssertThrowsError(try token.isStopRequested) { err in
                XCTAssertEqual(err as? AllocWardenError, .stopTokenInvalidated)
            }
            XCTAssertThrowsError(try token.registerCallback {}) { err in
                XCTAssertEqual(err as? AllocWardenError, .stopTokenInvalidated)
            }
        } else {
            XCTFail("Expected StopToken to be passed to load")
        }

        try manager.unload(id: "cancellable")
        XCTAssertEqual(destroys.current, 1)
        try manager.unregister(id: "cancellable")

        try manager.registerCancellable(
            id: "returns-nil",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { _ -> DummyModel? in nil }
        )
        XCTAssertThrowsError(try manager.acquire(id: "returns-nil", as: DummyModel.self)) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .loadFailed)
        }
    }

    func testSharedLeasePinningAndEvictionWeightsEndToEnd() throws {
        let destroys = LockedCounter()
        let manager = try AllocWarden.createManager(budgetBytes: 100, policy: .leastRecentlyUsed)
        defer { manager.close() }

        try manager.register(
            id: "pinned-base",
            estimate: try MemoryEstimate(residentBytes: 40, workingExtraBytes: 5),
            load: { DummyModel("base") },
            destroy: { _ in destroys.increment() }
        )
        try manager.register(
            id: "heavy-keep",
            estimate: try MemoryEstimate(residentBytes: 30),
            load: { DummyModel("heavy") },
            destroy: { _ in destroys.increment() }
        )
        try manager.register(
            id: "light-cache",
            estimate: try MemoryEstimate(residentBytes: 30),
            load: { DummyModel("light") },
            destroy: { _ in destroys.increment() }
        )
        try manager.register(
            id: "incoming",
            estimate: try MemoryEstimate(residentBytes: 30),
            load: { DummyModel("incoming") },
            destroy: { _ in destroys.increment() }
        )

        XCTAssertFalse(try manager.isPinned(id: "pinned-base"))
        XCTAssertEqual(try manager.evictionWeight(id: "pinned-base"), 1)
        XCTAssertThrowsError(try manager.isPinned(id: "missing")) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .unknownResource)
        }
        XCTAssertThrowsError(try manager.evictionWeight(id: "missing")) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .unknownResource)
        }

        // Concurrent SharedResourceLease access and mutual exclusion with exclusive acquire.
        let sh1 = try manager.acquireShared(id: "pinned-base", as: DummyModel.self)
        let sh2 = try manager.acquireShared(id: "pinned-base", as: DummyModel.self)
        XCTAssertTrue(try sh1.get() === sh2.get())
        XCTAssertEqual(try manager.state(id: "pinned-base"), .inUse)
        XCTAssertEqual(try manager.memory().reservedBytes, 50)
        XCTAssertThrowsError(try manager.acquire(id: "pinned-base", as: DummyModel.self)) { err in
            XCTAssertEqual((err as? AllocWardenError)?.status, .busy)
        }
        sh1.close()
        XCTAssertThrowsError(try sh1.get()) { err in
            if case .handleClosed = err as? AllocWardenError {} else {
                XCTFail("Expected .handleClosed, got \(err)")
            }
        }
        XCTAssertEqual(try manager.state(id: "pinned-base"), .inUse)
        sh2.close()
        XCTAssertEqual(try manager.state(id: "pinned-base"), .ready)
        XCTAssertEqual(try manager.memory().reservedBytes, 40)

        // Type mismatch on acquireShared must not leak lease.
        XCTAssertThrowsError(try manager.acquireShared(id: "pinned-base", as: String.self)) { err in
            if case .typeMismatch = err as? AllocWardenError {} else {
                XCTFail("Expected .typeMismatch, got \(err)")
            }
        }
        XCTAssertEqual(try manager.state(id: "pinned-base"), .ready)

        // Pin "pinned-base" and assign eviction weights (heavy-keep=10 > light-cache=0).
        try manager.setPinned(id: "pinned-base", pinned: true)
        XCTAssertTrue(try manager.isPinned(id: "pinned-base"))
        try manager.setEvictionWeight(id: "heavy-keep", weight: 10)
        try manager.setEvictionWeight(id: "light-cache", weight: 0)
        XCTAssertEqual(try manager.evictionWeight(id: "heavy-keep"), 10)
        XCTAssertEqual(try manager.evictionWeight(id: "light-cache"), 0)

        try manager.withSharedLease(id: "heavy-keep", as: DummyModel.self) { _ in }
        try manager.withSharedLease(id: "light-cache", as: DummyModel.self) { _ in }

        // Incoming evicts lower-weight light-cache despite heavy-keep being older in LRU.
        try manager.withLease(id: "incoming", as: DummyModel.self) { model in
            XCTAssertEqual(model.name, "incoming")
        }
        XCTAssertEqual(try manager.state(id: "light-cache"), .unloaded)
        XCTAssertEqual(try manager.state(id: "heavy-keep"), .ready)
        XCTAssertEqual(try manager.state(id: "pinned-base"), .ready)

        // trimIdle skips pinned resource.
        XCTAssertEqual(try manager.trimIdle(), 2)
        XCTAssertEqual(try manager.state(id: "pinned-base"), .ready)
        try manager.setPinned(id: "pinned-base", pinned: false)
        XCTAssertEqual(try manager.trimIdle(), 1)
        XCTAssertEqual(destroys.current, 4)

        // SharedResourceLease can safely outlive manager.close().
        let m2 = try AllocWarden.createManager(budgetBytes: 100)
        let outliveDestroys = LockedCounter()
        try m2.register(
            id: "weights",
            estimate: try MemoryEstimate(residentBytes: 20, workingExtraBytes: 5),
            load: { DummyModel("shared-outlive") },
            destroy: { _ in outliveDestroys.increment() }
        )
        let s1 = try m2.acquireShared(id: "weights", as: DummyModel.self)
        let s2 = try m2.acquireShared(id: "weights", as: DummyModel.self)
        m2.close()
        XCTAssertEqual(outliveDestroys.current, 0)
        XCTAssertEqual(try s1.get().name, "shared-outlive")
        s1.close()
        XCTAssertEqual(outliveDestroys.current, 0)
        s2.close()
        XCTAssertEqual(outliveDestroys.current, 1)
    }
}

import Dispatch
import Foundation
import XCTest

@testable import AllocWarden

final class TaskSchedulerConcurrencyTests: XCTestCase {
    func testAsyncExecuteRunsTaskAndReturnsTypedValue() async throws {
        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "llm",
            estimate: try MemoryEstimate(residentBytes: 2 * 1024 * 1024),
            load: { FakeEngine("gemma") },
            destroy: { _ in }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 2, maxPendingTasks: 16)
        )
        defer { scheduler.close() }

        let sawStopRequested = LockedFlag(true)
        let outcome: TaskOutcome<String> = try await scheduler.execute(
            resourceID: "llm",
            as: FakeEngine.self,
            priority: .high
        ) { engine, stop in
            sawStopRequested.set(try stop.isStopRequested)
            return "generated-by-\(engine.label)"
        }

        XCTAssertFalse(sawStopRequested.current)
        XCTAssertEqual(outcome.value, "generated-by-gemma")
        XCTAssertEqual(try outcome.get(), "generated-by-gemma")
    }

    func testTaskCancellationPropagatesViaNativeStopCallbackAndThrowsCancellationError() async throws {
        let started = DispatchSemaphore(value: 0)
        let stopFired = DispatchSemaphore(value: 0)
        let sawStop = LockedFlag()

        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "llm",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { FakeEngine("cancel-test") },
            destroy: { _ in }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 8)
        )
        defer { scheduler.close() }

        let waitSucceeded = LockedFlag(false)
        let stopRequestedAfterSignal = LockedFlag(false)
        let swiftTask = Task<TaskOutcome<String>, any Error> {
            try await scheduler.execute(resourceID: "llm", as: FakeEngine.self) { _, stop in
                let reg = try stop.registerCallback {
                    sawStop.set(true)
                    stopFired.signal()
                }
                defer { reg.close() }
                started.signal()
                waitSucceeded.set(stopFired.wait(timeout: .now() + 5) == .success)
                stopRequestedAfterSignal.set(try stop.isStopRequested)
                return "should-be-cancelled"
            }
        }

        XCTAssertEqual(started.wait(timeout: .now() + 5), .success)
        swiftTask.cancel()
        do {
            let outcome = try await swiftTask.value
            XCTFail("Expected CancellationError, got \(outcome)")
        } catch is CancellationError {
            // Expected unified cancellation semantics.
        }
        XCTAssertTrue(sawStop.current)
        XCTAssertTrue(waitSucceeded.current)
        XCTAssertTrue(stopRequestedAfterSignal.current)
    }

    func testPreCancelledTaskDoesNotSubmitOrphanedNativeTask() async throws {
        let executed = LockedCounter()

        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "llm",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { FakeEngine("pre-cancel") },
            destroy: { _ in }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 8)
        )
        defer { scheduler.close() }

        let cancelledTask = Task<Void, any Error> {
            while !Task.isCancelled {
                await Task.yield()
            }
            _ = try await scheduler.execute(resourceID: "llm", as: FakeEngine.self) { _, _ in
                executed.increment()
            }
        }
        cancelledTask.cancel()

        do {
            _ = try await cancelledTask.value
            XCTFail("Expected CancellationError")
        } catch is CancellationError {
            // Expected.
        }
        XCTAssertEqual(executed.current, 0)
    }

    func testHighConcurrencyAwaitDoesNotStarveCooperativePool() async throws {
        let manager = try AllocWarden.createManager(budgetBytes: 32 * 1024 * 1024)
        defer { manager.close() }
        for i in 0..<4 {
            try manager.register(
                id: "m\(i)",
                estimate: try MemoryEstimate(residentBytes: 1024),
                load: { FakeEngine("e\(i)") },
                destroy: { _ in }
            )
        }

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 4, maxPendingTasks: 128)
        )
        defer { scheduler.close() }

        let results = try await withThrowingTaskGroup(of: (Int, Int).self) { group in
            for i in 0..<64 {
                group.addTask {
                    let outcome: TaskOutcome<Int> = try await scheduler.execute(
                        resourceID: "m\(i % 4)",
                        as: FakeEngine.self
                    ) { _, _ in
                        i
                    }
                    return (i, try outcome.get())
                }
            }
            var collected: [(Int, Int)] = []
            for try await pair in group {
                collected.append(pair)
            }
            return collected
        }
        XCTAssertEqual(results.count, 64)
        for (expected, actual) in results {
            XCTAssertEqual(actual, expected)
        }
    }

    func testCallbackExceptionPreservesCauseAndRejectsOkStatusTrick() async throws {
        struct CustomError: Error, Equatable, Sendable {
            let code: Int
        }

        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "llm",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { FakeEngine("fail") },
            destroy: { _ in }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 8)
        )
        defer { scheduler.close() }

        let outcome1: TaskOutcome<String> = try await scheduler.execute(
            resourceID: "llm",
            as: FakeEngine.self
        ) { _, _ in
            throw CustomError(code: 42)
        }
        if case let .failed(status, cause) = outcome1 {
            XCTAssertEqual(status, .internalError)
            XCTAssertEqual(cause as? CustomError, CustomError(code: 42))
        } else {
            XCTFail("Expected .failed, got \(outcome1)")
        }
        XCTAssertThrowsError(try outcome1.get()) { error in
            XCTAssertEqual(error as? CustomError, CustomError(code: 42))
        }

        let outcome2: TaskOutcome<String> = try await scheduler.execute(
            resourceID: "llm",
            as: FakeEngine.self
        ) { _, _ in
            throw AllocWardenError.status(.ok, operation: "bogus")
        }
        if case let .failed(status, _) = outcome2 {
            XCTAssertEqual(status, .internalError)
        } else {
            XCTFail("Expected .failed, got \(outcome2)")
        }
    }

    func testUnknownResourceQueueFullAndTypeMismatchOutcomes() async throws {
        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "llm",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { FakeEngine("typed") },
            destroy: { _ in }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 1)
        )
        defer { scheduler.close() }

        // 1. Unknown resource -> .resourceUnavailable(.unknownResource)
        let missing: TaskOutcome<Int> = try await scheduler.execute(
            resourceID: "missing",
            as: FakeEngine.self
        ) { _, _ in 1 }
        if case let .resourceUnavailable(status) = missing {
            XCTAssertEqual(status, .unknownResource)
        } else {
            XCTFail("Expected .resourceUnavailable(.unknownResource), got \(missing)")
        }

        // 2. Type mismatch in execute -> .failed with .typeMismatch cause
        let mismatch: TaskOutcome<Int> = try await scheduler.execute(
            resourceID: "llm",
            as: String.self
        ) { _, _ in 1 }
        if case let .failed(status, cause) = mismatch {
            XCTAssertEqual(status, .internalError)
            guard case .typeMismatch = cause as? AllocWardenError else {
                XCTFail("Expected .typeMismatch cause, got \(String(describing: cause))")
                return
            }
        } else {
            XCTFail("Expected .failed, got \(mismatch)")
        }

        // 3. QueueFull when worker is busy and pending queue (size 1) is full
        let blockerStarted = DispatchSemaphore(value: 0)
        let releaseBlocker = DispatchSemaphore(value: 0)
        defer { releaseBlocker.signal() }

        let blocker = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { _, _ in
            blockerStarted.signal()
            _ = releaseBlocker.wait(timeout: .now() + 5)
            return 1
        }
        defer { blocker.close() }
        XCTAssertEqual(blockerStarted.wait(timeout: .now() + 5), .success)

        let queued = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { _, _ in 2 }
        defer { queued.close() }
        let overflowed = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { _, _ in 3 }
        defer { overflowed.close() }

        let overflowOutcome = await overflowed.value()
        guard case .queueFull = overflowOutcome else {
            XCTFail("Expected .queueFull, got \(overflowOutcome)")
            return
        }

        releaseBlocker.signal()
        let blockerOutcome = await blocker.value()
        let queuedOutcome = await queued.value()
        XCTAssertEqual(try blockerOutcome.get(), 1)
        XCTAssertEqual(try queuedOutcome.get(), 2)
    }

    func testScheduledTaskPollAwaitBlockingTimeoutAndCancel() throws {
        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "llm",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { FakeEngine("poll") }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 8)
        )
        defer { scheduler.close() }

        let entered = DispatchSemaphore(value: 0)
        let release = DispatchSemaphore(value: 0)
        defer { release.signal() }
        let running = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { _, _ in
            entered.signal()
            _ = release.wait(timeout: .now() + 5)
            return 7
        }
        defer { running.close() }
        XCTAssertEqual(entered.wait(timeout: .now() + 5), .success)

        XCTAssertNil(try running.poll())
        XCTAssertNil(try running.awaitBlocking(timeoutMs: 10))

        let pending = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { _, _ in 8 }
        defer { pending.close() }
        XCTAssertTrue(try pending.cancel())
        XCTAssertFalse(try pending.cancel())
        let cancelledOutcome = try pending.awaitBlocking()
        guard case .cancelled = cancelledOutcome else {
            XCTFail("Expected .cancelled, got \(String(describing: cancelledOutcome))")
            release.signal()
            return
        }

        release.signal()
        let doneOutcome = try running.awaitBlocking()
        XCTAssertEqual(doneOutcome?.value, 7)
        XCTAssertFalse(try running.cancel())
    }

    func testStopTokenInvalidateWaitsForConcurrentRegistrationCloseAndReentrantClose() async throws {
        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "llm",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { FakeEngine("race") },
            destroy: { _ in }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 8)
        )
        defer { scheduler.close() }

        // 1. Concurrent reg.close() racing with token.invalidate() across 40 iterations (TSan gate)
        for _ in 0..<40 {
            let regReady = DispatchSemaphore(value: 0)
            let racerDone = DispatchSemaphore(value: 0)
            let sharedReg = LockedBox<StopCallbackRegistration?>(nil)
            let sharedToken = LockedBox<StopToken?>(nil)

            DispatchQueue.global(qos: .userInitiated).async {
                defer { racerDone.signal() }
                guard regReady.wait(timeout: .now() + 5) == .success else { return }
                sharedReg.get()?.close()
            }

            let outcome: TaskOutcome<Int> = try await scheduler.execute(
                resourceID: "llm",
                as: FakeEngine.self
            ) { _, stop in
                sharedToken.set(stop)
                let reg = try stop.registerCallback {}
                sharedReg.set(reg)
                regReady.signal()
                return 1
            }
            XCTAssertEqual(racerDone.wait(timeout: .now() + 5), .success)
            XCTAssertEqual(outcome.value, 1)

            // Post-callback StopToken access must throw .stopTokenInvalidated
            if let token = sharedToken.get() {
                XCTAssertThrowsError(try token.isStopRequested) { error in
                    XCTAssertEqual(error as? AllocWardenError, .stopTokenInvalidated)
                }
                XCTAssertThrowsError(try token.registerCallback {}) { error in
                    XCTAssertEqual(error as? AllocWardenError, .stopTokenInvalidated)
                }
            }
        }

        // 2. Re-entrant reg.close() invoked from inside onStop() must NOT self-deadlock.
        let started = DispatchSemaphore(value: 0)
        let callbackDone = DispatchSemaphore(value: 0)
        let callbackWaitOk = LockedFlag(false)
        let regBox = LockedBox<StopCallbackRegistration?>(nil)
        defer { regBox.set(nil) }

        let task = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { _, stop in
            let reg = try stop.registerCallback {
                regBox.get()?.close()
                callbackDone.signal()
            }
            regBox.set(reg)
            started.signal()
            callbackWaitOk.set(callbackDone.wait(timeout: .now() + 5) == .success)
            return 0
        }
        defer { task.close() }
        XCTAssertEqual(started.wait(timeout: .now() + 5), .success)
        XCTAssertTrue(try task.cancel())
        let cancelOutcome = await task.value()
        guard case .cancelled = cancelOutcome else {
            XCTFail("Expected .cancelled, got \(cancelOutcome)")
            return
        }
        XCTAssertTrue(callbackWaitOk.current)
    }

    func testSchedulerCloseDoesNotDeadlockWhenWorkerTouchesScheduler() throws {
        let started = DispatchSemaphore(value: 0)
        let allowTouch = DispatchSemaphore(value: 0)
        let closerDone = DispatchSemaphore(value: 0)
        let sawClosed = LockedFlag()

        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "llm",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { FakeEngine("close-race") },
            destroy: { _ in }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 8)
        )
        let allowTouchOk = LockedFlag(false)
        let workerSawStop = LockedFlag(false)
        let task = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { _, stop in
            started.signal()
            allowTouchOk.set(allowTouch.wait(timeout: .now() + 5) == .success)
            let deadline = Date().addingTimeInterval(5)
            while !scheduler.isClosed && Date() < deadline {
                Thread.sleep(forTimeInterval: 0.001)
            }
            do {
                try scheduler.requestStop()
            } catch let error as AllocWardenError {
                if case .handleClosed = error {
                    sawClosed.set(true)
                }
            }
            workerSawStop.set(try stop.isStopRequested)
            return 0
        }

        XCTAssertEqual(started.wait(timeout: .now() + 5), .success)
        DispatchQueue.global(qos: .userInitiated).async {
            scheduler.close()
            closerDone.signal()
        }
        allowTouch.signal()
        XCTAssertEqual(closerDone.wait(timeout: .now() + 5), .success, "scheduler.close() deadlocked")
        XCTAssertTrue(allowTouchOk.current)
        XCTAssertTrue(sawClosed.current)
        XCTAssertTrue(workerSawStop.current)
        task.close()
    }

    func testSchedulerCanOutliveManagerCloseAndReleasesClosureAfterCompletion() throws {
        let destroys = LockedCounter()
        let capturedDeinit = LockedCounter()

        final class CapturedPayload: @unchecked Sendable {
            let counter: LockedCounter
            init(_ counter: LockedCounter) { self.counter = counter }
            deinit { counter.increment() }
        }

        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        try manager.register(
            id: "llm",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { FakeEngine("outlive") },
            destroy: { _ in destroys.increment() }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 4)
        )
        manager.close()

        let task: ScheduledTask<String>
        do {
            let payload = CapturedPayload(capturedDeinit)
            task = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { engine, _ in
                _ = payload
                return engine.label
            }
        }
        let outcome = try task.awaitBlocking()
        XCTAssertEqual(outcome?.value, "outlive")
        // CRIT-03 regression: captured closure payload must be released even while task handle lives.
        XCTAssertEqual(capturedDeinit.current, 1)
        task.close()

        try scheduler.requestStop()
        for _ in 0..<500 {
            let rejected = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { _, _ in 1 }
            let res = try rejected.awaitBlocking()
            guard case .stopped = res else {
                XCTFail("Expected .stopped, got \(String(describing: res))")
                return
            }
            rejected.close()
        }

        scheduler.close()
        XCTAssertEqual(destroys.current, 1)
    }

    func testSchedulerStatsTracksDispatchedOutcomesAndQueueWait() async throws {
        struct BoomError: Error {}

        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "llm",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { FakeEngine("stats") },
            destroy: { _ in }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 2)
        )
        defer { scheduler.close() }

        let blockerStarted = AsyncSignal()
        let releaseBlocker = DispatchSemaphore(value: 0)
        defer { releaseBlocker.signal() }

        let blocker = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { engine, _ in
            blockerStarted.signal()
            _ = releaseBlocker.wait(timeout: .now() + 5)
            return engine.label
        }
        defer { blocker.close() }
        await blockerStarted.wait()

        // Fill pending queue (2) and trigger queueFull (3rd pending).
        let queuedCancel = try scheduler.submit(
            resourceID: "llm",
            as: FakeEngine.self,
            priority: .low
        ) { engine, _ in engine.label }
        defer { queuedCancel.close() }

        let queuedRun = try scheduler.submit(
            resourceID: "llm",
            as: FakeEngine.self,
            priority: .high
        ) { engine, _ in engine.label }
        defer { queuedRun.close() }

        let overflow = try scheduler.submit(
            resourceID: "llm",
            as: FakeEngine.self
        ) { engine, _ in engine.label }
        defer { overflow.close() }
        if case .queueFull = await overflow.value() {} else {
            XCTFail("Expected .queueFull")
        }

        // Cancel one pending task and let queuedRun accumulate measurable queue wait time.
        XCTAssertTrue(try queuedCancel.cancel())
        if case .cancelled = await queuedCancel.value() {} else {
            XCTFail("Expected .cancelled for queued task")
        }
        try await Task.sleep(nanoseconds: 5_000_000)

        releaseBlocker.signal()
        if case .completed = await blocker.value() {} else {
            XCTFail("Expected .completed for blocker")
        }
        if case .completed = await queuedRun.value() {} else {
            XCTFail("Expected .completed for queuedRun")
        }

        // ResourceUnavailable and Failed outcomes.
        let missing = try await scheduler.execute(
            resourceID: "missing",
            as: FakeEngine.self
        ) { engine, _ in engine.label }
        if case .resourceUnavailable = missing {} else {
            XCTFail("Expected .resourceUnavailable")
        }

        let failed: TaskOutcome<String> = try await scheduler.execute(
            resourceID: "llm",
            as: FakeEngine.self
        ) { _, _ in throw BoomError() }
        if case .failed = failed {} else {
            XCTFail("Expected .failed")
        }

        // Running task + queued pending task cancelled via requestStop(), followed by Stopped.
        let runningStarted = AsyncSignal()
        let runningStop = DispatchSemaphore(value: 0)
        defer { runningStop.signal() }
        let running = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { engine, stop in
            let reg = try stop.registerCallback { runningStop.signal() }
            defer { reg.close() }
            runningStarted.signal()
            _ = runningStop.wait(timeout: .now() + 5)
            return engine.label
        }
        defer { running.close() }
        await runningStarted.wait()

        let drainedPending = try scheduler.submit(
            resourceID: "llm",
            as: FakeEngine.self
        ) { engine, _ in engine.label }
        defer { drainedPending.close() }

        try scheduler.requestStop()
        if case .cancelled = await running.value() {} else {
            XCTFail("Expected .cancelled for running task on requestStop")
        }
        if case .cancelled = await drainedPending.value() {} else {
            XCTFail("Expected .cancelled for pending task drained by requestStop")
        }

        let stopped = try await scheduler.execute(
            resourceID: "llm",
            as: FakeEngine.self
        ) { engine, _ in engine.label }
        if case .stopped = stopped {} else {
            XCTFail("Expected .stopped after requestStop")
        }

        let stats = try scheduler.stats()
        XCTAssertEqual(stats.submitted, 9)
        XCTAssertEqual(stats.dispatched, 5)
        XCTAssertEqual(stats.completed, 2)
        XCTAssertEqual(stats.cancelled, 3)
        XCTAssertEqual(stats.resourceUnavailable, 1)
        XCTAssertEqual(stats.failed, 1)
        XCTAssertEqual(stats.queueFull, 1)
        XCTAssertEqual(stats.stopped, 1)
        XCTAssertEqual(stats.pendingCurrent, 0)
        XCTAssertEqual(stats.runningCurrent, 0)
        XCTAssertEqual(stats.pendingPeak, 2)
        XCTAssertGreaterThan(stats.maxQueueWaitNs, 0)
        XCTAssertGreaterThanOrEqual(stats.totalQueueWaitNs, stats.maxQueueWaitNs)

        scheduler.close()
        XCTAssertThrowsError(try scheduler.stats()) { err in
            if case .handleClosed = err as? AllocWardenError {} else {
                XCTFail("Expected .handleClosed after scheduler.close(), got \(err)")
            }
        }
    }

    func testCancellableResourceFactoryAbortsMidLoadOnTaskCancel() async throws {
        let loadStarted = AsyncSignal()
        let stopFired = DispatchSemaphore(value: 0)
        defer { stopFired.signal() }
        let loadCalls = LockedCounter()
        let bodyCalls = LockedCounter()
        let blockFirstLoad = LockedFlag(true)

        let manager = try AllocWarden.createManager(budgetBytes: 32 * 1024 * 1024)
        defer { manager.close() }

        try manager.registerCancellable(
            id: "heavy-model",
            estimate: try MemoryEstimate(
                residentBytes: 4 * 1024 * 1024,
                initializationExtraBytes: 2 * 1024 * 1024,
                workingExtraBytes: 1 * 1024 * 1024
            ),
            load: { stop -> FakeEngine? in
                loadCalls.increment()
                if blockFirstLoad.current {
                    let reg = try stop.registerCallback { stopFired.signal() }
                    defer { reg.close() }
                    loadStarted.signal()
                    _ = stopFired.wait(timeout: .now() + 5)
                    if try stop.isStopRequested {
                        return nil
                    }
                }
                return FakeEngine("loaded-ok")
            },
            destroy: { _ in }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 8)
        )
        defer { scheduler.close() }

        let swiftTask = Task<TaskOutcome<String>, any Error> {
            try await scheduler.execute(resourceID: "heavy-model", as: FakeEngine.self) { engine, _ in
                bodyCalls.increment()
                return engine.label
            }
        }

        await loadStarted.wait()
        XCTAssertEqual(try manager.state(id: "heavy-model"), .loading)
        swiftTask.cancel()
        do {
            let unexpected = try await swiftTask.value
            XCTFail("Expected CancellationError, got \(unexpected)")
        } catch is CancellationError {
            // Expected.
        }

        XCTAssertEqual(try manager.state(id: "heavy-model"), .unloaded)
        XCTAssertEqual(try manager.memory().reservedBytes, 0)
        XCTAssertEqual(loadCalls.current, 1)
        XCTAssertEqual(bodyCalls.current, 0)

        blockFirstLoad.set(false)
        let ok: TaskOutcome<String> = try await scheduler.execute(
            resourceID: "heavy-model",
            as: FakeEngine.self
        ) { engine, _ in
            bodyCalls.increment()
            return engine.label
        }
        XCTAssertEqual(try ok.get(), "loaded-ok")
        XCTAssertEqual(loadCalls.current, 2)
        XCTAssertEqual(bodyCalls.current, 1)
    }

    func testPriorityAgingPreventsLowPriorityStarvationUnderHighSubmissions() async throws {
        let blockerStarted = AsyncSignal()
        let releaseBlocker = DispatchSemaphore(value: 0)
        defer { releaseBlocker.signal() }
        let executionOrder = LockedArray<String>()

        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        try manager.register(
            id: "llm",
            estimate: try MemoryEstimate(residentBytes: 1024),
            load: { FakeEngine("aging") },
            destroy: { _ in }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(
                maxConcurrentTasks: 1,
                maxPendingTasks: 16,
                agingIntervalMs: 15
            )
        )
        defer { scheduler.close() }

        let blocker = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { _, _ in
            blockerStarted.signal()
            _ = releaseBlocker.wait(timeout: .now() + 5)
            return 0
        }
        defer { blocker.close() }
        await blockerStarted.wait()

        let agedLow = try scheduler.submit(
            resourceID: "llm",
            as: FakeEngine.self,
            priority: .low
        ) { _, _ in
            executionOrder.append("low")
            return 1
        }
        defer { agedLow.close() }

        // Wait > 2 * agingIntervalMs so .low ages to effective .high with earlier enqueue_seq.
        try await Task.sleep(nanoseconds: 45_000_000)

        let freshHigh = try scheduler.submit(
            resourceID: "llm",
            as: FakeEngine.self,
            priority: .high
        ) { _, _ in
            executionOrder.append("high")
            return 2
        }
        defer { freshHigh.close() }

        releaseBlocker.signal()
        let blockerVal = try await blocker.value().get()
        let agedLowVal = try await agedLow.value().get()
        let freshHighVal = try await freshHigh.value().get()
        XCTAssertEqual(blockerVal, 0)
        XCTAssertEqual(agedLowVal, 1)
        XCTAssertEqual(freshHighVal, 2)
        XCTAssertEqual(executionOrder.snapshot, ["low", "high"])
    }

    func testMultiResourceTasksAcquireDeterministicallyPreserveOrderAndAvoidDeadlocks() async throws {
        final class LoraAdapter: @unchecked Sendable {
            let tag: String
            init(_ tag: String) { self.tag = tag }
        }

        let loadOrder = LockedArray<String>()
        let manager = try AllocWarden.createManager(budgetBytes: 32 * 1024 * 1024)
        defer { manager.close() }

        try manager.register(
            id: "base-llm",
            estimate: try MemoryEstimate(residentBytes: 4 * 1024 * 1024),
            load: {
                loadOrder.append("base-llm")
                return FakeEngine("base-4b")
            },
            destroy: { _ in }
        )
        try manager.register(
            id: "lora-pl",
            estimate: try MemoryEstimate(residentBytes: 1 * 1024 * 1024),
            load: {
                loadOrder.append("lora-pl")
                return LoraAdapter("polish")
            },
            destroy: { _ in }
        )

        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 4, maxPendingTasks: 64)
        )
        defer { scheduler.close() }

        XCTAssertThrowsError(try scheduler.submitMulti(resourceIDs: []) { _, _ in 0 }) { err in
            if case .invalidArgument = err as? AllocWardenError {} else {
                XCTFail("Expected .invalidArgument, got \(err)")
            }
        }
        XCTAssertThrowsError(try scheduler.submitMulti(resourceIDs: ["base-llm", ""]) { _, _ in 0 }) {
            err in
            if case .invalidArgument = err as? AllocWardenError {} else {
                XCTFail("Expected .invalidArgument, got \(err)")
            }
        }
        XCTAssertThrowsError(
            try scheduler.submitMulti(resourceIDs: ["base-llm", "base-llm"]) { _, _ in 0 }
        ) { err in
            if case .invalidArgument = err as? AllocWardenError {} else {
                XCTFail("Expected .invalidArgument, got \(err)")
            }
        }

        let pairOutcome: TaskOutcome<String> = try await scheduler.executePair(
            firstResourceID: "lora-pl",
            secondResourceID: "base-llm",
            as: LoraAdapter.self,
            and: FakeEngine.self,
            priority: .high
        ) { adapter, engine, stop in
            XCTAssertFalse(try stop.isStopRequested)
            return "\(adapter.tag)+\(engine.label)"
        }
        XCTAssertEqual(try pairOutcome.get(), "polish+base-4b")
        XCTAssertEqual(loadOrder.snapshot, ["base-llm", "lora-pl"])

        let mismatch: TaskOutcome<String> = try await scheduler.executePair(
            firstResourceID: "base-llm",
            secondResourceID: "lora-pl",
            as: String.self,
            and: LoraAdapter.self
        ) { _, _, _ in "nope" }
        if case let .failed(_, cause) = mismatch {
            guard case .typeMismatch = cause as? AllocWardenError else {
                XCTFail("Expected .typeMismatch cause, got \(String(describing: cause))")
                return
            }
        } else {
            XCTFail("Expected .failed, got \(mismatch)")
        }

        let missing: TaskOutcome<Int> = try await scheduler.executeMulti(
            resourceIDs: ["base-llm", "missing"]
        ) { _, _ in 0 }
        if case let .resourceUnavailable(status) = missing {
            XCTAssertEqual(status, .unknownResource)
        } else {
            XCTFail("Expected .resourceUnavailable(.unknownResource), got \(missing)")
        }
        XCTAssertEqual(try manager.state(id: "base-llm"), .ready)

        let results = try await withThrowingTaskGroup(of: Int.self) { group in
            for i in 1...32 {
                group.addTask {
                    let ids = (i % 2 == 0) ? ["base-llm", "lora-pl"] : ["lora-pl", "base-llm"]
                    let outcome: TaskOutcome<Int> = try await scheduler.executeMulti(
                        resourceIDs: ids
                    ) { resources, _ in
                        XCTAssertEqual(resources.count, 2)
                        return i
                    }
                    return try outcome.get()
                }
            }
            var sum = 0
            for try await v in group {
                sum += v
            }
            return sum
        }
        XCTAssertEqual(results, 32 * 33 / 2)
    }
}

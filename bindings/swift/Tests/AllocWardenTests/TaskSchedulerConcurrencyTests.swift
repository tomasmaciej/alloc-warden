import Dispatch
import Foundation
import XCTest

@testable import AllocWarden

private final class FakeEngine: @unchecked Sendable {
    let label: String
    init(_ label: String) {
        self.label = label
    }
}

private final class LockedFlag: @unchecked Sendable {
    private let lock = NSLock()
    private var value: Bool = false

    func set(_ newValue: Bool) {
        lock.lock()
        value = newValue
        lock.unlock()
    }

    var current: Bool {
        lock.lock()
        let v = value
        lock.unlock()
        return v
    }
}

private final class LockedCounter: @unchecked Sendable {
    private let lock = NSLock()
    private var value: Int = 0

    @discardableResult
    func increment() -> Int {
        lock.lock()
        value += 1
        let v = value
        lock.unlock()
        return v
    }

    var current: Int {
        lock.lock()
        let v = value
        lock.unlock()
        return v
    }
}

private final class LockedBox<T>: @unchecked Sendable {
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

        let outcome: TaskOutcome<String> = try await scheduler.execute(
            resourceID: "llm",
            as: FakeEngine.self,
            priority: .high
        ) { engine, stop in
            XCTAssertFalse(try stop.isStopRequested)
            return "generated-by-\(engine.label)"
        }

        if case let .completed(value) = outcome {
            XCTAssertEqual(value, "generated-by-gemma")
        } else {
            XCTFail("Expected .completed, got \(outcome)")
        }
    }

    func testTaskCancellationPropagatesViaNativeStopCallback() async throws {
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

        let swiftTask = Task<TaskOutcome<String>, any Error> {
            try await scheduler.execute(resourceID: "llm", as: FakeEngine.self) { _, stop in
                let reg = try stop.registerCallback {
                    sawStop.set(true)
                    stopFired.signal()
                }
                defer { reg.close() }
                started.signal()
                _ = stopFired.wait(timeout: .now() + 5)
                XCTAssertTrue(try stop.isStopRequested)
                return "should-be-cancelled"
            }
        }

        XCTAssertEqual(started.wait(timeout: .now() + 5), .success)
        swiftTask.cancel()
        let outcome = try await swiftTask.value
        guard case .cancelled = outcome else {
            XCTFail("Expected .cancelled, got \(outcome)")
            return
        }
        XCTAssertTrue(sawStop.current)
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

        let completedCount = try await withThrowingTaskGroup(of: Int.self) { group in
            for i in 0..<64 {
                group.addTask {
                    let outcome: TaskOutcome<Int> = try await scheduler.execute(
                        resourceID: "m\(i % 4)",
                        as: FakeEngine.self
                    ) { _, _ in
                        i
                    }
                    if case let .completed(value) = outcome {
                        XCTAssertEqual(value, i)
                        return 1
                    }
                    XCTFail("Unexpected outcome: \(outcome)")
                    return 0
                }
            }
            var total = 0
            for try await n in group {
                total += n
            }
            return total
        }
        XCTAssertEqual(completedCount, 64)
    }

    func testCallbackExceptionPreservesCauseAndRejectsOkStatusTrick() async throws {
        struct CustomError: Error, Equatable {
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

        // Even if someone constructs .status(.ok, ...) directly and throws it, it must map to .failed.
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

    func testUnknownResourceProducesResourceUnavailable() async throws {
        let manager = try AllocWarden.createManager(budgetBytes: 16 * 1024 * 1024)
        defer { manager.close() }
        let scheduler = try manager.createScheduler(
            options: try SchedulerOptions(maxConcurrentTasks: 1, maxPendingTasks: 8)
        )
        defer { scheduler.close() }

        let outcome: TaskOutcome<Int> = try await scheduler.execute(
            resourceID: "missing",
            as: FakeEngine.self
        ) { _, _ in 1 }
        if case let .resourceUnavailable(status) = outcome {
            XCTAssertEqual(status, .notFound)
        } else {
            XCTFail("Expected .resourceUnavailable(.notFound), got \(outcome)")
        }
    }

    func testStopTokenRegisterCallbackRacingWithInvalidateNeverLeaksOrHangs() async throws {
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

        for _ in 0..<40 {
            let tokenReady = DispatchSemaphore(value: 0)
            let allowExit = DispatchSemaphore(value: 0)
            let racerDone = DispatchSemaphore(value: 0)
            let sharedToken = LockedBox<StopToken?>(nil)

            DispatchQueue.global(qos: .userInitiated).async {
                defer { racerDone.signal() }
                guard tokenReady.wait(timeout: .now() + 5) == .success else { return }
                allowExit.signal()
                if let token = sharedToken.get() {
                    for _ in 0..<10 {
                        do {
                            let reg = try token.registerCallback {}
                            reg.close()
                        } catch {
                            return
                        }
                    }
                }
            }

            let outcome: TaskOutcome<Int> = try await scheduler.execute(
                resourceID: "llm",
                as: FakeEngine.self
            ) { _, stop in
                sharedToken.set(stop)
                tokenReady.signal()
                _ = allowExit.wait(timeout: .now() + 5)
                return 1
            }
            XCTAssertEqual(racerDone.wait(timeout: .now() + 5), .success)
            guard case .completed(1) = outcome else {
                XCTFail("Expected .completed(1), got \(outcome)")
                return
            }
            if let token = sharedToken.get() {
                XCTAssertThrowsError(try token.registerCallback {})
            }
        }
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
        let task = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { _, stop in
            started.signal()
            _ = allowTouch.wait(timeout: .now() + 5)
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
            XCTAssertTrue(try stop.isStopRequested)
            return 0
        }

        XCTAssertEqual(started.wait(timeout: .now() + 5), .success)
        DispatchQueue.global(qos: .userInitiated).async {
            scheduler.close()
            closerDone.signal()
        }
        allowTouch.signal()
        XCTAssertEqual(closerDone.wait(timeout: .now() + 5), .success, "scheduler.close() deadlocked")
        XCTAssertTrue(sawClosed.current)
        task.close()
    }

    func testSchedulerCanOutliveManagerCloseAndRejectedTasksDoNotLeak() throws {
        let destroys = LockedCounter()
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

        let task = try scheduler.submit(resourceID: "llm", as: FakeEngine.self) { engine, _ in
            engine.label
        }
        let outcome = try task.awaitBlocking()
        if case let .completed(label) = outcome {
            XCTAssertEqual(label, "outlive")
        } else {
            XCTFail("Expected .completed, got \(String(describing: outcome))")
        }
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
}

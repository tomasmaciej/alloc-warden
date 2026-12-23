import CAllocWarden
import Foundation

private final class StopCallbackKeyCounter: @unchecked Sendable {
    private let lock = NSLock()
    private var counter: UInt64 = 0

    func nextKey() -> String {
        lock.lock()
        counter &+= 1
        let value = counter
        lock.unlock()
        return "io.github.tomasmaciej.allocwarden.stopcb.\(value)"
    }
}

private let stopCallbackKeyCounter = StopCallbackKeyCounter()

private final class StopCallbackBox: @unchecked Sendable {
    let invocationKey: String
    let onStop: @Sendable () -> Void

    init(invocationKey: String, onStop: @escaping @Sendable () -> Void) {
        self.invocationKey = invocationKey
        self.onStop = onStop
    }
}

private func cStopCallbackInvoke(_ context: UnsafeMutableRawPointer?) {
    guard let context else {
        return
    }
    let box = Unmanaged<StopCallbackBox>.fromOpaque(context).takeUnretainedValue()
    let dict = Thread.current.threadDictionary
    dict[box.invocationKey] = true
    defer { dict.removeObject(forKey: box.invocationKey) }
    box.onStop()
}

/// Handle representing a cooperative stop callback registered on a `StopToken`.
///
/// Calling `close()` waits until any in-flight `onStop` invocation has returned and the native
/// callback has been destroyed, unless invoked re-entrantly from inside its own `onStop` closure
/// (in which case destruction is safely deferred to `StopToken.invalidate()` or `deinit`).
public final class StopCallbackRegistration: @unchecked Sendable {
    private let invocationKey: String
    private let condition = NSCondition()
    private var rawCallback: OpaquePointer?
    private var rawContext: UnsafeMutableRawPointer?
    private var onClose: (@Sendable (ObjectIdentifier) -> Void)?
    private var closing: Bool = false
    private var destroyed: Bool = false

    internal init(
        invocationKey: String,
        rawCallback: OpaquePointer,
        rawContext: UnsafeMutableRawPointer,
        onClose: @escaping @Sendable (ObjectIdentifier) -> Void
    ) {
        self.invocationKey = invocationKey
        self.rawCallback = rawCallback
        self.rawContext = rawContext
        self.onClose = onClose
    }

    public func close() {
        // Avoid self-deadlock or AB-BA deadlock when closed from inside its own onStop callback.
        if Thread.current.threadDictionary[invocationKey] != nil {
            return
        }

        condition.lock()
        if destroyed {
            condition.unlock()
            return
        }
        if closing {
            while !destroyed {
                condition.wait()
            }
            condition.unlock()
            return
        }
        closing = true
        let cb = rawCallback
        let ctx = rawContext
        let notify = onClose
        rawCallback = nil
        rawContext = nil
        onClose = nil
        condition.unlock()

        if let cb {
            // Destroy C stop callback first (waits for any in-flight invocation to return).
            aw_stop_callback_destroy(cb)
        }
        if let ctx {
            Unmanaged<StopCallbackBox>.fromOpaque(ctx).release()
        }

        condition.lock()
        destroyed = true
        condition.broadcast()
        condition.unlock()

        notify?(ObjectIdentifier(self))
    }

    deinit {
        close()
    }
}

/// Cooperative cancellation token valid only during the execution of a scheduled task callback
/// or a cancellable resource `load` callback.
///
/// Accessing `isStopRequested` or `registerCallback(_:)` after the callback returns throws
/// `AllocWardenError.stopTokenInvalidated`.
public final class StopToken: @unchecked Sendable {
    private let condition = NSCondition()
    private var rawHandle: OpaquePointer?
    private var activeReaders: Int = 0
    private var invalidated: Bool = false
    private var registrations: [ObjectIdentifier: StopCallbackRegistration] = [:]

    internal init(rawHandle: OpaquePointer) {
        self.rawHandle = rawHandle
    }

    private func beginRead() throws -> OpaquePointer {
        condition.lock()
        guard !invalidated, let handle = rawHandle else {
            condition.unlock()
            throw AllocWardenError.stopTokenInvalidated
        }
        activeReaders += 1
        condition.unlock()
        return handle
    }

    private func endRead() {
        condition.lock()
        activeReaders -= 1
        if invalidated && activeReaders == 0 {
            condition.broadcast()
        }
        condition.unlock()
    }

    public var isStopRequested: Bool {
        get throws {
            let handle = try beginRead()
            defer { endRead() }
            var requested: UInt32 = 0
            let status = aw_stop_requested(handle, &requested)
            try checkStatus(status, operation: "stopRequested")
            return requested != 0
        }
    }

    /// Registers a cooperative stop callback. If stop was already requested, `onStop` may run
    /// synchronously before this method returns.
    @discardableResult
    public func registerCallback(
        _ onStop: @escaping @Sendable () -> Void
    ) throws -> StopCallbackRegistration {
        let handle = try beginRead()
        defer { endRead() }

        let key = stopCallbackKeyCounter.nextKey()
        let box = StopCallbackBox(invocationKey: key, onStop: onStop)
        let rawCtx = Unmanaged.passRetained(box).toOpaque()
        var rawCb: OpaquePointer?
        // Invoked outside condition lock: synchronous onStop() may query isStopRequested safely.
        let status = aw_stop_callback_register(handle, cStopCallbackInvoke, rawCtx, &rawCb)
        guard status == Int32(AW_OK), let cbPtr = rawCb else {
            Unmanaged<StopCallbackBox>.fromOpaque(rawCtx).release()
            try checkStatus(status, operation: "registerStopCallback")
            throw AllocWardenError.status(.internalError, operation: "registerStopCallback")
        }

        let reg = StopCallbackRegistration(
            invocationKey: key,
            rawCallback: cbPtr,
            rawContext: rawCtx
        ) { [weak self] id in
            guard let self else {
                return
            }
            self.condition.lock()
            self.registrations.removeValue(forKey: id)
            self.condition.unlock()
        }

        condition.lock()
        registrations[ObjectIdentifier(reg)] = reg
        condition.unlock()
        return reg
    }

    internal func invalidate() {
        condition.lock()
        invalidated = true
        while activeReaders > 0 {
            condition.wait()
        }
        rawHandle = nil
        let dangling = Array(registrations.values)
        registrations.removeAll()
        condition.unlock()

        for reg in dangling {
            // Waits for any concurrent reg.close() to finish aw_stop_callback_destroy before
            // returning control to C where aw_stop_token will be destroyed.
            reg.close()
        }
    }
}

internal final class TaskCompletionState<R: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var outcome: TaskOutcome<R>?
    private var waiters: [CheckedContinuation<TaskOutcome<R>, Never>] = []

    var isCompleted: Bool {
        lock.lock()
        let done = outcome != nil
        lock.unlock()
        return done
    }

    func complete(_ result: TaskOutcome<R>) {
        lock.lock()
        if outcome != nil {
            lock.unlock()
            return
        }
        outcome = result
        let toResume = waiters
        waiters.removeAll()
        lock.unlock()

        for continuation in toResume {
            continuation.resume(returning: result)
        }
    }

    func wait() async -> TaskOutcome<R> {
        await withCheckedContinuation { continuation in
            lock.lock()
            if let existing = outcome {
                lock.unlock()
                continuation.resume(returning: existing)
                return
            }
            waiters.append(continuation)
            lock.unlock()
        }
    }
}

internal class AnyTaskContextBox: @unchecked Sendable {
    func executeErased(
        resource: UnsafeMutableRawPointer?,
        stopToken: OpaquePointer?
    ) -> aw_status {
        Int32(AW_INTERNAL_ERROR)
    }

    func executeMultiErased(
        resources: UnsafePointer<UnsafeMutableRawPointer?>?,
        count: Int,
        stopToken: OpaquePointer?
    ) -> aw_status {
        Int32(AW_INTERNAL_ERROR)
    }

    func completeErased(result: aw_task_result?) {}
}

private final class TypedTaskContextBox<T: Sendable, R: Sendable>: AnyTaskContextBox,
    @unchecked Sendable
{
    let completionState = TaskCompletionState<R>()
    private let stateLock = NSLock()
    private var block: (@Sendable (T, StopToken) throws -> R)?
    private var resultValue: R?
    private var failureError: (any Error)?

    init(block: @escaping @Sendable (T, StopToken) throws -> R) {
        self.block = block
    }

    override func executeErased(
        resource: UnsafeMutableRawPointer?,
        stopToken: OpaquePointer?
    ) -> aw_status {
        stateLock.lock()
        let currentBlock = block
        block = nil
        stateLock.unlock()

        guard let currentBlock, let resource, let stopToken else {
            return Int32(AW_INTERNAL_ERROR)
        }
        let token = StopToken(rawHandle: stopToken)
        defer { token.invalidate() }

        do {
            let erased = Unmanaged<AnyResourceValueBox>.fromOpaque(resource).takeUnretainedValue()
            guard let typed = erased as? TypedResourceValueBox<T> else {
                let err = AllocWardenError.typeMismatch(
                    expected: String(describing: T.self),
                    actual: erased.valueTypeName
                )
                stateLock.lock()
                failureError = err
                stateLock.unlock()
                return Int32(AW_INTERNAL_ERROR)
            }
            let value = try currentBlock(typed.value, token)
            stateLock.lock()
            resultValue = value
            stateLock.unlock()
            return Int32(AW_OK)
        } catch {
            stateLock.lock()
            failureError = error
            stateLock.unlock()
            if let awErr = error as? AllocWardenError,
               case let .status(status, _) = awErr,
               status != .ok
            {
                return status.rawValue
            }
            return Int32(AW_INTERNAL_ERROR)
        }
    }

    override func completeErased(result: aw_task_result?) {
        // Always release captured closure even for rejected tasks (QueueFull/Stopped/Cancelled).
        stateLock.lock()
        block = nil
        stateLock.unlock()

        guard let result else {
            completionState.complete(
                .failed(
                    status: .internalError,
                    cause: AllocWardenError.status(.internalError, operation: "taskComplete")
                )
            )
            return
        }
        completionState.complete(decodeOutcome(result))
    }

    func decodeOutcome(_ result: aw_task_result) -> TaskOutcome<R> {
        let taskStatus: TaskStatus
        do {
            taskStatus = try TaskStatus.fromNative(result.status)
        } catch {
            return .failed(status: .internalError, cause: error)
        }

        switch taskStatus {
        case .completed:
            stateLock.lock()
            let val = resultValue
            stateLock.unlock()
            if let val {
                return .completed(val)
            }
            return .failed(
                status: .internalError,
                cause: AllocWardenError.status(.internalError, operation: "decodeTaskResult")
            )
        case .cancelled:
            return .cancelled
        case .resourceUnavailable:
            return .resourceUnavailable(AllocWardenStatus.fromCode(result.acquire_status))
        case .failed:
            stateLock.lock()
            let err = failureError
            stateLock.unlock()
            let cbStatus = AllocWardenStatus.fromCode(result.callback_status)
            return .failed(
                status: cbStatus == .ok ? .internalError : cbStatus,
                cause: err
            )
        case .queueFull:
            return .queueFull
        case .stopped:
            return .stopped
        }
    }
}

private final class MultiTaskContextBox<R: Sendable>: AnyTaskContextBox, @unchecked Sendable {
    let completionState = TaskCompletionState<R>()
    private let stateLock = NSLock()
    private var block: (@Sendable ([any Sendable], StopToken) throws -> R)?
    private var resultValue: R?
    private var failureError: (any Error)?

    init(block: @escaping @Sendable ([any Sendable], StopToken) throws -> R) {
        self.block = block
    }

    override func executeMultiErased(
        resources: UnsafePointer<UnsafeMutableRawPointer?>?,
        count: Int,
        stopToken: OpaquePointer?
    ) -> aw_status {
        stateLock.lock()
        let currentBlock = block
        block = nil
        stateLock.unlock()

        guard let currentBlock, let resources, count > 0, let stopToken else {
            return Int32(AW_INTERNAL_ERROR)
        }
        let token = StopToken(rawHandle: stopToken)
        defer { token.invalidate() }

        var values: [any Sendable] = []
        values.reserveCapacity(count)
        for i in 0..<count {
            guard let ptr = resources[i] else {
                return Int32(AW_INTERNAL_ERROR)
            }
            let erased = Unmanaged<AnyResourceValueBox>.fromOpaque(ptr).takeUnretainedValue()
            guard let unwrapped = erased.erasedValue else {
                return Int32(AW_INTERNAL_ERROR)
            }
            values.append(unwrapped)
        }

        do {
            let value = try currentBlock(values, token)
            stateLock.lock()
            resultValue = value
            stateLock.unlock()
            return Int32(AW_OK)
        } catch {
            stateLock.lock()
            failureError = error
            stateLock.unlock()
            if let awErr = error as? AllocWardenError,
               case let .status(status, _) = awErr,
               status != .ok
            {
                return status.rawValue
            }
            return Int32(AW_INTERNAL_ERROR)
        }
    }

    override func completeErased(result: aw_task_result?) {
        stateLock.lock()
        block = nil
        stateLock.unlock()

        guard let result else {
            completionState.complete(
                .failed(
                    status: .internalError,
                    cause: AllocWardenError.status(.internalError, operation: "multiTaskComplete")
                )
            )
            return
        }
        completionState.complete(decodeOutcome(result))
    }

    func decodeOutcome(_ result: aw_task_result) -> TaskOutcome<R> {
        let taskStatus: TaskStatus
        do {
            taskStatus = try TaskStatus.fromNative(result.status)
        } catch {
            return .failed(status: .internalError, cause: error)
        }

        switch taskStatus {
        case .completed:
            stateLock.lock()
            let val = resultValue
            stateLock.unlock()
            if let val {
                return .completed(val)
            }
            return .failed(
                status: .internalError,
                cause: AllocWardenError.status(.internalError, operation: "decodeMultiTaskResult")
            )
        case .cancelled:
            return .cancelled
        case .resourceUnavailable:
            return .resourceUnavailable(AllocWardenStatus.fromCode(result.acquire_status))
        case .failed:
            stateLock.lock()
            let err = failureError
            stateLock.unlock()
            let cbStatus = AllocWardenStatus.fromCode(result.callback_status)
            return .failed(
                status: cbStatus == .ok ? .internalError : cbStatus,
                cause: err
            )
        case .queueFull:
            return .queueFull
        case .stopped:
            return .stopped
        }
    }
}

private func cTaskExecute(
    _ context: UnsafeMutableRawPointer?,
    _ resource: UnsafeMutableRawPointer?,
    _ stop: OpaquePointer?
) -> aw_status {
    guard let context else {
        return Int32(AW_INTERNAL_ERROR)
    }
    let box = Unmanaged<AnyTaskContextBox>.fromOpaque(context).takeUnretainedValue()
    return box.executeErased(resource: resource, stopToken: stop)
}

private func cMultiTaskExecute(
    _ context: UnsafeMutableRawPointer?,
    _ resources: UnsafePointer<UnsafeMutableRawPointer?>?,
    _ resourceCount: Int,
    _ stop: OpaquePointer?
) -> aw_status {
    guard let context else {
        return Int32(AW_INTERNAL_ERROR)
    }
    let box = Unmanaged<AnyTaskContextBox>.fromOpaque(context).takeUnretainedValue()
    return box.executeMultiErased(resources: resources, count: resourceCount, stopToken: stop)
}

private func cTaskComplete(
    _ context: UnsafeMutableRawPointer?,
    _ result: UnsafePointer<aw_task_result>?
) {
    guard let context else {
        return
    }
    let box = Unmanaged<AnyTaskContextBox>.fromOpaque(context).takeUnretainedValue()
    box.completeErased(result: result?.pointee)
}

private func cTaskContextDestroy(_ context: UnsafeMutableRawPointer?) {
    guard let context else {
        return
    }
    Unmanaged<AnyTaskContextBox>.fromOpaque(context).release()
}

/// Handle to a task submitted to `TaskScheduler`.
///
/// Destroying (`close()`) a task handle does not cancel the task. Prefer `await task.value()`
/// in async contexts; avoid calling `awaitBlocking(timeoutMs:)` from the Swift Concurrency
/// cooperative thread pool.
public final class ScheduledTask<R: Sendable>: @unchecked Sendable {
    public static var infiniteTimeoutMs: UInt32 {
        UInt32.max
    }

    private let handle: NativeHandle
    private let decodeFn: @Sendable (aw_task_result) -> TaskOutcome<R>
    private let completionState: TaskCompletionState<R>

    internal init(
        handle: NativeHandle,
        completionState: TaskCompletionState<R>,
        decodeFn: @escaping @Sendable (aw_task_result) -> TaskOutcome<R>
    ) {
        self.handle = handle
        self.completionState = completionState
        self.decodeFn = decodeFn
    }

    public var isClosed: Bool {
        handle.isClosed
    }

    public var isCompleted: Bool {
        completionState.isCompleted
    }

    /// Requests cooperative cancellation; returns `true` if this call transitioned the task
    /// to cancelled/stopping.
    @discardableResult
    public func cancel() throws -> Bool {
        var accepted: UInt32 = 0
        let status = try handle.use { taskPtr in
            aw_task_cancel(taskPtr, &accepted)
        }
        try checkStatus(status, operation: "taskCancel")
        return accepted != 0
    }

    /// Non-blocking poll returning the terminal outcome if ready, or `nil` if still in flight.
    public func poll() throws -> TaskOutcome<R>? {
        try awaitBlocking(timeoutMs: 0)
    }

    /// Blocks the calling OS thread up to `timeoutMs` milliseconds waiting for completion.
    ///
    /// - Important: Do not call from a Swift Concurrency cooperative thread; use `await value()`.
    public func awaitBlocking(timeoutMs: UInt32 = UInt32.max) throws -> TaskOutcome<R>? {
        var rawResult = aw_task_result()
        let status = try handle.use { taskPtr in
            aw_task_wait(taskPtr, timeoutMs, &rawResult)
        }
        if status == Int32(AW_TIMEOUT) {
            return nil
        }
        try checkStatus(status, operation: "taskWait")
        return decodeFn(rawResult)
    }

    /// Suspends without blocking any cooperative thread until the task reaches a terminal state.
    ///
    /// Cancelling the enclosing Swift `Task` forwards cooperative cancellation to the native task
    /// and awaits its terminal outcome (typically `.cancelled`).
    public func value() async -> TaskOutcome<R> {
        await withTaskCancellationHandler {
            await completionState.wait()
        } onCancel: {
            _ = try? self.cancel()
        }
    }

    public func close() {
        handle.close()
    }
}

/// Bounded, priority-aware worker pool executing tasks with exclusive resource leases.
public final class TaskScheduler: @unchecked Sendable {
    private let handle: NativeHandle
    private let retention: ResourceManagerRetention

    internal init(handle: NativeHandle, retention: ResourceManagerRetention) {
        self.handle = handle
        self.retention = retention
    }

    public var isClosed: Bool {
        handle.isClosed
    }

    /// Submits a task for asynchronous execution and returns its `ScheduledTask` handle.
    public func submit<T: Sendable, R: Sendable>(
        resourceID: String,
        as type: T.Type = T.self,
        priority: TaskPriority = .normal,
        _ block: @escaping @Sendable (T, StopToken) throws -> R
    ) throws -> ScheduledTask<R> {
        try validateResourceID(resourceID)
        let typedBox = TypedTaskContextBox<T, R>(block: block)
        let erasedBox: AnyTaskContextBox = typedBox
        let rawCtx = Unmanaged.passRetained(erasedBox).toOpaque()
        var rawTask: OpaquePointer?

        let status: aw_status
        do {
            status = try handle.use { schedulerPtr in
                resourceID.withCString { cId in
                    aw_scheduler_submit_ex(
                        schedulerPtr,
                        cId,
                        priority.rawValue,
                        cTaskExecute,
                        cTaskComplete,
                        cTaskContextDestroy,
                        rawCtx,
                        &rawTask
                    )
                }
            }
        } catch {
            Unmanaged<AnyTaskContextBox>.fromOpaque(rawCtx).release()
            throw error
        }

        if status != Int32(AW_OK) {
            // C ABI guarantees neither on_complete nor context_destroy ran on non-AW_OK return.
            Unmanaged<AnyTaskContextBox>.fromOpaque(rawCtx).release()
            try checkStatus(status, operation: "submit('\(resourceID)')")
        }

        guard let taskPtr = rawTask else {
            // Ownership of rawCtx transferred to C ABI on AW_OK; do not double-release.
            throw AllocWardenError.status(.internalError, operation: "submit('\(resourceID)')")
        }

        let sharedRetention = retention
        let taskHandle = NativeHandle(rawHandle: taskPtr, name: "ScheduledTask('\(resourceID)')") { raw in
            // aw_task_destroy is O(1) non-blocking deletion of the handle wrapper.
            aw_task_destroy(raw)
            withExtendedLifetime(sharedRetention) {}
        }
        return ScheduledTask(
            handle: taskHandle,
            completionState: typedBox.completionState,
            decodeFn: { result in typedBox.decodeOutcome(result) }
        )
    }

    /// Submits a task, suspends until it completes without blocking cooperative threads, and
    /// closes the task handle.
    ///
    /// Cancellation contract:
    /// - If the enclosing Swift `Task` is already cancelled before submission, throws
    ///   `CancellationError` without submitting native work.
    /// - If the enclosing Swift `Task` is cancelled while running, forwards cooperative stop to
    ///   the native worker, waits for the resource lease to be released, and throws
    ///   `CancellationError` when the task terminates as `.cancelled`.
    /// - If cancelled externally via `requestStop()` while the Swift `Task` is not cancelled,
    ///   returns `TaskOutcome.cancelled`.
    public func execute<T: Sendable, R: Sendable>(
        resourceID: String,
        as type: T.Type = T.self,
        priority: TaskPriority = .normal,
        _ block: @escaping @Sendable (T, StopToken) throws -> R
    ) async throws -> TaskOutcome<R> {
        try Task.checkCancellation()
        let task = try submit(resourceID: resourceID, as: type, priority: priority, block)
        defer { task.close() }
        let outcome = await task.value()
        if Task.isCancelled, case .cancelled = outcome {
            throw CancellationError()
        }
        return outcome
    }

    /// Submits a multi-resource task that atomically acquires all unique `resourceIDs` in
    /// deterministic sorted order (preventing deadlocks) and delivers them in caller order.
    public func submitMulti<R: Sendable>(
        resourceIDs: [String],
        priority: TaskPriority = .normal,
        _ block: @escaping @Sendable ([any Sendable], StopToken) throws -> R
    ) throws -> ScheduledTask<R> {
        guard !resourceIDs.isEmpty else {
            throw AllocWardenError.invalidArgument("resourceIDs must not be empty")
        }
        var seen = Set<[UInt8]>()
        seen.reserveCapacity(resourceIDs.count)
        for id in resourceIDs {
            try validateResourceID(id)
            let bytes = Array(id.utf8)
            if !seen.insert(bytes).inserted {
                throw AllocWardenError.invalidArgument("resourceIDs must not contain duplicates")
            }
        }

        let multiBox = MultiTaskContextBox<R>(block: block)
        let erasedBox: AnyTaskContextBox = multiBox
        let rawCtx = Unmanaged.passRetained(erasedBox).toOpaque()
        var rawTask: OpaquePointer?

        var utf8Buffer: [CChar] = []
        var offsets: [Int] = []
        offsets.reserveCapacity(resourceIDs.count)
        for id in resourceIDs {
            offsets.append(utf8Buffer.count)
            utf8Buffer.append(contentsOf: id.utf8.map { CChar(bitPattern: $0) })
            utf8Buffer.append(0)
        }

        let status: aw_status
        do {
            status = try utf8Buffer.withUnsafeBufferPointer { buf in
                guard let base = buf.baseAddress else {
                    throw AllocWardenError.invalidArgument("resourceIDs must not be empty")
                }
                let ptrs: [UnsafePointer<CChar>?] = offsets.map { base.advanced(by: $0) }
                return try ptrs.withUnsafeBufferPointer { ptrBuf in
                    try handle.use { schedulerPtr in
                        aw_scheduler_submit_multi_ex(
                            schedulerPtr,
                            ptrBuf.baseAddress,
                            ptrBuf.count,
                            priority.rawValue,
                            cMultiTaskExecute,
                            cTaskComplete,
                            cTaskContextDestroy,
                            rawCtx,
                            &rawTask
                        )
                    }
                }
            }
        } catch {
            Unmanaged<AnyTaskContextBox>.fromOpaque(rawCtx).release()
            throw error
        }

        if status != Int32(AW_OK) {
            Unmanaged<AnyTaskContextBox>.fromOpaque(rawCtx).release()
            try checkStatus(status, operation: "submitMulti(\(resourceIDs.joined(separator: ",")))")
        }

        guard let taskPtr = rawTask else {
            throw AllocWardenError.status(.internalError, operation: "submitMulti")
        }

        let sharedRetention = retention
        let taskHandle = NativeHandle(
            rawHandle: taskPtr,
            name: "ScheduledTask(\(resourceIDs.joined(separator: ",")))"
        ) { raw in
            aw_task_destroy(raw)
            withExtendedLifetime(sharedRetention) {}
        }
        return ScheduledTask(
            handle: taskHandle,
            completionState: multiBox.completionState,
            decodeFn: { result in multiBox.decodeOutcome(result) }
        )
    }

    /// Submits a multi-resource task, suspends until completion without blocking cooperative
    /// threads, and closes the task handle.
    public func executeMulti<R: Sendable>(
        resourceIDs: [String],
        priority: TaskPriority = .normal,
        _ block: @escaping @Sendable ([any Sendable], StopToken) throws -> R
    ) async throws -> TaskOutcome<R> {
        try Task.checkCancellation()
        let task = try submitMulti(resourceIDs: resourceIDs, priority: priority, block)
        defer { task.close() }
        let outcome = await task.value()
        if Task.isCancelled, case .cancelled = outcome {
            throw CancellationError()
        }
        return outcome
    }

    /// Type-safe convenience wrapper for executing a task requiring two distinct resources
    /// (for example, base weights + LoRA adapter or encoder + decoder).
    public func executePair<A: Sendable, B: Sendable, R: Sendable>(
        firstResourceID: String,
        secondResourceID: String,
        as firstType: A.Type = A.self,
        and secondType: B.Type = B.self,
        priority: TaskPriority = .normal,
        _ block: @escaping @Sendable (A, B, StopToken) throws -> R
    ) async throws -> TaskOutcome<R> {
        try await executeMulti(resourceIDs: [firstResourceID, secondResourceID], priority: priority) {
            resources, stop in
            guard let first = resources[0] as? A else {
                throw AllocWardenError.typeMismatch(
                    expected: String(describing: A.self),
                    actual: String(describing: type(of: resources[0]))
                )
            }
            guard let second = resources[1] as? B else {
                throw AllocWardenError.typeMismatch(
                    expected: String(describing: B.self),
                    actual: String(describing: type(of: resources[1]))
                )
            }
            return try block(first, second, stop)
        }
    }

    /// Stops admission, cancels pending tasks, and signals stop tokens on running tasks.
    public func requestStop() throws {
        let status = try handle.use { schedulerPtr in
            aw_scheduler_request_stop(schedulerPtr)
        }
        try checkStatus(status, operation: "requestStop")
    }

    /// Returns lifetime scheduler counters and live queue gauges captured atomically.
    public func stats() throws -> TaskSchedulerStats {
        var rawStats = aw_scheduler_stats()
        let status = try handle.use { schedulerPtr in
            aw_scheduler_get_stats(schedulerPtr, &rawStats)
        }
        try checkStatus(status, operation: "schedulerStats")
        return TaskSchedulerStats(cValue: rawStats)
    }

    /// Stops the scheduler and joins all worker threads before returning.
    public func close() {
        handle.close()
    }
}

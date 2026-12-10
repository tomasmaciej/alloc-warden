import CAllocWarden
import Foundation

private final class StopCallbackBox: @unchecked Sendable {
    let onStop: @Sendable () -> Void

    init(onStop: @escaping @Sendable () -> Void) {
        self.onStop = onStop
    }
}

private func cStopCallbackInvoke(_ context: UnsafeMutableRawPointer?) {
    guard let context else {
        return
    }
    let box = Unmanaged<StopCallbackBox>.fromOpaque(context).takeUnretainedValue()
    box.onStop()
}

public final class StopCallbackRegistration: @unchecked Sendable {
    private let lock = NSLock()
    private var rawCallback: OpaquePointer?
    private var rawContext: UnsafeMutableRawPointer?
    private var onClose: (@Sendable (ObjectIdentifier) -> Void)?

    internal init(
        rawCallback: OpaquePointer,
        rawContext: UnsafeMutableRawPointer,
        onClose: @escaping @Sendable (ObjectIdentifier) -> Void
    ) {
        self.rawCallback = rawCallback
        self.rawContext = rawContext
        self.onClose = onClose
    }

    public func close() {
        lock.lock()
        let cb = rawCallback
        let ctx = rawContext
        let notify = onClose
        rawCallback = nil
        rawContext = nil
        onClose = nil
        lock.unlock()

        if let cb {
            // Destroy C stop callback first (waits for any in-flight invocation to return).
            aw_stop_callback_destroy(cb)
        }
        if let ctx {
            Unmanaged<StopCallbackBox>.fromOpaque(ctx).release()
        }
        notify?(ObjectIdentifier(self))
    }

    deinit {
        close()
    }
}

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
            throw AllocWardenError.handleClosed(
                "StopToken is only valid during task callback execution"
            )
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

    @discardableResult
    public func registerCallback(
        _ onStop: @escaping @Sendable () -> Void
    ) throws -> StopCallbackRegistration {
        let handle = try beginRead()
        defer { endRead() }

        let box = StopCallbackBox(onStop: onStop)
        let rawCtx = Unmanaged.passRetained(box).toOpaque()
        var rawCb: OpaquePointer?
        // Invoked outside condition lock: synchronous onStop() may query isStopRequested safely.
        let status = aw_stop_callback_register(handle, cStopCallbackInvoke, rawCtx, &rawCb)
        guard status == Int32(AW_OK), let cbPtr = rawCb else {
            Unmanaged<StopCallbackBox>.fromOpaque(rawCtx).release()
            try checkStatus(status, operation: "registerStopCallback")
            throw AllocWardenError.status(.internalError, operation: "registerStopCallback")
        }

        let reg = StopCallbackRegistration(rawCallback: cbPtr, rawContext: rawCtx) { [weak self] id in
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

    func completeErased(result: aw_task_result) {}
}

private final class TypedTaskContextBox<T: Sendable, R: Sendable>: AnyTaskContextBox,
    @unchecked Sendable
{
    private let block: @Sendable (T, StopToken) throws -> R
    let completionState = TaskCompletionState<R>()
    private let stateLock = NSLock()
    private var resultValue: R?
    private var failureError: (any Error)?

    init(block: @escaping @Sendable (T, StopToken) throws -> R) {
        self.block = block
    }

    override func executeErased(
        resource: UnsafeMutableRawPointer?,
        stopToken: OpaquePointer?
    ) -> aw_status {
        guard let resource, let stopToken else {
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
            let value = try block(typed.value, token)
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

    override func completeErased(result: aw_task_result) {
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

private func cTaskComplete(
    _ context: UnsafeMutableRawPointer?,
    _ result: UnsafePointer<aw_task_result>?
) {
    guard let context, let result else {
        return
    }
    let box = Unmanaged<AnyTaskContextBox>.fromOpaque(context).takeUnretainedValue()
    box.completeErased(result: result.pointee)
}

private func cTaskContextDestroy(_ context: UnsafeMutableRawPointer?) {
    guard let context else {
        return
    }
    Unmanaged<AnyTaskContextBox>.fromOpaque(context).release()
}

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

    @discardableResult
    public func cancel() throws -> Bool {
        var accepted: UInt32 = 0
        let status = try handle.use { taskPtr in
            aw_task_cancel(taskPtr, &accepted)
        }
        try checkStatus(status, operation: "taskCancel")
        return accepted != 0
    }

    public func poll() throws -> TaskOutcome<R>? {
        try awaitBlocking(timeoutMs: 0)
    }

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
            throw AllocWardenError.status(.internalError, operation: "submit('\(resourceID)')")
        }

        let sharedRetention = retention
        let taskHandle = NativeHandle(rawHandle: taskPtr, name: "ScheduledTask('\(resourceID)')") { raw in
            aw_task_destroy(raw)
            withExtendedLifetime(sharedRetention) {}
        }
        return ScheduledTask(
            handle: taskHandle,
            completionState: typedBox.completionState,
            decodeFn: { result in typedBox.decodeOutcome(result) }
        )
    }

    public func execute<T: Sendable, R: Sendable>(
        resourceID: String,
        as type: T.Type = T.self,
        priority: TaskPriority = .normal,
        _ block: @escaping @Sendable (T, StopToken) throws -> R
    ) async throws -> TaskOutcome<R> {
        try Task.checkCancellation()
        let task = try submit(resourceID: resourceID, as: type, priority: priority, block)
        defer { task.close() }
        return await task.value()
    }

    public func requestStop() throws {
        let status = try handle.use { schedulerPtr in
            aw_scheduler_request_stop(schedulerPtr)
        }
        try checkStatus(status, operation: "requestStop")
    }

    public func close() {
        handle.close()
    }
}

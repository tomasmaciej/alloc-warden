import Foundation

internal final class NativeHandle: @unchecked Sendable {
    private let rawHandle: OpaquePointer
    private let name: String
    private let destroyFn: @Sendable (OpaquePointer) -> Void
    private let condition = NSCondition()
    private var activeCount: Int = 0
    private var closing: Bool = false

    init(
        rawHandle: OpaquePointer,
        name: String,
        destroyFn: @escaping @Sendable (OpaquePointer) -> Void
    ) {
        self.rawHandle = rawHandle
        self.name = name
        self.destroyFn = destroyFn
    }

    var isClosed: Bool {
        condition.lock()
        let closed = closing
        condition.unlock()
        return closed
    }

    func use<R>(_ body: (OpaquePointer) throws -> R) throws -> R {
        condition.lock()
        if closing {
            condition.unlock()
            throw AllocWardenError.handleClosed(name)
        }
        activeCount += 1
        condition.unlock()

        defer {
            condition.lock()
            activeCount -= 1
            if closing && activeCount == 0 {
                condition.broadcast()
            }
            condition.unlock()
        }

        return try body(rawHandle)
    }

    func close() {
        condition.lock()
        if closing {
            condition.unlock()
            return
        }
        closing = true
        while activeCount > 0 {
            condition.wait()
        }
        condition.unlock()

        // Invoke blocking C destroy outside the lock so callbacks on worker threads
        // observing this handle immediately receive .handleClosed instead of deadlocking.
        destroyFn(rawHandle)
    }

    deinit {
        close()
    }
}

import Foundation

private final class NativeHandleKeyCounter: @unchecked Sendable {
    private let lock = NSLock()
    private var counter: UInt64 = 0

    func nextKey() -> String {
        lock.lock()
        counter &+= 1
        let value = counter
        lock.unlock()
        return "io.github.tomasmaciej.allocwarden.handle.\(value)"
    }
}

private let handleKeyCounter = NativeHandleKeyCounter()

internal final class NativeHandle: @unchecked Sendable {
    private let rawHandle: OpaquePointer
    private let name: String
    private let threadKey: String
    private let destroyFn: @Sendable (OpaquePointer) -> Void
    private let condition = NSCondition()
    private var activeCount: Int = 0
    private var closing: Bool = false
    private var destroyClaimed: Bool = false
    private var destroyed: Bool = false

    init(
        rawHandle: OpaquePointer,
        name: String,
        destroyFn: @escaping @Sendable (OpaquePointer) -> Void
    ) {
        self.rawHandle = rawHandle
        self.name = name
        self.threadKey = handleKeyCounter.nextKey()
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

        let threadDict = Thread.current.threadDictionary
        let previousDepth = (threadDict[threadKey] as? Int) ?? 0
        threadDict[threadKey] = previousDepth + 1

        defer {
            if previousDepth == 0 {
                threadDict.removeObject(forKey: threadKey)
            } else {
                threadDict[threadKey] = previousDepth
            }

            condition.lock()
            activeCount -= 1
            var shouldDestroyHere = false
            if closing && activeCount == 0 {
                if !destroyClaimed {
                    destroyClaimed = true
                    shouldDestroyHere = true
                } else {
                    condition.broadcast()
                }
            }
            condition.unlock()

            if shouldDestroyHere {
                runDestroy()
            }
        }

        return try body(rawHandle)
    }

    func close() {
        let currentDepth = (Thread.current.threadDictionary[threadKey] as? Int) ?? 0

        condition.lock()
        if destroyed {
            condition.unlock()
            return
        }

        // Re-entrant close() from inside use() or destroyFn() on the same thread:
        // mark closing and defer destruction until the outermost scope exits.
        if currentDepth > 0 {
            closing = true
            condition.unlock()
            return
        }

        if !closing {
            closing = true
        }

        if destroyClaimed {
            // Another thread owns destruction; wait until destroyFn() has completed.
            while !destroyed {
                condition.wait()
            }
            condition.unlock()
            return
        }

        destroyClaimed = true
        while activeCount > 0 {
            condition.wait()
        }
        condition.unlock()

        runDestroy()
    }

    private func runDestroy() {
        let threadDict = Thread.current.threadDictionary
        let previousDepth = (threadDict[threadKey] as? Int) ?? 0
        threadDict[threadKey] = previousDepth + 1

        // Invoke blocking C destroy outside the lock so concurrent callers and worker
        // callbacks immediately receive .handleClosed instead of deadlocking.
        destroyFn(rawHandle)

        if previousDepth == 0 {
            threadDict.removeObject(forKey: threadKey)
        } else {
            threadDict[threadKey] = previousDepth
        }

        condition.lock()
        destroyed = true
        condition.broadcast()
        condition.unlock()
    }

    deinit {
        close()
    }
}

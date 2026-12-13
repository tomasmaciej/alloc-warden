import Foundation

internal final class DummyModel: @unchecked Sendable {
    let name: String
    init(_ name: String) {
        self.name = name
    }
}

internal final class FakeEngine: @unchecked Sendable {
    let label: String
    init(_ label: String) {
        self.label = label
    }
}

internal final class LockedCounter: @unchecked Sendable {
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

    @discardableResult
    func decrement() -> Int {
        lock.lock()
        value -= 1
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

internal final class LockedFlag: @unchecked Sendable {
    private let lock = NSLock()
    private var value: Bool

    init(_ initial: Bool = false) {
        self.value = initial
    }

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

internal final class LockedBox<T>: @unchecked Sendable {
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

internal final class LockedArray<T: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var values: [T] = []

    func append(_ value: T) {
        lock.lock()
        values.append(value)
        lock.unlock()
    }

    var snapshot: [T] {
        lock.lock()
        let copy = values
        lock.unlock()
        return copy
    }
}

internal final class AsyncSignal: @unchecked Sendable {
    private let lock = NSLock()
    private var signaled: Bool = false
    private var waiters: [CheckedContinuation<Void, Never>] = []

    func signal() {
        lock.lock()
        if signaled {
            lock.unlock()
            return
        }
        signaled = true
        let toResume = waiters
        waiters.removeAll()
        lock.unlock()

        for continuation in toResume {
            continuation.resume()
        }
    }

    func wait() async {
        await withCheckedContinuation { continuation in
            lock.lock()
            if signaled {
                lock.unlock()
                continuation.resume()
                return
            }
            waiters.append(continuation)
            lock.unlock()
        }
    }
}

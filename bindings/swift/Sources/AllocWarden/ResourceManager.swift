import CAllocWarden
import Foundation

internal class AnyResourceValueBox: @unchecked Sendable {
    var valueTypeName: String {
        String(describing: type(of: self))
    }
}

internal final class TypedResourceValueBox<T: Sendable>: AnyResourceValueBox, @unchecked Sendable {
    let value: T

    init(_ value: T) {
        self.value = value
    }

    override var valueTypeName: String {
        String(describing: T.self)
    }
}

internal class AnyResourceLifecycleBox: @unchecked Sendable {
    func loadErased() -> UnsafeMutableRawPointer? {
        nil
    }

    func destroyErased(_ rawResource: UnsafeMutableRawPointer) {}
}

private final class TypedResourceLifecycleBox<T: Sendable>: AnyResourceLifecycleBox,
    @unchecked Sendable
{
    private let loadFn: @Sendable () throws -> T
    private let destroyFn: @Sendable (T) -> Void

    init(
        load: @escaping @Sendable () throws -> T,
        destroy: @escaping @Sendable (T) -> Void
    ) {
        self.loadFn = load
        self.destroyFn = destroy
    }

    override func loadErased() -> UnsafeMutableRawPointer? {
        do {
            let value = try loadFn()
            let box: AnyResourceValueBox = TypedResourceValueBox(value)
            return Unmanaged.passRetained(box).toOpaque()
        } catch {
            return nil
        }
    }

    override func destroyErased(_ rawResource: UnsafeMutableRawPointer) {
        let box = Unmanaged<AnyResourceValueBox>.fromOpaque(rawResource).takeRetainedValue()
        if let typed = box as? TypedResourceValueBox<T> {
            destroyFn(typed.value)
        }
    }
}

private func cResourceLoad(_ context: UnsafeMutableRawPointer?) -> UnsafeMutableRawPointer? {
    guard let context else {
        return nil
    }
    let lifecycle = Unmanaged<AnyResourceLifecycleBox>.fromOpaque(context).takeUnretainedValue()
    return lifecycle.loadErased()
}

private func cResourceDestroy(
    _ context: UnsafeMutableRawPointer?,
    _ resource: UnsafeMutableRawPointer?
) {
    guard let resource else {
        return
    }
    if let context {
        let lifecycle = Unmanaged<AnyResourceLifecycleBox>.fromOpaque(context).takeUnretainedValue()
        lifecycle.destroyErased(resource)
    } else {
        _ = Unmanaged<AnyResourceValueBox>.fromOpaque(resource).takeRetainedValue()
    }
}

internal final class ResourceManagerRetention: @unchecked Sendable {
    private let lock = NSLock()
    private var boxes: [AnyResourceLifecycleBox] = []

    func append(_ box: AnyResourceLifecycleBox) {
        lock.lock()
        boxes.append(box)
        lock.unlock()
    }

    func remove(_ box: AnyResourceLifecycleBox) {
        lock.lock()
        if let idx = boxes.firstIndex(where: { $0 === box }) {
            boxes.remove(at: idx)
        }
        lock.unlock()
    }
}

public final class ResourceLease<T: Sendable>: @unchecked Sendable {
    private let handle: NativeHandle
    private let cacheLock = NSLock()
    private var cachedValue: T?

    internal init(handle: NativeHandle, initialValue: T? = nil) {
        self.handle = handle
        self.cachedValue = initialValue
    }

    public var isClosed: Bool {
        handle.isClosed
    }

    public func get() throws -> T {
        try handle.use { leasePtr in
            cacheLock.lock()
            if let existing = cachedValue {
                cacheLock.unlock()
                return existing
            }
            cacheLock.unlock()

            var rawPtr: UnsafeMutableRawPointer?
            let status = aw_lease_get(leasePtr, &rawPtr)
            try checkStatus(status, operation: "leaseGet")
            guard let ptr = rawPtr else {
                throw AllocWardenError.status(.internalError, operation: "leaseGet")
            }
            let erased = Unmanaged<AnyResourceValueBox>.fromOpaque(ptr).takeUnretainedValue()
            guard let typed = erased as? TypedResourceValueBox<T> else {
                throw AllocWardenError.typeMismatch(
                    expected: String(describing: T.self),
                    actual: erased.valueTypeName
                )
            }
            cacheLock.lock()
            cachedValue = typed.value
            cacheLock.unlock()
            return typed.value
        }
    }

    public func close() {
        cacheLock.lock()
        cachedValue = nil
        cacheLock.unlock()
        defer {
            cacheLock.lock()
            cachedValue = nil
            cacheLock.unlock()
        }
        handle.close()
    }
}

public final class ResourceManager: @unchecked Sendable {
    private let handle: NativeHandle
    internal let retention: ResourceManagerRetention

    internal init(handle: NativeHandle, retention: ResourceManagerRetention) {
        self.handle = handle
        self.retention = retention
    }

    public var isClosed: Bool {
        handle.isClosed
    }

    public func register<T: Sendable>(
        id: String,
        estimate: MemoryEstimate,
        load: @escaping @Sendable () throws -> T,
        destroy: @escaping @Sendable (T) -> Void = { _ in }
    ) throws {
        try validateResourceID(id)
        let box: AnyResourceLifecycleBox = TypedResourceLifecycleBox(load: load, destroy: destroy)
        retention.append(box)
        let rawContext = Unmanaged.passUnretained(box).toOpaque()

        do {
            let status: aw_status = try handle.use { managerPtr in
                id.withCString { cId in
                    var spec = aw_resource_spec(
                        id: cId,
                        memory: estimate.cValue,
                        load: cResourceLoad,
                        destroy: cResourceDestroy,
                        context: rawContext
                    )
                    return aw_manager_register(managerPtr, &spec)
                }
            }
            if status != Int32(AW_OK) {
                retention.remove(box)
                try checkStatus(status, operation: "register('\(id)')")
            }
        } catch {
            retention.remove(box)
            throw error
        }
    }

    public func acquire<T: Sendable>(
        id: String,
        as type: T.Type = T.self
    ) throws -> ResourceLease<T> {
        try validateResourceID(id)
        var rawLease: OpaquePointer?
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_acquire(managerPtr, cId, &rawLease)
            }
        }
        try checkStatus(status, operation: "acquire('\(id)')")
        guard let leasePtr = rawLease else {
            throw AllocWardenError.status(.internalError, operation: "acquire('\(id)')")
        }
        let sharedRetention = retention
        let leaseHandle = NativeHandle(rawHandle: leasePtr, name: "ResourceLease('\(id)')") { raw in
            aw_lease_destroy(raw)
            withExtendedLifetime(sharedRetention) {}
        }
        let lease = ResourceLease<T>(handle: leaseHandle)
        do {
            // Validate type eagerly so mismatched acquires never leak a live native lease.
            _ = try lease.get()
            return lease
        } catch {
            lease.close()
            throw error
        }
    }

    public func withLease<T: Sendable, R>(
        id: String,
        as type: T.Type = T.self,
        _ body: (T) throws -> R
    ) throws -> R {
        let lease = try acquire(id: id, as: type)
        defer { lease.close() }
        return try body(try lease.get())
    }

    public func unload(id: String) throws {
        try validateResourceID(id)
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_unload(managerPtr, cId)
            }
        }
        try checkStatus(status, operation: "unload('\(id)')")
    }

    public func state(id: String) throws -> ResourceState {
        try validateResourceID(id)
        var rawState: aw_resource_state = 0
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_get_state(managerPtr, cId, &rawState)
            }
        }
        try checkStatus(status, operation: "state('\(id)')")
        return try ResourceState.fromNative(rawState)
    }

    public func estimate(id: String) throws -> MemoryEstimate {
        try validateResourceID(id)
        var rawEstimate = aw_memory_estimate()
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_get_estimate(managerPtr, cId, &rawEstimate)
            }
        }
        try checkStatus(status, operation: "estimate('\(id)')")
        return try MemoryEstimate(cValue: rawEstimate)
    }

    public func raiseEstimate(id: String, minimum: MemoryEstimate) throws {
        try validateResourceID(id)
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_raise_estimate(managerPtr, cId, minimum.cValue)
            }
        }
        try checkStatus(status, operation: "raiseEstimate('\(id)')")
    }

    public func memory() throws -> MemorySnapshot {
        var rawSnapshot = aw_memory_snapshot()
        let status = try handle.use { managerPtr in
            aw_manager_get_memory(managerPtr, &rawSnapshot)
        }
        try checkStatus(status, operation: "memory")
        return MemorySnapshot(cValue: rawSnapshot)
    }

    public func setBudget(_ budgetBytes: UInt64) throws {
        let status = try handle.use { managerPtr in
            aw_manager_set_budget(managerPtr, budgetBytes)
        }
        try checkStatus(status, operation: "setBudget")
    }

    @discardableResult
    public func trimIdle() throws -> UInt64 {
        var evicted: UInt64 = 0
        let status = try handle.use { managerPtr in
            aw_manager_trim_idle(managerPtr, &evicted)
        }
        try checkStatus(status, operation: "trimIdle")
        return evicted
    }

    public func admission() throws -> AdmissionSnapshot {
        var rawSnapshot = aw_admission_snapshot()
        let status = try handle.use { managerPtr in
            aw_manager_get_admission(managerPtr, &rawSnapshot)
        }
        try checkStatus(status, operation: "admission")
        return AdmissionSnapshot(cValue: rawSnapshot)
    }

    public func updateAdmission(
        expectedRevision: UInt64,
        headroomBytes: UInt64?
    ) throws -> AdmissionSnapshot {
        var rawSnapshot = aw_admission_snapshot()
        let status = try handle.use { managerPtr in
            aw_manager_update_admission(
                managerPtr,
                expectedRevision,
                optionalBytesToC(headroomBytes),
                &rawSnapshot
            )
        }
        try checkStatus(status, operation: "updateAdmission")
        return AdmissionSnapshot(cValue: rawSnapshot)
    }

    public func refreshPressure(
        probe: MemoryProbe,
        options: PressureOptions = .default
    ) throws -> PressureResult {
        var cOptions = options.cValue
        var rawResult = aw_pressure_result()
        let status = try handle.use { managerPtr in
            try probe.withNativeHandle { probePtr in
                aw_manager_refresh_pressure(managerPtr, probePtr, &cOptions, &rawResult)
            }
        }
        try checkStatus(status, operation: "refreshPressure")
        return PressureResult(cValue: rawResult)
    }

    public func createScheduler(options: SchedulerOptions = .default) throws -> TaskScheduler {
        var cOptions = options.cValue
        var rawScheduler: OpaquePointer?
        let status = try handle.use { managerPtr in
            aw_scheduler_create(managerPtr, &cOptions, &rawScheduler)
        }
        try checkStatus(status, operation: "createScheduler")
        guard let schedulerPtr = rawScheduler else {
            throw AllocWardenError.status(.internalError, operation: "createScheduler")
        }
        let sharedRetention = retention
        let schedulerHandle = NativeHandle(rawHandle: schedulerPtr, name: "TaskScheduler") { raw in
            aw_scheduler_destroy(raw)
            withExtendedLifetime(sharedRetention) {}
        }
        return TaskScheduler(handle: schedulerHandle, retention: sharedRetention)
    }

    public func close() {
        handle.close()
    }
}

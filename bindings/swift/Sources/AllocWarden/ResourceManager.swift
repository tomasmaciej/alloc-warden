import CAllocWarden
import Foundation

internal class AnyResourceValueBox: @unchecked Sendable {
    var valueTypeName: String {
        String(describing: type(of: self))
    }

    var erasedValue: (any Sendable)? {
        nil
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

    override var erasedValue: (any Sendable)? {
        value
    }
}

internal class AnyResourceLifecycleBox: @unchecked Sendable {
    func loadErased() -> UnsafeMutableRawPointer? {
        nil
    }

    func loadCancellableErased(_ stopToken: OpaquePointer?) -> UnsafeMutableRawPointer? {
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

private final class TypedCancellableResourceLifecycleBox<T: Sendable>: AnyResourceLifecycleBox,
    @unchecked Sendable
{
    private let loadFn: @Sendable (StopToken) throws -> T?
    private let destroyFn: @Sendable (T) -> Void

    init(
        load: @escaping @Sendable (StopToken) throws -> T?,
        destroy: @escaping @Sendable (T) -> Void
    ) {
        self.loadFn = load
        self.destroyFn = destroy
    }

    override func loadCancellableErased(
        _ stopToken: OpaquePointer?
    ) -> UnsafeMutableRawPointer? {
        guard let stopToken else {
            return nil
        }
        let token = StopToken(rawHandle: stopToken)
        defer { token.invalidate() }
        do {
            guard let value = try loadFn(token) else {
                return nil
            }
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

private func cResourceLoadEx(
    _ context: UnsafeMutableRawPointer?,
    _ stop: OpaquePointer?
) -> UnsafeMutableRawPointer? {
    guard let context else {
        return nil
    }
    let lifecycle = Unmanaged<AnyResourceLifecycleBox>.fromOpaque(context).takeUnretainedValue()
    return lifecycle.loadCancellableErased(stop)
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
    // Key by raw UTF-8 bytes so Swift matches C++ std::string byte-for-byte without
    // Unicode NFC/NFD canonical equivalence collapsing distinct C++ IDs.
    private var boxes: [[UInt8]: AnyResourceLifecycleBox] = [:]

    func withLock<R>(
        _ body: (inout [[UInt8]: AnyResourceLifecycleBox]) throws -> R
    ) rethrows -> R {
        lock.lock()
        defer { lock.unlock() }
        return try body(&boxes)
    }
}

internal final class LeaseCacheBox<T: Sendable>: @unchecked Sendable {
    private let lock = NSLock()
    private var value: T?

    init(_ initialValue: T? = nil) {
        self.value = initialValue
    }

    func get() -> T? {
        lock.lock()
        defer { lock.unlock() }
        return value
    }

    func set(_ newValue: T) {
        lock.lock()
        defer { lock.unlock() }
        value = newValue
    }

    func clear() {
        lock.lock()
        defer { lock.unlock() }
        value = nil
    }
}

/// Exclusive active lease keeping a loaded resource pinned in memory.
///
/// Leases may outlive `ResourceManager.close()`. Call `close()` deterministically when finished;
/// `deinit` also closes the lease and guarantees the cached Swift reference is released before
/// `aw_lease_destroy` runs.
public final class ResourceLease<T: Sendable>: @unchecked Sendable {
    private let handle: NativeHandle
    private let cache: LeaseCacheBox<T>

    internal init(handle: NativeHandle, cache: LeaseCacheBox<T>) {
        self.handle = handle
        self.cache = cache
    }

    public var isClosed: Bool {
        handle.isClosed
    }

    /// Returns the leased resource value, or throws `.handleClosed` if already closed.
    public func get() throws -> T {
        try handle.use { leasePtr in
            if let existing = cache.get() {
                return existing
            }
            let value: T = try extractLeasedResource(leasePtr)
            cache.set(value)
            return value
        }
    }

    public func close() {
        handle.close()
    }

    deinit {
        close()
    }
}

/// Shared read-only lease allowing concurrent readers on the same loaded resource.
///
/// Multiple `SharedResourceLease` handles may coexist for the same resource and may outlive
/// `ResourceManager.close()`. Call `close()` deterministically when finished; `deinit` also
/// closes the lease and releases the cached Swift value before `aw_shared_lease_destroy` runs.
public final class SharedResourceLease<T: Sendable>: @unchecked Sendable {
    private let handle: NativeHandle
    private let cache: LeaseCacheBox<T>

    internal init(handle: NativeHandle, cache: LeaseCacheBox<T>) {
        self.handle = handle
        self.cache = cache
    }

    public var isClosed: Bool {
        handle.isClosed
    }

    /// Returns the shared resource value, or throws `.handleClosed` if already closed.
    public func get() throws -> T {
        try handle.use { leasePtr in
            if let existing = cache.get() {
                return existing
            }
            let value: T = try extractSharedLeasedResource(leasePtr)
            cache.set(value)
            return value
        }
    }

    public func close() {
        handle.close()
    }

    deinit {
        close()
    }
}

private func extractLeasedResource<T: Sendable>(_ leasePtr: OpaquePointer) throws -> T {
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
    return typed.value
}

private func extractSharedLeasedResource<T: Sendable>(_ leasePtr: OpaquePointer) throws -> T {
    var rawPtr: UnsafeRawPointer?
    let status = aw_shared_lease_get(leasePtr, &rawPtr)
    try checkStatus(status, operation: "sharedLeaseGet")
    guard let ptr = rawPtr else {
        throw AllocWardenError.status(.internalError, operation: "sharedLeaseGet")
    }
    let erased = Unmanaged<AnyResourceValueBox>.fromOpaque(ptr).takeUnretainedValue()
    guard let typed = erased as? TypedResourceValueBox<T> else {
        throw AllocWardenError.typeMismatch(
            expected: String(describing: T.self),
            actual: erased.valueTypeName
        )
    }
    return typed.value
}

/// Thread-safe logical memory governor and resource lifecycle manager.
///
/// All methods on a live `ResourceManager` are safe to call concurrently. `close()` is
/// idempotent, waits for in-flight calls to complete, and defers native destruction safely if
/// invoked re-entrantly from inside a `load` or `destroy` callback.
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

    /// Registers a resource specification and lifecycle callbacks under a unique identifier.
    ///
    /// Registered specifications stay associated with the manager until removed with
    /// `unregister(id:)` or until the manager is destroyed.
    public func register<T: Sendable>(
        id: String,
        estimate: MemoryEstimate,
        load: @escaping @Sendable () throws -> T,
        destroy: @escaping @Sendable (T) -> Void = { _ in }
    ) throws {
        try validateResourceID(id)
        let key = Array(id.utf8)
        let box: AnyResourceLifecycleBox = TypedResourceLifecycleBox(load: load, destroy: destroy)
        let rawContext = Unmanaged.passUnretained(box).toOpaque()

        let status: aw_status = try handle.use { managerPtr in
            retention.withLock { boxes in
                if boxes[key] != nil {
                    return Int32(AW_ALREADY_REGISTERED)
                }
                boxes[key] = box
                let regStatus = id.withCString { cId in
                    var spec = aw_resource_spec()
                    spec.id = cId
                    spec.memory = estimate.cValue
                    spec.load = cResourceLoad
                    spec.destroy = cResourceDestroy
                    spec.context = rawContext
                    return aw_manager_register(managerPtr, &spec)
                }
                if regStatus != Int32(AW_OK) {
                    _ = boxes.removeValue(forKey: key)
                }
                return regStatus
            }
        }
        // Keep `box` alive until after retention.lock and handle.use exit so any captured Swift
        // objects are released outside locks on registration failure.
        withExtendedLifetime(box) {}
        try checkStatus(status, operation: "register('\(id)')")
    }

    /// Registers a resource with a cooperative cancellable `load` closure receiving a borrowed
    /// `StopToken`.
    ///
    /// Return `nil` or throw from `load` to abort loading when cancellation is observed. Any
    /// `StopCallbackRegistration` created during `load` is deterministically cleaned up when
    /// `load` returns, and the `StopToken` is invalidated afterwards.
    public func registerCancellable<T: Sendable>(
        id: String,
        estimate: MemoryEstimate,
        load: @escaping @Sendable (StopToken) throws -> T?,
        destroy: @escaping @Sendable (T) -> Void = { _ in }
    ) throws {
        try validateResourceID(id)
        let key = Array(id.utf8)
        let box: AnyResourceLifecycleBox = TypedCancellableResourceLifecycleBox(
            load: load,
            destroy: destroy
        )
        let rawContext = Unmanaged.passUnretained(box).toOpaque()

        let status: aw_status = try handle.use { managerPtr in
            retention.withLock { boxes in
                if boxes[key] != nil {
                    return Int32(AW_ALREADY_REGISTERED)
                }
                boxes[key] = box
                let regStatus = id.withCString { cId in
                    var spec = aw_resource_spec_ex()
                    spec.id = cId
                    spec.memory = estimate.cValue
                    spec.load = cResourceLoadEx
                    spec.destroy = cResourceDestroy
                    spec.context = rawContext
                    return aw_manager_register_ex(managerPtr, &spec)
                }
                if regStatus != Int32(AW_OK) {
                    _ = boxes.removeValue(forKey: key)
                }
                return regStatus
            }
        }
        withExtendedLifetime(box) {}
        try checkStatus(status, operation: "registerCancellable('\(id)')")
    }

    /// Removes an unloaded resource from the catalog and releases its retained lifecycle closures.
    ///
    /// Fails with `.unknownResource` if `id` is not registered, or `.busy` if the resource is
    /// currently loaded (`ready`/`inUse`) or transitioning (`loading`/`unloading`).
    public func unregister(id: String) throws {
        try validateResourceID(id)
        let key = Array(id.utf8)
        let (status, removedBox): (aw_status, AnyResourceLifecycleBox?) =
            try handle.use { managerPtr in
                retention.withLock { boxes in
                    let unregStatus = id.withCString { cId in
                        aw_manager_unregister(managerPtr, cId)
                    }
                    let removed =
                        unregStatus == Int32(AW_OK) ? boxes.removeValue(forKey: key) : nil
                    return (unregStatus, removed)
                }
            }
        // Release removed lifecycle closures outside both retention.lock and handle.use.
        withExtendedLifetime(removedBox) {}
        try checkStatus(status, operation: "unregister('\(id)')")
    }

    /// Acquires an exclusive `ResourceLease`, loading the resource on demand if needed.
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
        let initialValue: T
        do {
            // Validate and extract once before constructing the lease so mismatched types
            // never leak a native aw_lease.
            initialValue = try extractLeasedResource(leasePtr)
        } catch {
            aw_lease_destroy(leasePtr)
            withExtendedLifetime(sharedRetention) {}
            throw error
        }

        let cacheBox = LeaseCacheBox<T>(initialValue)
        let leaseHandle = NativeHandle(rawHandle: leasePtr, name: "ResourceLease('\(id)')") { raw in
            // Release cached Swift value strictly before native destroy can run.
            cacheBox.clear()
            aw_lease_destroy(raw)
            withExtendedLifetime(sharedRetention) {}
        }
        return ResourceLease<T>(handle: leaseHandle, cache: cacheBox)
    }

    /// Acquires a lease, executes `body`, and deterministically closes the lease afterwards.
    public func withLease<T: Sendable, R>(
        id: String,
        as type: T.Type = T.self,
        _ body: (T) throws -> R
    ) throws -> R {
        let lease = try acquire(id: id, as: type)
        defer { lease.close() }
        return try body(try lease.get())
    }

    /// Acquires a shared read-only `SharedResourceLease`, loading the resource on demand if needed.
    public func acquireShared<T: Sendable>(
        id: String,
        as type: T.Type = T.self
    ) throws -> SharedResourceLease<T> {
        try validateResourceID(id)
        var rawLease: OpaquePointer?
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_acquire_shared(managerPtr, cId, &rawLease)
            }
        }
        try checkStatus(status, operation: "acquireShared('\(id)')")
        guard let leasePtr = rawLease else {
            throw AllocWardenError.status(.internalError, operation: "acquireShared('\(id)')")
        }

        let sharedRetention = retention
        let initialValue: T
        do {
            initialValue = try extractSharedLeasedResource(leasePtr)
        } catch {
            aw_shared_lease_destroy(leasePtr)
            withExtendedLifetime(sharedRetention) {}
            throw error
        }

        let cacheBox = LeaseCacheBox<T>(initialValue)
        let leaseHandle = NativeHandle(
            rawHandle: leasePtr,
            name: "SharedResourceLease('\(id)')"
        ) { raw in
            cacheBox.clear()
            aw_shared_lease_destroy(raw)
            withExtendedLifetime(sharedRetention) {}
        }
        return SharedResourceLease<T>(handle: leaseHandle, cache: cacheBox)
    }

    /// Acquires a shared lease, executes `body`, and deterministically closes the lease afterwards.
    public func withSharedLease<T: Sendable, R>(
        id: String,
        as type: T.Type = T.self,
        _ body: (T) throws -> R
    ) throws -> R {
        let lease = try acquireShared(id: id, as: type)
        defer { lease.close() }
        return try body(try lease.get())
    }

    /// Pins or unpins a registered resource, protecting it from automatic LRU eviction and
    /// `trimIdle()`.
    public func setPinned(id: String, pinned: Bool) throws {
        try validateResourceID(id)
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_set_pinned(managerPtr, cId, pinned ? 1 : 0)
            }
        }
        try checkStatus(status, operation: "setPinned('\(id)')")
    }

    /// Returns whether a registered resource is currently pinned.
    public func isPinned(id: String) throws -> Bool {
        try validateResourceID(id)
        var pinned: UInt32 = 0
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_is_pinned(managerPtr, cId, &pinned)
            }
        }
        try checkStatus(status, operation: "isPinned('\(id)')")
        return pinned != 0
    }

    /// Sets the LRU eviction retention weight for a registered resource (default `1`).
    /// Lower weights are evicted before higher weights; equal weights use LRU order.
    public func setEvictionWeight(id: String, weight: UInt32) throws {
        try validateResourceID(id)
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_set_eviction_weight(managerPtr, cId, weight)
            }
        }
        try checkStatus(status, operation: "setEvictionWeight('\(id)')")
    }

    /// Returns the LRU eviction retention weight for a registered resource.
    public func evictionWeight(id: String) throws -> UInt32 {
        try validateResourceID(id)
        var weight: UInt32 = 0
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_get_eviction_weight(managerPtr, cId, &weight)
            }
        }
        try checkStatus(status, operation: "evictionWeight('\(id)')")
        return weight
    }

    /// Unloads an idle (`ready`) resource and releases its resident memory reservation.
    public func unload(id: String) throws {
        try validateResourceID(id)
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_unload(managerPtr, cId)
            }
        }
        try checkStatus(status, operation: "unload('\(id)')")
    }

    /// Queries the current lifecycle state of a registered resource.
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

    /// Returns the active memory estimate for a registered resource.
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

    /// Monotonically raises an unloaded resource's memory estimate to at least `minimum`.
    public func raiseEstimate(id: String, minimum: MemoryEstimate) throws {
        try validateResourceID(id)
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_raise_estimate(managerPtr, cId, minimum.cValue)
            }
        }
        try checkStatus(status, operation: "raiseEstimate('\(id)')")
    }

    /// Replaces the memory estimate (may raise or lower) for an unloaded resource.
    ///
    /// Fails with `.unknownResource` if `id` is not registered, `.busy` if the resource is
    /// loaded or transitioning, or `.estimateRejected` on overflow.
    public func setEstimate(id: String, estimate: MemoryEstimate) throws {
        try validateResourceID(id)
        let status: aw_status = try handle.use { managerPtr in
            id.withCString { cId in
                aw_manager_set_estimate(managerPtr, cId, estimate.cValue)
            }
        }
        try checkStatus(status, operation: "setEstimate('\(id)')")
    }

    /// Returns lifetime resource manager counters captured consistently under the manager lock.
    public func stats() throws -> ResourceManagerStats {
        var rawStats = aw_manager_stats()
        let status = try handle.use { managerPtr in
            aw_manager_get_stats(managerPtr, &rawStats)
        }
        try checkStatus(status, operation: "stats")
        return ResourceManagerStats(cValue: rawStats)
    }

    /// Returns the current logical memory budget, reserved, and available byte counts.
    public func memory() throws -> MemorySnapshot {
        var rawSnapshot = aw_memory_snapshot()
        let status = try handle.use { managerPtr in
            aw_manager_get_memory(managerPtr, &rawSnapshot)
        }
        try checkStatus(status, operation: "memory")
        return MemorySnapshot(cValue: rawSnapshot)
    }

    /// Adjusts the logical memory budget; fails with `.budgetExceeded` if below reserved bytes.
    public func setBudget(_ budgetBytes: UInt64) throws {
        let status = try handle.use { managerPtr in
            aw_manager_set_budget(managerPtr, budgetBytes)
        }
        try checkStatus(status, operation: "setBudget")
    }

    /// Atomically evicts all currently idle (`ready`) resources in a single batch.
    @discardableResult
    public func trimIdle() throws -> UInt64 {
        var evicted: UInt64 = 0
        let status = try handle.use { managerPtr in
            aw_manager_trim_idle(managerPtr, &evicted)
        }
        try checkStatus(status, operation: "trimIdle")
        return evicted
    }

    /// Returns the current admission headroom limit and optimistic revision counter.
    public func admission() throws -> AdmissionSnapshot {
        var rawSnapshot = aw_admission_snapshot()
        let status = try handle.use { managerPtr in
            aw_manager_get_admission(managerPtr, &rawSnapshot)
        }
        try checkStatus(status, operation: "admission")
        return try AdmissionSnapshot(cValue: rawSnapshot)
    }

    /// Conditionally updates admission headroom when the manager's revision still equals
    /// `expectedRevision`.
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
        return try AdmissionSnapshot(cValue: rawSnapshot)
    }

    /// Polls `probe` and updates admission headroom (and optionally trims idle resources on
    /// `.critical` pressure).
    ///
    /// For non-zero hysteresis (`options.hysteresisBytes > 0`), use a stateful
    /// `MemoryPressureController` created via `AllocWarden.createPressureController(options:)`.
    public func refreshPressure(
        probe: MemoryProbe,
        options: PressureOptions = .default
    ) throws -> PressureResult {
        guard options.hysteresisBytes == 0 else {
            throw AllocWardenError.invalidArgument(
                "Use AllocWarden.createPressureController(options:) when hysteresisBytes > 0"
            )
        }
        var cOptions = options.cValue
        var rawResult = aw_pressure_result()
        let status = try handle.use { managerPtr in
            try probe.withNativeHandle { probePtr in
                aw_manager_refresh_pressure(managerPtr, probePtr, &cOptions, &rawResult)
            }
        }
        try checkStatus(status, operation: "refreshPressure")
        return try PressureResult(cValue: rawResult)
    }

    /// Creates a `TaskScheduler` backed by this manager. The scheduler may safely outlive
    /// `ResourceManager.close()`.
    public func createScheduler(options: SchedulerOptions = .default) throws -> TaskScheduler {
        var rawScheduler: OpaquePointer?
        let status: aw_status
        if options.agingIntervalMs > 0 {
            var cOptionsEx = options.cExValue
            status = try handle.use { managerPtr in
                aw_scheduler_create_ex(managerPtr, &cOptionsEx, &rawScheduler)
            }
        } else {
            var cOptions = options.cValue
            status = try handle.use { managerPtr in
                aw_scheduler_create(managerPtr, &cOptions, &rawScheduler)
            }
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

    internal func withNativeHandle<R>(_ body: (OpaquePointer) throws -> R) throws -> R {
        try handle.use(body)
    }

    public func close() {
        handle.close()
    }
}

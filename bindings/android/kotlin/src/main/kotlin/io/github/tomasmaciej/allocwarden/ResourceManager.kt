package io.github.tomasmaciej.allocwarden

class ResourceLease<T : Any> internal constructor(
    private val handle: NativeHandle,
    private val resourceType: Class<T>,
) : AutoCloseable {
    @Volatile
    private var cachedResource: T? = null

    val isClosed: Boolean
        get() = handle.isClosed

    fun get(): T =
        handle.use { leaseHandle ->
            cachedResource?.let { return@use it }
            val out = arrayOfNulls<Any>(1)
            val status = NativeBridge.nativeLeaseGet(leaseHandle, out)
            checkStatus(status, "leaseGet")
            val raw = out[0] ?: throw AllocWardenException(
                AllocWardenStatus.INTERNAL_ERROR,
                "Lease returned null resource",
            )
            val typed = resourceType.cast(raw)
            cachedResource = typed
            typed
        }

    override fun close() {
        cachedResource = null
        try {
            handle.close()
        } finally {
            cachedResource = null
        }
    }
}

class SharedResourceLease<T : Any> internal constructor(
    private val handle: NativeHandle,
    private val resourceType: Class<T>,
) : AutoCloseable {
    @Volatile
    private var cachedResource: T? = null

    val isClosed: Boolean
        get() = handle.isClosed

    fun get(): T =
        handle.use { leaseHandle ->
            cachedResource?.let { return@use it }
            val out = arrayOfNulls<Any>(1)
            val status = NativeBridge.nativeSharedLeaseGet(leaseHandle, out)
            checkStatus(status, "sharedLeaseGet")
            val raw = out[0] ?: throw AllocWardenException(
                AllocWardenStatus.INTERNAL_ERROR,
                "SharedLease returned null resource",
            )
            val typed = resourceType.cast(raw)
            cachedResource = typed
            typed
        }

    override fun close() {
        cachedResource = null
        try {
            handle.close()
        } finally {
            cachedResource = null
        }
    }
}

private class ResourceLifecycleAdapter<T : Any>(
    private val loadFn: () -> T,
    private val destroyFn: (T) -> Unit,
) : NativeResourceAdapter {
    override fun load(): Any = loadFn()

    @Suppress("UNCHECKED_CAST")
    override fun destroy(resource: Any) {
        destroyFn(resource as T)
    }
}

private class CancellableResourceLifecycleAdapter<T : Any>(
    private val loadFn: (StopToken) -> T?,
    private val destroyFn: (T) -> Unit,
) : NativeCancellableResourceAdapter {
    override fun load(stopTokenHandle: Long): Any? {
        val token = StopToken(stopTokenHandle)
        return try {
            loadFn(token)
        } finally {
            token.invalidate()
        }
    }

    @Suppress("UNCHECKED_CAST")
    override fun destroy(resource: Any) {
        destroyFn(resource as T)
    }
}

class ResourceManager internal constructor(
    private val handle: NativeHandle,
) : AutoCloseable {
    val isClosed: Boolean
        get() = handle.isClosed

    fun <T : Any> register(
        id: String,
        estimate: MemoryEstimate,
        load: () -> T,
        destroy: (T) -> Unit,
    ) {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val adapter = ResourceLifecycleAdapter(load, destroy)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeRegisterResource(
                managerHandle = managerHandle,
                id = id,
                residentBytes = estimate.residentBytes,
                initializationExtraBytes = estimate.initializationExtraBytes,
                workingExtraBytes = estimate.workingExtraBytes,
                lifecycleAdapter = adapter,
            )
        }
        checkStatus(status, "registerResource('$id')")
    }

    fun <T : Any> registerCancellable(
        id: String,
        estimate: MemoryEstimate,
        load: (StopToken) -> T?,
        destroy: (T) -> Unit,
    ) {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val adapter = CancellableResourceLifecycleAdapter(load, destroy)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeRegisterCancellableResource(
                managerHandle = managerHandle,
                id = id,
                residentBytes = estimate.residentBytes,
                initializationExtraBytes = estimate.initializationExtraBytes,
                workingExtraBytes = estimate.workingExtraBytes,
                lifecycleAdapter = adapter,
            )
        }
        checkStatus(status, "registerCancellableResource('$id')")
    }

    fun unregister(id: String) {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val status = handle.use { managerHandle ->
            NativeBridge.nativeUnregisterResource(managerHandle, id)
        }
        checkStatus(status, "unregisterResource('$id')")
    }

    fun <T : Any> acquire(id: String, type: Class<T>): ResourceLease<T> {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val out = LongArray(1)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeAcquireResource(managerHandle, id, out)
        }
        checkStatus(status, "acquireResource('$id')")
        val leaseHandle = NativeHandle(out[0], "ResourceLease('$id')") { raw ->
            NativeBridge.nativeDestroyLease(raw)
        }
        val lease = ResourceLease(leaseHandle, type)
        try {
            lease.get()
        } catch (t: Throwable) {
            lease.close()
            throw t
        }
        return lease
    }

    inline fun <reified T : Any> acquire(id: String): ResourceLease<T> =
        acquire(id, T::class.java)

    inline fun <reified T : Any, R> useLease(id: String, block: (T) -> R): R =
        acquire<T>(id).use { lease -> block(lease.get()) }

    fun <T : Any> acquireShared(id: String, type: Class<T>): SharedResourceLease<T> {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val out = LongArray(1)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeAcquireSharedResource(managerHandle, id, out)
        }
        checkStatus(status, "acquireSharedResource('$id')")
        val leaseHandle = NativeHandle(out[0], "SharedResourceLease('$id')") { raw ->
            NativeBridge.nativeDestroySharedLease(raw)
        }
        val lease = SharedResourceLease(leaseHandle, type)
        try {
            lease.get()
        } catch (t: Throwable) {
            lease.close()
            throw t
        }
        return lease
    }

    inline fun <reified T : Any> acquireShared(id: String): SharedResourceLease<T> =
        acquireShared(id, T::class.java)

    inline fun <reified T : Any, R> useSharedLease(id: String, block: (T) -> R): R =
        acquireShared<T>(id).use { lease -> block(lease.get()) }

    fun setPinned(id: String, pinned: Boolean) {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val status = handle.use { managerHandle ->
            NativeBridge.nativeSetResourcePinned(managerHandle, id, pinned)
        }
        checkStatus(status, "setResourcePinned('$id')")
    }

    fun isPinned(id: String): Boolean {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val out = BooleanArray(1)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeIsResourcePinned(managerHandle, id, out)
        }
        checkStatus(status, "isResourcePinned('$id')")
        return out[0]
    }

    fun setEvictionWeight(id: String, weight: Int) {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        require(weight >= 0) { "Eviction weight must be non-negative" }
        val status = handle.use { managerHandle ->
            NativeBridge.nativeSetResourceEvictionWeight(managerHandle, id, weight)
        }
        checkStatus(status, "setResourceEvictionWeight('$id')")
    }

    fun evictionWeight(id: String): Int {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val out = IntArray(1)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeGetResourceEvictionWeight(managerHandle, id, out)
        }
        checkStatus(status, "getResourceEvictionWeight('$id')")
        return out[0]
    }

    fun unload(id: String) {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val status = handle.use { managerHandle ->
            NativeBridge.nativeUnloadResource(managerHandle, id)
        }
        checkStatus(status, "unloadResource('$id')")
    }

    fun state(id: String): ResourceState {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val out = IntArray(1)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeGetResourceState(managerHandle, id, out)
        }
        checkStatus(status, "getResourceState('$id')")
        return ResourceState.fromNative(out[0])
    }

    fun estimate(id: String): MemoryEstimate {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val out = LongArray(NativeDecoders.MEMORY_ESTIMATE_FIELDS)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeGetResourceEstimate(managerHandle, id, out)
        }
        checkStatus(status, "getResourceEstimate('$id')")
        return MemoryEstimate(
            residentBytes = out[0],
            initializationExtraBytes = out[1],
            workingExtraBytes = out[2],
        )
    }

    fun raiseEstimate(id: String, minimum: MemoryEstimate) {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val status = handle.use { managerHandle ->
            NativeBridge.nativeRaiseResourceEstimate(
                managerHandle = managerHandle,
                id = id,
                residentBytes = minimum.residentBytes,
                initializationExtraBytes = minimum.initializationExtraBytes,
                workingExtraBytes = minimum.workingExtraBytes,
            )
        }
        checkStatus(status, "raiseResourceEstimate('$id')")
    }

    fun setEstimate(id: String, estimate: MemoryEstimate) {
        require(id.isNotEmpty()) { "Resource id must not be empty" }
        val status = handle.use { managerHandle ->
            NativeBridge.nativeSetResourceEstimate(
                managerHandle = managerHandle,
                id = id,
                residentBytes = estimate.residentBytes,
                initializationExtraBytes = estimate.initializationExtraBytes,
                workingExtraBytes = estimate.workingExtraBytes,
            )
        }
        checkStatus(status, "setResourceEstimate('$id')")
    }

    fun stats(): ResourceManagerStats {
        val out = LongArray(NativeDecoders.MANAGER_STATS_FIELDS)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeGetManagerStats(managerHandle, out)
        }
        checkStatus(status, "getManagerStats")
        return NativeDecoders.decodeManagerStats(out)
    }

    fun memory(): MemorySnapshot {
        val out = LongArray(NativeDecoders.MEMORY_SNAPSHOT_FIELDS)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeGetMemory(managerHandle, out)
        }
        checkStatus(status, "getMemory")
        return MemorySnapshot(
            budgetBytes = out[0],
            reservedBytes = out[1],
            availableBytes = out[2],
        )
    }

    fun setBudget(budgetBytes: Long) {
        require(budgetBytes >= 0L) { "budgetBytes must be non-negative" }
        val status = handle.use { managerHandle ->
            NativeBridge.nativeSetBudget(managerHandle, budgetBytes)
        }
        checkStatus(status, "setBudget")
    }

    fun trimIdle(): Long {
        val out = LongArray(1)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeTrimIdle(managerHandle, out)
        }
        checkStatus(status, "trimIdle")
        return out[0]
    }

    fun admission(): AdmissionSnapshot {
        val out = LongArray(NativeDecoders.ADMISSION_SNAPSHOT_FIELDS)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeGetAdmission(managerHandle, out)
        }
        checkStatus(status, "getAdmission")
        return NativeDecoders.decodeAdmission(out)
    }

    fun updateAdmission(
        expectedRevision: Long,
        headroomBytes: Long?,
    ): AdmissionSnapshot {
        if (headroomBytes != null) {
            require(headroomBytes >= 0L) { "headroomBytes must be non-negative" }
        }
        val out = LongArray(NativeDecoders.ADMISSION_SNAPSHOT_FIELDS)
        val status = handle.use { managerHandle ->
            NativeBridge.nativeUpdateAdmission(
                managerHandle = managerHandle,
                expectedRevision = expectedRevision,
                headroomBytes = headroomBytes ?: 0L,
                hasHeadroom = headroomBytes != null,
                outSnapshot = out,
            )
        }
        checkStatus(status, "updateAdmission")
        return NativeDecoders.decodeAdmission(out)
    }

    fun refreshPressure(
        probe: MemoryProbe,
        options: PressureOptions = PressureOptions(),
    ): PressureResult {
        require(options.hysteresisBytes == 0L) {
            "Use AllocWarden.createPressureController(options) when hysteresisBytes > 0"
        }
        val out = LongArray(NativeDecoders.PRESSURE_RESULT_FIELDS)
        val status = handle.use { managerHandle ->
            probe.withNativeHandle { probeHandle ->
                NativeBridge.nativeRefreshPressure(
                    managerHandle = managerHandle,
                    probeHandle = probeHandle,
                    safetyReserve = options.safetyReserveBytes,
                    lowHeadroom = options.lowHeadroomBytes,
                    maxSampleAgeMs = options.maxSampleAgeMs,
                    trimOnCritical = options.trimOnCritical,
                    outResult = out,
                )
            }
        }
        checkStatus(status, "refreshPressure")
        return NativeDecoders.decodePressureResult(out)
    }

    fun createScheduler(options: SchedulerOptions = SchedulerOptions()): TaskScheduler {
        val out = LongArray(1)
        val status = handle.use { managerHandle ->
            if (options.agingIntervalMs > 0L) {
                NativeBridge.nativeCreateSchedulerEx(
                    managerHandle = managerHandle,
                    maxConcurrentTasks = options.maxConcurrentTasks,
                    maxPendingTasks = options.maxPendingTasks,
                    agingIntervalMs = options.agingIntervalMs,
                    outSchedulerHandle = out,
                )
            } else {
                NativeBridge.nativeCreateScheduler(
                    managerHandle = managerHandle,
                    maxConcurrentTasks = options.maxConcurrentTasks,
                    maxPendingTasks = options.maxPendingTasks,
                    outSchedulerHandle = out,
                )
            }
        }
        checkStatus(status, "createScheduler")
        val schedulerHandle = NativeHandle(out[0], "TaskScheduler") { raw ->
            NativeBridge.nativeDestroyScheduler(raw)
        }
        return TaskScheduler(schedulerHandle)
    }

    internal fun <R> withNativeHandle(block: (Long) -> R): R = handle.use(block)

    override fun close() {
        handle.close()
    }
}

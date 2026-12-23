package io.github.tomasmaciej.allocwarden

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import java.util.concurrent.locks.ReentrantLock
import java.util.concurrent.locks.ReentrantReadWriteLock
import kotlin.concurrent.read
import kotlin.concurrent.withLock
import kotlin.concurrent.write

private class StopCallbackAdapter(
    private val invocationDepth: ThreadLocal<Int>,
    private val callback: () -> Unit,
) : NativeStopCallback {
    override fun onStop() {
        val prev = invocationDepth.get() ?: 0
        invocationDepth.set(prev + 1)
        try {
            callback()
        } finally {
            if (prev == 0) {
                invocationDepth.remove()
            } else {
                invocationDepth.set(prev)
            }
        }
    }
}

private class StopCallbackRegistration(
    initialRawCallback: Long,
    private val invocationDepth: ThreadLocal<Int>,
    private val onDestroyed: (StopCallbackRegistration) -> Unit,
) : AutoCloseable {
    private val stateLock = ReentrantLock()
    private val destroyedCondition = stateLock.newCondition()
    private var rawCallback: Long = initialRawCallback
    private var closing: Boolean = false
    private var destroyed: Boolean = false

    override fun close() {
        // Re-entrant close() from inside its own onStop() callback avoids self-deadlock;
        // destruction is safely deferred until StopToken.invalidate().
        if ((invocationDepth.get() ?: 0) > 0) {
            return
        }

        val handleToDestroy: Long = stateLock.withLock {
            if (destroyed) {
                return
            }
            if (closing) {
                var interrupted = false
                while (!destroyed) {
                    try {
                        destroyedCondition.await()
                    } catch (_: InterruptedException) {
                        interrupted = true
                    }
                }
                if (interrupted) {
                    Thread.currentThread().interrupt()
                }
                return
            }
            closing = true
            val raw = rawCallback
            rawCallback = 0L
            raw
        }

        try {
            if (handleToDestroy != 0L) {
                // Blocks until any in-flight native onStop() invocation has returned.
                NativeBridge.nativeDestroyStopCallback(handleToDestroy)
            }
        } finally {
            stateLock.withLock {
                destroyed = true
                destroyedCondition.signalAll()
            }
            onDestroyed(this)
        }
    }
}

class StopToken internal constructor(initialHandle: Long) {
    private val lock = ReentrantReadWriteLock()
    private val registrations = mutableListOf<StopCallbackRegistration>()

    @Volatile
    private var rawHandle: Long = initialHandle

    val isStopRequested: Boolean
        get() = lock.read {
            val handle = rawHandle
            check(handle != 0L) {
                "StopToken is only valid during task or cancellable load callback execution"
            }
            val out = BooleanArray(1)
            val status = NativeBridge.nativeStopRequested(handle, out)
            checkStatus(status, "stopRequested")
            out[0]
        }

    fun registerCallback(onStop: () -> Unit): AutoCloseable {
        val out = LongArray(1)
        val depth = ThreadLocal<Int>()
        val adapter = StopCallbackAdapter(depth, onStop)
        return lock.read {
            val handle = rawHandle
            check(handle != 0L) {
                "StopToken is only valid during task or cancellable load callback execution"
            }
            val status = NativeBridge.nativeRegisterStopCallback(handle, adapter, out)
            checkStatus(status, "registerStopCallback")
            try {
                val reg = StopCallbackRegistration(out[0], depth) { completed ->
                    synchronized(registrations) {
                        registrations.remove(completed)
                    }
                }
                synchronized(registrations) {
                    registrations.add(reg)
                }
                reg
            } catch (t: Throwable) {
                NativeBridge.nativeDestroyStopCallback(out[0])
                throw t
            }
        }
    }

    internal fun invalidate() {
        lock.write {
            rawHandle = 0L
        }
        val dangling = synchronized(registrations) {
            val copy = registrations.toList()
            registrations.clear()
            copy
        }
        // Waits for any concurrent reg.close() to finish nativeDestroyStopCallback before
        // returning to native C++ where aw_stop_token will be destroyed.
        dangling.forEach { it.close() }
    }
}

internal interface TaskOutcomeAdapter<R> {
    val completion: CompletableDeferred<TaskOutcome<R>>

    fun decodeOutcome(status: Int, acquireStatus: Int, callbackStatus: Int): TaskOutcome<R>
}

internal class TaskCallbackAdapter<T : Any, R>(
    private val resourceType: Class<T>,
    private val block: (T, StopToken) -> R,
) : NativeTaskCallback, TaskOutcomeAdapter<R> {
    override val completion: CompletableDeferred<TaskOutcome<R>> = CompletableDeferred()

    @Volatile
    var value: R? = null
        private set

    @Volatile
    var failure: Throwable? = null
        private set

    override fun execute(resource: Any, stopTokenHandle: Long): Int {
        val token = StopToken(stopTokenHandle)
        return try {
            val typed = resourceType.cast(resource)
            value = block(typed, token)
            AllocWardenStatus.OK.code
        } catch (t: Throwable) {
            failure = t
            when (t) {
                is AllocWardenException ->
                    if (t.status != AllocWardenStatus.OK) t.status.code
                    else AllocWardenStatus.INTERNAL_ERROR.code
                is OutOfMemoryError -> AllocWardenStatus.OUT_OF_MEMORY.code
                else -> AllocWardenStatus.INTERNAL_ERROR.code
            }
        } finally {
            token.invalidate()
        }
    }

    override fun onComplete(status: Int, acquireStatus: Int, callbackStatus: Int) {
        try {
            completion.complete(decodeOutcome(status, acquireStatus, callbackStatus))
        } catch (t: Throwable) {
            completion.completeExceptionally(t)
        }
    }

    @Suppress("UNCHECKED_CAST")
    override fun decodeOutcome(status: Int, acquireStatus: Int, callbackStatus: Int): TaskOutcome<R> =
        when (TaskStatus.fromNative(status)) {
            TaskStatus.COMPLETED -> TaskOutcome.Completed(value as R)
            TaskStatus.CANCELLED -> TaskOutcome.Cancelled
            TaskStatus.RESOURCE_UNAVAILABLE ->
                TaskOutcome.ResourceUnavailable(AllocWardenStatus.fromCode(acquireStatus))
            TaskStatus.FAILED ->
                TaskOutcome.Failed(
                    status = AllocWardenStatus.fromCode(callbackStatus),
                    cause = failure,
                )
            TaskStatus.QUEUE_FULL -> TaskOutcome.QueueFull
            TaskStatus.STOPPED -> TaskOutcome.Stopped
        }
}

internal class MultiTaskCallbackAdapter<R>(
    private val block: (List<Any>, StopToken) -> R,
) : NativeMultiTaskCallback, TaskOutcomeAdapter<R> {
    override val completion: CompletableDeferred<TaskOutcome<R>> = CompletableDeferred()

    @Volatile
    var value: R? = null
        private set

    @Volatile
    var failure: Throwable? = null
        private set

    override fun execute(resources: Array<Any>, stopTokenHandle: Long): Int {
        val token = StopToken(stopTokenHandle)
        return try {
            value = block(resources.asList(), token)
            AllocWardenStatus.OK.code
        } catch (t: Throwable) {
            failure = t
            when (t) {
                is AllocWardenException ->
                    if (t.status != AllocWardenStatus.OK) t.status.code
                    else AllocWardenStatus.INTERNAL_ERROR.code
                is OutOfMemoryError -> AllocWardenStatus.OUT_OF_MEMORY.code
                else -> AllocWardenStatus.INTERNAL_ERROR.code
            }
        } finally {
            token.invalidate()
        }
    }

    override fun onComplete(status: Int, acquireStatus: Int, callbackStatus: Int) {
        try {
            completion.complete(decodeOutcome(status, acquireStatus, callbackStatus))
        } catch (t: Throwable) {
            completion.completeExceptionally(t)
        }
    }

    @Suppress("UNCHECKED_CAST")
    override fun decodeOutcome(status: Int, acquireStatus: Int, callbackStatus: Int): TaskOutcome<R> =
        when (TaskStatus.fromNative(status)) {
            TaskStatus.COMPLETED -> TaskOutcome.Completed(value as R)
            TaskStatus.CANCELLED -> TaskOutcome.Cancelled
            TaskStatus.RESOURCE_UNAVAILABLE ->
                TaskOutcome.ResourceUnavailable(AllocWardenStatus.fromCode(acquireStatus))
            TaskStatus.FAILED ->
                TaskOutcome.Failed(
                    status = AllocWardenStatus.fromCode(callbackStatus),
                    cause = failure,
                )
            TaskStatus.QUEUE_FULL -> TaskOutcome.QueueFull
            TaskStatus.STOPPED -> TaskOutcome.Stopped
        }
}

class ScheduledTask<R> internal constructor(
    private val handle: NativeHandle,
    private val adapter: TaskOutcomeAdapter<R>,
) : AutoCloseable {
    companion object {
        const val INFINITE_TIMEOUT_MS: Long = -1L
        private const val MAX_FINITE_TIMEOUT_MS: Long = 0xFFFFFFFEL
    }

    val isClosed: Boolean
        get() = handle.isClosed

    val isCompleted: Boolean
        get() = adapter.completion.isCompleted

    fun cancel(): Boolean {
        val out = BooleanArray(1)
        val status = handle.use { taskHandle ->
            NativeBridge.nativeTaskCancel(taskHandle, out)
        }
        checkStatus(status, "taskCancel")
        return out[0]
    }

    fun poll(): TaskOutcome<R>? = awaitBlocking(0L)

    fun awaitBlocking(timeoutMs: Long = INFINITE_TIMEOUT_MS): TaskOutcome<R>? {
        require(timeoutMs == INFINITE_TIMEOUT_MS || timeoutMs in 0L..MAX_FINITE_TIMEOUT_MS) {
            "timeoutMs must be -1 (infinite) or in 0..$MAX_FINITE_TIMEOUT_MS"
        }
        val out = IntArray(NativeDecoders.TASK_RESULT_FIELDS)
        val status = handle.use { taskHandle ->
            NativeBridge.nativeTaskWait(taskHandle, timeoutMs, out)
        }
        if (status == AllocWardenStatus.TIMEOUT.code) {
            return null
        }
        checkStatus(status, "taskWait")
        return adapter.decodeOutcome(out[0], out[1], out[2])
    }

    suspend fun await(): TaskOutcome<R> {
        return try {
            currentCoroutineContext().ensureActive()
            adapter.completion.await()
        } catch (ce: CancellationException) {
            runCatching { cancel() }
            throw ce
        }
    }

    override fun close() {
        handle.close()
    }
}

class TaskScheduler internal constructor(
    private val handle: NativeHandle,
) : AutoCloseable {
    val isClosed: Boolean
        get() = handle.isClosed

    fun <T : Any, R> submit(
        resourceId: String,
        type: Class<T>,
        priority: TaskPriority = TaskPriority.NORMAL,
        block: (resource: T, stopToken: StopToken) -> R,
    ): ScheduledTask<R> {
        require(resourceId.isNotEmpty()) { "resourceId must not be empty" }
        val adapter = TaskCallbackAdapter(type, block)
        val out = LongArray(1)
        val status = handle.use { schedulerHandle ->
            NativeBridge.nativeSchedulerSubmit(
                schedulerHandle = schedulerHandle,
                id = resourceId,
                priority = priority.nativeValue,
                taskCallback = adapter,
                outTaskHandle = out,
            )
        }
        checkStatus(status, "schedulerSubmit('$resourceId')")
        val taskHandle = NativeHandle(out[0], "ScheduledTask('$resourceId')") { raw ->
            NativeBridge.nativeDestroyTask(raw)
        }
        return ScheduledTask(taskHandle, adapter)
    }

    inline fun <reified T : Any, R> submit(
        resourceId: String,
        priority: TaskPriority = TaskPriority.NORMAL,
        noinline block: (resource: T, stopToken: StopToken) -> R,
    ): ScheduledTask<R> = submit(resourceId, T::class.java, priority, block)

    suspend fun <T : Any, R> execute(
        resourceId: String,
        type: Class<T>,
        priority: TaskPriority = TaskPriority.NORMAL,
        block: (resource: T, stopToken: StopToken) -> R,
    ): TaskOutcome<R> {
        currentCoroutineContext().ensureActive()
        val task = submit(resourceId, type, priority, block)
        return try {
            task.await()
        } finally {
            task.close()
        }
    }

    suspend inline fun <reified T : Any, R> execute(
        resourceId: String,
        priority: TaskPriority = TaskPriority.NORMAL,
        noinline block: (resource: T, stopToken: StopToken) -> R,
    ): TaskOutcome<R> = execute(resourceId, T::class.java, priority, block)

    fun <R> submitMulti(
        resourceIds: List<String>,
        priority: TaskPriority = TaskPriority.NORMAL,
        block: (resources: List<Any>, stopToken: StopToken) -> R,
    ): ScheduledTask<R> {
        require(resourceIds.isNotEmpty()) { "resourceIds must not be empty" }
        require(resourceIds.all { it.isNotEmpty() }) { "resourceIds must not contain empty IDs" }
        require(resourceIds.toSet().size == resourceIds.size) {
            "resourceIds must not contain duplicates"
        }
        val adapter = MultiTaskCallbackAdapter(block)
        val out = LongArray(1)
        val idsArray = resourceIds.toTypedArray()
        val status = handle.use { schedulerHandle ->
            NativeBridge.nativeSchedulerSubmitMulti(
                schedulerHandle = schedulerHandle,
                ids = idsArray,
                priority = priority.nativeValue,
                taskCallback = adapter,
                outTaskHandle = out,
            )
        }
        checkStatus(status, "schedulerSubmitMulti(${resourceIds.joinToString()})")
        val taskHandle = NativeHandle(out[0], "ScheduledTask(${resourceIds.joinToString()})") { raw ->
            NativeBridge.nativeDestroyTask(raw)
        }
        return ScheduledTask(taskHandle, adapter)
    }

    suspend fun <R> executeMulti(
        resourceIds: List<String>,
        priority: TaskPriority = TaskPriority.NORMAL,
        block: (resources: List<Any>, stopToken: StopToken) -> R,
    ): TaskOutcome<R> {
        currentCoroutineContext().ensureActive()
        val task = submitMulti(resourceIds, priority, block)
        return try {
            task.await()
        } finally {
            task.close()
        }
    }

    suspend fun <A : Any, B : Any, R> executePair(
        firstResourceId: String,
        secondResourceId: String,
        firstType: Class<A>,
        secondType: Class<B>,
        priority: TaskPriority = TaskPriority.NORMAL,
        block: (first: A, second: B, stopToken: StopToken) -> R,
    ): TaskOutcome<R> =
        executeMulti(listOf(firstResourceId, secondResourceId), priority) { resources, stop ->
            val first = firstType.cast(resources[0])
            val second = secondType.cast(resources[1])
            block(first, second, stop)
        }

    suspend inline fun <reified A : Any, reified B : Any, R> executePair(
        firstResourceId: String,
        secondResourceId: String,
        priority: TaskPriority = TaskPriority.NORMAL,
        noinline block: (first: A, second: B, stopToken: StopToken) -> R,
    ): TaskOutcome<R> =
        executePair(
            firstResourceId = firstResourceId,
            secondResourceId = secondResourceId,
            firstType = A::class.java,
            secondType = B::class.java,
            priority = priority,
            block = block,
        )

    fun requestStop() {
        val status = handle.use { schedulerHandle ->
            NativeBridge.nativeSchedulerRequestStop(schedulerHandle)
        }
        checkStatus(status, "schedulerRequestStop")
    }

    fun stats(): TaskSchedulerStats {
        val out = LongArray(NativeDecoders.SCHEDULER_STATS_FIELDS)
        val status = handle.use { schedulerHandle ->
            NativeBridge.nativeGetSchedulerStats(schedulerHandle, out)
        }
        checkStatus(status, "getSchedulerStats")
        return NativeDecoders.decodeSchedulerStats(out)
    }

    override fun close() {
        handle.close()
    }
}

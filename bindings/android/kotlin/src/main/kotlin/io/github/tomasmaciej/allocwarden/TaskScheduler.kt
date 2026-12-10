package io.github.tomasmaciej.allocwarden

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import java.util.concurrent.locks.ReentrantReadWriteLock
import kotlin.concurrent.read
import kotlin.concurrent.write

private class StopCallbackAdapter(
    private val callback: () -> Unit,
) : NativeStopCallback {
    override fun onStop() {
        callback()
    }
}

class StopToken internal constructor(initialHandle: Long) {
    private val lock = ReentrantReadWriteLock()
    private val registrations = mutableListOf<NativeHandle>()

    @Volatile
    private var rawHandle: Long = initialHandle

    val isStopRequested: Boolean
        get() = lock.read {
            val handle = rawHandle
            check(handle != 0L) { "StopToken is only valid during task callback execution" }
            val out = BooleanArray(1)
            val status = NativeBridge.nativeStopRequested(handle, out)
            checkStatus(status, "stopRequested")
            out[0]
        }

    fun registerCallback(onStop: () -> Unit): AutoCloseable {
        val out = LongArray(1)
        val adapter = StopCallbackAdapter(onStop)
        val registrationHandle = lock.read {
            val handle = rawHandle
            check(handle != 0L) { "StopToken is only valid during task callback execution" }
            val status = NativeBridge.nativeRegisterStopCallback(handle, adapter, out)
            checkStatus(status, "registerStopCallback")
            NativeHandle(out[0], "StopCallback") { raw ->
                NativeBridge.nativeDestroyStopCallback(raw)
            }
        }
        synchronized(registrations) {
            if (rawHandle == 0L) {
                registrationHandle.close()
                throw IllegalStateException("StopToken is only valid during task callback execution")
            }
            registrations.add(registrationHandle)
        }
        return AutoCloseable {
            synchronized(registrations) {
                registrations.remove(registrationHandle)
            }
            registrationHandle.close()
        }
    }

    internal fun invalidate() {
        val dangling = synchronized(registrations) {
            val copy = registrations.toList()
            registrations.clear()
            copy
        }
        dangling.forEach { it.close() }
        lock.write {
            rawHandle = 0L
        }
    }
}

internal class TaskCallbackAdapter<T : Any, R>(
    private val resourceType: Class<T>,
    private val block: (T, StopToken) -> R,
) : NativeTaskCallback {
    val completion: CompletableDeferred<TaskOutcome<R>> = CompletableDeferred()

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
                is AllocWardenException -> t.status.code
                is OutOfMemoryError -> AllocWardenStatus.OUT_OF_MEMORY.code
                else -> AllocWardenStatus.INTERNAL_ERROR.code
            }
        } finally {
            token.invalidate()
        }
    }

    override fun onComplete(status: Int, acquireStatus: Int, callbackStatus: Int) {
        completion.complete(decodeOutcome(status, acquireStatus, callbackStatus))
    }

    @Suppress("UNCHECKED_CAST")
    fun decodeOutcome(status: Int, acquireStatus: Int, callbackStatus: Int): TaskOutcome<R> =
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
    private val adapter: TaskCallbackAdapter<*, R>,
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
        } catch (ce: CancellationException) {
            runCatching { task.cancel() }
            throw ce
        } finally {
            task.close()
        }
    }

    suspend inline fun <reified T : Any, R> execute(
        resourceId: String,
        priority: TaskPriority = TaskPriority.NORMAL,
        noinline block: (resource: T, stopToken: StopToken) -> R,
    ): TaskOutcome<R> = execute(resourceId, T::class.java, priority, block)

    fun requestStop() {
        val status = handle.use { schedulerHandle ->
            NativeBridge.nativeSchedulerRequestStop(schedulerHandle)
        }
        checkStatus(status, "schedulerRequestStop")
    }

    override fun close() {
        handle.close()
    }
}

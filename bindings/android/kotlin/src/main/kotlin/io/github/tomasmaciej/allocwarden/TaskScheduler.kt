package io.github.tomasmaciej.allocwarden

import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.launch
import kotlinx.coroutines.suspendCancellableCoroutine
import java.util.concurrent.atomic.AtomicReference
import java.util.concurrent.locks.ReentrantReadWriteLock
import kotlin.concurrent.read
import kotlin.concurrent.write
import kotlin.coroutines.resume
import kotlin.coroutines.resumeWithException

class StopToken internal constructor(initialHandle: Long) {
    private val lock = ReentrantReadWriteLock()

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

    internal fun invalidate() {
        lock.write {
            rawHandle = 0L
        }
    }
}

internal class TaskCallbackAdapter<T : Any, R>(
    private val resourceType: Class<T>,
    private val block: (T, StopToken) -> R,
) {
    @Volatile
    var value: R? = null
        private set

    @Volatile
    var failure: Throwable? = null
        private set

    @Suppress("unused")
    fun execute(resource: Any, stopTokenHandle: Long): Int {
        val token = StopToken(stopTokenHandle)
        return try {
            val typed = resourceType.cast(resource)
            value = block(typed, token)
            AllocWardenStatus.OK.code
        } catch (t: Throwable) {
            failure = t
            if (t is AllocWardenException) {
                t.status.code
            } else {
                AllocWardenStatus.INTERNAL_ERROR.code
            }
        } finally {
            token.invalidate()
        }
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
        return decodeOutcome(out)
    }

    suspend fun await(
        waitDispatcher: CoroutineDispatcher = Dispatchers.IO,
    ): TaskOutcome<R> = coroutineScope {
        val outcomeRef = AtomicReference<TaskOutcome<R>?>()
        val errorRef = AtomicReference<Throwable?>()
        val waiter = launch(waitDispatcher) {
            try {
                outcomeRef.set(
                    awaitBlocking(INFINITE_TIMEOUT_MS)
                        ?: throw AllocWardenException(
                            AllocWardenStatus.TIMEOUT,
                            "Infinite task wait returned timeout",
                        )
                )
            } catch (t: Throwable) {
                errorRef.set(t)
            }
        }
        suspendCancellableCoroutine { cont ->
            cont.invokeOnCancellation {
                runCatching { cancel() }
            }
            waiter.invokeOnCompletion { completionError ->
                if (!cont.isActive) {
                    return@invokeOnCompletion
                }
                val err = errorRef.get() ?: completionError
                if (err != null) {
                    cont.resumeWithException(err)
                } else {
                    @Suppress("UNCHECKED_CAST")
                    cont.resume(outcomeRef.get() as TaskOutcome<R>)
                }
            }
        }
    }

    @Suppress("UNCHECKED_CAST")
    private fun decodeOutcome(raw: IntArray): TaskOutcome<R> =
        when (TaskStatus.fromNative(raw[0])) {
            TaskStatus.COMPLETED -> TaskOutcome.Completed(adapter.value as R)
            TaskStatus.CANCELLED -> TaskOutcome.Cancelled
            TaskStatus.RESOURCE_UNAVAILABLE ->
                TaskOutcome.ResourceUnavailable(AllocWardenStatus.fromCode(raw[1]))
            TaskStatus.FAILED ->
                TaskOutcome.Failed(
                    status = AllocWardenStatus.fromCode(raw[2]),
                    cause = adapter.failure,
                )
            TaskStatus.QUEUE_FULL -> TaskOutcome.QueueFull
            TaskStatus.STOPPED -> TaskOutcome.Stopped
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
        waitDispatcher: CoroutineDispatcher = Dispatchers.IO,
        block: (resource: T, stopToken: StopToken) -> R,
    ): TaskOutcome<R> {
        val task = submit(resourceId, type, priority, block)
        return try {
            task.await(waitDispatcher)
        } finally {
            task.close()
        }
    }

    suspend inline fun <reified T : Any, R> execute(
        resourceId: String,
        priority: TaskPriority = TaskPriority.NORMAL,
        waitDispatcher: CoroutineDispatcher = Dispatchers.IO,
        noinline block: (resource: T, stopToken: StopToken) -> R,
    ): TaskOutcome<R> = execute(resourceId, T::class.java, priority, waitDispatcher, block)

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

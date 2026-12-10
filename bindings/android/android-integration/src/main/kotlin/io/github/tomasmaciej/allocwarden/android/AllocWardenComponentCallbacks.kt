package io.github.tomasmaciej.allocwarden.android

import android.content.ComponentCallbacks2
import android.content.res.Configuration
import java.util.concurrent.Executor
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.TimeUnit

class AllocWardenComponentCallbacks private constructor(
    private val controller: AndroidMemoryTrimController,
    private val executor: Executor,
    private val ownedExecutor: ExecutorService?,
    private val onReport: ((TrimMemoryReport) -> Unit)?,
    private val onError: ((Throwable) -> Unit)?,
) : ComponentCallbacks2, AutoCloseable {
    @Volatile
    private var closed: Boolean = false

    constructor(
        controller: AndroidMemoryTrimController,
        executor: Executor,
        onReport: ((TrimMemoryReport) -> Unit)? = null,
        onError: ((Throwable) -> Unit)? = null,
    ) : this(
        controller = controller,
        executor = executor,
        ownedExecutor = null,
        onReport = onReport,
        onError = onError,
    )

    private constructor(
        controller: AndroidMemoryTrimController,
        ownedExecutor: ExecutorService,
        onReport: ((TrimMemoryReport) -> Unit)?,
        onError: ((Throwable) -> Unit)?,
    ) : this(
        controller = controller,
        executor = ownedExecutor,
        ownedExecutor = ownedExecutor,
        onReport = onReport,
        onError = onError,
    )

    constructor(
        controller: AndroidMemoryTrimController,
        onReport: ((TrimMemoryReport) -> Unit)? = null,
        onError: ((Throwable) -> Unit)? = null,
    ) : this(
        controller = controller,
        ownedExecutor = Executors.newSingleThreadExecutor { runnable ->
            Thread(runnable, "alloc-warden-trim").apply { isDaemon = true }
        },
        onReport = onReport,
        onError = onError,
    )

    override fun onTrimMemory(level: Int) {
        dispatch { controller.onTrimMemory(level) }
    }

    override fun onConfigurationChanged(newConfig: Configuration) = Unit

    @Suppress("OVERRIDE_DEPRECATION")
    @Deprecated("Deprecated in Android API 34; forwards to complete trim.")
    override fun onLowMemory() {
        dispatch { controller.onLowMemory() }
    }

    override fun close() {
        closed = true
        ownedExecutor?.shutdown()
    }

    fun close(awaitTerminationMs: Long): Boolean {
        require(awaitTerminationMs >= 0L) { "awaitTerminationMs must be non-negative" }
        closed = true
        val owned = ownedExecutor ?: return true
        owned.shutdown()
        return owned.awaitTermination(awaitTerminationMs, TimeUnit.MILLISECONDS)
    }

    private fun dispatch(action: () -> TrimMemoryReport) {
        if (closed) {
            return
        }
        try {
            executor.execute {
                if (closed) {
                    return@execute
                }
                try {
                    val report = action()
                    if (!closed) {
                        onReport?.invoke(report)
                    }
                } catch (e: IllegalStateException) {
                    if (!closed) {
                        onError?.invoke(e)
                    }
                } catch (e: Exception) {
                    onError?.invoke(e)
                } catch (err: Error) {
                    val handler = onError
                    if (handler != null) {
                        handler.invoke(err)
                    } else {
                        throw err
                    }
                }
            }
        } catch (e: RejectedExecutionException) {
            if (!closed) {
                onError?.invoke(e)
            }
        }
    }
}

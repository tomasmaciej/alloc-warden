package io.github.tomasmaciej.allocwarden.android

import android.content.ComponentCallbacks2
import android.content.res.Configuration
import java.util.concurrent.Executor
import java.util.concurrent.ExecutorService
import java.util.concurrent.Executors

class AllocWardenComponentCallbacks private constructor(
    private val controller: AndroidMemoryTrimController,
    private val executor: Executor,
    private val ownedExecutor: ExecutorService?,
    private val onReport: ((TrimMemoryReport) -> Unit)?,
    private val onError: ((Throwable) -> Unit)?,
) : ComponentCallbacks2, AutoCloseable {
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

    @Deprecated("Deprecated in Android API 34; forwards to complete trim.")
    override fun onLowMemory() {
        dispatch { controller.onLowMemory() }
    }

    override fun close() {
        ownedExecutor?.shutdown()
    }

    private fun dispatch(action: () -> TrimMemoryReport) {
        executor.execute {
            try {
                val report = action()
                onReport?.invoke(report)
            } catch (t: Throwable) {
                onError?.invoke(t)
            }
        }
    }
}

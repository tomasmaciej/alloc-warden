package io.github.tomasmaciej.allocwarden.android

import android.content.ComponentCallbacks2
import android.content.res.Configuration
import io.github.tomasmaciej.allocwarden.AllocWarden
import io.github.tomasmaciej.allocwarden.MemoryEstimate
import io.github.tomasmaciej.allocwarden.ResourceState
import org.junit.jupiter.api.Test
import java.util.concurrent.CountDownLatch
import java.util.concurrent.Executor
import java.util.concurrent.Executors
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertIs
import kotlin.test.assertNotEquals
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertTrue

class AllocWardenComponentCallbacksTest {
    @Test
    fun onTrimMemoryOffloadsWorkOffCallingThreadAndDeliversReport() {
        val callerThread = Thread.currentThread()
        val reportThread = AtomicReference<Thread?>(null)
        val reportRef = AtomicReference<TrimMemoryReport?>(null)
        val errorRef = AtomicReference<Throwable?>(null)
        val done = CountDownLatch(1)

        AllocWarden.createManager(32L * 1024 * 1024).use { manager ->
            manager.register(
                id = "model",
                estimate = MemoryEstimate(residentBytes = 4L * 1024 * 1024),
                load = { "weights" },
                destroy = {},
            )
            manager.useLease<String, Unit>("model") {}

            val controller = AndroidMemoryTrimController(
                manager = manager,
                probe = null,
                policy = TrimMemoryPolicy(
                    trimOnUiHidden = true,
                    backgroundBudgetBytes = 8L * 1024 * 1024,
                ),
            )

            val callbacks = AllocWardenComponentCallbacks(
                controller = controller,
                onReport = { report ->
                    reportThread.set(Thread.currentThread())
                    reportRef.set(report)
                    done.countDown()
                },
                onError = { err ->
                    errorRef.set(err)
                    done.countDown()
                },
            )

            callbacks.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN)
            assertTrue(done.await(5, TimeUnit.SECONDS))
            assertTrue(callbacks.close(5_000))

            assertNull(errorRef.get())
            assertNotEquals(callerThread, reportThread.get())
            val report = assertNotNull(reportRef.get())
            assertEquals(TrimMemoryLevel.UI_HIDDEN, report.level)
            assertEquals(1L, report.idleEvictedCount)
            assertTrue(report.budgetAdjusted)
            assertEquals(8L * 1024 * 1024, manager.memory().budgetBytes)
            assertEquals(ResourceState.UNLOADED, manager.state("model"))
        }
    }

    @Test
    @Suppress("DEPRECATION")
    fun onLowMemoryForwardsToCompleteTrim() {
        val reportRef = AtomicReference<TrimMemoryReport?>(null)
        val directExecutor = Executor { runnable -> runnable.run() }

        AllocWarden.createManager(32L * 1024 * 1024).use { manager ->
            manager.register(
                id = "cache",
                estimate = MemoryEstimate(residentBytes = 2L * 1024 * 1024),
                load = { ByteArray(64) },
                destroy = {},
            )
            manager.useLease<ByteArray, Unit>("cache") {}

            val controller = AndroidMemoryTrimController(manager = manager, probe = null)
            AllocWardenComponentCallbacks(
                controller = controller,
                executor = directExecutor,
                onReport = { reportRef.set(it) },
            ).use { callbacks ->
                callbacks.onLowMemory()
            }

            val report = assertNotNull(reportRef.get())
            assertEquals(TrimMemoryLevel.COMPLETE, report.level)
            assertEquals(1L, report.idleEvictedCount)
            assertEquals(ResourceState.UNLOADED, manager.state("cache"))
        }
    }

    @Test
    @Suppress("DEPRECATION")
    fun trimCallbacksAfterCloseNeverThrowOrInvokeHandlers() {
        val reportCount = AtomicInteger(0)
        val errorCount = AtomicInteger(0)

        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            val controller = AndroidMemoryTrimController(manager = manager, probe = null)
            val callbacks = AllocWardenComponentCallbacks(
                controller = controller,
                onReport = { reportCount.incrementAndGet() },
                onError = { errorCount.incrementAndGet() },
            )
            assertTrue(callbacks.close(5_000))

            // Late Android callbacks arriving after close() must be ignored cleanly on caller thread.
            callbacks.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_BACKGROUND)
            callbacks.onLowMemory()
            callbacks.onConfigurationChanged(Configuration())

            assertEquals(0, reportCount.get())
            assertEquals(0, errorCount.get())
        }
    }

    @Test
    fun rejectedExecutionFromExternalExecutorRoutesToOnErrorWithoutCrashingCaller() {
        val errorRef = AtomicReference<Throwable?>(null)
        val externalExecutor = Executors.newSingleThreadExecutor()
        externalExecutor.shutdownNow()

        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            val controller = AndroidMemoryTrimController(manager = manager, probe = null)
            AllocWardenComponentCallbacks(
                controller = controller,
                executor = externalExecutor,
                onError = { errorRef.set(it) },
            ).use { callbacks ->
                callbacks.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_BACKGROUND)
            }
        }

        assertIs<RejectedExecutionException>(errorRef.get())
    }

    @Test
    fun errorsArePropagatedWhenOnErrorIsNullAndDeliveredWhenConfigured() {
        val directExecutor = Executor { runnable -> runnable.run() }

        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            val controller = AndroidMemoryTrimController(manager = manager, probe = null)

            val withoutHandler = AllocWardenComponentCallbacks(
                controller = controller,
                executor = directExecutor,
                onReport = { throw AssertionError("fatal test error") },
                onError = null,
            )
            val propagated = assertFailsWith<AssertionError> {
                withoutHandler.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW)
            }
            assertEquals("fatal test error", propagated.message)
            withoutHandler.close()

            val captured = AtomicReference<Throwable?>(null)
            val withHandler = AllocWardenComponentCallbacks(
                controller = controller,
                executor = directExecutor,
                onReport = { throw AssertionError("handled test error") },
                onError = { captured.set(it) },
            )
            withHandler.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW)
            withHandler.close()
            val delivered = assertIs<AssertionError>(captured.get())
            assertEquals("handled test error", delivered.message)
        }
    }

    @Test
    fun closedManagerDuringInFlightTrimIsIgnoredAfterCallbacksClose() {
        val manager = AllocWarden.createManager(16L * 1024 * 1024)
        val controller = AndroidMemoryTrimController(manager = manager, probe = null)
        val errorCount = AtomicInteger(0)
        val queuedTask = AtomicReference<Runnable?>(null)
        val deferredExecutor = Executor { runnable -> queuedTask.set(runnable) }

        val callbacks = AllocWardenComponentCallbacks(
            controller = controller,
            executor = deferredExecutor,
            onError = { errorCount.incrementAndGet() },
        )
        callbacks.onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW)
        callbacks.close()
        manager.close()

        // Running the already-enqueued runnable after close() must skip cleanly with 0 errors.
        assertNotNull(queuedTask.get()).run()
        assertEquals(0, errorCount.get())
    }
}

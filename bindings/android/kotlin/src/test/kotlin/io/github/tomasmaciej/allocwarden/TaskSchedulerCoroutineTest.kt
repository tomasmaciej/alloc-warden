package io.github.tomasmaciej.allocwarden

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.runBlocking
import org.junit.jupiter.api.Test
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertIs
import kotlin.test.assertNotNull
import kotlin.test.assertTrue

class TaskSchedulerCoroutineTest {
    private data class FakeEngine(val tag: String)

    @Test
    fun coroutineExecuteRunsTaskAndReturnsTypedValue() = runBlocking {
        val destroys = AtomicInteger(0)

        AllocWarden.createManager(32L * 1024 * 1024).use { manager ->
            manager.register(
                id = "llm",
                estimate = MemoryEstimate(residentBytes = 4L * 1024 * 1024),
                load = { FakeEngine("v1") },
                destroy = { destroys.incrementAndGet() },
            )

            manager.createScheduler(SchedulerOptions(maxConcurrentTasks = 2, maxPendingTasks = 16))
                .use { scheduler ->
                    val outcome = scheduler.execute<FakeEngine, String>(
                        resourceId = "llm",
                        priority = TaskPriority.HIGH,
                    ) { engine, stop ->
                        assertEquals(false, stop.isStopRequested)
                        "ok:${engine.tag}"
                    }

                    val completed = assertIs<TaskOutcome.Completed<String>>(outcome)
                    assertEquals("ok:v1", completed.value)
                }
        }
        assertEquals(1, destroys.get())
    }

    @Test
    fun coroutineCancellationPropagatesToNativeStopToken() = runBlocking {
        val started = CountDownLatch(1)
        val sawStop = AtomicBoolean(false)

        AllocWarden.createManager(32L * 1024 * 1024).use { manager ->
            manager.register(
                id = "llm",
                estimate = MemoryEstimate(residentBytes = 2L * 1024 * 1024),
                load = { FakeEngine("cancel-test") },
                destroy = {},
            )

            manager.createScheduler(SchedulerOptions(maxConcurrentTasks = 1, maxPendingTasks = 8))
                .use { scheduler ->
                    val deferred = async(Dispatchers.Default) {
                        scheduler.execute<FakeEngine, Unit>("llm") { _, stop ->
                            started.countDown()
                            while (!stop.isStopRequested) {
                                Thread.sleep(2)
                            }
                            sawStop.set(true)
                        }
                    }

                    assertTrue(started.await(5, TimeUnit.SECONDS))
                    deferred.cancel()

                    assertFailsWith<CancellationException> {
                        deferred.await()
                    }
                    assertTrue(sawStop.get())

                    // After cancellation completes, resource must be released back to READY.
                    assertEquals(ResourceState.READY, manager.state("llm"))
                }
        }
    }

    @Test
    fun callbackExceptionPreservesCauseInFailedOutcome() = runBlocking {
        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            manager.register(
                id = "llm",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { FakeEngine("fail-test") },
                destroy = {},
            )

            manager.createScheduler().use { scheduler ->
                val outcome = scheduler.execute<FakeEngine, Unit>("llm") { _, _ ->
                    throw IllegalArgumentException("bad prompt")
                }

                val failed = assertIs<TaskOutcome.Failed>(outcome)
                assertEquals(AllocWardenStatus.INTERNAL_ERROR, failed.status)
                assertIs<IllegalArgumentException>(failed.cause)
                assertEquals("bad prompt", failed.cause?.message)
            }
        }
    }

    @Test
    fun unknownResourceProducesResourceUnavailableOutcome() = runBlocking {
        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            manager.createScheduler().use { scheduler ->
                val outcome = scheduler.execute<FakeEngine, Unit>("missing") { _, _ -> }
                val unavailable = assertIs<TaskOutcome.ResourceUnavailable>(outcome)
                assertEquals(AllocWardenStatus.UNKNOWN_RESOURCE, unavailable.status)
            }
        }
    }

    @Test
    fun leakedStopTokenThrowsAfterCallbackExits() = runBlocking {
        var leaked: StopToken? = null

        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            manager.register(
                id = "llm",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { FakeEngine("leak-test") },
                destroy = {},
            )

            manager.createScheduler().use { scheduler ->
                val outcome = scheduler.execute<FakeEngine, Unit>("llm") { _, stop ->
                    leaked = stop
                }
                assertIs<TaskOutcome.Completed<Unit>>(outcome)
            }
        }

        assertFailsWith<IllegalStateException> {
            assertNotNull(leaked).isStopRequested
        }
    }

    @Test
    fun schedulerCanOutliveManagerCloseSafely() = runBlocking {
        val destroys = AtomicInteger(0)
        val manager = AllocWarden.createManager(16L * 1024 * 1024)
        manager.register(
            id = "llm",
            estimate = MemoryEstimate(residentBytes = 1024L),
            load = { FakeEngine("outlive") },
            destroy = { destroys.incrementAndGet() },
        )
        val scheduler = manager.createScheduler()
        manager.close()

        scheduler.use {
            val outcome = it.execute<FakeEngine, String>("llm") { engine, _ -> engine.tag }
            val completed = assertIs<TaskOutcome.Completed<String>>(outcome)
            assertEquals("outlive", completed.value)
        }
        assertEquals(1, destroys.get())
    }
}

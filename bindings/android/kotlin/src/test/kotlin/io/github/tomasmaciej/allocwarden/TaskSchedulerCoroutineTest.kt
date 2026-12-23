package io.github.tomasmaciej.allocwarden

import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withContext
import org.junit.jupiter.api.Test
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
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
    fun coroutineCancellationPropagatesViaNativeStopCallback() = runBlocking {
        val started = CountDownLatch(1)
        val stopTriggered = CountDownLatch(1)
        val finished = CountDownLatch(1)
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
                            stop.registerCallback {
                                stopTriggered.countDown()
                            }.use {
                                started.countDown()
                                assertTrue(stopTriggered.await(5, TimeUnit.SECONDS))
                                sawStop.set(stop.isStopRequested)
                                finished.countDown()
                            }
                        }
                    }

                    assertTrue(started.await(5, TimeUnit.SECONDS))
                    deferred.cancel()

                    assertFailsWith<CancellationException> {
                        deferred.await()
                    }
                    assertTrue(finished.await(5, TimeUnit.SECONDS))
                    assertTrue(sawStop.get())

                    // Wait briefly for the worker thread to release its lease after callback return.
                    val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5)
                    while (manager.state("llm") != ResourceState.READY && System.nanoTime() < deadline) {
                        Thread.sleep(1)
                    }
                    assertEquals(ResourceState.READY, manager.state("llm"))
                }
        }
    }

    @Test
    fun preCancelledCoroutineDoesNotSubmitOrphanedNativeTask() = runBlocking {
        val executed = AtomicInteger(0)

        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            manager.register(
                id = "llm",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { FakeEngine("pre-cancel") },
                destroy = {},
            )

            manager.createScheduler().use { scheduler ->
                val job = async(Dispatchers.Default) {
                    cancel()
                    scheduler.execute<FakeEngine, Unit>("llm") { _, _ ->
                        executed.incrementAndGet()
                    }
                }
                assertFailsWith<CancellationException> {
                    job.await()
                }
                // Submit a fence task to ensure nothing else was queued before it.
                val fence = scheduler.execute<FakeEngine, String>("llm") { engine, _ -> engine.tag }
                assertIs<TaskOutcome.Completed<String>>(fence)
                assertEquals(0, executed.get())
            }
        }
    }

    @Test
    fun highConcurrencyAwaitDoesNotStarveOrDeadlockDispatchersIo() = runBlocking {
        // CRIT-03 regression: 128 concurrent execute() coroutines (> default 64 Dispatchers.IO
        // threads) whose callbacks perform work on Dispatchers.IO must complete without deadlock.
        AllocWarden.createManager(64L * 1024 * 1024).use { manager ->
            manager.register(
                id = "llm",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { FakeEngine("io-stress") },
                destroy = {},
            )

            manager.createScheduler(SchedulerOptions(maxConcurrentTasks = 2, maxPendingTasks = 256))
                .use { scheduler ->
                    val jobs = (1..128).map { index ->
                        async(Dispatchers.Default) {
                            scheduler.execute<FakeEngine, Int>("llm") { _, _ ->
                                runBlocking {
                                    withContext(Dispatchers.IO) {
                                        index * 2
                                    }
                                }
                            }
                        }
                    }

                    val outcomes = jobs.awaitAll()
                    assertEquals(128, outcomes.size)
                    outcomes.forEachIndexed { idx, outcome ->
                        val completed = assertIs<TaskOutcome.Completed<Int>>(outcome)
                        assertEquals((idx + 1) * 2, completed.value)
                    }
                }
        }
    }

    @Test
    fun fireAndForgetRejectedTasksDoNotLeakGlobalRefs() = runBlocking {
        // CRIT-02 regression: thousands of fire-and-forget tasks failing acquire() with early
        // handle close must clean up their JNI context deterministically via context_destroy.
        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            manager.register(
                id = "fence",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { FakeEngine("fence") },
                destroy = {},
            )
            manager.createScheduler(SchedulerOptions(maxConcurrentTasks = 2, maxPendingTasks = 256))
                .use { scheduler ->
                    repeat(5_000) {
                        val task = scheduler.submit<FakeEngine, Unit>("missing-resource") { _, _ -> }
                        task.close()
                    }
                    // Wait for the bounded queue to drain after the 5 000 fire-and-forget storm
                    // so slower CI runners do not reject the fence task with QueueFull.
                    val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5)
                    var fence: TaskOutcome<String> = TaskOutcome.QueueFull
                    while (fence == TaskOutcome.QueueFull && System.nanoTime() < deadline) {
                        fence = scheduler.execute<FakeEngine, String>("fence") { engine, _ -> engine.tag }
                        if (fence == TaskOutcome.QueueFull) {
                            delay(5)
                        }
                    }
                    val completed = assertIs<TaskOutcome.Completed<String>>(fence)
                    assertEquals("fence", completed.value)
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
                val cause = assertIs<IllegalArgumentException>(failed.cause)
                assertEquals("bad prompt", cause.message)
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

        val token = assertNotNull(leaked)
        assertFailsWith<IllegalStateException> {
            token.isStopRequested
        }
        assertFailsWith<IllegalStateException> {
            token.registerCallback {}
        }
    }

    @Test
    fun stopTokenRegisterCallbackRacingWithInvalidateNeverLeaksOrHangs() = runBlocking {
        // NEW-HIGH-02 regression: racing registerCallback() from a helper thread against
        // callback exit / invalidate() must either register+clean up or throw IllegalStateException.
        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            manager.register(
                id = "llm",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { FakeEngine("race-stop") },
                destroy = {},
            )

            manager.createScheduler(SchedulerOptions(maxConcurrentTasks = 1, maxPendingTasks = 8))
                .use { scheduler ->
                    repeat(50) {
                        val tokenReady = CountDownLatch(1)
                        val allowExit = CountDownLatch(1)
                        val sharedToken = AtomicReference<StopToken?>(null)
                        val racer = Thread {
                            if (tokenReady.await(5, TimeUnit.SECONDS)) {
                                allowExit.countDown()
                                val token = sharedToken.get()
                                if (token != null) {
                                    repeat(10) {
                                        try {
                                            token.registerCallback {}.close()
                                        } catch (_: IllegalStateException) {
                                            return@Thread
                                        }
                                    }
                                }
                            }
                        }
                        racer.start()

                        val outcome = scheduler.execute<FakeEngine, Unit>("llm") { _, stop ->
                            sharedToken.set(stop)
                            tokenReady.countDown()
                            allowExit.await(5, TimeUnit.SECONDS)
                        }
                        racer.join(5_000)
                        assertIs<TaskOutcome.Completed<Unit>>(outcome)
                        assertFailsWith<IllegalStateException> {
                            assertNotNull(sharedToken.get()).registerCallback {}
                        }
                    }
                }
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

    @Test
    fun schedulerCloseDoesNotDeadlockWhenWorkerTouchesScheduler() = runBlocking {
        // KT-02 regression: a worker invoking scheduler.requestStop() while another thread
        // is inside scheduler.close() must get IllegalStateException instead of deadlocking.
        val started = CountDownLatch(1)
        val allowTouch = CountDownLatch(1)
        val sawClosed = AtomicBoolean(false)

        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            manager.register(
                id = "llm",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { FakeEngine("close-race") },
                destroy = {},
            )

            val scheduler =
                manager.createScheduler(SchedulerOptions(maxConcurrentTasks = 1, maxPendingTasks = 8))
            val task = scheduler.submit<FakeEngine, Unit>("llm") { _, stop ->
                started.countDown()
                allowTouch.await(5, TimeUnit.SECONDS)
                // Wait briefly until close() has marked the handle closed.
                val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5)
                while (!scheduler.isClosed && System.nanoTime() < deadline) {
                    Thread.sleep(1)
                }
                try {
                    scheduler.requestStop()
                } catch (_: IllegalStateException) {
                    sawClosed.set(true)
                }
                assertTrue(stop.isStopRequested)
            }

            assertTrue(started.await(5, TimeUnit.SECONDS))
            val closer = Thread { scheduler.close() }
            closer.start()
            allowTouch.countDown()
            closer.join(5_000)
            assertTrue(!closer.isAlive, "scheduler.close() deadlocked!")
            assertTrue(sawClosed.get())
            task.close()
        }
    }

    @Test
    fun schedulerStatsTracksDispatchedOutcomesAndQueueWait() = runBlocking {
        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            manager.register(
                id = "llm",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { FakeEngine("stats") },
                destroy = {},
            )
            manager.createScheduler(SchedulerOptions(maxConcurrentTasks = 1, maxPendingTasks = 2))
                .use { scheduler ->
                    val blockerStarted = CountDownLatch(1)
                    val releaseBlocker = CountDownLatch(1)

                    val blocker = scheduler.submit<FakeEngine, String>("llm") { engine, _ ->
                        blockerStarted.countDown()
                        releaseBlocker.await(5, TimeUnit.SECONDS)
                        engine.tag
                    }
                    assertTrue(blockerStarted.await(5, TimeUnit.SECONDS))

                    // Fill pending queue (2) and trigger QueueFull (3rd pending).
                    val queuedCancel = scheduler.submit<FakeEngine, String>("llm", TaskPriority.LOW) { engine, _ ->
                        engine.tag
                    }
                    val queuedRun = scheduler.submit<FakeEngine, String>("llm", TaskPriority.HIGH) { engine, _ ->
                        engine.tag
                    }
                    val overflow = scheduler.submit<FakeEngine, String>("llm") { engine, _ ->
                        engine.tag
                    }
                    assertTrue(overflow.await() is TaskOutcome.QueueFull)
                    overflow.close()

                    // Cancel queued task and wait briefly so queuedRun accumulates queue wait time.
                    assertTrue(queuedCancel.cancel())
                    assertTrue(queuedCancel.await() is TaskOutcome.Cancelled)
                    queuedCancel.close()
                    Thread.sleep(5)

                    releaseBlocker.countDown()
                    assertTrue(blocker.await() is TaskOutcome.Completed)
                    assertTrue(queuedRun.await() is TaskOutcome.Completed)
                    blocker.close()
                    queuedRun.close()

                    val missing = scheduler.execute<FakeEngine, String>("missing") { engine, _ ->
                        engine.tag
                    }
                    assertTrue(missing is TaskOutcome.ResourceUnavailable)

                    val failed = scheduler.execute<FakeEngine, String>("llm") { _, _ ->
                        error("task boom")
                    }
                    assertTrue(failed is TaskOutcome.Failed)

                    // Cancel a running task via requestStop().
                    val runningStarted = CountDownLatch(1)
                    val runningStop = CountDownLatch(1)
                    val running = scheduler.submit<FakeEngine, String>("llm") { engine, stop ->
                        stop.registerCallback { runningStop.countDown() }.use {
                            runningStarted.countDown()
                            runningStop.await(5, TimeUnit.SECONDS)
                        }
                        engine.tag
                    }
                    assertTrue(runningStarted.await(5, TimeUnit.SECONDS))
                    scheduler.requestStop()
                    assertTrue(running.await() is TaskOutcome.Cancelled)
                    running.close()

                    val stopped = scheduler.execute<FakeEngine, String>("llm") { engine, _ ->
                        engine.tag
                    }
                    assertTrue(stopped is TaskOutcome.Stopped)

                    val stats = scheduler.stats()
                    assertEquals(8L, stats.submitted)
                    assertEquals(5L, stats.dispatched)
                    assertEquals(2L, stats.completed)
                    assertEquals(2L, stats.cancelled)
                    assertEquals(1L, stats.resourceUnavailable)
                    assertEquals(1L, stats.failed)
                    assertEquals(1L, stats.queueFull)
                    assertEquals(1L, stats.stopped)
                    assertEquals(0L, stats.pendingCurrent)
                    assertEquals(0L, stats.runningCurrent)
                    assertEquals(2L, stats.pendingPeak)
                    assertTrue(stats.maxQueueWaitNs > 0L)
                    assertTrue(stats.totalQueueWaitNs >= stats.maxQueueWaitNs)
                }
        }
    }

    @Test
    fun cancellableResourceFactoryAbortsMidLoadOnCoroutineCancelAndInvalidatesStopToken() = runBlocking {
        val loadStarted = CountDownLatch(1)
        val stopFired = CountDownLatch(1)
        val loadCalls = AtomicInteger(0)
        val bodyCalls = AtomicInteger(0)
        val leakedToken = AtomicReference<StopToken?>(null)
        val blockFirstLoad = AtomicBoolean(true)

        AllocWarden.createManager(32L * 1024 * 1024).use { manager ->
            manager.registerCancellable(
                id = "heavy-model",
                estimate = MemoryEstimate(
                    residentBytes = 4L * 1024 * 1024,
                    initializationExtraBytes = 2L * 1024 * 1024,
                    workingExtraBytes = 1L * 1024 * 1024,
                ),
                load = { stop ->
                    leakedToken.set(stop)
                    loadCalls.incrementAndGet()
                    if (blockFirstLoad.get()) {
                        stop.registerCallback { stopFired.countDown() }.use {
                            loadStarted.countDown()
                            assertTrue(stopFired.await(5, TimeUnit.SECONDS))
                        }
                        if (stop.isStopRequested) {
                            return@registerCancellable null
                        }
                    }
                    FakeEngine("loaded-ok")
                },
                destroy = {},
            )

            manager.createScheduler(SchedulerOptions(maxConcurrentTasks = 1, maxPendingTasks = 8))
                .use { scheduler ->
                    val job = async(Dispatchers.Default) {
                        scheduler.execute<FakeEngine, String>("heavy-model") { engine, _ ->
                            bodyCalls.incrementAndGet()
                            engine.tag
                        }
                    }
                    assertTrue(loadStarted.await(5, TimeUnit.SECONDS))
                    assertEquals(ResourceState.LOADING, manager.state("heavy-model"))

                    job.cancel()
                    assertFailsWith<CancellationException> {
                        job.await()
                    }

                    // Wait briefly for the worker to finish cleanup back to UNLOADED.
                    val deadline = System.nanoTime() + TimeUnit.SECONDS.toNanos(5)
                    while (manager.state("heavy-model") != ResourceState.UNLOADED &&
                        System.nanoTime() < deadline
                    ) {
                        Thread.sleep(1)
                    }
                    assertEquals(ResourceState.UNLOADED, manager.state("heavy-model"))
                    assertEquals(0L, manager.memory().reservedBytes)
                    assertEquals(1, loadCalls.get())
                    assertEquals(0, bodyCalls.get())

                    // Leaked StopToken from load() must be invalidated.
                    val token = assertNotNull(leakedToken.get())
                    assertFailsWith<IllegalStateException> { token.isStopRequested }
                    assertFailsWith<IllegalStateException> { token.registerCallback {} }

                    // Subsequent load succeeds normally.
                    blockFirstLoad.set(false)
                    val ok = scheduler.execute<FakeEngine, String>("heavy-model") { engine, _ ->
                        bodyCalls.incrementAndGet()
                        engine.tag
                    }
                    val completed = assertIs<TaskOutcome.Completed<String>>(ok)
                    assertEquals("loaded-ok", completed.value)
                    assertEquals(2, loadCalls.get())
                    assertEquals(1, bodyCalls.get())
                }
        }
    }

    @Test
    fun priorityAgingPreventsLowPriorityStarvationUnderHighSubmissions() = runBlocking {
        assertFailsWith<IllegalArgumentException> {
            SchedulerOptions(maxConcurrentTasks = 1, maxPendingTasks = 8, agingIntervalMs = -1L)
        }

        val blockerStarted = CountDownLatch(1)
        val releaseBlocker = CountDownLatch(1)
        val executionOrder = java.util.Collections.synchronizedList(mutableListOf<String>())

        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            manager.register(
                id = "llm",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { FakeEngine("aging") },
                destroy = {},
            )

            manager.createScheduler(
                SchedulerOptions(
                    maxConcurrentTasks = 1,
                    maxPendingTasks = 16,
                    agingIntervalMs = 15L,
                ),
            ).use { scheduler ->
                val blocker = scheduler.submit<FakeEngine, Unit>("llm") { _, _ ->
                    blockerStarted.countDown()
                    releaseBlocker.await(5, TimeUnit.SECONDS)
                }
                assertTrue(blockerStarted.await(5, TimeUnit.SECONDS))

                val agedLow = scheduler.submit<FakeEngine, Unit>("llm", TaskPriority.LOW) { _, _ ->
                    executionOrder.add("low")
                }

                // Wait > 2 * agingIntervalMs so LOW ages to effective HIGH with older enqueue_seq.
                delay(45L)

                val freshHigh = scheduler.submit<FakeEngine, Unit>("llm", TaskPriority.HIGH) { _, _ ->
                    executionOrder.add("high")
                }

                releaseBlocker.countDown()
                assertIs<TaskOutcome.Completed<Unit>>(blocker.await())
                assertIs<TaskOutcome.Completed<Unit>>(agedLow.await())
                assertIs<TaskOutcome.Completed<Unit>>(freshHigh.await())
                blocker.close()
                agedLow.close()
                freshHigh.close()

                assertEquals(listOf("low", "high"), executionOrder)
            }
        }
    }

    @Test
    fun multiResourceTasksAcquireDeterministicallyPreserveOrderAndAvoidDeadlocks() = runBlocking {
        data class LoraAdapter(val name: String)

        val loadOrder = java.util.Collections.synchronizedList(mutableListOf<String>())

        AllocWarden.createManager(32L * 1024 * 1024).use { manager ->
            manager.register(
                id = "base-llm",
                estimate = MemoryEstimate(residentBytes = 4L * 1024 * 1024),
                load = {
                    loadOrder.add("base-llm")
                    FakeEngine("base-4b")
                },
                destroy = {},
            )
            manager.register(
                id = "lora-pl",
                estimate = MemoryEstimate(residentBytes = 1L * 1024 * 1024),
                load = {
                    loadOrder.add("lora-pl")
                    LoraAdapter("polish")
                },
                destroy = {},
            )

            manager.createScheduler(SchedulerOptions(maxConcurrentTasks = 4, maxPendingTasks = 64))
                .use { scheduler ->
                    assertFailsWith<IllegalArgumentException> {
                        scheduler.submitMulti(emptyList()) { _, _ -> Unit }
                    }
                    assertFailsWith<IllegalArgumentException> {
                        scheduler.submitMulti(listOf("base-llm", "")) { _, _ -> Unit }
                    }
                    assertFailsWith<IllegalArgumentException> {
                        scheduler.submitMulti(listOf("base-llm", "base-llm")) { _, _ -> Unit }
                    }

                    val pairOutcome = scheduler.executePair<LoraAdapter, FakeEngine, String>(
                        firstResourceId = "lora-pl",
                        secondResourceId = "base-llm",
                        priority = TaskPriority.HIGH,
                    ) { adapter, engine, stop ->
                        assertEquals(false, stop.isStopRequested)
                        "${adapter.name}+${engine.tag}"
                    }
                    val completed = assertIs<TaskOutcome.Completed<String>>(pairOutcome)
                    assertEquals("polish+base-4b", completed.value)
                    assertEquals(listOf("base-llm", "lora-pl"), loadOrder)

                    val missing = scheduler.executeMulti(listOf("base-llm", "missing")) { _, _ -> "no" }
                    val unavail = assertIs<TaskOutcome.ResourceUnavailable>(missing)
                    assertEquals(AllocWardenStatus.UNKNOWN_RESOURCE, unavail.status)
                    assertEquals(ResourceState.READY, manager.state("base-llm"))

                    val jobs = (1..32).map { i ->
                        async(Dispatchers.Default) {
                            val ids = if (i % 2 == 0) {
                                listOf("base-llm", "lora-pl")
                            } else {
                                listOf("lora-pl", "base-llm")
                            }
                            scheduler.executeMulti(ids) { res, _ ->
                                assertEquals(2, res.size)
                                i
                            }
                        }
                    }
                    val outcomes = jobs.awaitAll()
                    outcomes.forEachIndexed { idx, outcome ->
                        val ok = assertIs<TaskOutcome.Completed<Int>>(outcome)
                        assertEquals(idx + 1, ok.value)
                    }
                }
        }
    }

    @Test
    fun stopTokenInvalidateWaitsForConcurrentRegCloseAndReentrantClose() = runBlocking {
        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            manager.register(
                id = "llm",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { FakeEngine("stop-reg-race") },
                destroy = {},
            )
            manager.createScheduler(SchedulerOptions(maxConcurrentTasks = 1, maxPendingTasks = 8))
                .use { scheduler ->
                    // 1. Concurrent reg.close() racing with token.invalidate() across 40 iterations.
                    repeat(40) {
                        val regReady = CountDownLatch(1)
                        val sharedReg = AtomicReference<AutoCloseable?>(null)
                        val racer = Thread {
                            if (regReady.await(5, TimeUnit.SECONDS)) {
                                sharedReg.get()?.close()
                            }
                        }
                        racer.start()
                        val outcome = scheduler.execute<FakeEngine, Int>("llm") { _, stop ->
                            val reg = stop.registerCallback {}
                            sharedReg.set(reg)
                            regReady.countDown()
                            1
                        }
                        racer.join(5_000)
                        val completed = assertIs<TaskOutcome.Completed<Int>>(outcome)
                        assertEquals(1, completed.value)
                    }

                    // 2. Re-entrant reg.close() invoked from inside onStop() must not self-deadlock.
                    val started = CountDownLatch(1)
                    val stopDone = CountDownLatch(1)
                    val regRef = AtomicReference<AutoCloseable?>(null)
                    val task = scheduler.submit<FakeEngine, Int>("llm") { _, stop ->
                        val reg = stop.registerCallback {
                            regRef.get()?.close()
                            stopDone.countDown()
                        }
                        regRef.set(reg)
                        started.countDown()
                        assertTrue(stopDone.await(5, TimeUnit.SECONDS))
                        0
                    }
                    assertTrue(started.await(5, TimeUnit.SECONDS))
                    assertTrue(task.cancel())
                    assertIs<TaskOutcome.Cancelled>(task.await())
                    task.close()
                }
        }
    }
}

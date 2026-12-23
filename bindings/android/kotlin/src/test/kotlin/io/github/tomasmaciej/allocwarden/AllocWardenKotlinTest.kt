package io.github.tomasmaciej.allocwarden

import org.junit.jupiter.api.Test
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import kotlin.concurrent.thread
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertSame
import kotlin.test.assertTrue

class AllocWardenKotlinTest {
    private data class DummyModel(val name: String)

    private fun pssObservation(timestampNs: Long, pssBytes: Long): MemoryObservation =
        MemoryObservation(
            sampledAtNs = timestampNs,
            residentBytes = pssBytes,
            proportionalBytes = pssBytes,
            peakResidentBytes = null,
            swapBytes = null,
            totalBytes = null,
            availableBytes = null,
            residentSource = ResidentMemorySource.SMAPS_ROLLUP,
            detail = MemoryDetail.DETAILED,
        )

    @Test
    fun abiVersionAndMemoryProbeWork() {
        assertEquals(1, AllocWarden.abiVersion)

        AllocWarden.createMemoryProbe().use { probe ->
            assertFalse(probe.isClosed)
            val obs = probe.sample(MemoryDetail.DETAILED)
            assertTrue(obs.sampledAtNs > 0L)
            val resident = assertNotNull(obs.residentBytes)
            assertTrue(resident > 0L)
            assertEquals(MemoryDetail.DETAILED, obs.detail)
        }
    }

    @Test
    fun handlesAreIdempotentOnCloseAndRejectUseAfterClose() {
        val manager = AllocWarden.createManager(64L * 1024 * 1024)
        manager.close()
        manager.close()
        assertTrue(manager.isClosed)
        assertFailsWith<IllegalStateException> {
            manager.memory()
        }

        val probe = AllocWarden.createMemoryProbe()
        probe.close()
        probe.close()
        assertTrue(probe.isClosed)
        assertFailsWith<IllegalStateException> {
            probe.sample()
        }
    }

    @Test
    fun memoryEstimateRejectsOverflow() {
        assertFailsWith<IllegalArgumentException> {
            MemoryEstimate(residentBytes = Long.MAX_VALUE, initializationExtraBytes = 1L)
        }
        assertFailsWith<IllegalArgumentException> {
            MemoryEstimate(residentBytes = Long.MAX_VALUE, workingExtraBytes = 1L)
        }
        val valid = MemoryEstimate(residentBytes = Long.MAX_VALUE, initializationExtraBytes = 0L)
        assertEquals(Long.MAX_VALUE, valid.residentBytes)
    }

    @Test
    fun resourceLifecycleBudgetEstimatesAndLeaseCachingWork() {
        val loads = AtomicInteger(0)
        val destroys = AtomicInteger(0)

        AllocWarden.createManager(10L * 1024 * 1024, EvictionPolicy.LRU).use { manager ->
            manager.register(
                id = "model-a",
                estimate = MemoryEstimate(
                    residentBytes = 4L * 1024 * 1024,
                    initializationExtraBytes = 1L * 1024 * 1024,
                    workingExtraBytes = 512L * 1024,
                ),
                load = {
                    loads.incrementAndGet()
                    DummyModel("alpha")
                },
                destroy = {
                    destroys.incrementAndGet()
                },
            )

            assertEquals(ResourceState.UNLOADED, manager.state("model-a"))
            manager.raiseEstimate("model-a", MemoryEstimate(residentBytes = 5L * 1024 * 1024))
            assertEquals(5L * 1024 * 1024, manager.estimate("model-a").residentBytes)

            val lease = manager.acquire<DummyModel>("model-a")
            val firstRef = lease.get()
            val secondRef = lease.get()
            assertSame(firstRef, secondRef)
            assertEquals("alpha", firstRef.name)
            assertEquals(ResourceState.IN_USE, manager.state("model-a"))
            lease.close()
            assertFailsWith<IllegalStateException> {
                lease.get()
            }

            assertEquals(1, loads.get())
            assertEquals(ResourceState.READY, manager.state("model-a"))

            manager.useLease<DummyModel, Unit>("model-a") { model ->
                assertEquals("alpha", model.name)
            }
            assertEquals(1, loads.get())

            assertEquals(1L, manager.trimIdle())
            assertEquals(1, destroys.get())
            assertEquals(ResourceState.UNLOADED, manager.state("model-a"))
        }
    }

    @Test
    fun typeMismatchOnAcquireDoesNotLeakLease() {
        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            manager.register(
                id = "model-str",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { "string-resource" },
                destroy = {},
            )

            assertFailsWith<ClassCastException> {
                manager.acquire<DummyModel>("model-str")
            }

            assertEquals(ResourceState.READY, manager.state("model-str"))
            manager.unload("model-str")
            assertEquals(ResourceState.UNLOADED, manager.state("model-str"))
        }
    }

    @Test
    fun pressureRefreshAndAdmissionUpdateWork() {
        AllocWarden.createManager(64L * 1024 * 1024).use { manager ->
            AllocWarden.createMemoryProbe().use { probe ->
                val result = manager.refreshPressure(
                    probe = probe,
                    options = PressureOptions(
                        safetyReserveBytes = 1024L * 1024,
                        lowHeadroomBytes = 1024L * 1024,
                        maxSampleAgeMs = 5_000,
                        trimOnCritical = false,
                    ),
                )
                assertTrue(result.applied)
                assertNotNull(result.admission)

                val current = manager.admission()
                val disabled = manager.updateAdmission(
                    expectedRevision = current.revision,
                    headroomBytes = null,
                )
                assertNull(disabled.remainingBytes)
                assertTrue(disabled.revision > current.revision)
            }
        }
    }

    @Test
    fun calibrateMemoryComputesObservedAndRecommendedEstimates() {
        val run = CalibrationRun(
            baseline = pssObservation(10L, 100L),
            loading = listOf(pssObservation(20L, 260L)),
            resident = pssObservation(30L, 200L),
            working = listOf(pssObservation(40L, 230L)),
        )
        val result = AllocWarden.calibrateMemory(
            run = run,
            floor = MemoryEstimate(residentBytes = 50L),
            options = CalibrationOptions(metric = CalibrationMetric.PSS, safetyMarginPercent = 20),
        )
        assertEquals(CalibrationError.OK, result.error)
        val observed = assertNotNull(result.observed)
        assertEquals(MemoryEstimate(100L, 60L, 30L), observed)
        val recommended = assertNotNull(result.recommended)
        assertEquals(MemoryEstimate(120L, 72L, 36L), recommended)

        val missing = AllocWarden.calibrateMemory(
            run = run.copy(loading = emptyList()),
        )
        assertEquals(CalibrationError.MISSING_SAMPLES, missing.error)
        assertNull(missing.recommended)
    }

    @Test
    fun calibrateMemoryMapsLongAndEstimateSumOverflowToOverflowError() {
        // Case 1: Single padded component exceeds Long.MAX_VALUE (0.9 * MAX * 1.2 > MAX).
        val nineTenths = (Long.MAX_VALUE / 10L) * 9L
        val singleOverflowRun = CalibrationRun(
            baseline = pssObservation(10L, 0L),
            loading = listOf(pssObservation(20L, nineTenths)),
            resident = pssObservation(30L, nineTenths),
            working = listOf(pssObservation(40L, nineTenths)),
        )
        val singleOverflow = AllocWarden.calibrateMemory(
            run = singleOverflowRun,
            options = CalibrationOptions(metric = CalibrationMetric.PSS, safetyMarginPercent = 20),
        )
        assertEquals(CalibrationError.OVERFLOW, singleOverflow.error)
        assertNotNull(singleOverflow.observed)
        assertNull(singleOverflow.recommended)

        // Case 2: Each recommended component fits in Long.MAX_VALUE, but resident + init_extra
        // exceeds Long.MAX_VALUE (0.6*1.2 = 0.72 MAX + 0.4*1.2 = 0.48 MAX = 1.20 MAX).
        val sixTenths = (Long.MAX_VALUE / 10L) * 6L
        val sumOverflowRun = CalibrationRun(
            baseline = pssObservation(10L, 0L),
            loading = listOf(pssObservation(20L, Long.MAX_VALUE)),
            resident = pssObservation(30L, sixTenths),
            working = listOf(pssObservation(40L, sixTenths)),
        )
        val sumOverflow = AllocWarden.calibrateMemory(
            run = sumOverflowRun,
            options = CalibrationOptions(metric = CalibrationMetric.PSS, safetyMarginPercent = 20),
        )
        assertEquals(CalibrationError.OVERFLOW, sumOverflow.error)
        val observed = assertNotNull(sumOverflow.observed)
        assertEquals(sixTenths, observed.residentBytes)
        assertNull(sumOverflow.recommended)
    }

    @Test
    fun loadFailureMapsToAllocWardenException() {
        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            manager.register<DummyModel>(
                id = "broken",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { error("boom") },
                destroy = {},
            )
            val ex = assertFailsWith<AllocWardenException> {
                manager.acquire<DummyModel>("broken")
            }
            assertEquals(AllocWardenStatus.LOAD_FAILED, ex.status)
        }
    }

    @Test
    fun concurrentCloseDuringActiveCallsIsSafe() {
        val manager = AllocWarden.createManager(32L * 1024 * 1024)
        val start = CountDownLatch(1)
        val threads = (1..4).map {
            thread {
                start.await(5, TimeUnit.SECONDS)
                repeat(200) {
                    try {
                        manager.memory()
                    } catch (_: IllegalStateException) {
                        return@thread
                    }
                }
            }
        }
        start.countDown()
        Thread.sleep(2)
        manager.close()
        threads.forEach { it.join(5_000) }
        assertTrue(manager.isClosed)
    }

    @Test
    fun allocWardenExceptionRejectsOkStatus() {
        assertFailsWith<IllegalArgumentException> {
            AllocWardenException(AllocWardenStatus.OK)
        }
    }

    @Test
    fun raiseEstimateEnforcesBusyAndMergedLongOverflowAndRejectsEmbeddedNul() {
        AllocWarden.createManager(Long.MAX_VALUE).use { manager ->
            val sixTenths = (Long.MAX_VALUE / 10L) * 6L
            val fiveTenths = (Long.MAX_VALUE / 10L) * 5L
            manager.register(
                id = "large",
                estimate = MemoryEstimate(residentBytes = sixTenths),
                load = { DummyModel("large") },
                destroy = {},
            )

            // Merged resident (0.6 MAX) + init_extra (0.5 MAX) exceeds Long.MAX_VALUE.
            val overflowEx = assertFailsWith<AllocWardenException> {
                manager.raiseEstimate(
                    "large",
                    MemoryEstimate(residentBytes = 0L, initializationExtraBytes = fiveTenths),
                )
            }
            assertEquals(AllocWardenStatus.ESTIMATE_REJECTED, overflowEx.status)
            assertEquals(sixTenths, manager.estimate("large").residentBytes)

            // Busy resource returns BUSY (not ESTIMATE_REJECTED).
            manager.register(
                id = "small",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { DummyModel("small") },
                destroy = {},
            )
            manager.useLease<DummyModel, Unit>("small") {
                val busyEx = assertFailsWith<AllocWardenException> {
                    manager.raiseEstimate("small", MemoryEstimate(residentBytes = 2048L))
                }
                assertEquals(AllocWardenStatus.BUSY, busyEx.status)
            }

            // Embedded NUL in JNI resource ID must be rejected as INVALID_ARGUMENT.
            val nulEx = assertFailsWith<AllocWardenException> {
                manager.register(
                    id = "bad\u0000id",
                    estimate = MemoryEstimate(residentBytes = 64L),
                    load = { DummyModel("bad") },
                    destroy = {},
                )
            }
            assertEquals(AllocWardenStatus.INVALID_ARGUMENT, nulEx.status)
        }
    }

    @Test
    fun unregisterSetEstimateAndManagerStatsWorkEndToEnd() {
        val destroys = AtomicInteger(0)
        AllocWarden.createManager(4L * 1024 * 1024, EvictionPolicy.LRU).use { manager ->
            manager.register(
                id = "model",
                estimate = MemoryEstimate(residentBytes = 2L * 1024 * 1024, workingExtraBytes = 512L * 1024),
                load = { DummyModel("v1") },
                destroy = { destroys.incrementAndGet() },
            )
            manager.register(
                id = "bad",
                estimate = MemoryEstimate(residentBytes = 64L * 1024),
                load = { error("boom") },
                destroy = {},
            )

            // setEstimate can lower and raise unloaded resources.
            val lowered = MemoryEstimate(
                residentBytes = 1024L * 1024,
                initializationExtraBytes = 128L * 1024,
                workingExtraBytes = 64L * 1024,
            )
            manager.setEstimate("model", lowered)
            assertEquals(lowered, manager.estimate("model"))

            // First acquire (miss + load), then warm hit, then Busy check on unregister/setEstimate.
            manager.useLease<DummyModel, Unit>("model") { model ->
                assertEquals("v1", model.name)
                val busyUnreg = assertFailsWith<AllocWardenException> { manager.unregister("model") }
                assertEquals(AllocWardenStatus.BUSY, busyUnreg.status)
                val busySet = assertFailsWith<AllocWardenException> {
                    manager.setEstimate("model", MemoryEstimate(residentBytes = 512L * 1024))
                }
                assertEquals(AllocWardenStatus.BUSY, busySet.status)
            }
            manager.useLease<DummyModel, Unit>("model") { model ->
                assertEquals("v1", model.name)
            }

            // Ready (idle) resource also rejects unregister and setEstimate.
            assertEquals(
                AllocWardenStatus.BUSY,
                assertFailsWith<AllocWardenException> { manager.unregister("model") }.status,
            )
            assertEquals(
                AllocWardenStatus.BUSY,
                assertFailsWith<AllocWardenException> {
                    manager.setEstimate("model", MemoryEstimate(residentBytes = 512L * 1024))
                }.status,
            )

            // Load failure increments loadsFailed and acquireMisses.
            assertEquals(
                AllocWardenStatus.LOAD_FAILED,
                assertFailsWith<AllocWardenException> { manager.acquire<DummyModel>("bad") }.status,
            )
            assertEquals(
                AllocWardenStatus.UNKNOWN_RESOURCE,
                assertFailsWith<AllocWardenException> { manager.acquire<DummyModel>("missing") }.status,
            )

            // Unload then unregister and re-register the same ID cleanly.
            manager.unload("model")
            assertEquals(1, destroys.get())
            manager.unregister("model")
            assertEquals(
                AllocWardenStatus.UNKNOWN_RESOURCE,
                assertFailsWith<AllocWardenException> { manager.state("model") }.status,
            )

            manager.register(
                id = "model",
                estimate = MemoryEstimate(residentBytes = 512L * 1024),
                load = { DummyModel("v2") },
                destroy = { destroys.incrementAndGet() },
            )
            manager.useLease<DummyModel, Unit>("model") { model ->
                assertEquals("v2", model.name)
            }
            assertEquals(1L, manager.trimIdle())
            assertEquals(2, destroys.get())

            val stats = manager.stats()
            assertEquals(1L, stats.acquireHits)
            assertEquals(3L, stats.acquireMisses)
            assertEquals(2L, stats.loadsSucceeded)
            assertEquals(1L, stats.loadsFailed)
            assertEquals(1L, stats.evictionsManual)
            assertEquals(1L, stats.evictionsTrim)
            assertEquals(1L, stats.rejectionsUnknown)
        }
    }

    @Test
    fun statefulMemoryPressureControllerRefreshesAndTracksLastPressure() {
        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            AllocWarden.createMemoryProbe().use { probe ->
                val options = PressureOptions(
                    safetyReserveBytes = 1024L * 1024,
                    lowHeadroomBytes = 1024L * 1024,
                    maxSampleAgeMs = 5_000,
                    trimOnCritical = false,
                    hysteresisBytes = 512L * 1024,
                )
                AllocWarden.createPressureController(options).use { controller ->
                    assertEquals(MemoryPressure.UNKNOWN, controller.lastPressure())
                    val result = controller.refresh(manager, probe)
                    assertTrue(result.applied)
                    assertEquals(result.pressure, controller.lastPressure())
                }
            }
        }
    }

    @Test
    fun managerStatsCoversAllRejectionAndEvictionPathsAndErrorValidation() {
        AllocWarden.createManager(2L * 1024 * 1024, EvictionPolicy.LRU).use { manager ->
            manager.register(
                id = "a",
                estimate = MemoryEstimate(residentBytes = 1024L * 1024),
                load = { DummyModel("a") },
                destroy = {},
            )
            manager.register(
                id = "b",
                estimate = MemoryEstimate(residentBytes = 1024L * 1024, workingExtraBytes = 512L * 1024),
                load = { DummyModel("b") },
                destroy = {},
            )
            manager.register(
                id = "huge",
                estimate = MemoryEstimate(residentBytes = 3L * 1024 * 1024),
                load = { DummyModel("huge") },
                destroy = {},
            )

            // Trigger Busy while "a" is leased, then leave "a" idle (Ready).
            manager.useLease<DummyModel, Unit>("a") {
                assertEquals(
                    AllocWardenStatus.BUSY,
                    assertFailsWith<AllocWardenException> { manager.acquire<DummyModel>("a") }.status,
                )
            }
            // Trigger BudgetExceeded on "huge".
            assertEquals(
                AllocWardenStatus.BUDGET_EXCEEDED,
                assertFailsWith<AllocWardenException> { manager.acquire<DummyModel>("huge") }.status,
            )
            // Trigger LRU eviction of "a" by acquiring "b" (1.5 MiB > 1 MiB available).
            manager.useLease<DummyModel, Unit>("b") { model ->
                assertEquals("b", model.name)
            }
            // Trigger MemoryPressure by setting admission headroom to 0.
            val adm = manager.admission()
            manager.updateAdmission(adm.revision, 0L)
            assertEquals(
                AllocWardenStatus.MEMORY_PRESSURE,
                assertFailsWith<AllocWardenException> { manager.acquire<DummyModel>("a") }.status,
            )

            val stats = manager.stats()
            assertEquals(1L, stats.evictionsLru)
            assertEquals(1L, stats.rejectionsBusy)
            assertEquals(1L, stats.rejectionsBudget)
            assertEquals(1L, stats.rejectionsPressure)

            // Validation errors for setEstimate and unregister.
            assertFailsWith<IllegalArgumentException> {
                manager.setEstimate("", MemoryEstimate(residentBytes = 64L))
            }
            assertEquals(
                AllocWardenStatus.UNKNOWN_RESOURCE,
                assertFailsWith<AllocWardenException> {
                    manager.setEstimate("missing", MemoryEstimate(residentBytes = 64L))
                }.status,
            )
            assertEquals(
                AllocWardenStatus.INVALID_ARGUMENT,
                assertFailsWith<AllocWardenException> {
                    manager.setEstimate("bad\u0000id", MemoryEstimate(residentBytes = 64L))
                }.status,
            )
            assertFailsWith<IllegalArgumentException> { manager.unregister("") }
            assertEquals(
                AllocWardenStatus.UNKNOWN_RESOURCE,
                assertFailsWith<AllocWardenException> { manager.unregister("missing") }.status,
            )
            assertEquals(
                AllocWardenStatus.INVALID_ARGUMENT,
                assertFailsWith<AllocWardenException> { manager.unregister("bad\u0000id") }.status,
            )
        }

        // Calibration with ResidentMemorySource.WINDOWS_PROCESS_MEMORY.
        fun winRss(ts: Long, rss: Long): MemoryObservation =
            MemoryObservation(
                sampledAtNs = ts,
                residentBytes = rss,
                proportionalBytes = null,
                peakResidentBytes = null,
                swapBytes = null,
                totalBytes = null,
                availableBytes = null,
                residentSource = ResidentMemorySource.WINDOWS_PROCESS_MEMORY,
                detail = MemoryDetail.BASIC,
            )

        val cal = AllocWarden.calibrateMemory(
            run = CalibrationRun(
                baseline = winRss(10L, 100L),
                loading = listOf(winRss(20L, 250L)),
                resident = winRss(30L, 200L),
                working = listOf(winRss(40L, 230L)),
            ),
            options = CalibrationOptions(metric = CalibrationMetric.RSS, safetyMarginPercent = 0),
        )
        assertEquals(CalibrationError.OK, cal.error)
        assertEquals(MemoryEstimate(100L, 50L, 30L), cal.recommended)
    }

    @Test
    fun pressureControllerLifecycleAndStatelessHysteresisGuard() {
        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            AllocWarden.createMemoryProbe().use { probe ->
                // H1: stateless manager.refreshPressure must reject hysteresisBytes > 0.
                assertFailsWith<IllegalArgumentException> {
                    manager.refreshPressure(
                        probe,
                        PressureOptions(hysteresisBytes = 1024L * 1024),
                    )
                }

                // Closed controller is idempotent on close() and rejects subsequent calls.
                val controller = AllocWarden.createPressureController(
                    PressureOptions(hysteresisBytes = 512L * 1024),
                )
                assertFalse(controller.isClosed)
                controller.close()
                controller.close()
                assertTrue(controller.isClosed)
                assertFailsWith<IllegalStateException> { controller.lastPressure() }
                assertFailsWith<IllegalStateException> { controller.refresh(manager, probe) }
            }
        }

        // Closed manager or closed probe passed to live controller must throw IllegalStateException.
        AllocWarden.createPressureController().use { controller ->
            val closedManager = AllocWarden.createManager(8L * 1024 * 1024)
            closedManager.close()
            AllocWarden.createMemoryProbe().use { liveProbe ->
                assertFailsWith<IllegalStateException> {
                    controller.refresh(closedManager, liveProbe)
                }
            }

            AllocWarden.createManager(8L * 1024 * 1024).use { liveManager ->
                val closedProbe = AllocWarden.createMemoryProbe()
                closedProbe.close()
                assertFailsWith<IllegalStateException> {
                    controller.refresh(liveManager, closedProbe)
                }
            }
        }
    }

    @Test
    fun concurrentRegisterUnregisterAcquireAndSetEstimateIsThreadSafe() {
        val resourceCount = 6
        val threadCount = 6
        val iterations = 80
        val liveCount = AtomicInteger(0)
        val errors = java.util.concurrent.CopyOnWriteArrayList<Throwable>()

        AllocWarden.createManager(256L * 1024, EvictionPolicy.LRU).use { manager ->
            for (i in 0 until resourceCount) {
                manager.register(
                    id = "res-$i",
                    estimate = MemoryEstimate(residentBytes = 32L * 1024, workingExtraBytes = 8L * 1024),
                    load = {
                        liveCount.incrementAndGet()
                        DummyModel("res-$i")
                    },
                    destroy = { liveCount.decrementAndGet() },
                )
            }

            val start = CountDownLatch(1)
            val workers = (0 until threadCount).map { workerIdx ->
                thread(name = "jni-dyn-$workerIdx") {
                    start.await(5, TimeUnit.SECONDS)
                    try {
                        for (iter in 0 until iterations) {
                            val id = "res-${(workerIdx + iter) % resourceCount}"
                            when (iter % 4) {
                                0, 1 -> {
                                    try {
                                        manager.useLease<DummyModel, Unit>(id) { model ->
                                            assertEquals(id, model.name)
                                        }
                                    } catch (e: AllocWardenException) {
                                        assertTrue(
                                            e.status == AllocWardenStatus.BUSY ||
                                                e.status == AllocWardenStatus.BUDGET_EXCEEDED ||
                                                e.status == AllocWardenStatus.UNKNOWN_RESOURCE,
                                            "Unexpected acquire status: ${e.status}",
                                        )
                                    }
                                }
                                2 -> {
                                    try {
                                        manager.unload(id)
                                    } catch (e: AllocWardenException) {
                                        assertTrue(
                                            e.status == AllocWardenStatus.BUSY ||
                                                e.status == AllocWardenStatus.UNKNOWN_RESOURCE,
                                            "Unexpected unload status: ${e.status}",
                                        )
                                    }
                                    val unregistered = try {
                                        manager.unregister(id)
                                        true
                                    } catch (e: AllocWardenException) {
                                        assertTrue(
                                            e.status == AllocWardenStatus.BUSY ||
                                                e.status == AllocWardenStatus.UNKNOWN_RESOURCE,
                                            "Unexpected unregister status: ${e.status}",
                                        )
                                        false
                                    }
                                    if (unregistered) {
                                        try {
                                            manager.register(
                                                id = id,
                                                estimate = MemoryEstimate(
                                                    residentBytes = 24L * 1024,
                                                    workingExtraBytes = 8L * 1024,
                                                ),
                                                load = {
                                                    liveCount.incrementAndGet()
                                                    DummyModel(id)
                                                },
                                                destroy = { liveCount.decrementAndGet() },
                                            )
                                        } catch (e: AllocWardenException) {
                                            assertEquals(AllocWardenStatus.ALREADY_REGISTERED, e.status)
                                        }
                                    }
                                }
                                else -> {
                                    try {
                                        manager.unload(id)
                                    } catch (e: AllocWardenException) {
                                        assertTrue(
                                            e.status == AllocWardenStatus.BUSY ||
                                                e.status == AllocWardenStatus.UNKNOWN_RESOURCE,
                                            "Unexpected unload status: ${e.status}",
                                        )
                                    }
                                    try {
                                        manager.setEstimate(
                                            id,
                                            MemoryEstimate(
                                                residentBytes = (16L + (iter % 3) * 8L) * 1024,
                                                workingExtraBytes = 8L * 1024,
                                            ),
                                        )
                                    } catch (e: AllocWardenException) {
                                        assertTrue(
                                            e.status == AllocWardenStatus.BUSY ||
                                                e.status == AllocWardenStatus.UNKNOWN_RESOURCE,
                                            "Unexpected setEstimate status: ${e.status}",
                                        )
                                    }
                                    val stats = manager.stats()
                                    assertEquals(
                                        stats.loadsSucceeded + stats.loadsFailed,
                                        stats.acquireMisses,
                                    )
                                }
                            }
                        }
                    } catch (t: Throwable) {
                        errors.add(t)
                    }
                }
            }

            start.countDown()
            workers.forEach {
                it.join(15_000)
                assertFalse(it.isAlive, "Worker ${it.name} timed out")
            }
            assertTrue(errors.isEmpty(), "Concurrent JNI errors: $errors")
            manager.trimIdle()
        }
        assertEquals(0, liveCount.get(), "All loaded JNI resources must be destroyed")
    }

    @Test
    fun registerCancellableValidatesDuplicatesNullReturnAndUnregister() {
        val destroys = AtomicInteger(0)
        assertEquals(13, AllocWardenStatus.CANCELLED.code)

        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            assertFailsWith<IllegalArgumentException> {
                manager.registerCancellable(
                    id = "",
                    estimate = MemoryEstimate(residentBytes = 64L),
                    load = { DummyModel("empty") },
                    destroy = {},
                )
            }
            assertEquals(
                AllocWardenStatus.INVALID_ARGUMENT,
                assertFailsWith<AllocWardenException> {
                    manager.registerCancellable(
                        id = "bad\u0000id",
                        estimate = MemoryEstimate(residentBytes = 64L),
                        load = { DummyModel("bad") },
                        destroy = {},
                    )
                }.status,
            )

            manager.registerCancellable(
                id = "cancellable",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { stop ->
                    assertFalse(stop.isStopRequested)
                    DummyModel("ok")
                },
                destroy = { destroys.incrementAndGet() },
            )
            assertEquals(
                AllocWardenStatus.ALREADY_REGISTERED,
                assertFailsWith<AllocWardenException> {
                    manager.registerCancellable(
                        id = "cancellable",
                        estimate = MemoryEstimate(residentBytes = 1024L),
                        load = { DummyModel("dup") },
                        destroy = {},
                    )
                }.status,
            )

            manager.useLease<DummyModel, Unit>("cancellable") { model ->
                assertEquals("ok", model.name)
            }
            manager.unload("cancellable")
            assertEquals(1, destroys.get())
            manager.unregister("cancellable")

            manager.registerCancellable<DummyModel>(
                id = "returns-null",
                estimate = MemoryEstimate(residentBytes = 1024L),
                load = { null },
                destroy = {},
            )
            assertEquals(
                AllocWardenStatus.LOAD_FAILED,
                assertFailsWith<AllocWardenException> {
                    manager.acquire<DummyModel>("returns-null")
                }.status,
            )
        }
    }

    @Test
    fun sharedLeasePinningAndEvictionWeightsWorkEndToEnd() {
        val destroys = AtomicInteger(0)

        AllocWarden.createManager(100L, EvictionPolicy.LRU).use { manager ->
            manager.register(
                id = "pinned-base",
                estimate = MemoryEstimate(residentBytes = 40L, workingExtraBytes = 5L),
                load = { DummyModel("base") },
                destroy = { destroys.incrementAndGet() },
            )
            manager.register(
                id = "heavy-keep",
                estimate = MemoryEstimate(residentBytes = 30L),
                load = { DummyModel("heavy") },
                destroy = { destroys.incrementAndGet() },
            )
            manager.register(
                id = "light-cache",
                estimate = MemoryEstimate(residentBytes = 30L),
                load = { DummyModel("light") },
                destroy = { destroys.incrementAndGet() },
            )
            manager.register(
                id = "incoming",
                estimate = MemoryEstimate(residentBytes = 30L),
                load = { DummyModel("incoming") },
                destroy = { destroys.incrementAndGet() },
            )

            // Default pinning and eviction weight values + validation.
            assertFalse(manager.isPinned("pinned-base"))
            assertEquals(1, manager.evictionWeight("pinned-base"))
            assertFailsWith<IllegalArgumentException> {
                manager.setEvictionWeight("pinned-base", -1)
            }
            assertEquals(
                AllocWardenStatus.UNKNOWN_RESOURCE,
                assertFailsWith<AllocWardenException> { manager.isPinned("missing") }.status,
            )
            assertEquals(
                AllocWardenStatus.UNKNOWN_RESOURCE,
                assertFailsWith<AllocWardenException> { manager.evictionWeight("missing") }.status,
            )

            // Concurrent SharedResourceLease access and mutual exclusion with exclusive acquire.
            val sh1 = manager.acquireShared<DummyModel>("pinned-base")
            val sh2 = manager.acquireShared<DummyModel>("pinned-base")
            assertSame(sh1.get(), sh2.get())
            assertEquals(ResourceState.IN_USE, manager.state("pinned-base"))
            assertEquals(50L, manager.memory().reservedBytes) // 40 resident + 2 * 5 working
            assertEquals(
                AllocWardenStatus.BUSY,
                assertFailsWith<AllocWardenException> {
                    manager.acquire<DummyModel>("pinned-base")
                }.status,
            )
            sh1.close()
            assertEquals(ResourceState.IN_USE, manager.state("pinned-base"))
            sh2.close()
            assertEquals(ResourceState.READY, manager.state("pinned-base"))
            assertEquals(40L, manager.memory().reservedBytes)

            // Pin "pinned-base"; give "heavy-keep" higher weight (10) than "light-cache" (0).
            manager.setPinned("pinned-base", true)
            assertTrue(manager.isPinned("pinned-base"))
            manager.setEvictionWeight("heavy-keep", 10)
            manager.setEvictionWeight("light-cache", 0)
            assertEquals(10, manager.evictionWeight("heavy-keep"))
            assertEquals(0, manager.evictionWeight("light-cache"))

            // Load heavy-keep first (older LRU), then light-cache (newer LRU, lower weight).
            manager.useSharedLease<DummyModel, Unit>("heavy-keep") {}
            manager.useSharedLease<DummyModel, Unit>("light-cache") {}

            // Acquiring "incoming" (30) needs 30 from 0 available: must evict "light-cache"
            // (weight 0) despite it being newer than "heavy-keep" (weight 10) and "pinned-base".
            manager.useLease<DummyModel, Unit>("incoming") { model ->
                assertEquals("incoming", model.name)
            }
            assertEquals(ResourceState.UNLOADED, manager.state("light-cache"))
            assertEquals(ResourceState.READY, manager.state("heavy-keep"))
            assertEquals(ResourceState.READY, manager.state("pinned-base"))

            // trimIdle() evicts unpinned idle resources ("heavy-keep", "incoming") and keeps pinned.
            assertEquals(2L, manager.trimIdle())
            assertEquals(ResourceState.READY, manager.state("pinned-base"))
            assertEquals(ResourceState.UNLOADED, manager.state("heavy-keep"))
            assertEquals(ResourceState.UNLOADED, manager.state("incoming"))

            // Type mismatch on acquireShared must not leak native lease.
            assertFailsWith<ClassCastException> {
                manager.acquireShared<String>("pinned-base")
            }
            assertEquals(ResourceState.READY, manager.state("pinned-base"))

            // Unpinning allows trimIdle() to evict "pinned-base".
            manager.setPinned("pinned-base", false)
            assertEquals(1L, manager.trimIdle())
            assertEquals(ResourceState.UNLOADED, manager.state("pinned-base"))
            assertEquals(4, destroys.get())
        }

        // SharedResourceLease use-after-close and outliving manager.close().
        val outliveDestroys = AtomicInteger(0)
        val m2 = AllocWarden.createManager(100L)
        m2.register(
            id = "weights",
            estimate = MemoryEstimate(residentBytes = 20L, workingExtraBytes = 5L),
            load = { DummyModel("shared-outlive") },
            destroy = { outliveDestroys.incrementAndGet() },
        )
        val lease1 = m2.acquireShared<DummyModel>("weights")
        val lease2 = m2.acquireShared<DummyModel>("weights")
        m2.close()
        assertEquals(0, outliveDestroys.get())
        assertEquals("shared-outlive", lease1.get().name)
        lease1.close()
        assertFailsWith<IllegalStateException> { lease1.get() }
        assertEquals(0, outliveDestroys.get())
        lease2.close()
        assertEquals(1, outliveDestroys.get())
    }
}

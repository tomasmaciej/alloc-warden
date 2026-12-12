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
}

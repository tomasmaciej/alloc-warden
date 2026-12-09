package io.github.tomasmaciej.allocwarden

import org.junit.jupiter.api.Test
import java.util.concurrent.atomic.AtomicInteger
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertTrue

class AllocWardenKotlinTest {
    private data class DummyModel(val name: String)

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
    fun resourceLifecycleBudgetAndEstimatesWork() {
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

            val modelName = manager.useLease<DummyModel, String>("model-a") { model ->
                assertEquals(ResourceState.IN_USE, manager.state("model-a"))
                model.name
            }
            assertEquals("alpha", modelName)
            assertEquals(1, loads.get())
            assertEquals(ResourceState.READY, manager.state("model-a"))

            // Reuse warm resource without reloading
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

            // Lease must have been released automatically so unload succeeds (not BUSY).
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
}

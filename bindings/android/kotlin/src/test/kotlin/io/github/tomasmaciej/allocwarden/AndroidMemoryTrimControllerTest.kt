package io.github.tomasmaciej.allocwarden.android

import io.github.tomasmaciej.allocwarden.AllocWarden
import io.github.tomasmaciej.allocwarden.MemoryEstimate
import io.github.tomasmaciej.allocwarden.PressureOptions
import io.github.tomasmaciej.allocwarden.ResourceState
import org.junit.jupiter.api.Test
import java.util.concurrent.atomic.AtomicInteger
import kotlin.test.assertEquals
import kotlin.test.assertFalse
import kotlin.test.assertNotNull
import kotlin.test.assertNull
import kotlin.test.assertTrue

class AndroidMemoryTrimControllerTest {
    @Test
    fun trimMemoryRefreshesPressureAndEvictsIdleResources() {
        val destroys = AtomicInteger(0)

        AllocWarden.createManager(32L * 1024 * 1024).use { manager ->
            AllocWarden.createMemoryProbe().use { probe ->
                manager.register(
                    id = "cache",
                    estimate = MemoryEstimate(residentBytes = 2L * 1024 * 1024),
                    load = { ByteArray(1024) },
                    destroy = { destroys.incrementAndGet() },
                )
                manager.useLease<ByteArray, Unit>("cache") {}
                assertEquals(ResourceState.READY, manager.state("cache"))

                val controller = AndroidMemoryTrimController(
                    manager = manager,
                    probe = probe,
                    policy = TrimMemoryPolicy(
                        pressureOptions = PressureOptions(
                            safetyReserveBytes = 1024L * 1024,
                            lowHeadroomBytes = 1024L * 1024,
                            trimOnCritical = false,
                        ),
                    ),
                )

                // RUNNING_MODERATE refreshes pressure, does not trim idle by default
                val moderate = controller.onTrimMemory(TrimMemoryLevel.RUNNING_MODERATE.androidLevel)
                assertEquals(TrimMemoryLevel.RUNNING_MODERATE, moderate.level)
                assertNotNull(moderate.pressureResult)
                assertEquals(0L, moderate.idleEvictedCount)
                assertEquals(ResourceState.READY, manager.state("cache"))

                // RUNNING_LOW trims idle resources
                val low = controller.onTrimMemory(TrimMemoryLevel.RUNNING_LOW.androidLevel)
                assertEquals(TrimMemoryLevel.RUNNING_LOW, low.level)
                assertEquals(1L, low.idleEvictedCount)
                assertEquals(1, destroys.get())
                assertEquals(ResourceState.UNLOADED, manager.state("cache"))
            }
        }
    }

    @Test
    fun backgroundAndForegroundTransitionsAdjustAndRestoreBudget() {
        val foregroundBudget = 64L * 1024 * 1024
        val backgroundBudget = 16L * 1024 * 1024

        AllocWarden.createManager(foregroundBudget).use { manager ->
            manager.register(
                id = "model",
                estimate = MemoryEstimate(residentBytes = 8L * 1024 * 1024),
                load = { "loaded" },
                destroy = {},
            )
            manager.useLease<String, Unit>("model") {}

            val controller = AndroidMemoryTrimController(
                manager = manager,
                probe = null,
                policy = TrimMemoryPolicy(
                    trimOnUiHidden = true,
                    backgroundBudgetBytes = backgroundBudget,
                ),
            )

            val bgReport = controller.onAppBackgrounded()
            assertEquals(TrimMemoryLevel.UI_HIDDEN, bgReport.level)
            assertNull(bgReport.pressureResult)
            assertEquals(1L, bgReport.idleEvictedCount)
            assertTrue(bgReport.budgetAdjusted)
            assertEquals(backgroundBudget, manager.memory().budgetBytes)

            assertTrue(controller.onAppForegrounded())
            assertEquals(foregroundBudget, manager.memory().budgetBytes)
            assertFalse(controller.onAppForegrounded())
        }
    }

    @Test
    fun lowMemoryDoesNotCrashWhenActiveLeaseBlocksBackgroundBudget() {
        AllocWarden.createManager(32L * 1024 * 1024).use { manager ->
            manager.register(
                id = "active",
                estimate = MemoryEstimate(residentBytes = 20L * 1024 * 1024),
                load = { "pinned" },
                destroy = {},
            )

            val controller = AndroidMemoryTrimController(
                manager = manager,
                probe = null,
                policy = TrimMemoryPolicy(backgroundBudgetBytes = 8L * 1024 * 1024),
            )

            manager.useLease<String, Unit>("active") {
                val report = controller.onLowMemory()
                assertEquals(TrimMemoryLevel.COMPLETE, report.level)
                assertEquals(0L, report.idleEvictedCount)
                assertFalse(report.budgetAdjusted)
                assertEquals(32L * 1024 * 1024, manager.memory().budgetBytes)
            }
        }
    }
}

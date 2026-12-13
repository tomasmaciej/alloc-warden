package io.github.tomasmaciej.allocwarden.android

import io.github.tomasmaciej.allocwarden.AllocWarden
import io.github.tomasmaciej.allocwarden.MemoryEstimate
import io.github.tomasmaciej.allocwarden.MemoryPressure
import io.github.tomasmaciej.allocwarden.PressureOptions
import io.github.tomasmaciej.allocwarden.ResourceState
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

                val moderate = controller.onTrimMemory(TrimMemoryLevel.RUNNING_MODERATE.androidLevel)
                assertEquals(TrimMemoryLevel.RUNNING_MODERATE, moderate.level)
                assertNotNull(moderate.pressureResult)
                assertEquals(0L, moderate.idleEvictedCount)
                assertEquals(0L, moderate.totalEvictedCount)
                assertEquals(ResourceState.READY, manager.state("cache"))

                val low = controller.onTrimMemory(TrimMemoryLevel.RUNNING_LOW.androidLevel)
                assertEquals(TrimMemoryLevel.RUNNING_LOW, low.level)
                assertEquals(1L, low.idleEvictedCount)
                assertEquals(1L, low.totalEvictedCount)
                assertEquals(1, destroys.get())
                assertEquals(ResourceState.UNLOADED, manager.state("cache"))
            }
        }
    }

    @Test
    fun criticalPressureWithTrimOnCriticalReportsTotalEvictedWithoutDoubleTrim() {
        AllocWarden.createManager(32L * 1024 * 1024).use { manager ->
            AllocWarden.createMemoryProbe().use { probe ->
                manager.register(
                    id = "cache",
                    estimate = MemoryEstimate(residentBytes = 2L * 1024 * 1024),
                    load = { ByteArray(1024) },
                    destroy = {},
                )
                manager.useLease<ByteArray, Unit>("cache") {}

                // Huge safetyReserve forces CRITICAL pressure so refreshPressure performs the trim.
                val controller = AndroidMemoryTrimController(
                    manager = manager,
                    probe = probe,
                    policy = TrimMemoryPolicy(
                        pressureOptions = PressureOptions(
                            safetyReserveBytes = Long.MAX_VALUE / 2,
                            lowHeadroomBytes = 0L,
                            trimOnCritical = true,
                        ),
                    ),
                )

                val report = controller.onTrimMemory(TrimMemoryLevel.RUNNING_CRITICAL.androidLevel)
                val pressure = assertNotNull(report.pressureResult)
                assertTrue(pressure.applied)
                assertEquals(MemoryPressure.CRITICAL, pressure.pressure)
                assertEquals(1L, pressure.evictedCount)
                assertEquals(0L, report.idleEvictedCount)
                assertEquals(1L, report.totalEvictedCount)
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
    fun failedBackgroundBudgetDoesNotCorruptForegroundRestoreState() {
        // HIGH-02 regression: if setBudget(backgroundBudget) fails with BUDGET_EXCEEDED,
        // subsequent manual budget changes must not be overwritten by onAppForegrounded().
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

            manager.setBudget(48L * 1024 * 1024)
            assertFalse(controller.onAppForegrounded())
            assertEquals(48L * 1024 * 1024, manager.memory().budgetBytes)
        }
    }

    @Test
    fun concurrentBackgroundAndForegroundTransitionsPreserveConsistentBudget() {
        // HIGH-02 regression: interleaving background/foreground calls across threads
        // must never leave foreground state stuck with the background budget.
        val foregroundBudget = 64L * 1024 * 1024
        val backgroundBudget = 16L * 1024 * 1024

        AllocWarden.createManager(foregroundBudget).use { manager ->
            val controller = AndroidMemoryTrimController(
                manager = manager,
                probe = null,
                policy = TrimMemoryPolicy(backgroundBudgetBytes = backgroundBudget),
            )

            val start = CountDownLatch(1)
            val threads = (1..4).map { idx ->
                thread {
                    start.await(5, TimeUnit.SECONDS)
                    repeat(200) {
                        if (idx % 2 == 0) {
                            controller.onAppBackgrounded()
                        } else {
                            controller.onAppForegrounded()
                        }
                    }
                }
            }
            start.countDown()
            threads.forEach { it.join(5_000) }

            // Finalize in foreground: budget must always return to foregroundBudget.
            controller.onAppForegrounded()
            assertEquals(foregroundBudget, manager.memory().budgetBytes)
        }
    }

    @Test
    fun backgroundTransitionDoesNotRaiseBudgetAndForegroundClearsStaleState() {
        // KT-06 regression 1: backgroundBudgetBytes > current budget must NOT raise budget.
        AllocWarden.createManager(8L * 1024 * 1024).use { manager ->
            val controller = AndroidMemoryTrimController(
                manager = manager,
                probe = null,
                policy = TrimMemoryPolicy(backgroundBudgetBytes = 16L * 1024 * 1024),
            )
            val report = controller.onAppBackgrounded()
            assertFalse(report.budgetAdjusted)
            assertEquals(8L * 1024 * 1024, manager.memory().budgetBytes)
            assertFalse(controller.onAppForegrounded())
        }

        // KT-06 regression 2: if budget is raised externally above saved foreground budget while
        // backgrounded, onAppForegrounded() clears background state without lowering budget.
        AllocWarden.createManager(32L * 1024 * 1024).use { manager ->
            val controller = AndroidMemoryTrimController(
                manager = manager,
                probe = null,
                policy = TrimMemoryPolicy(backgroundBudgetBytes = 8L * 1024 * 1024),
            )
            assertTrue(controller.onAppBackgrounded().budgetAdjusted)
            assertEquals(8L * 1024 * 1024, manager.memory().budgetBytes)

            manager.setBudget(64L * 1024 * 1024)
            assertFalse(controller.onAppForegrounded())
            assertEquals(64L * 1024 * 1024, manager.memory().budgetBytes)

            // Subsequent backgrounding captures the new 64 MB foreground budget properly.
            assertTrue(controller.onAppBackgrounded().budgetAdjusted)
            assertEquals(8L * 1024 * 1024, manager.memory().budgetBytes)
            assertTrue(controller.onAppForegrounded())
            assertEquals(64L * 1024 * 1024, manager.memory().budgetBytes)
        }
    }

    @Test
    fun trimControllerDelegatesToStatefulPressureControllerAndValidatesHysteresis() {
        AllocWarden.createManager(16L * 1024 * 1024).use { manager ->
            AllocWarden.createMemoryProbe().use { probe ->
                // Hysteresis > 0 without an explicit MemoryPressureController must fail fast.
                assertFailsWith<IllegalArgumentException> {
                    AndroidMemoryTrimController(
                        manager = manager,
                        probe = probe,
                        policy = TrimMemoryPolicy(
                            pressureOptions = PressureOptions(hysteresisBytes = 512L * 1024),
                        ),
                    )
                }

                val opts = PressureOptions(
                    safetyReserveBytes = 1024L * 1024,
                    lowHeadroomBytes = 1024L * 1024,
                    maxSampleAgeMs = 5_000,
                    trimOnCritical = true,
                    hysteresisBytes = 512L * 1024,
                )
                AllocWarden.createPressureController(opts).use { pressureCtrl ->
                    val trimCtrl = AndroidMemoryTrimController(
                        manager = manager,
                        probe = probe,
                        policy = TrimMemoryPolicy(pressureOptions = opts),
                        pressureController = pressureCtrl,
                    )
                    val report = trimCtrl.onTrimMemory(TrimMemoryLevel.RUNNING_MODERATE.androidLevel)
                    val pressureResult = assertNotNull(report.pressureResult)
                    assertEquals(pressureResult.pressure, pressureCtrl.lastPressure())

                    // UI_HIDDEN (onAppBackgrounded) also delegates to pressureController.
                    val bgReport = trimCtrl.onAppBackgrounded()
                    val bgPressure = assertNotNull(bgReport.pressureResult)
                    assertEquals(bgPressure.pressure, pressureCtrl.lastPressure())
                }

                // M1: pressureController != null with probe == null must fail fast.
                AllocWarden.createPressureController().use { pressureCtrl ->
                    assertFailsWith<IllegalArgumentException> {
                        AndroidMemoryTrimController(
                            manager = manager,
                            probe = null,
                            policy = TrimMemoryPolicy(),
                            pressureController = pressureCtrl,
                        )
                    }
                }

                // Precedence: pressureController.options.trimOnCritical = false overrides
                // policy.pressureOptions.trimOnCritical = true so trimIdle() still runs.
                manager.register(
                    id = "idle-res",
                    estimate = MemoryEstimate(residentBytes = 1024L * 1024),
                    load = { ByteArray(64) },
                    destroy = {},
                )
                manager.useLease<ByteArray, Unit>("idle-res") {}
                assertEquals(ResourceState.READY, manager.state("idle-res"))

                val noTrimOpts = PressureOptions(
                    safetyReserveBytes = Long.MAX_VALUE,
                    lowHeadroomBytes = 0L,
                    maxSampleAgeMs = 5_000,
                    trimOnCritical = false,
                    hysteresisBytes = 512L * 1024,
                )
                AllocWarden.createPressureController(noTrimOpts).use { noTrimCtrl ->
                    val trimCtrl = AndroidMemoryTrimController(
                        manager = manager,
                        probe = probe,
                        policy = TrimMemoryPolicy(
                            pressureOptions = PressureOptions(trimOnCritical = true),
                        ),
                        pressureController = noTrimCtrl,
                    )
                    val report = trimCtrl.onTrimMemory(TrimMemoryLevel.RUNNING_LOW.androidLevel)
                    val pr = assertNotNull(report.pressureResult)
                    assertTrue(pr.applied)
                    assertEquals(MemoryPressure.CRITICAL, pr.pressure)
                    assertEquals(0L, pr.evictedCount)
                    assertEquals(1L, report.idleEvictedCount)
                    assertEquals(ResourceState.UNLOADED, manager.state("idle-res"))
                }
            }
        }
    }
}

package io.github.tomasmaciej.allocwarden.android

import io.github.tomasmaciej.allocwarden.AllocWardenException
import io.github.tomasmaciej.allocwarden.AllocWardenStatus
import io.github.tomasmaciej.allocwarden.MemoryPressure
import io.github.tomasmaciej.allocwarden.MemoryPressureController
import io.github.tomasmaciej.allocwarden.MemoryProbe
import io.github.tomasmaciej.allocwarden.PressureOptions
import io.github.tomasmaciej.allocwarden.PressureResult
import io.github.tomasmaciej.allocwarden.ResourceManager

enum class TrimMemoryLevel(val androidLevel: Int) {
    RUNNING_MODERATE(5),
    RUNNING_LOW(10),
    RUNNING_CRITICAL(15),
    UI_HIDDEN(20),
    BACKGROUND(40),
    MODERATE(60),
    COMPLETE(80);

    companion object {
        fun fromAndroidLevel(level: Int): TrimMemoryLevel? =
            entries.firstOrNull { it.androidLevel == level }
    }
}

data class TrimMemoryPolicy(
    val refreshPressureFromLevel: TrimMemoryLevel? = TrimMemoryLevel.RUNNING_MODERATE,
    val trimIdleFromLevel: TrimMemoryLevel? = TrimMemoryLevel.RUNNING_LOW,
    val trimOnUiHidden: Boolean = true,
    val backgroundBudgetBytes: Long? = null,
    val pressureOptions: PressureOptions = PressureOptions(),
) {
    init {
        if (backgroundBudgetBytes != null) {
            require(backgroundBudgetBytes >= 0L) { "backgroundBudgetBytes must be non-negative" }
        }
    }
}

data class TrimMemoryReport(
    val level: TrimMemoryLevel?,
    val rawLevel: Int,
    val pressureResult: PressureResult?,
    val idleEvictedCount: Long,
    val budgetAdjusted: Boolean,
) {
    val totalEvictedCount: Long
        get() = (pressureResult?.evictedCount ?: 0L) + idleEvictedCount
}

/**
 * Coordinates memory pressure refreshes, idle evictions, and background/foreground budget
 * transitions for a [ResourceManager] on Android.
 *
 * When [pressureController] is provided:
 * - [probe] must also be non-null.
 * - [pressureController]'s [MemoryPressureController.options] (including `trimOnCritical` and
 *   `hysteresisBytes`) take precedence over [policy.pressureOptions].
 * - Lifecycle ownership of [pressureController] remains with the caller (this controller does
 *   not close it).
 */
class AndroidMemoryTrimController @JvmOverloads constructor(
    private val manager: ResourceManager,
    private val probe: MemoryProbe? = null,
    private val policy: TrimMemoryPolicy = TrimMemoryPolicy(),
    private val pressureController: MemoryPressureController? = null,
) {
    init {
        require(pressureController == null || probe != null) {
            "probe must be provided when pressureController is set"
        }
        if (pressureController == null && probe != null) {
            require(policy.pressureOptions.hysteresisBytes == 0L) {
                "Pass a MemoryPressureController when policy.pressureOptions.hysteresisBytes > 0"
            }
        }
    }

    private val stateLock = Any()
    private var foregroundBudgetBytes: Long? = null
    private var isBackgrounded: Boolean = false

    fun onTrimMemory(level: Int): TrimMemoryReport {
        val mapped = TrimMemoryLevel.fromAndroidLevel(level)
        if (mapped == TrimMemoryLevel.UI_HIDDEN) {
            return handleBackgroundTransition(rawLevel = level, mappedLevel = mapped)
        }

        val activeProbe = probe
        val pressureResult = if (activeProbe != null &&
            policy.refreshPressureFromLevel != null &&
            level >= policy.refreshPressureFromLevel.androidLevel
        ) {
            refreshPressureWithPolicy(activeProbe)
        } else {
            null
        }

        val effectiveTrimOnCritical =
            pressureController?.options?.trimOnCritical ?: policy.pressureOptions.trimOnCritical
        val alreadyTrimmedByPressure = pressureResult != null &&
                pressureResult.applied &&
                pressureResult.pressure == MemoryPressure.CRITICAL &&
                effectiveTrimOnCritical

        val shouldTrim = policy.trimIdleFromLevel != null &&
                level >= policy.trimIdleFromLevel.androidLevel &&
                !alreadyTrimmedByPressure
        val idleEvicted = if (shouldTrim) {
            manager.trimIdle()
        } else {
            0L
        }

        val budgetAdjusted = if (level >= TrimMemoryLevel.BACKGROUND.androidLevel) {
            applyBackgroundBudgetIfConfigured()
        } else {
            false
        }

        return TrimMemoryReport(
            level = mapped,
            rawLevel = level,
            pressureResult = pressureResult,
            idleEvictedCount = idleEvicted,
            budgetAdjusted = budgetAdjusted,
        )
    }

    fun onLowMemory(): TrimMemoryReport = onTrimMemory(TrimMemoryLevel.COMPLETE.androidLevel)

    fun onAppBackgrounded(): TrimMemoryReport =
        handleBackgroundTransition(
            rawLevel = TrimMemoryLevel.UI_HIDDEN.androidLevel,
            mappedLevel = TrimMemoryLevel.UI_HIDDEN,
        )

    fun onAppForegrounded(): Boolean =
        synchronized(stateLock) {
            val saved = foregroundBudgetBytes ?: return false
            val currentBudget = manager.memory().budgetBytes
            if (currentBudget >= saved) {
                isBackgrounded = false
                foregroundBudgetBytes = null
                return false
            }
            try {
                manager.setBudget(saved)
                isBackgrounded = false
                foregroundBudgetBytes = null
                true
            } catch (e: AllocWardenException) {
                if (e.status == AllocWardenStatus.BUDGET_EXCEEDED) {
                    false
                } else {
                    throw e
                }
            }
        }

    private fun handleBackgroundTransition(
        rawLevel: Int,
        mappedLevel: TrimMemoryLevel?,
    ): TrimMemoryReport {
        val activeProbe = probe
        val pressureResult = if (activeProbe != null &&
            policy.refreshPressureFromLevel != null &&
            rawLevel >= policy.refreshPressureFromLevel.androidLevel
        ) {
            refreshPressureWithPolicy(activeProbe)
        } else {
            null
        }

        val effectiveTrimOnCritical =
            pressureController?.options?.trimOnCritical ?: policy.pressureOptions.trimOnCritical
        val alreadyTrimmedByPressure = pressureResult != null &&
                pressureResult.applied &&
                pressureResult.pressure == MemoryPressure.CRITICAL &&
                effectiveTrimOnCritical

        val idleEvicted = if (policy.trimOnUiHidden && !alreadyTrimmedByPressure) {
            manager.trimIdle()
        } else {
            0L
        }

        val budgetAdjusted = applyBackgroundBudgetIfConfigured()

        return TrimMemoryReport(
            level = mappedLevel,
            rawLevel = rawLevel,
            pressureResult = pressureResult,
            idleEvictedCount = idleEvicted,
            budgetAdjusted = budgetAdjusted,
        )
    }

    private fun refreshPressureWithPolicy(activeProbe: MemoryProbe): PressureResult =
        pressureController?.refresh(manager, activeProbe)
            ?: manager.refreshPressure(activeProbe, policy.pressureOptions)

    private fun applyBackgroundBudgetIfConfigured(): Boolean {
        val targetBudget = policy.backgroundBudgetBytes ?: return false
        return synchronized(stateLock) {
            val currentBudget = manager.memory().budgetBytes
            if (targetBudget >= currentBudget) {
                return false
            }
            val previousBudget = if (!isBackgrounded) currentBudget else foregroundBudgetBytes
            try {
                manager.setBudget(targetBudget)
                if (!isBackgrounded) {
                    foregroundBudgetBytes = previousBudget
                    isBackgrounded = true
                }
                true
            } catch (e: AllocWardenException) {
                if (e.status == AllocWardenStatus.BUDGET_EXCEEDED) {
                    false
                } else {
                    throw e
                }
            }
        }
    }
}

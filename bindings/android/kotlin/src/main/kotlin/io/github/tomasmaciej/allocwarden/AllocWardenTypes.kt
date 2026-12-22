package io.github.tomasmaciej.allocwarden

enum class AllocWardenStatus(val code: Int) {
    OK(0),
    INVALID_ARGUMENT(1),
    UNKNOWN_RESOURCE(2),
    BUSY(3),
    BUDGET_EXCEEDED(4),
    LOAD_FAILED(5),
    MEMORY_PRESSURE(6),
    ALREADY_REGISTERED(7),
    OUT_OF_MEMORY(8),
    INTERNAL_ERROR(9),
    TIMEOUT(10),
    UNSUPPORTED(11),
    ESTIMATE_REJECTED(12),
    CANCELLED(13);

    companion object {
        fun fromCode(code: Int): AllocWardenStatus =
            entries.firstOrNull { it.code == code } ?: INTERNAL_ERROR
    }
}

class AllocWardenException(
    val status: AllocWardenStatus,
    message: String = "AllocWarden operation failed with status ${status.name} (${status.code})",
    cause: Throwable? = null,
) : RuntimeException(message, cause) {
    init {
        require(status != AllocWardenStatus.OK) {
            "AllocWardenException requires a non-OK status"
        }
    }
}

internal fun checkStatus(statusCode: Int, operation: String) {
    if (statusCode != AllocWardenStatus.OK.code) {
        val status = AllocWardenStatus.fromCode(statusCode)
        throw AllocWardenException(
            status = status,
            message = "$operation failed with ${status.name} ($statusCode)",
        )
    }
}

enum class EvictionPolicy(internal val nativeValue: Int) {
    MANUAL(0),
    LRU(1),
}

enum class ResourceState(internal val nativeValue: Int) {
    UNLOADED(0),
    READY(1),
    IN_USE(2),
    LOADING(3),
    UNLOADING(4);

    companion object {
        internal fun fromNative(value: Int): ResourceState =
            entries.firstOrNull { it.nativeValue == value }
                ?: throw AllocWardenException(
                    AllocWardenStatus.INTERNAL_ERROR,
                    "Unexpected native resource state: $value",
                )
    }
}

enum class MemoryDetail(internal val nativeValue: Int) {
    BASIC(0),
    DETAILED(1);

    companion object {
        internal fun fromNative(value: Int): MemoryDetail =
            entries.firstOrNull { it.nativeValue == value } ?: BASIC
    }
}

enum class ResidentMemorySource(internal val nativeValue: Int) {
    UNAVAILABLE(0),
    PROCESS_STATUS(1),
    SMAPS_ROLLUP(2),
    MACH_TASK_INFO(3),
    WINDOWS_PROCESS_MEMORY(4);

    companion object {
        internal fun fromNative(value: Int): ResidentMemorySource =
            entries.firstOrNull { it.nativeValue == value } ?: UNAVAILABLE
    }
}

enum class MemoryPressure(internal val nativeValue: Int) {
    UNKNOWN(0),
    NORMAL(1),
    LOW(2),
    CRITICAL(3);

    companion object {
        internal fun fromNative(value: Int): MemoryPressure =
            entries.firstOrNull { it.nativeValue == value } ?: UNKNOWN
    }
}

enum class TaskPriority(internal val nativeValue: Int) {
    LOW(0),
    NORMAL(1),
    HIGH(2),
}

enum class TaskStatus(internal val nativeValue: Int) {
    COMPLETED(0),
    CANCELLED(1),
    RESOURCE_UNAVAILABLE(2),
    FAILED(3),
    QUEUE_FULL(4),
    STOPPED(5);

    companion object {
        internal fun fromNative(value: Int): TaskStatus =
            entries.firstOrNull { it.nativeValue == value }
                ?: throw AllocWardenException(
                    AllocWardenStatus.INTERNAL_ERROR,
                    "Unexpected native task status: $value",
                )
    }
}

enum class CalibrationMetric(internal val nativeValue: Int) {
    PSS(0),
    RSS(1),
}

enum class CalibrationError(internal val nativeValue: Int) {
    OK(0),
    MISSING_SAMPLES(1),
    MISSING_METRIC(2),
    INCONSISTENT_SOURCE(3),
    INVALID_CHRONOLOGY(4),
    OVERFLOW(5),
    INVALID_METRIC(6);

    companion object {
        internal fun fromNative(value: Int): CalibrationError =
            entries.firstOrNull { it.nativeValue == value }
                ?: throw AllocWardenException(
                    AllocWardenStatus.INTERNAL_ERROR,
                    "Unexpected native calibration error: $value",
                )
    }
}

data class MemoryEstimate(
    val residentBytes: Long,
    val initializationExtraBytes: Long = 0L,
    val workingExtraBytes: Long = 0L,
) {
    init {
        require(residentBytes >= 0L) { "residentBytes must be non-negative" }
        require(initializationExtraBytes >= 0L) { "initializationExtraBytes must be non-negative" }
        require(workingExtraBytes >= 0L) { "workingExtraBytes must be non-negative" }
        require(maxOf(initializationExtraBytes, workingExtraBytes) <= Long.MAX_VALUE - residentBytes) {
            "MemoryEstimate sum exceeds Long.MAX_VALUE"
        }
    }
}

data class MemorySnapshot(
    val budgetBytes: Long,
    val reservedBytes: Long,
    val availableBytes: Long,
)

data class AdmissionSnapshot(
    val remainingBytes: Long?,
    val revision: Long,
)

data class MemoryObservation(
    val sampledAtNs: Long,
    val residentBytes: Long?,
    val proportionalBytes: Long?,
    val peakResidentBytes: Long?,
    val swapBytes: Long?,
    val totalBytes: Long?,
    val availableBytes: Long?,
    val residentSource: ResidentMemorySource,
    val detail: MemoryDetail,
)

data class PressureOptions @JvmOverloads constructor(
    val safetyReserveBytes: Long = 256L * 1024 * 1024,
    val lowHeadroomBytes: Long = 128L * 1024 * 1024,
    val maxSampleAgeMs: Int = 5_000,
    val trimOnCritical: Boolean = true,
    val hysteresisBytes: Long = 0L,
) {
    init {
        require(safetyReserveBytes >= 0L) { "safetyReserveBytes must be non-negative" }
        require(lowHeadroomBytes >= 0L) { "lowHeadroomBytes must be non-negative" }
        require(maxSampleAgeMs > 0) { "maxSampleAgeMs must be positive" }
        require(hysteresisBytes >= 0L) { "hysteresisBytes must be non-negative" }
    }
}

data class PressureResult(
    val pressure: MemoryPressure,
    val observedHeadroomBytes: Long,
    val applied: Boolean,
    val admission: AdmissionSnapshot?,
    val evictedCount: Long,
    val observation: MemoryObservation,
)

data class SchedulerOptions @JvmOverloads constructor(
    val maxConcurrentTasks: Int = 1,
    val maxPendingTasks: Int = 64,
    val agingIntervalMs: Long = 0L,
) {
    init {
        require(maxConcurrentTasks > 0) { "maxConcurrentTasks must be positive" }
        require(maxPendingTasks > 0) { "maxPendingTasks must be positive" }
        require(agingIntervalMs >= 0L) { "agingIntervalMs must be non-negative" }
    }
}

data class ResourceManagerStats(
    val acquireHits: Long,
    val acquireMisses: Long,
    val loadsSucceeded: Long,
    val loadsFailed: Long,
    val evictionsLru: Long,
    val evictionsManual: Long,
    val evictionsTrim: Long,
    val rejectionsBusy: Long,
    val rejectionsBudget: Long,
    val rejectionsPressure: Long,
    val rejectionsUnknown: Long,
)

data class TaskSchedulerStats(
    val submitted: Long,
    val dispatched: Long,
    val completed: Long,
    val cancelled: Long,
    val failed: Long,
    val resourceUnavailable: Long,
    val queueFull: Long,
    val stopped: Long,
    val pendingCurrent: Long,
    val runningCurrent: Long,
    val pendingPeak: Long,
    val totalQueueWaitNs: Long,
    val maxQueueWaitNs: Long,
)

data class CalibrationOptions(
    val metric: CalibrationMetric = CalibrationMetric.PSS,
    val safetyMarginPercent: Int = 20,
) {
    init {
        require(safetyMarginPercent >= 0) { "safetyMarginPercent must be non-negative" }
    }
}

data class CalibrationRun(
    val baseline: MemoryObservation,
    val loading: List<MemoryObservation>,
    val resident: MemoryObservation,
    val working: List<MemoryObservation>,
)

data class CalibrationResult(
    val error: CalibrationError,
    val observed: MemoryEstimate?,
    val recommended: MemoryEstimate?,
)

sealed class TaskOutcome<out R> {
    data class Completed<out R>(val value: R) : TaskOutcome<R>()
    data object Cancelled : TaskOutcome<Nothing>()
    data class ResourceUnavailable(val status: AllocWardenStatus) : TaskOutcome<Nothing>()
    data class Failed(
        val status: AllocWardenStatus,
        val cause: Throwable? = null,
    ) : TaskOutcome<Nothing>()
    data object QueueFull : TaskOutcome<Nothing>()
    data object Stopped : TaskOutcome<Nothing>()
}

internal object NativeDecoders {
    const val OBSERVATION_FIELDS = 15
    const val PRESSURE_RESULT_FIELDS = 22
    const val MEMORY_SNAPSHOT_FIELDS = 3
    const val MEMORY_ESTIMATE_FIELDS = 3
    const val ADMISSION_SNAPSHOT_FIELDS = 3
    const val TASK_RESULT_FIELDS = 3
    const val CALIBRATION_RESULT_FIELDS = 9
    const val MANAGER_STATS_FIELDS = 11
    const val SCHEDULER_STATS_FIELDS = 13

    private fun decodeOptional(value: Long, present: Long): Long? =
        if (present != 0L) value else null

    private fun encodeOptional(value: Long?, dest: LongArray, offset: Int) {
        if (value != null) {
            require(value >= 0L) { "Memory byte count must be non-negative" }
            dest[offset] = value
            dest[offset + 1] = 1L
        } else {
            dest[offset] = 0L
            dest[offset + 1] = 0L
        }
    }

    fun encodeObservation(observation: MemoryObservation, dest: LongArray, offset: Int = 0) {
        dest[offset + 0] = observation.sampledAtNs
        encodeOptional(observation.residentBytes, dest, offset + 1)
        encodeOptional(observation.proportionalBytes, dest, offset + 3)
        encodeOptional(observation.peakResidentBytes, dest, offset + 5)
        encodeOptional(observation.swapBytes, dest, offset + 7)
        encodeOptional(observation.totalBytes, dest, offset + 9)
        encodeOptional(observation.availableBytes, dest, offset + 11)
        dest[offset + 13] = observation.residentSource.nativeValue.toLong()
        dest[offset + 14] = observation.detail.nativeValue.toLong()
    }

    fun encodeObservation(observation: MemoryObservation): LongArray =
        LongArray(OBSERVATION_FIELDS).also { encodeObservation(observation, it, 0) }

    fun encodeObservations(observations: List<MemoryObservation>): LongArray {
        require(observations.size <= Int.MAX_VALUE / OBSERVATION_FIELDS) {
            "Too many memory observations: ${observations.size}"
        }
        val out = LongArray(observations.size * OBSERVATION_FIELDS)
        observations.forEachIndexed { index, obs ->
            encodeObservation(obs, out, index * OBSERVATION_FIELDS)
        }
        return out
    }

    fun decodeObservation(raw: LongArray, offset: Int = 0): MemoryObservation =
        MemoryObservation(
            sampledAtNs = raw[offset + 0],
            residentBytes = decodeOptional(raw[offset + 1], raw[offset + 2]),
            proportionalBytes = decodeOptional(raw[offset + 3], raw[offset + 4]),
            peakResidentBytes = decodeOptional(raw[offset + 5], raw[offset + 6]),
            swapBytes = decodeOptional(raw[offset + 7], raw[offset + 8]),
            totalBytes = decodeOptional(raw[offset + 9], raw[offset + 10]),
            availableBytes = decodeOptional(raw[offset + 11], raw[offset + 12]),
            residentSource = ResidentMemorySource.fromNative(raw[offset + 13].toInt()),
            detail = MemoryDetail.fromNative(raw[offset + 14].toInt()),
        )

    fun decodeAdmission(raw: LongArray): AdmissionSnapshot =
        AdmissionSnapshot(
            remainingBytes = decodeOptional(raw[0], raw[1]),
            revision = raw[2],
        )

    fun decodePressureResult(raw: LongArray): PressureResult {
        val applied = raw[2] != 0L
        val admission = if (applied) {
            AdmissionSnapshot(
                remainingBytes = decodeOptional(raw[3], raw[4]),
                revision = raw[5],
            )
        } else {
            null
        }
        return PressureResult(
            pressure = MemoryPressure.fromNative(raw[0].toInt()),
            observedHeadroomBytes = raw[1],
            applied = applied,
            admission = admission,
            evictedCount = raw[6],
            observation = decodeObservation(raw, offset = 7),
        )
    }

    fun decodeCalibrationResult(raw: LongArray): CalibrationResult {
        val error = CalibrationError.fromNative(raw[0].toInt())
        val observed = if (raw[1] != 0L) {
            MemoryEstimate(
                residentBytes = raw[3],
                initializationExtraBytes = raw[4],
                workingExtraBytes = raw[5],
            )
        } else {
            null
        }
        val recommended = if (raw[2] != 0L) {
            MemoryEstimate(
                residentBytes = raw[6],
                initializationExtraBytes = raw[7],
                workingExtraBytes = raw[8],
            )
        } else {
            null
        }
        return CalibrationResult(
            error = error,
            observed = observed,
            recommended = recommended,
        )
    }

    fun decodeManagerStats(raw: LongArray): ResourceManagerStats =
        ResourceManagerStats(
            acquireHits = raw[0],
            acquireMisses = raw[1],
            loadsSucceeded = raw[2],
            loadsFailed = raw[3],
            evictionsLru = raw[4],
            evictionsManual = raw[5],
            evictionsTrim = raw[6],
            rejectionsBusy = raw[7],
            rejectionsBudget = raw[8],
            rejectionsPressure = raw[9],
            rejectionsUnknown = raw[10],
        )

    fun decodeSchedulerStats(raw: LongArray): TaskSchedulerStats =
        TaskSchedulerStats(
            submitted = raw[0],
            dispatched = raw[1],
            completed = raw[2],
            cancelled = raw[3],
            failed = raw[4],
            resourceUnavailable = raw[5],
            queueFull = raw[6],
            stopped = raw[7],
            pendingCurrent = raw[8],
            runningCurrent = raw[9],
            pendingPeak = raw[10],
            totalQueueWaitNs = raw[11],
            maxQueueWaitNs = raw[12],
        )
}

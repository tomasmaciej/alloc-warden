package io.github.tomasmaciej.allocwarden

object AllocWarden {
    val abiVersion: Int
        get() = NativeBridge.nativeAbiVersion()

    fun createManager(
        budgetBytes: Long,
        evictionPolicy: EvictionPolicy = EvictionPolicy.LRU,
    ): ResourceManager {
        require(budgetBytes >= 0L) { "budgetBytes must be non-negative" }
        val out = LongArray(1)
        val status = NativeBridge.nativeCreateManager(
            budgetBytes = budgetBytes,
            evictionPolicy = evictionPolicy.nativeValue,
            outHandle = out,
        )
        checkStatus(status, "createManager")
        val handle = NativeHandle(out[0], "ResourceManager") { raw ->
            NativeBridge.nativeDestroyManager(raw)
        }
        return ResourceManager(handle)
    }

    fun createMemoryProbe(): MemoryProbe {
        val out = LongArray(1)
        val status = NativeBridge.nativeCreateMemoryProbe(out)
        checkStatus(status, "createMemoryProbe")
        val handle = NativeHandle(out[0], "MemoryProbe") { raw ->
            NativeBridge.nativeDestroyMemoryProbe(raw)
        }
        return MemoryProbe(handle)
    }

    fun createPressureController(
        options: PressureOptions = PressureOptions(),
    ): MemoryPressureController {
        val out = LongArray(1)
        val status = NativeBridge.nativeCreatePressureController(
            safetyReserve = options.safetyReserveBytes,
            lowHeadroom = options.lowHeadroomBytes,
            hysteresis = options.hysteresisBytes,
            maxSampleAgeMs = options.maxSampleAgeMs,
            trimOnCritical = options.trimOnCritical,
            outHandle = out,
        )
        checkStatus(status, "createPressureController")
        val handle = NativeHandle(out[0], "MemoryPressureController") { raw ->
            NativeBridge.nativeDestroyPressureController(raw)
        }
        return MemoryPressureController(handle, options)
    }

    fun calibrateMemory(
        run: CalibrationRun,
        floor: MemoryEstimate = MemoryEstimate(0L),
        options: CalibrationOptions = CalibrationOptions(),
    ): CalibrationResult {
        val baseline = NativeDecoders.encodeObservation(run.baseline)
        val loading = NativeDecoders.encodeObservations(run.loading)
        val resident = NativeDecoders.encodeObservation(run.resident)
        val working = NativeDecoders.encodeObservations(run.working)
        val out = LongArray(NativeDecoders.CALIBRATION_RESULT_FIELDS)
        val status = NativeBridge.nativeCalibrateMemory(
            baselineObservation = baseline,
            loadingObservations = loading,
            loadingCount = run.loading.size,
            residentObservation = resident,
            workingObservations = working,
            workingCount = run.working.size,
            floorResident = floor.residentBytes,
            floorInitExtra = floor.initializationExtraBytes,
            floorWorkingExtra = floor.workingExtraBytes,
            metric = options.metric.nativeValue,
            safetyMarginPercent = options.safetyMarginPercent,
            outResult = out,
        )
        checkStatus(status, "calibrateMemory")
        return NativeDecoders.decodeCalibrationResult(out)
    }
}

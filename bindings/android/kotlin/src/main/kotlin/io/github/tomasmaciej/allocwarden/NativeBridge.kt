package io.github.tomasmaciej.allocwarden

internal object NativeBridge {
    init {
        System.loadLibrary("alloc_warden_android")
    }

    @JvmStatic
    external fun nativeAbiVersion(): Int

    @JvmStatic
    external fun nativeCreateManager(
        budgetBytes: Long,
        evictionPolicy: Int,
        outHandle: LongArray,
    ): Int

    @JvmStatic
    external fun nativeDestroyManager(managerHandle: Long)

    @JvmStatic
    external fun nativeCreateMemoryProbe(outHandle: LongArray): Int

    @JvmStatic
    external fun nativeDestroyMemoryProbe(probeHandle: Long)

    @JvmStatic
    external fun nativeSampleMemory(
        probeHandle: Long,
        detail: Int,
        outObservation: LongArray,
    ): Int

    @JvmStatic
    external fun nativeRefreshPressure(
        managerHandle: Long,
        probeHandle: Long,
        safetyReserve: Long,
        lowHeadroom: Long,
        maxSampleAgeMs: Int,
        trimOnCritical: Boolean,
        outResult: LongArray,
    ): Int

    @JvmStatic
    external fun nativeCreatePressureController(
        safetyReserve: Long,
        lowHeadroom: Long,
        hysteresis: Long,
        maxSampleAgeMs: Int,
        trimOnCritical: Boolean,
        outHandle: LongArray,
    ): Int

    @JvmStatic
    external fun nativeDestroyPressureController(controllerHandle: Long)

    @JvmStatic
    external fun nativePressureControllerLastPressure(
        controllerHandle: Long,
        outPressure: IntArray,
    ): Int

    @JvmStatic
    external fun nativePressureControllerRefresh(
        controllerHandle: Long,
        managerHandle: Long,
        probeHandle: Long,
        outResult: LongArray,
    ): Int

    @JvmStatic
    external fun nativeGetMemory(
        managerHandle: Long,
        outSnapshot: LongArray,
    ): Int

    @JvmStatic
    external fun nativeSetBudget(
        managerHandle: Long,
        budgetBytes: Long,
    ): Int

    @JvmStatic
    external fun nativeTrimIdle(
        managerHandle: Long,
        outCount: LongArray,
    ): Int

    @JvmStatic
    external fun nativeRegisterResource(
        managerHandle: Long,
        id: String,
        residentBytes: Long,
        initializationExtraBytes: Long,
        workingExtraBytes: Long,
        lifecycleAdapter: Any,
    ): Int

    @JvmStatic
    external fun nativeRegisterCancellableResource(
        managerHandle: Long,
        id: String,
        residentBytes: Long,
        initializationExtraBytes: Long,
        workingExtraBytes: Long,
        lifecycleAdapter: Any,
    ): Int

    @JvmStatic
    external fun nativeUnregisterResource(
        managerHandle: Long,
        id: String,
    ): Int

    @JvmStatic
    external fun nativeAcquireResource(
        managerHandle: Long,
        id: String,
        outLeaseHandle: LongArray,
    ): Int

    @JvmStatic
    external fun nativeLeaseGet(
        leaseHandle: Long,
        outResource: Array<Any?>,
    ): Int

    @JvmStatic
    external fun nativeDestroyLease(leaseHandle: Long)

    @JvmStatic
    external fun nativeAcquireSharedResource(
        managerHandle: Long,
        id: String,
        outLeaseHandle: LongArray,
    ): Int

    @JvmStatic
    external fun nativeSharedLeaseGet(
        leaseHandle: Long,
        outResource: Array<Any?>,
    ): Int

    @JvmStatic
    external fun nativeDestroySharedLease(leaseHandle: Long)

    @JvmStatic
    external fun nativeSetResourcePinned(
        managerHandle: Long,
        id: String,
        pinned: Boolean,
    ): Int

    @JvmStatic
    external fun nativeIsResourcePinned(
        managerHandle: Long,
        id: String,
        outPinned: BooleanArray,
    ): Int

    @JvmStatic
    external fun nativeSetResourceEvictionWeight(
        managerHandle: Long,
        id: String,
        weight: Int,
    ): Int

    @JvmStatic
    external fun nativeGetResourceEvictionWeight(
        managerHandle: Long,
        id: String,
        outWeight: IntArray,
    ): Int

    @JvmStatic
    external fun nativeUnloadResource(
        managerHandle: Long,
        id: String,
    ): Int

    @JvmStatic
    external fun nativeGetResourceState(
        managerHandle: Long,
        id: String,
        outState: IntArray,
    ): Int

    @JvmStatic
    external fun nativeGetResourceEstimate(
        managerHandle: Long,
        id: String,
        outEstimate: LongArray,
    ): Int

    @JvmStatic
    external fun nativeRaiseResourceEstimate(
        managerHandle: Long,
        id: String,
        residentBytes: Long,
        initializationExtraBytes: Long,
        workingExtraBytes: Long,
    ): Int

    @JvmStatic
    external fun nativeSetResourceEstimate(
        managerHandle: Long,
        id: String,
        residentBytes: Long,
        initializationExtraBytes: Long,
        workingExtraBytes: Long,
    ): Int

    @JvmStatic
    external fun nativeGetManagerStats(
        managerHandle: Long,
        outStats: LongArray,
    ): Int

    @JvmStatic
    external fun nativeGetAdmission(
        managerHandle: Long,
        outSnapshot: LongArray,
    ): Int

    @JvmStatic
    external fun nativeUpdateAdmission(
        managerHandle: Long,
        expectedRevision: Long,
        headroomBytes: Long,
        hasHeadroom: Boolean,
        outSnapshot: LongArray,
    ): Int

    @JvmStatic
    external fun nativeCreateScheduler(
        managerHandle: Long,
        maxConcurrentTasks: Int,
        maxPendingTasks: Int,
        outSchedulerHandle: LongArray,
    ): Int

    @JvmStatic
    external fun nativeCreateSchedulerEx(
        managerHandle: Long,
        maxConcurrentTasks: Int,
        maxPendingTasks: Int,
        agingIntervalMs: Long,
        outSchedulerHandle: LongArray,
    ): Int

    @JvmStatic
    external fun nativeDestroyScheduler(schedulerHandle: Long)

    @JvmStatic
    external fun nativeSchedulerRequestStop(schedulerHandle: Long): Int

    @JvmStatic
    external fun nativeGetSchedulerStats(
        schedulerHandle: Long,
        outStats: LongArray,
    ): Int

    @JvmStatic
    external fun nativeSchedulerSubmit(
        schedulerHandle: Long,
        id: String,
        priority: Int,
        taskCallback: Any,
        outTaskHandle: LongArray,
    ): Int

    @JvmStatic
    external fun nativeSchedulerSubmitMulti(
        schedulerHandle: Long,
        ids: Array<String>,
        priority: Int,
        taskCallback: Any,
        outTaskHandle: LongArray,
    ): Int

    @JvmStatic
    external fun nativeDestroyTask(taskHandle: Long)

    @JvmStatic
    external fun nativeTaskCancel(
        taskHandle: Long,
        outAccepted: BooleanArray,
    ): Int

    @JvmStatic
    external fun nativeTaskWait(
        taskHandle: Long,
        timeoutMs: Long,
        outResult: IntArray,
    ): Int

    @JvmStatic
    external fun nativeStopRequested(
        stopTokenHandle: Long,
        outRequested: BooleanArray,
    ): Int

    @JvmStatic
    external fun nativeRegisterStopCallback(
        stopTokenHandle: Long,
        stopCallback: Any,
        outCallbackHandle: LongArray,
    ): Int

    @JvmStatic
    external fun nativeDestroyStopCallback(callbackHandle: Long)

    @JvmStatic
    external fun nativeCalibrateMemory(
        baselineObservation: LongArray,
        loadingObservations: LongArray,
        loadingCount: Int,
        residentObservation: LongArray,
        workingObservations: LongArray,
        workingCount: Int,
        floorResident: Long,
        floorInitExtra: Long,
        floorWorkingExtra: Long,
        metric: Int,
        safetyMarginPercent: Int,
        outResult: LongArray,
    ): Int
}

package io.github.tomasmaciej.allocwarden;

public final class NativeBridge {
    static {
        System.loadLibrary("alloc_warden_android");
    }

    private NativeBridge() {}

    public static native int nativeAbiVersion();

    public static native int nativeCreateManager(long budgetBytes, int evictionPolicy,
                                                  long[] outHandle);

    public static native void nativeDestroyManager(long managerHandle);

    public static native int nativeCreateMemoryProbe(long[] outHandle);

    public static native void nativeDestroyMemoryProbe(long probeHandle);

    public static native int nativeSampleMemory(long probeHandle, int detail,
                                                 long[] outObservation);

    public static native int nativeRefreshPressure(long managerHandle, long probeHandle,
                                                    long safetyReserve, long lowHeadroom,
                                                    int maxSampleAgeMs, boolean trimOnCritical,
                                                    long[] outResult);

    public static native int nativeCreatePressureController(long safetyReserve, long lowHeadroom,
                                                             long hysteresis, int maxSampleAgeMs,
                                                             boolean trimOnCritical,
                                                             long[] outHandle);

    public static native void nativeDestroyPressureController(long controllerHandle);

    public static native int nativePressureControllerLastPressure(long controllerHandle,
                                                                   int[] outPressure);

    public static native int nativePressureControllerRefresh(long controllerHandle,
                                                              long managerHandle,
                                                              long probeHandle,
                                                              long[] outResult);

    public static native int nativeGetMemory(long managerHandle, long[] outSnapshot);

    public static native int nativeSetBudget(long managerHandle, long budgetBytes);

    public static native int nativeTrimIdle(long managerHandle, long[] outCount);

    public static native int nativeRegisterResource(long managerHandle, String id,
                                                     long residentBytes,
                                                     long initializationExtraBytes,
                                                     long workingExtraBytes,
                                                     Object lifecycleAdapter);

    public static native int nativeRegisterCancellableResource(long managerHandle, String id,
                                                                long residentBytes,
                                                                long initializationExtraBytes,
                                                                long workingExtraBytes,
                                                                Object lifecycleAdapter);

    public static native int nativeUnregisterResource(long managerHandle, String id);

    public static native int nativeAcquireResource(long managerHandle, String id,
                                                    long[] outLeaseHandle);

    public static native int nativeLeaseGet(long leaseHandle, Object[] outResource);

    public static native void nativeDestroyLease(long leaseHandle);

    public static native int nativeAcquireSharedResource(long managerHandle, String id,
                                                          long[] outLeaseHandle);

    public static native int nativeSharedLeaseGet(long leaseHandle, Object[] outResource);

    public static native void nativeDestroySharedLease(long leaseHandle);

    public static native int nativeSetResourcePinned(long managerHandle, String id,
                                                      boolean pinned);

    public static native int nativeIsResourcePinned(long managerHandle, String id,
                                                     boolean[] outPinned);

    public static native int nativeSetResourceEvictionWeight(long managerHandle, String id,
                                                              int weight);

    public static native int nativeGetResourceEvictionWeight(long managerHandle, String id,
                                                              int[] outWeight);

    public static native int nativeUnloadResource(long managerHandle, String id);

    public static native int nativeGetResourceState(long managerHandle, String id,
                                                     int[] outState);

    public static native int nativeGetResourceEstimate(long managerHandle, String id,
                                                        long[] outEstimate);

    public static native int nativeRaiseResourceEstimate(long managerHandle, String id,
                                                          long residentBytes,
                                                          long initializationExtraBytes,
                                                          long workingExtraBytes);

    public static native int nativeSetResourceEstimate(long managerHandle, String id,
                                                        long residentBytes,
                                                        long initializationExtraBytes,
                                                        long workingExtraBytes);

    public static native int nativeGetManagerStats(long managerHandle, long[] outStats);

    public static native int nativeGetAdmission(long managerHandle, long[] outSnapshot);

    public static native int nativeUpdateAdmission(long managerHandle, long expectedRevision,
                                                    long headroomBytes, boolean hasHeadroom,
                                                    long[] outSnapshot);

    public static native int nativeCreateScheduler(long managerHandle, int maxConcurrentTasks,
                                                    int maxPendingTasks,
                                                    long[] outSchedulerHandle);

    public static native int nativeCreateSchedulerEx(long managerHandle, int maxConcurrentTasks,
                                                      int maxPendingTasks, long agingIntervalMs,
                                                      long[] outSchedulerHandle);

    public static native void nativeDestroyScheduler(long schedulerHandle);

    public static native int nativeSchedulerRequestStop(long schedulerHandle);

    public static native int nativeGetSchedulerStats(long schedulerHandle, long[] outStats);

    public static native int nativeSchedulerSubmit(long schedulerHandle, String id, int priority,
                                                    Object taskCallback, long[] outTaskHandle);

    public static native int nativeSchedulerSubmitMulti(long schedulerHandle, String[] ids,
                                                         int priority, Object taskCallback,
                                                         long[] outTaskHandle);

    public static native void nativeDestroyTask(long taskHandle);

    public static native int nativeTaskCancel(long taskHandle, boolean[] outAccepted);

    public static native int nativeTaskWait(long taskHandle, long timeoutMs, int[] outResult);

    public static native int nativeStopRequested(long stopTokenHandle, boolean[] outRequested);

    public static native int nativeRegisterStopCallback(long stopTokenHandle, Object stopCallback,
                                                         long[] outCallbackHandle);

    public static native void nativeDestroyStopCallback(long callbackHandle);

    public static native int nativeCalibrateMemory(long[] baselineObservation,
                                                    long[] loadingObservations, int loadingCount,
                                                    long[] residentObservation,
                                                    long[] workingObservations, int workingCount,
                                                    long floorResident, long floorInitExtra,
                                                    long floorWorkingExtra, int metric,
                                                    int safetyMarginPercent, long[] outResult);
}

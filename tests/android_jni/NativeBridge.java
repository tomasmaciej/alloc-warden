package dev.allocwarden;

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

    public static native int nativeGetMemory(long managerHandle, long[] outSnapshot);

    public static native int nativeSetBudget(long managerHandle, long budgetBytes);

    public static native int nativeTrimIdle(long managerHandle, long[] outCount);
}

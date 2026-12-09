package dev.allocwarden;

public final class NativeBridgeSmokeTest {
    private static final int AW_OK = 0;
    private static final int AW_INVALID_ARGUMENT = 1;
    private static final int AW_EVICTION_LRU = 1;
    private static final int AW_MEMORY_DETAILED = 1;
    private static final int OBSERVATION_FIELDS = 15;
    private static final int PRESSURE_RESULT_FIELDS = 22;

    private NativeBridgeSmokeTest() {}

    private static void require(boolean condition, String message) {
        if (!condition) {
            throw new AssertionError(message);
        }
    }

    private static void requireStatus(int status, String operation) {
        require(status == AW_OK, operation + " failed with status " + status);
    }

    public static void main(String[] args) {
        require(NativeBridge.nativeAbiVersion() == 1, "unexpected ABI version");

        long[] managerHandle = new long[1];
        requireStatus(NativeBridge.nativeCreateManager(256L * 1024 * 1024,
                                                        AW_EVICTION_LRU, managerHandle),
                      "create manager");
        require(managerHandle[0] != 0, "manager handle is null");

        long[] invalidHandle = new long[] {42};
        require(NativeBridge.nativeCreateManager(-1, AW_EVICTION_LRU, invalidHandle)
                        == AW_INVALID_ARGUMENT,
                "negative manager budget must be rejected");
        require(invalidHandle[0] == 0, "failed creation must clear its output handle");

        long[] probeHandle = new long[1];
        requireStatus(NativeBridge.nativeCreateMemoryProbe(probeHandle), "create memory probe");
        require(probeHandle[0] != 0, "probe handle is null");

        long[] observation = new long[OBSERVATION_FIELDS];
        requireStatus(NativeBridge.nativeSampleMemory(probeHandle[0], AW_MEMORY_DETAILED,
                                                       observation),
                      "sample memory");
        require(observation[0] > 0, "sample timestamp must be populated");
        require(observation[2] == 1, "RSS should be available on procfs host");
        require(observation[1] > 0, "RSS must be greater than zero");

        long[] shortObservation = new long[1];
        require(NativeBridge.nativeSampleMemory(probeHandle[0], AW_MEMORY_DETAILED,
                                                 shortObservation)
                        == AW_INVALID_ARGUMENT,
                "undersized observation output must be rejected");
        java.util.Arrays.fill(observation, 123);
        require(NativeBridge.nativeSampleMemory(probeHandle[0], 99, observation)
                        == AW_INVALID_ARGUMENT,
                "invalid memory detail must be rejected");
        require(observation[0] == 0, "failed sample must clear its output");

        long[] snapshot = new long[3];
        requireStatus(NativeBridge.nativeGetMemory(managerHandle[0], snapshot), "get memory");
        require(snapshot[0] == 256L * 1024 * 1024, "unexpected manager budget");
        require(snapshot[1] == 0, "new manager must not reserve memory");
        require(snapshot[2] == snapshot[0], "available budget is inconsistent");

        requireStatus(NativeBridge.nativeSetBudget(managerHandle[0], 192L * 1024 * 1024),
                      "set budget");
        requireStatus(NativeBridge.nativeGetMemory(managerHandle[0], snapshot),
                      "get updated memory");
        require(snapshot[0] == 192L * 1024 * 1024, "budget update was not applied");

        long[] pressure = new long[PRESSURE_RESULT_FIELDS];
        requireStatus(NativeBridge.nativeRefreshPressure(
                          managerHandle[0], probeHandle[0], 1024L * 1024, 1024L * 1024,
                          5000, false, pressure),
                      "refresh memory pressure");
        require(pressure[0] >= 0 && pressure[0] <= 3, "invalid pressure classification");
        require(pressure[2] == 1, "pressure result should report whether admission was applied");

        long[] evicted = new long[1];
        requireStatus(NativeBridge.nativeTrimIdle(managerHandle[0], evicted), "trim idle");
        require(evicted[0] == 0, "empty manager must not evict resources");

        NativeBridge.nativeDestroyMemoryProbe(probeHandle[0]);
        NativeBridge.nativeDestroyManager(managerHandle[0]);
        System.out.println("Android JNI smoke test passed");
    }
}

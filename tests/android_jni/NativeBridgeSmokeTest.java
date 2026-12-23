package io.github.tomasmaciej.allocwarden;

import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;

public final class NativeBridgeSmokeTest {
    private static final int AW_OK = 0;
    private static final int AW_INVALID_ARGUMENT = 1;
    private static final int AW_UNKNOWN_RESOURCE = 2;
    private static final int AW_BUSY = 3;
    private static final int AW_ALREADY_REGISTERED = 7;
    private static final int AW_CANCELLED = 13;
    private static final int AW_PRESSURE_UNKNOWN = 0;
    private static final int AW_EVICTION_LRU = 1;
    private static final int AW_RESOURCE_UNLOADED = 0;
    private static final int AW_RESOURCE_READY = 1;
    private static final int AW_RESOURCE_IN_USE = 2;
    private static final int AW_MEMORY_DETAILED = 1;
    private static final int AW_RESIDENT_SMAPS_ROLLUP = 2;
    private static final int AW_PRIORITY_NORMAL = 1;
    private static final int AW_PRIORITY_HIGH = 2;
    private static final int AW_TASK_COMPLETED = 0;
    private static final int AW_TASK_CANCELLED = 1;
    private static final int AW_CALIBRATION_PSS = 0;
    private static final int AW_CALIBRATION_OK = 0;
    private static final int OBSERVATION_FIELDS = 15;
    private static final int PRESSURE_RESULT_FIELDS = 22;
    private static final int CALIBRATION_RESULT_FIELDS = 9;
    private static final int MANAGER_STATS_FIELDS = 11;
    private static final int SCHEDULER_STATS_FIELDS = 13;

    private NativeBridgeSmokeTest() {}

    private static void require(boolean condition, String message) {
        if (!condition) {
            throw new AssertionError(message);
        }
    }

    private static void requireStatus(int status, String operation) {
        require(status == AW_OK, operation + " failed with status " + status);
    }

    private static long[] makePssObservation(long timestampNs, long pssBytes) {
        long[] obs = new long[OBSERVATION_FIELDS];
        obs[0] = timestampNs;
        obs[3] = pssBytes;
        obs[4] = 1L;
        obs[13] = AW_RESIDENT_SMAPS_ROLLUP;
        obs[14] = AW_MEMORY_DETAILED;
        return obs;
    }

    private static final class TestLifecycleAdapter {
        final AtomicInteger loads = new AtomicInteger();
        final AtomicInteger destroys = new AtomicInteger();
        final String payload;

        TestLifecycleAdapter(String payload) {
            this.payload = payload;
        }

        public Object load() {
            loads.incrementAndGet();
            return payload;
        }

        public void destroy(Object resource) {
            require(payload.equals(resource), "unexpected resource passed to destroy");
            destroys.incrementAndGet();
        }
    }

    private static final class TestTaskCallback {
        final String expectedPayload;
        final AtomicBoolean ran = new AtomicBoolean(false);
        final CountDownLatch completed = new CountDownLatch(1);
        final AtomicInteger completedStatus = new AtomicInteger(-1);

        TestTaskCallback(String expectedPayload) {
            this.expectedPayload = expectedPayload;
        }

        public int execute(Object resource, long stopTokenHandle) {
            require(expectedPayload.equals(resource), "unexpected resource in task callback");
            boolean[] stopRequested = new boolean[1];
            requireStatus(NativeBridge.nativeStopRequested(stopTokenHandle, stopRequested),
                          "stop requested");
            require(!stopRequested[0], "stop should not be requested for normal task");
            ran.set(true);
            return AW_OK;
        }

        public void onComplete(int status, int acquireStatus, int callbackStatus) {
            completedStatus.set(status);
            completed.countDown();
        }
    }

    private static final class TestMultiTaskCallback {
        final String expectedFirst;
        final String expectedSecond;
        final AtomicBoolean ran = new AtomicBoolean(false);
        final CountDownLatch completed = new CountDownLatch(1);
        final AtomicInteger completedStatus = new AtomicInteger(-1);

        TestMultiTaskCallback(String expectedFirst, String expectedSecond) {
            this.expectedFirst = expectedFirst;
            this.expectedSecond = expectedSecond;
        }

        public int execute(Object[] resources, long stopTokenHandle) {
            require(resources != null && resources.length == 2,
                    "expected 2 resources in multi-task callback");
            require(expectedFirst.equals(resources[0]) && expectedSecond.equals(resources[1]),
                    "multi-task resources not in caller order");
            boolean[] stopRequested = new boolean[1];
            requireStatus(NativeBridge.nativeStopRequested(stopTokenHandle, stopRequested),
                          "multi-task stop requested");
            require(!stopRequested[0], "stop should not be requested");
            ran.set(true);
            return AW_OK;
        }

        public void onComplete(int status, int acquireStatus, int callbackStatus) {
            completedStatus.set(status);
            completed.countDown();
        }
    }

    private static final class TestCancellableLifecycleAdapter {
        final CountDownLatch entered = new CountDownLatch(1);
        final CountDownLatch stopFired = new CountDownLatch(1);
        final AtomicBoolean sawStop = new AtomicBoolean(false);
        final AtomicInteger loads = new AtomicInteger();

        public Object load(long stopTokenHandle) {
            loads.incrementAndGet();
            long[] cbHandle = new long[1];
            requireStatus(NativeBridge.nativeRegisterStopCallback(
                              stopTokenHandle, new TestStopCallback(stopFired), cbHandle),
                          "register load stop callback");
            try {
                entered.countDown();
                require(stopFired.await(5, TimeUnit.SECONDS), "load stop callback did not fire");
                boolean[] stopRequested = new boolean[1];
                requireStatus(NativeBridge.nativeStopRequested(stopTokenHandle, stopRequested),
                              "check load stop requested");
                sawStop.set(stopRequested[0]);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            } finally {
                NativeBridge.nativeDestroyStopCallback(cbHandle[0]);
            }
            return null;
        }

        public void destroy(Object resource) {}
    }

    private static final class TestStopCallback {
        final CountDownLatch stopFired;

        TestStopCallback(CountDownLatch stopFired) {
            this.stopFired = stopFired;
        }

        public void onStop() {
            stopFired.countDown();
        }
    }

    private static final class CancellableTaskCallback {
        final CountDownLatch started = new CountDownLatch(1);
        final CountDownLatch stopFired = new CountDownLatch(1);
        final AtomicBoolean observedStop = new AtomicBoolean(false);

        public int execute(Object resource, long stopTokenHandle) {
            long[] cbHandle = new long[1];
            requireStatus(NativeBridge.nativeRegisterStopCallback(
                              stopTokenHandle, new TestStopCallback(stopFired), cbHandle),
                          "register stop callback");
            try {
                started.countDown();
                require(stopFired.await(5, TimeUnit.SECONDS), "stop callback did not fire");
                boolean[] stopRequested = new boolean[1];
                requireStatus(NativeBridge.nativeStopRequested(stopTokenHandle, stopRequested),
                              "check stop requested");
                observedStop.set(stopRequested[0]);
            } catch (InterruptedException ignored) {
                Thread.currentThread().interrupt();
            } finally {
                NativeBridge.nativeDestroyStopCallback(cbHandle[0]);
            }
            return AW_OK;
        }
    }

    public static void main(String[] args) throws Exception {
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

        // Calibration over JNI
        long[] calResult = new long[CALIBRATION_RESULT_FIELDS];
        requireStatus(NativeBridge.nativeCalibrateMemory(
                          makePssObservation(10L, 100L),
                          makePssObservation(20L, 250L), 1,
                          makePssObservation(30L, 200L),
                          makePssObservation(40L, 230L), 1,
                          0L, 0L, 0L, AW_CALIBRATION_PSS, 20, calResult),
                      "calibrate memory");
        require(calResult[0] == AW_CALIBRATION_OK, "calibration must succeed");
        require(calResult[1] == 1 && calResult[2] == 1, "observed and recommended must exist");
        require(calResult[3] == 100L && calResult[4] == 50L && calResult[5] == 30L,
                "unexpected observed calibration");
        require(calResult[6] == 120L && calResult[7] == 60L && calResult[8] == 36L,
                "unexpected recommended calibration");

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

        // Reset admission gate so subsequent resource tests do not depend on host free RAM.
        long[] admission = new long[3];
        requireStatus(NativeBridge.nativeGetAdmission(managerHandle[0], admission),
                      "get admission");
        requireStatus(NativeBridge.nativeUpdateAdmission(
                          managerHandle[0], admission[2], 0, false, admission),
                      "disable admission gate");
        require(admission[1] == 0, "admission gate should be disabled");

        // Resource lifecycle over JNI
        TestLifecycleAdapter adapter = new TestLifecycleAdapter("model-payload");
        requireStatus(NativeBridge.nativeRegisterResource(
                          managerHandle[0], "model-a", 1024L * 1024, 256L * 1024, 128L * 1024,
                          adapter),
                      "register resource");
        require(NativeBridge.nativeRegisterResource(
                        managerHandle[0], "model-a", 1024L * 1024, 0, 0, adapter)
                        == AW_ALREADY_REGISTERED,
                "duplicate registration must fail");

        int[] state = new int[1];
        requireStatus(NativeBridge.nativeGetResourceState(managerHandle[0], "model-a", state),
                      "get resource state");
        require(state[0] == AW_RESOURCE_UNLOADED, "newly registered resource must be unloaded");

        long[] estimate = new long[3];
        requireStatus(NativeBridge.nativeGetResourceEstimate(managerHandle[0], "model-a", estimate),
                      "get resource estimate");
        require(estimate[0] == 1024L * 1024 && estimate[1] == 256L * 1024
                        && estimate[2] == 128L * 1024,
                "unexpected resource estimate");

        requireStatus(NativeBridge.nativeRaiseResourceEstimate(
                          managerHandle[0], "model-a", 2L * 1024 * 1024, 256L * 1024, 128L * 1024),
                      "raise resource estimate");
        requireStatus(NativeBridge.nativeGetResourceEstimate(managerHandle[0], "model-a", estimate),
                      "get raised estimate");
        require(estimate[0] == 2L * 1024 * 1024, "raised estimate was not applied");

        requireStatus(NativeBridge.nativeSetResourceEstimate(
                          managerHandle[0], "model-a", 1536L * 1024, 128L * 1024, 64L * 1024),
                      "set resource estimate");
        requireStatus(NativeBridge.nativeGetResourceEstimate(managerHandle[0], "model-a", estimate),
                      "get set estimate");
        require(estimate[0] == 1536L * 1024 && estimate[1] == 128L * 1024
                        && estimate[2] == 64L * 1024,
                "set estimate was not applied");

        long[] leaseHandle = new long[1];
        requireStatus(NativeBridge.nativeAcquireResource(managerHandle[0], "model-a", leaseHandle),
                      "acquire resource");
        require(leaseHandle[0] != 0, "lease handle is null");
        require(adapter.loads.get() == 1, "resource should have been loaded once");

        Object[] resourceOut = new Object[1];
        requireStatus(NativeBridge.nativeLeaseGet(leaseHandle[0], resourceOut), "lease get");
        require("model-payload".equals(resourceOut[0]), "unexpected leased resource object");

        requireStatus(NativeBridge.nativeGetResourceState(managerHandle[0], "model-a", state),
                      "get in-use state");
        require(state[0] == AW_RESOURCE_IN_USE, "acquired resource must be in use");

        NativeBridge.nativeDestroyLease(leaseHandle[0]);
        requireStatus(NativeBridge.nativeGetResourceState(managerHandle[0], "model-a", state),
                      "get ready state");
        require(state[0] == AW_RESOURCE_READY, "released resource must remain ready");

        // Scheduler, onComplete & stop callback over JNI
        long[] schedulerHandle = new long[1];
        requireStatus(NativeBridge.nativeCreateScheduler(managerHandle[0], 2, 16, schedulerHandle),
                      "create scheduler");
        require(schedulerHandle[0] != 0, "scheduler handle is null");

        TestTaskCallback taskCallback = new TestTaskCallback("model-payload");
        long[] taskHandle = new long[1];
        requireStatus(NativeBridge.nativeSchedulerSubmit(
                          schedulerHandle[0], "model-a", AW_PRIORITY_HIGH, taskCallback,
                          taskHandle),
                      "submit task");
        require(taskCallback.completed.await(5, TimeUnit.SECONDS), "onComplete did not fire");
        require(taskCallback.completedStatus.get() == AW_TASK_COMPLETED,
                "onComplete reported unexpected status");
        int[] taskResult = new int[3];
        requireStatus(NativeBridge.nativeTaskWait(taskHandle[0], -1L, taskResult), "wait task");
        require(taskResult[0] == AW_TASK_COMPLETED, "task must complete");
        require(taskCallback.ran.get(), "task callback did not execute");
        NativeBridge.nativeDestroyTask(taskHandle[0]);

        CancellableTaskCallback cancellable = new CancellableTaskCallback();
        long[] cancelTaskHandle = new long[1];
        requireStatus(NativeBridge.nativeSchedulerSubmit(
                          schedulerHandle[0], "model-a", AW_PRIORITY_NORMAL, cancellable,
                          cancelTaskHandle),
                      "submit cancellable task");
        require(cancellable.started.await(5, TimeUnit.SECONDS), "cancellable task did not start");
        boolean[] cancelAccepted = new boolean[1];
        requireStatus(NativeBridge.nativeTaskCancel(cancelTaskHandle[0], cancelAccepted),
                      "cancel running task");
        require(cancelAccepted[0], "cancel request should be accepted");
        requireStatus(NativeBridge.nativeTaskWait(cancelTaskHandle[0], -1L, taskResult),
                      "wait cancelled task");
        require(taskResult[0] == AW_TASK_CANCELLED, "task must report cancelled");
        require(cancellable.observedStop.get(), "running task must observe stop callback");
        NativeBridge.nativeDestroyTask(cancelTaskHandle[0]);

        require(NativeBridge.nativeUnregisterResource(managerHandle[0], "model-a") == AW_BUSY,
                "loaded resource must reject unregister");
        requireStatus(NativeBridge.nativeUnloadResource(managerHandle[0], "model-a"),
                      "unload resource");
        require(adapter.destroys.get() == 1, "unloaded resource must be destroyed once");
        requireStatus(NativeBridge.nativeUnregisterResource(managerHandle[0], "model-a"),
                      "unregister unloaded resource");
        require(NativeBridge.nativeUnregisterResource(managerHandle[0], "model-a")
                        == AW_UNKNOWN_RESOURCE,
                "second unregister must return UNKNOWN_RESOURCE");

        // Manager & scheduler stats over JNI
        long[] managerStats = new long[MANAGER_STATS_FIELDS];
        requireStatus(NativeBridge.nativeGetManagerStats(managerHandle[0], managerStats),
                      "get manager stats");
        require(managerStats[1] == 1 && managerStats[2] == 1,
                "manager stats should report 1 miss / 1 load");
        require(managerStats[0] >= 2, "manager stats should report warm acquire hits");
        require(managerStats[5] == 1, "manager stats should report 1 manual eviction");

        long[] schedulerStats = new long[SCHEDULER_STATS_FIELDS];
        requireStatus(NativeBridge.nativeGetSchedulerStats(schedulerHandle[0], schedulerStats),
                      "get scheduler stats");
        require(schedulerStats[0] == 2 && schedulerStats[1] == 2 && schedulerStats[2] == 1
                        && schedulerStats[3] == 1,
                "unexpected scheduler stats counters");

        // Stateful pressure controller over JNI
        long[] controllerHandle = new long[1];
        requireStatus(NativeBridge.nativeCreatePressureController(
                          1024L * 1024, 1024L * 1024, 512L * 1024, 5000, false, controllerHandle),
                      "create pressure controller");
        require(controllerHandle[0] != 0, "pressure controller handle is null");
        int[] lastPressure = new int[] {99};
        requireStatus(NativeBridge.nativePressureControllerLastPressure(
                          controllerHandle[0], lastPressure),
                      "get initial last pressure");
        require(lastPressure[0] == AW_PRESSURE_UNKNOWN, "initial last pressure must be UNKNOWN");
        requireStatus(NativeBridge.nativePressureControllerRefresh(
                          controllerHandle[0], managerHandle[0], probeHandle[0], pressure),
                      "refresh stateful pressure controller");
        require(pressure[0] >= 0 && pressure[0] <= 3, "invalid controller pressure classification");
        requireStatus(NativeBridge.nativePressureControllerLastPressure(
                          controllerHandle[0], lastPressure),
                      "get refreshed last pressure");
        require(lastPressure[0] == pressure[0], "last pressure must reflect applied refresh");
        require(NativeBridge.nativePressureControllerLastPressure(controllerHandle[0], new int[0])
                        == AW_INVALID_ARGUMENT,
                "undersized outPressure must be rejected");
        NativeBridge.nativeDestroyPressureController(controllerHandle[0]);
        NativeBridge.nativeDestroyPressureController(0L);

        // Negative JNI boundary tests for v0.2.0 methods
        require(NativeBridge.nativeGetManagerStats(managerHandle[0], new long[MANAGER_STATS_FIELDS - 1])
                        == AW_INVALID_ARGUMENT,
                "undersized manager stats array must be rejected");
        require(NativeBridge.nativeGetSchedulerStats(
                        schedulerHandle[0], new long[SCHEDULER_STATS_FIELDS - 1])
                        == AW_INVALID_ARGUMENT,
                "undersized scheduler stats array must be rejected");
        require(NativeBridge.nativeCreatePressureController(
                        0L, 0L, -1L, 5000, false, new long[1])
                        == AW_INVALID_ARGUMENT,
                "negative hysteresis must be rejected");
        require(NativeBridge.nativeCreatePressureController(
                        0L, 0L, 0L, 0, false, new long[1])
                        == AW_INVALID_ARGUMENT,
                "non-positive maxSampleAgeMs must be rejected");
        require(NativeBridge.nativeCreatePressureController(
                        0L, 0L, 0L, 5000, false, new long[0])
                        == AW_INVALID_ARGUMENT,
                "undersized controller outHandle must be rejected");
        require(NativeBridge.nativePressureControllerLastPressure(0L, lastPressure)
                        == AW_INVALID_ARGUMENT,
                "null controller handle must be rejected in lastPressure");
        require(NativeBridge.nativePressureControllerRefresh(
                        0L, managerHandle[0], probeHandle[0], pressure)
                        == AW_INVALID_ARGUMENT,
                "null controller handle must be rejected in refresh");

        long[] evicted = new long[1];
        requireStatus(NativeBridge.nativeTrimIdle(managerHandle[0], evicted), "trim idle");
        require(evicted[0] == 0, "no idle resources should remain after unload");

        // Cancellable resource factory over JNI
        TestCancellableLifecycleAdapter cancellableAdapter = new TestCancellableLifecycleAdapter();
        requireStatus(NativeBridge.nativeRegisterCancellableResource(
                          managerHandle[0], "slow-cancellable", 1024L * 1024, 256L * 1024,
                          128L * 1024, cancellableAdapter),
                      "register cancellable resource");
        require(NativeBridge.nativeRegisterCancellableResource(
                        managerHandle[0], "slow-cancellable", 1024L * 1024, 0, 0,
                        cancellableAdapter)
                        == AW_ALREADY_REGISTERED,
                "duplicate cancellable registration must fail");
        long[] slowTaskHandle = new long[1];
        requireStatus(NativeBridge.nativeSchedulerSubmit(
                          schedulerHandle[0], "slow-cancellable", AW_PRIORITY_NORMAL, taskCallback,
                          slowTaskHandle),
                      "submit cancellable load task");
        require(cancellableAdapter.entered.await(5, TimeUnit.SECONDS),
                "cancellable factory did not start");
        boolean[] slowCancelAccepted = new boolean[1];
        requireStatus(NativeBridge.nativeTaskCancel(slowTaskHandle[0], slowCancelAccepted),
                      "cancel task during load");
        require(slowCancelAccepted[0], "mid-load cancel must be accepted");
        requireStatus(NativeBridge.nativeTaskWait(slowTaskHandle[0], -1L, taskResult),
                      "wait mid-load cancelled task");
        require(taskResult[0] == AW_TASK_CANCELLED, "mid-load cancelled task must report cancelled");
        require(cancellableAdapter.sawStop.get() && cancellableAdapter.loads.get() == 1,
                "cancellable factory must observe stop once");
        requireStatus(NativeBridge.nativeGetResourceState(
                          managerHandle[0], "slow-cancellable", state),
                      "get state after cancelled load");
        require(state[0] == AW_RESOURCE_UNLOADED,
                "aborted cancellable load must leave resource unloaded");
        require(AW_CANCELLED == 13, "AW_CANCELLED constant mismatch");
        NativeBridge.nativeDestroyTask(slowTaskHandle[0]);
        requireStatus(NativeBridge.nativeUnregisterResource(managerHandle[0], "slow-cancellable"),
                      "unregister cancellable resource");

        // Multi-resource task submission over JNI
        TestLifecycleAdapter encAdapter = new TestLifecycleAdapter("encoder-payload");
        TestLifecycleAdapter decAdapter = new TestLifecycleAdapter("decoder-payload");
        requireStatus(NativeBridge.nativeRegisterResource(
                          managerHandle[0], "encoder", 512L * 1024, 0, 0, encAdapter),
                      "register encoder");
        requireStatus(NativeBridge.nativeRegisterResource(
                          managerHandle[0], "decoder", 512L * 1024, 0, 0, decAdapter),
                      "register decoder");

        TestMultiTaskCallback multiCb =
            new TestMultiTaskCallback("encoder-payload", "decoder-payload");
        long[] multiTaskHandle = new long[1];
        require(NativeBridge.nativeSchedulerSubmitMulti(
                        schedulerHandle[0], new String[0], AW_PRIORITY_NORMAL, multiCb,
                        multiTaskHandle)
                        == AW_INVALID_ARGUMENT,
                "empty multi-resource array must be rejected");
        require(NativeBridge.nativeSchedulerSubmitMulti(
                        schedulerHandle[0], new String[] {"encoder", "encoder"}, AW_PRIORITY_NORMAL,
                        multiCb, multiTaskHandle)
                        == AW_INVALID_ARGUMENT,
                "duplicate multi-resource IDs must be rejected");
        requireStatus(NativeBridge.nativeSchedulerSubmitMulti(
                          schedulerHandle[0], new String[] {"encoder", "decoder"}, AW_PRIORITY_HIGH,
                          multiCb, multiTaskHandle),
                      "submit multi-resource task");
        require(multiCb.completed.await(5, TimeUnit.SECONDS), "multi onComplete did not fire");
        require(multiCb.completedStatus.get() == AW_TASK_COMPLETED && multiCb.ran.get(),
                "multi-resource task must complete");
        requireStatus(NativeBridge.nativeTaskWait(multiTaskHandle[0], -1L, taskResult),
                      "wait multi-resource task");
        require(taskResult[0] == AW_TASK_COMPLETED, "multi-resource task wait status");
        NativeBridge.nativeDestroyTask(multiTaskHandle[0]);
        requireStatus(NativeBridge.nativeUnloadResource(managerHandle[0], "encoder"),
                      "unload encoder");
        requireStatus(NativeBridge.nativeUnloadResource(managerHandle[0], "decoder"),
                      "unload decoder");
        requireStatus(NativeBridge.nativeUnregisterResource(managerHandle[0], "encoder"),
                      "unregister encoder");
        requireStatus(NativeBridge.nativeUnregisterResource(managerHandle[0], "decoder"),
                      "unregister decoder");

        // SharedLease, pinning & eviction weight over JNI
        TestLifecycleAdapter sharedAdapter = new TestLifecycleAdapter("shared-weights");
        requireStatus(NativeBridge.nativeRegisterResource(
                          managerHandle[0], "shared-m", 512L * 1024, 0, 64L * 1024, sharedAdapter),
                      "register shared resource");
        boolean[] pinnedOut = new boolean[1];
        requireStatus(NativeBridge.nativeIsResourcePinned(managerHandle[0], "shared-m", pinnedOut),
                      "is pinned default");
        require(!pinnedOut[0], "resource must be unpinned by default");
        requireStatus(NativeBridge.nativeSetResourcePinned(managerHandle[0], "shared-m", true),
                      "pin resource");
        requireStatus(NativeBridge.nativeIsResourcePinned(managerHandle[0], "shared-m", pinnedOut),
                      "is pinned after set");
        require(pinnedOut[0], "resource must report pinned");

        int[] weightOut = new int[1];
        requireStatus(NativeBridge.nativeGetResourceEvictionWeight(
                          managerHandle[0], "shared-m", weightOut),
                      "default eviction weight");
        require(weightOut[0] == 1, "default eviction weight must be 1");
        require(NativeBridge.nativeSetResourceEvictionWeight(managerHandle[0], "shared-m", -1)
                        == AW_INVALID_ARGUMENT,
                "negative eviction weight must be rejected");
        requireStatus(NativeBridge.nativeSetResourceEvictionWeight(
                          managerHandle[0], "shared-m", 10),
                      "set eviction weight");
        requireStatus(NativeBridge.nativeGetResourceEvictionWeight(
                          managerHandle[0], "shared-m", weightOut),
                      "get updated eviction weight");
        require(weightOut[0] == 10, "eviction weight must be updated to 10");

        long[] sh1 = new long[1];
        long[] sh2 = new long[1];
        requireStatus(NativeBridge.nativeAcquireSharedResource(managerHandle[0], "shared-m", sh1),
                      "acquire first shared lease");
        requireStatus(NativeBridge.nativeAcquireSharedResource(managerHandle[0], "shared-m", sh2),
                      "acquire second concurrent shared lease");
        Object[] shRes1 = new Object[1];
        Object[] shRes2 = new Object[1];
        requireStatus(NativeBridge.nativeSharedLeaseGet(sh1[0], shRes1), "shared lease get 1");
        requireStatus(NativeBridge.nativeSharedLeaseGet(sh2[0], shRes2), "shared lease get 2");
        require("shared-weights".equals(shRes1[0]) && shRes1[0] == shRes2[0],
                "shared leases must expose same weights object");
        long[] exclBlocked = new long[1];
        require(NativeBridge.nativeAcquireResource(managerHandle[0], "shared-m", exclBlocked)
                        == AW_BUSY,
                "exclusive acquire must return BUSY while shared leases are active");
        NativeBridge.nativeDestroySharedLease(sh1[0]);
        NativeBridge.nativeDestroySharedLease(sh2[0]);
        NativeBridge.nativeDestroySharedLease(0L);

        // Pinned resource must survive trimIdle(), then unload after unpin/explicit unload.
        long[] trimPinned = new long[1];
        requireStatus(NativeBridge.nativeTrimIdle(managerHandle[0], trimPinned), "trim pinned");
        require(trimPinned[0] == 0, "pinned resource must be skipped by trimIdle");
        requireStatus(NativeBridge.nativeSetResourcePinned(managerHandle[0], "shared-m", false),
                      "unpin resource");
        requireStatus(NativeBridge.nativeTrimIdle(managerHandle[0], trimPinned), "trim unpinned");
        require(trimPinned[0] == 1, "unpinned resource must be evicted by trimIdle");
        requireStatus(NativeBridge.nativeUnregisterResource(managerHandle[0], "shared-m"),
                      "unregister shared resource");

        // Extended scheduler creation with priority aging over JNI
        long[] agingSchedulerHandle = new long[1];
        require(NativeBridge.nativeCreateSchedulerEx(
                        managerHandle[0], 1, 8, -1L, agingSchedulerHandle)
                        == AW_INVALID_ARGUMENT,
                "negative agingIntervalMs must be rejected");
        requireStatus(NativeBridge.nativeCreateSchedulerEx(
                          managerHandle[0], 1, 8, 10L, agingSchedulerHandle),
                      "create aging scheduler");
        require(agingSchedulerHandle[0] != 0, "aging scheduler handle is null");
        NativeBridge.nativeDestroyScheduler(agingSchedulerHandle[0]);

        requireStatus(NativeBridge.nativeSchedulerRequestStop(schedulerHandle[0]),
                      "request scheduler stop");
        NativeBridge.nativeDestroyScheduler(schedulerHandle[0]);
        NativeBridge.nativeDestroyMemoryProbe(probeHandle[0]);
        NativeBridge.nativeDestroyManager(managerHandle[0]);
        System.out.println("Android JNI smoke test passed");
    }
}

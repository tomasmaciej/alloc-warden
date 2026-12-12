package io.github.tomasmaciej.allocwarden

/**
 * Stateful pressure controller supporting hysteresis across [refresh] calls.
 *
 * Use one controller instance per [ResourceManager] (do not reuse a controller across different
 * manager instances). Calls to [refresh] and [lastPressure] on a live controller are thread-safe.
 * Call [close] when finished to release the native controller handle.
 */
class MemoryPressureController internal constructor(
    private val handle: NativeHandle,
    val options: PressureOptions,
) : AutoCloseable {
    val isClosed: Boolean
        get() = handle.isClosed

    fun lastPressure(): MemoryPressure {
        val out = IntArray(1)
        val status = handle.use { controllerHandle ->
            NativeBridge.nativePressureControllerLastPressure(controllerHandle, out)
        }
        checkStatus(status, "pressureControllerLastPressure")
        return MemoryPressure.fromNative(out[0])
    }

    fun refresh(
        manager: ResourceManager,
        probe: MemoryProbe,
    ): PressureResult {
        val out = LongArray(NativeDecoders.PRESSURE_RESULT_FIELDS)
        val status = handle.use { controllerHandle ->
            manager.withNativeHandle { managerHandle ->
                probe.withNativeHandle { probeHandle ->
                    NativeBridge.nativePressureControllerRefresh(
                        controllerHandle = controllerHandle,
                        managerHandle = managerHandle,
                        probeHandle = probeHandle,
                        outResult = out,
                    )
                }
            }
        }
        checkStatus(status, "pressureControllerRefresh")
        return NativeDecoders.decodePressureResult(out)
    }

    override fun close() {
        handle.close()
    }
}

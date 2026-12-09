package io.github.tomasmaciej.allocwarden

class MemoryProbe internal constructor(
    private val handle: NativeHandle,
) : AutoCloseable {
    val isClosed: Boolean
        get() = handle.isClosed

    fun sample(detail: MemoryDetail = MemoryDetail.BASIC): MemoryObservation {
        val raw = LongArray(NativeDecoders.OBSERVATION_FIELDS)
        val status = handle.use { probeHandle ->
            NativeBridge.nativeSampleMemory(probeHandle, detail.nativeValue, raw)
        }
        checkStatus(status, "sampleMemory")
        return NativeDecoders.decodeObservation(raw)
    }

    internal fun <R> withNativeHandle(block: (Long) -> R): R = handle.use(block)

    override fun close() {
        handle.close()
    }
}

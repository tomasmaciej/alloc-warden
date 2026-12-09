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
}

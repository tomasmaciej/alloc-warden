package io.github.tomasmaciej.allocwarden

internal interface NativeResourceAdapter {
    fun load(): Any

    fun destroy(resource: Any)
}

internal interface NativeCancellableResourceAdapter {
    fun load(stopTokenHandle: Long): Any?

    fun destroy(resource: Any)
}

internal interface NativeTaskCallback {
    fun execute(resource: Any, stopTokenHandle: Long): Int

    fun onComplete(status: Int, acquireStatus: Int, callbackStatus: Int)
}

internal interface NativeMultiTaskCallback {
    fun execute(resources: Array<Any>, stopTokenHandle: Long): Int

    fun onComplete(status: Int, acquireStatus: Int, callbackStatus: Int)
}

internal interface NativeStopCallback {
    fun onStop()
}

package io.github.tomasmaciej.allocwarden

import java.util.concurrent.locks.ReentrantReadWriteLock
import kotlin.concurrent.read
import kotlin.concurrent.write

internal class NativeHandle(
    initialHandle: Long,
    private val resourceName: String,
    private val destroyFn: (Long) -> Unit,
) : AutoCloseable {
    init {
        require(initialHandle != 0L) { "$resourceName native handle must not be null" }
    }

    private val lock = ReentrantReadWriteLock()

    @Volatile
    private var rawHandle: Long = initialHandle

    val isClosed: Boolean
        get() = rawHandle == 0L

    fun <R> use(block: (Long) -> R): R =
        lock.read {
            val handle = rawHandle
            check(handle != 0L) { "$resourceName has already been closed" }
            block(handle)
        }

    override fun close() {
        lock.write {
            val handle = rawHandle
            if (handle != 0L) {
                rawHandle = 0L
                destroyFn(handle)
            }
        }
    }
}

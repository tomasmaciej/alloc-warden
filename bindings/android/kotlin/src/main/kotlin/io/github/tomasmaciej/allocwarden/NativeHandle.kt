package io.github.tomasmaciej.allocwarden

import java.util.concurrent.CountDownLatch
import java.util.concurrent.atomic.AtomicLong

internal class NativeHandle(
    initialHandle: Long,
    private val name: String,
    private val destroyFn: (Long) -> Unit,
) : AutoCloseable {
    companion object {
        private const val CLOSING_BIT: Long = Long.MIN_VALUE
        private const val COUNT_MASK: Long = Long.MAX_VALUE
    }

    private val rawHandle: Long = initialHandle
    private val state = AtomicLong(0L)
    private val drainedLatch = CountDownLatch(1)

    init {
        require(initialHandle != 0L) { "$name received null native handle" }
    }

    val isClosed: Boolean
        get() = (state.get() and CLOSING_BIT) != 0L

    @PublishedApi
    internal fun acquireOrThrow(): Long {
        while (true) {
            val current = state.get()
            if ((current and CLOSING_BIT) != 0L) {
                throw IllegalStateException("$name has been closed")
            }
            val count = current and COUNT_MASK
            check(count < COUNT_MASK) { "$name active reference count overflow" }
            if (state.compareAndSet(current, current + 1L)) {
                return rawHandle
            }
        }
    }

    @PublishedApi
    internal fun release() {
        val updated = state.decrementAndGet()
        if (updated == CLOSING_BIT) {
            drainedLatch.countDown()
        }
    }

    inline fun <R> use(block: (Long) -> R): R {
        val current = acquireOrThrow()
        return try {
            block(current)
        } finally {
            release()
        }
    }

    override fun close() {
        var activeAtClose = 0L
        while (true) {
            val current = state.get()
            if ((current and CLOSING_BIT) != 0L) {
                return
            }
            if (state.compareAndSet(current, current or CLOSING_BIT)) {
                activeAtClose = current and COUNT_MASK
                break
            }
        }
        if (activeAtClose > 0L) {
            var interrupted = false
            while (true) {
                try {
                    drainedLatch.await()
                    break
                } catch (_: InterruptedException) {
                    interrupted = true
                }
            }
            if (interrupted) {
                Thread.currentThread().interrupt()
            }
        }
        destroyFn(rawHandle)
    }
}

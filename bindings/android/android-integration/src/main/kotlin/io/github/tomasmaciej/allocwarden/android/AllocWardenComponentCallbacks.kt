package io.github.tomasmaciej.allocwarden.android

import android.content.ComponentCallbacks2
import android.content.res.Configuration

class AllocWardenComponentCallbacks(
    private val controller: AndroidMemoryTrimController,
    private val onReport: ((TrimMemoryReport) -> Unit)? = null,
) : ComponentCallbacks2 {
    override fun onTrimMemory(level: Int) {
        val report = controller.onTrimMemory(level)
        onReport?.invoke(report)
    }

    override fun onConfigurationChanged(newConfig: Configuration) = Unit

    @Deprecated("Deprecated in Android API 34; forwards to complete trim.")
    override fun onLowMemory() {
        val report = controller.onLowMemory()
        onReport?.invoke(report)
    }
}

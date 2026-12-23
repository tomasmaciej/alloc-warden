package io.github.tomasmaciej.allocwarden

import org.junit.jupiter.api.Test
import java.io.File
import kotlin.test.assertEquals
import kotlin.test.assertNotNull
import kotlin.test.assertTrue

class ProGuardRulesTest {
    @Test
    fun proGuardRulesArePackagedOnClasspathAndMatchConsumerRules() {
        val resourceStream = AllocWarden::class.java.classLoader
            .getResourceAsStream("META-INF/proguard/alloc-warden.pro")
        val packagedRules = assertNotNull(
            resourceStream,
            "META-INF/proguard/alloc-warden.pro must be packaged in src/main/resources",
        ).bufferedReader(Charsets.UTF_8).use { it.readText() }

        val requiredEntries = listOf(
            "io.github.tomasmaciej.allocwarden.NativeBridge",
            "io.github.tomasmaciej.allocwarden.NativeResourceAdapter",
            "io.github.tomasmaciej.allocwarden.NativeCancellableResourceAdapter",
            "io.github.tomasmaciej.allocwarden.NativeTaskCallback",
            "io.github.tomasmaciej.allocwarden.NativeMultiTaskCallback",
            "io.github.tomasmaciej.allocwarden.NativeStopCallback",
            "java.lang.Object load();",
            "java.lang.Object load(long);",
            "void destroy(java.lang.Object);",
            "int execute(java.lang.Object, long);",
            "int execute(java.lang.Object[], long);",
            "void onComplete(int, int, int);",
            "void onStop();",
        )
        requiredEntries.forEach { entry ->
            assertTrue(
                packagedRules.contains(entry),
                "Missing required ProGuard keep entry: $entry",
            )
        }

        val consumerFile = File("../consumer-rules.pro")
        if (consumerFile.isFile) {
            val consumerRules = consumerFile.readText(Charsets.UTF_8)
                .replace("\r\n", "\n")
            assertEquals(
                consumerRules,
                packagedRules.replace("\r\n", "\n"),
                "META-INF/proguard/alloc-warden.pro must stay identical to bindings/android/consumer-rules.pro",
            )
        }
    }
}

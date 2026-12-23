import org.jetbrains.kotlin.gradle.dsl.JvmTarget

plugins {
    kotlin("jvm") version "2.3.0"
}

group = "io.github.tomasmaciej"
version = "0.3.0"

repositories {
    mavenCentral()
}

dependencies {
    implementation("org.jetbrains.kotlinx:kotlinx-coroutines-core:1.10.2")

    testImplementation(kotlin("test-junit5"))
    testImplementation("org.junit.jupiter:junit-jupiter:5.12.2")
    testRuntimeOnly("org.junit.platform:junit-platform-launcher")
}

java {
    sourceCompatibility = JavaVersion.VERSION_17
    targetCompatibility = JavaVersion.VERSION_17
}

kotlin {
    compilerOptions {
        jvmTarget.set(JvmTarget.JVM_17)
        allWarningsAsErrors.set(true)
    }
}

val nativeLibDirProvider = providers.systemProperty("allocWarden.nativeLibDir")
    .orElse(providers.environmentVariable("ALLOC_WARDEN_NATIVE_LIB_DIR"))
    .orElse(
        provider {
            val candidates = listOf(
                file("../../../build/debug"),
                file("../../../build/release"),
                file("../../../build/shared"),
                file("../../../build/android-host"),
            )
            candidates.firstOrNull { dir ->
                File(dir, "liballoc_warden_android.so").exists() ||
                    File(dir, "liballoc_warden_android.dylib").exists() ||
                    File(dir, "alloc_warden_android.dll").exists()
            }?.absolutePath ?: file("../../../build/debug").absolutePath
        }
    )

tasks.jar {
    from(layout.projectDirectory.dir("../../..")) {
        include("LICENSE", "NOTICE")
        into("META-INF")
    }
}

tasks.test {
    useJUnitPlatform()
    jvmArgs("-Xcheck:jni")
    systemProperty("java.library.path", nativeLibDirProvider.get())
    if (JavaVersion.current() >= JavaVersion.VERSION_24) {
        jvmArgs("--enable-native-access=ALL-UNNAMED")
    }
    testLogging {
        events("passed", "skipped", "failed")
    }
}

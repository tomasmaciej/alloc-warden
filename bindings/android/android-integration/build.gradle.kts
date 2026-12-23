import org.jetbrains.kotlin.gradle.dsl.JvmTarget

plugins {
    kotlin("jvm")
}

group = rootProject.group
version = rootProject.version

base {
    archivesName.set("alloc-warden-android-integration")
}

repositories {
    mavenCentral()
}

val androidStubs = sourceSets.create("androidStubs")

dependencies {
    implementation(project(":"))
    compileOnly(androidStubs.output)
    testImplementation(androidStubs.output)
    testImplementation(kotlin("test"))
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
            val repoRoot = layout.projectDirectory.dir("../../..").asFile
            val candidates = listOf(
                File(repoRoot, "build/debug"),
                File(repoRoot, "build/release"),
                File(repoRoot, "build/shared"),
                File(repoRoot, "build/android-host"),
            )
            candidates.firstOrNull { dir ->
                dir.isDirectory && (
                    File(dir, "liballoc_warden_android.so").isFile ||
                        File(dir, "liballoc_warden_android.dylib").isFile ||
                        File(dir, "alloc_warden_android.dll").isFile
                    )
            }?.absolutePath ?: File(repoRoot, "build/debug").absolutePath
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

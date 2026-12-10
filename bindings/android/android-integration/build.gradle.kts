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

val androidStubs by sourceSets.creating

dependencies {
    implementation(project(":"))
    compileOnly(androidStubs.output)
    testImplementation(androidStubs.output)
    testImplementation(kotlin("test"))
    testRuntimeOnly("org.junit.platform:junit-platform-launcher")
}

java {
    toolchain {
        languageVersion.set(JavaLanguageVersion.of(17))
    }
}

kotlin {
    compilerOptions {
        jvmTarget.set(JvmTarget.JVM_17)
        allWarningsAsErrors.set(true)
    }
}

tasks.withType<JavaCompile>().configureEach {
    options.release.set(17)
}

tasks.test {
    useJUnitPlatform()

    val configuredDir = System.getenv("ALLOC_WARDEN_NATIVE_LIB_DIR")
        ?: providers.gradleProperty("allocWardenNativeLibDir").orNull
    val repoRoot = layout.projectDirectory.dir("../../..").asFile
    val candidates = buildList {
        if (!configuredDir.isNullOrBlank()) {
            add(file(configuredDir))
        }
        add(File(repoRoot, "build/debug"))
        add(File(repoRoot, "build/release"))
        add(File(repoRoot, "build/shared"))
    }
    val nativeDir = candidates.firstOrNull { dir ->
        dir.isDirectory && (
            File(dir, "liballoc_warden_android.so").isFile ||
                File(dir, "liballoc_warden_android.dylib").isFile ||
                File(dir, "alloc_warden_android.dll").isFile
            )
    }
    if (nativeDir != null) {
        systemProperty("java.library.path", nativeDir.absolutePath)
    }
    testLogging {
        events("passed", "skipped", "failed")
    }
}

import java.util.Properties

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "dev.hyperwin.app"
    compileSdk = 35

    buildFeatures { aidl = true }

    defaultConfig {
        applicationId = "dev.hyperwin.app"
        minSdk = 34
        targetSdk = 35
        versionCode = 3
        versionName = "0.1.3"
        ndk { abiFilters += "arm64-v8a" }
    }

    // Release signing: keystore.properties (storeFile, storePassword, keyAlias, keyPassword) in the
    // project root or in ~/.hyperwin-release. It is never committed. Without it the release APK is unsigned.
    val keystoreProps = Properties().apply {
        listOf(rootProject.file("keystore.properties"), File(System.getProperty("user.home"), ".hyperwin-release/keystore.properties"))
            .firstOrNull { it.exists() }?.inputStream()?.use { load(it) }
    }
    signingConfigs {
        if (keystoreProps.containsKey("storeFile")) create("release") {
            storeFile = file(keystoreProps.getProperty("storeFile"))
            storePassword = keystoreProps.getProperty("storePassword")
            keyAlias = keystoreProps.getProperty("keyAlias")
            keyPassword = keystoreProps.getProperty("keyPassword")
        }
    }
    buildTypes {
        release {
            signingConfig = signingConfigs.findByName("release")
            isMinifyEnabled = false   // the app reaches AVF by reflection
        }
    }

    ndkVersion = "27.2.12479018"
    externalNativeBuild { cmake { path = file("src/main/cpp/CMakeLists.txt"); version = "3.22.1" } }

    sourceSets {
        getByName("main") {
            jniLibs.srcDirs("src/main/jniLibs", "../gpu/work/android")
        }
    }

    packaging {
        jniLibs {
            // Vulkan wrappers are opened by HwD3D with dlopen(). Install-time extraction puts
            // them in nativeLibraryDir and avoids runtime extraction from a writable cache dir.
            useLegacyPackaging = true
            // GPU PhysX's library ships byte for byte as its thread built it, so its sha256 can be checked in the APK.
            keepDebugSymbols += "**/libhwphysx.so"
            excludes += setOf(
                "**/ring_test",
                "**/bctest",
                "**/scaledtest",
                "**/spvtest",
            )
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
}

// The GPU renderer libraries (libhwgpu, libgfxstream_backend, libc++_shared) are built, not checked
// in. Build them before the app when missing or older than their C++ sources; see gpu/README.md.
val gpuHostLibs by tasks.registering(Exec::class) {
    val lib = rootProject.file("gpu/work/android/arm64-v8a/libhwgpu.so")
    val fsrLayer = rootProject.file("gpu/work/android/arm64-v8a/libvulkan_fsr1.so")
    val fsrSources = listOf(
        "gpu/host/icd/fsr1/build.sh",
        "gpu/host/icd/fsr1/fsr1.cpp",
        "gpu/host/icd/fsr1/fsr1.comp",
    ).map { rootProject.file(it) }
    val malivkSource = File(System.getenv("MALIVK") ?: "/Volumes/Storage/.t3/projects/malivk/out/libvulkan_malivk.so")
    val malivkStaged = rootProject.file("gpu/work/android/arm64-v8a/libvulkan_malivk.so")
    val sources = listOf(
        "gpu/host/build-android.sh",
        "gpu/host/hwgpu_host.cpp",
        "gpu/host/hwgpu_host.h",
        "gpu/host/hwgpu_jni.cpp",
        "gpu/host/hwd3d/hwd3d.cpp",
        "gpu/host/fsr_show/fsr_show.cpp",
        "gpu/host/fsr_show/make_shaders.py",
        "gpu/host/fsr_show/easu.glsl",
        "gpu/host/fsr_show/easu_body.glsl",
        "gpu/host/fsr_show/rcas.glsl",
        "gpu/host/fsr_show/rcas_body.glsl",
        "gpu/host/hwd3d/video_codec.cpp",
        "gpu/host/hwd3d/video_codec.h",
        "gpu/host/hwd3d/hwd3d9.inc",
        "gpu/host/icd/wrap.cpp",
        "gpu/host/icd/wrap.h",
        "gpu/include/hwgpu_ring.h",
        "include/hw_d3d.h",
    ).map { rootProject.file(it) }
    onlyIf {
        val malivkChanged = (malivkSource.exists() && (!malivkStaged.exists() || malivkSource.lastModified() > malivkStaged.lastModified())) ||
            (!malivkSource.exists() && malivkStaged.exists())
        val fsrChanged = !fsrLayer.exists() || fsrSources.any { it.exists() && it.lastModified() > fsrLayer.lastModified() }
        !lib.exists() || sources.any { it.exists() && it.lastModified() > lib.lastModified() } || malivkChanged || fsrChanged
    }
    workingDir = rootProject.projectDir
    commandLine("bash", "gpu/host/build-android.sh")
}
tasks.named("preBuild") { dependsOn(gpuHostLibs) }

// Gladio is an Android GLES server loaded only for GLDO channels. Its Windows ICD is staged with
// the WDDM package; the Windows system opengl32.dll remains the app-facing loader.
val gladioHostBuild by tasks.registering(Exec::class) {
    dependsOn(gpuHostLibs)
    workingDir = rootProject.projectDir
    commandLine("bash", "gpu/host/gladio/build.sh")
}
val stageGladioHost by tasks.registering(Copy::class) {
    dependsOn(gladioHostBuild)
    from(rootProject.file("gpu/work/gladio/out/libgladio.so"))
    into(rootProject.file("gpu/work/android/arm64-v8a"))
}
val stageGladioGuest by tasks.registering(Copy::class) {
    dependsOn(gladioHostBuild)
    from(rootProject.file("gpu/work/gladio/out")) {
        include("hwgladio.dll", "hwgladio_x86.dll", "hwopengl.dll", "hwopengl_x86.dll")
    }
    into(rootProject.file("app/src/main/assets/machine/guest/gpu/hwtriton"))
}
val stageGladioLicense by tasks.registering(Copy::class) {
    dependsOn(gladioHostBuild)
    from(rootProject.file("gpu/work/gladio/LICENSE"))
    into(rootProject.file("app/src/main/assets/licenses"))
    rename { "Gladio-LGPL-2.1.txt" }
}
tasks.named("preBuild") { dependsOn(stageGladioHost, stageGladioGuest, stageGladioLicense) }

// The boot files name the firmware "HyperWin <versionName>" (guest/efi/gop_driver.c, apply_firmware_name), set when
// tools/efi/build-avf-compat.sh builds them. A version bump without rebuilding them would ship the old name: stop.
val firmwareVersionCheck by tasks.registering {
    val version = android.defaultConfig.versionName ?: ""
    val files = listOf("src/main/assets/machine/efi/GOP.EFI", "src/main/assets/setup-esp.img").map { project.file(it) }
    inputs.files(files)
    doLast {
        val want = "HyperWin $version".toByteArray()
        for (f in files) {
            val bytes = f.readBytes()
            val found = (0..bytes.size - want.size).any { i -> want.indices.all { bytes[i + it] == want[it] } }
            if (!found) throw GradleException("${f.name} does not name the firmware \"HyperWin $version\": run tools/efi/build-avf-compat.sh")
        }
    }
}
tasks.named("preBuild") { dependsOn(firmwareVersionCheck) }

dependencies {
    // Shizuku grants the two virtual machine permissions once (VmAccess.kt).
    implementation("dev.rikka.shizuku:api:13.1.5")
    implementation("dev.rikka.shizuku:provider:13.1.5")
    // AVF's custom-image and service APIs are hidden @SystemApi classes reached by reflection.
    implementation("org.lsposed.hiddenapibypass:hiddenapibypass:6.1")
    // Material Design 3 widgets and dynamic colour for the setup and settings screens.
    implementation("com.google.android.material:material:1.12.0")
}

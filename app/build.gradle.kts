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
        versionCode = 4
        versionName = "0.1.4"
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
                "**/libgfxstream_backend.so",
            )
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
    kotlinOptions { jvmTarget = "17" }
}

// The GPU renderer libraries (libhwgpu, libc++_shared) are built, not checked
// in. Build them before the app when missing or older than their C++ sources; see gpu/README.md.
val gpuHostLibs by tasks.registering(Exec::class) {
    val lib = rootProject.file("gpu/work/android/arm64-v8a/libhwgpu.so")
    val hwgl = rootProject.file("gpu/work/android/arm64-v8a/libhwgl.so")
    val hwglZink = rootProject.file("gpu/work/android/arm64-v8a/libhwgl_zink.so")
    val hwglGladio = rootProject.file("gpu/work/android/arm64-v8a/libhwgl_gladio.so")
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
        "include/hw_vk.h",
        "include/hw_vk_pack.h",
        "include/hw_gl.h",
        "include/hw_gl_driver.h",
        "include/hw_gl_pixel.h",
        "gpu/host/hwvk/hwvk.cpp",
        "gpu/host/hwgl/hwgl.cpp",
        "gpu/host/hwgl/egl_icd_adapter.cpp",
        "gpu/host/hwgl/egl_icd_adapter.h",
        "gpu/host/hwgl/driver_zink.c",
        "gpu/host/hwgl/driver_gladio.c",
        "gpu/host/hwgl/gladio_sync_ring.c",
        "gpu/host/hwgl/gladio_sync_ring.h",
        "gpu/host/hwgl/gladio_client_support.c",
        "gpu/host/hwgl/gen_gl.py",
        "gpu/host/hwgl/build-zink.sh",
        "gpu/host/hwgl/build-gladio.sh",
        "gpu/host/stream_renderer_abi.h",
        "gpu/host/stream_renderer_disabled.cpp",
    ).map { rootProject.file(it) }
    onlyIf {
        val malivkChanged = (malivkSource.exists() && (!malivkStaged.exists() || malivkSource.lastModified() > malivkStaged.lastModified())) ||
            (!malivkSource.exists() && malivkStaged.exists())
        val fsrChanged = !fsrLayer.exists() || fsrSources.any { it.exists() && it.lastModified() > fsrLayer.lastModified() }
        !lib.exists() || !hwgl.exists() || !hwglZink.exists() || !hwglGladio.exists() ||
            sources.any { it.exists() && it.lastModified() > hwgl.lastModified() } || malivkChanged || fsrChanged
    }
    workingDir = rootProject.projectDir
    commandLine("bash", "gpu/host/build-android.sh")
}
tasks.named("preBuild") { dependsOn(gpuHostLibs) }

// Thin Windows HwGL ICD (hwopengl.dll / hwopengl_x86.dll) forwarding OpenGL to libhwgl.so.
val hwglGuestBuild by tasks.registering(Exec::class) {
    val dll = rootProject.file("gpu/work/out/hwgl/hwopengl.dll")
    val dll86 = rootProject.file("gpu/work/out/hwgl/hwopengl_x86.dll")
    val sources = listOf(
        "gpu/guest/hwgl/hwgl.def",
        "gpu/guest/hwgl/hwgl_internal.h",
        "gpu/guest/hwgl/hwgl_wgl.cpp",
        "gpu/guest/hwgl/hwgl_state.cpp",
        "gpu/guest/hwgl/hwgl_custom.cpp",
        "gpu/guest/hwgl/hwgl_icd.cpp",
        "gpu/guest/hwgl/build.sh",
        "gpu/host/hwgl/gen_gl.py",
        "include/hw_gl.h",
        "include/hw_gl_pixel.h",
    ).map { rootProject.file(it) }
    onlyIf {
        !dll.exists() || !dll86.exists() || sources.any { it.exists() && it.lastModified() > dll.lastModified() }
    }
    workingDir = rootProject.projectDir
    commandLine("bash", "gpu/guest/hwgl/build.sh")
}
val stageHwglGuest by tasks.registering(Copy::class) {
    dependsOn(hwglGuestBuild)
    from(rootProject.file("gpu/work/out/hwgl")) {
        include("hwopengl.dll", "hwopengl_x86.dll")
    }
    into(rootProject.file("app/src/main/assets/machine/guest/gpu/hwtriton"))
}
val stageGladioLicense by tasks.registering(Copy::class) {
    dependsOn(gpuHostLibs)
    from(rootProject.file("gpu/work/gladio/LICENSE"))
    into(rootProject.file("app/src/main/assets/licenses"))
    rename { "Gladio-LGPL-2.1.txt" }
}
tasks.named("preBuild") { dependsOn(stageHwglGuest, stageGladioLicense) }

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

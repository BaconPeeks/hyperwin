package dev.hyperwin.app

import android.app.Service
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.graphics.Color
import android.graphics.PixelFormat
import android.net.Uri
import android.os.Bundle
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.Message
import android.os.Messenger
import android.os.Process
import android.os.SharedMemory
import android.os.SystemClock
import android.view.Surface
import android.view.SurfaceControl
import android.util.Log
import java.io.BufferedInputStream
import java.io.File
import java.io.FileOutputStream
import java.io.InputStream
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.util.zip.GZIPInputStream
import java.util.zip.ZipFile
import java.util.zip.ZipInputStream

/**
 * Host side of the GPU rings. The direct HwVk/HwD3D channel server runs in a process of its own
 * ([GpuService], ":gpu"), which maps the same shared window. A renderer crash does not take Windows
 * down; the system restarts the service and [connection] hands it the window again.
 */
object HwGpu {
    data class ShaderCacheEntry(val id: String, val name: String, val bytes: Long, val shared: Boolean)
    @Volatile var onScanoutHidden: (() -> Unit)? = null
    private const val TAG = "HwGpu"
    private const val STACK = "gpuStack"   // preference: one "1|id" or "0|id" line per entry, top first
    private const val OLD_DRIVER = "gpuDriver"
    private const val OPENGL_BACKEND = "openGlBackend"
    private val shaderCacheFileName = Regex("[0-9a-f]{32}-[0-9a-f]{8}\\.bin")
    private val shaderCacheTempName = Regex("[0-9a-f]{32}-[0-9a-f]{8}\\.bin\\.tmp")
    const val PHONE = "phone"

    const val OPENGL_ZINK = "zink"
    const val OPENGL_GLADIO = "gladio"

    /** OpenGL ICD selected for the HyperWin WDDM adapter; DWM does not use this OpenGL path. */
    fun openGlBackend(ctx: Context): String =
        prefs(ctx).getString(OPENGL_BACKEND, OPENGL_ZINK)?.takeIf { it == OPENGL_GLADIO } ?: OPENGL_ZINK

    /** Changes the game-only OpenGL backend on the phone and restarts that renderer; Windows and DWM are unchanged. */
    fun setOpenGlBackend(ctx: Context, backend: String) {
        require(backend == OPENGL_ZINK || backend == OPENGL_GLADIO)
        if (openGlBackend(ctx) == backend) return
        prefs(ctx).edit().putString(OPENGL_BACKEND, backend).apply()
        restartGames()
    }

    /**
     * What the app carries. Layers are wrappers (gpu/host/icd) that sit on top of a driver and can
     * be stacked; a driver is what the GPU work finally reaches, the phone's own or one added from
     * a file, and exactly one is on.
     */
    val BUILT_IN = linkedMapOf(
        "vortek" to "Vortek",
        "fsr1" to "FSR 1.0",
        "bcn" to "BC textures",
        "malivk" to "MaliVK",
        PHONE to "Phone default",
    )
    private val LAYER_LIBS = mapOf(
        "vortek" to "libvulkan_vortek.so",
        "fsr1" to "libvulkan_fsr1.so",
        "bcn" to "libvulkan_bcn.so",
        "malivk" to "libvulkan_malivk.so",
    )

    /** Stack ids of layers added from files that are not the app's own: "layer:<file name>". */
    private const val ADDED = "layer:"

    data class Entry(val id: String, val on: Boolean) {
        val isLayer get() = id in LAYER_LIBS || id.startsWith(ADDED)
        val builtIn get() = id in BUILT_IN
        val label get() = BUILT_IN[id] ?: id.removePrefix(ADDED).removeSuffix(".so")
        /** The library file name this layer is in the chain as; null for drivers. */
        val library get() = LAYER_LIBS[id] ?: if (id.startsWith(ADDED)) id.removePrefix(ADDED) else null
    }

    private fun prefs(ctx: Context) = ctx.getSharedPreferences("hyperwin", Context.MODE_PRIVATE)

    /** ABIs the current renderer process can load, rather than every ABI supported by the device. */
    private fun processAbis(): List<String> =
        (if (Process.is64Bit()) Build.SUPPORTED_64_BIT_ABIS else Build.SUPPORTED_32_BIT_ABIS).toList()

    private fun hasBundledLibrary(ctx: Context, name: String): Boolean {
        if (File(ctx.applicationInfo.nativeLibraryDir, name).isFile) return true
        val entries = processAbis().map { "lib/$it/$name" }
        val apks = listOf(ctx.applicationInfo.sourceDir) + ctx.applicationInfo.splitSourceDirs.orEmpty()
        return apks.any { path -> runCatching {
            ZipFile(path).use { apk -> entries.any { apk.getEntry(it) != null } }
        }.getOrDefault(false) }
    }

    /**
     * Prefer Android's install-time native-library extraction. Keep an APK fallback for package
     * variants that leave jniLibs compressed; publish it atomically and read-only so Android 14+
     * accepts it for dynamic loading and concurrent renderer starts cannot see a partial file.
     */
    @Synchronized
    private fun bundledLibraryPath(ctx: Context, name: String, role: String): String {
        File(ctx.applicationInfo.nativeLibraryDir, name).takeIf { it.isFile }?.let { return it.absolutePath }
        val entries = processAbis().map { "lib/$it/$name" }
        val apks = listOf(ctx.applicationInfo.sourceDir) + ctx.applicationInfo.splitSourceDirs.orEmpty()
        val targetDir = File(ctx.cacheDir, "vulkan-libs/$role").apply { mkdirs() }
        val target = File(targetDir, name)
        for (apkPath in apks) {
            val copied = runCatching {
                ZipFile(apkPath).use { apk ->
                    val entry = entries.firstNotNullOfOrNull(apk::getEntry) ?: return@use false
                    val temp = File(targetDir, ".$name.${Process.myPid()}.${Thread.currentThread().id}.${System.nanoTime()}.tmp")
                    try {
                        apk.getInputStream(entry).use { input ->
                            FileOutputStream(temp).use { output ->
                                check(temp.setReadOnly()) { "could not mark $name read-only before writing" }
                                input.copyTo(output)
                                output.fd.sync()
                            }
                        }
                        Files.move(temp.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE, StandardCopyOption.REPLACE_EXISTING)
                    } finally {
                        temp.delete()
                    }
                    check(target.isFile && target.canRead()) { "extracted $name is not readable" }
                    true
                }
            }.getOrDefault(false)
            if (copied && target.isFile) return target.absolutePath
        }
        error("bundled Vulkan library $name was listed but could not be extracted")
    }

    /** The stack, top first: saved order, then anything new (an added file, a new built-in). */
    fun stack(ctx: Context): List<Entry> {
        val p = prefs(ctx)
        val saved = p.getString(STACK, null)?.lines()?.filter { it.length > 2 }?.map { Entry(it.substring(2), it[0] == '1') }
            ?: when (val old = p.getString(OLD_DRIVER, null)) {  // the single-choice setting this replaced
                null -> listOf(Entry("vortek", true))
                "vortek", "bcn" -> listOf(Entry(old, true))
                "" -> listOf(Entry(PHONE, true))
                else -> listOf(Entry(old, true))
            }
        // MaliVK is an optional native wrapper supplied by the local MaliVK build. Do not show or
        // activate it when the APK does not actually contain the library it would dlopen.
        val imported = layers(ctx).map { it.library }.toSet()
        val availableBuiltIns = BUILT_IN.filterKeys { id ->
            val library = LAYER_LIBS[id] ?: return@filterKeys true
            library in imported || hasBundledLibrary(ctx, library)
        }
        val added = (imported - LAYER_LIBS.values.toSet()).map { ADDED + it }.toSet()
        val files = drivers(ctx).map { it.name }.toSet()
        val known = availableBuiltIns.keys + added + files
        val list = saved.filter { it.id in known }.distinctBy { it.id }.toMutableList()
        for (id in known) if (list.none { it.id == id }) list += Entry(id, false)
        // Exactly one driver on: the first one switched on, else the phone's.
        val driver = list.firstOrNull { !it.isLayer && it.on }?.id ?: PHONE
        // Layers always sit above the drivers, as they run.
        return list.filter { it.isLayer } + list.filter { !it.isLayer }.map { it.copy(on = it.id == driver) }
    }

    fun saveStack(ctx: Context, list: List<Entry>) {
        prefs(ctx).edit().putString(STACK, list.joinToString("\n") { (if (it.on) "1|" else "0|") + it.id }).apply()
        writeFsrLive(ctx)
    }

    /** The app's own FSR only works where a frame is shown, so games need no restart when it changes. */
    fun isLiveFsr(ctx: Context, entry: Entry) = entry.id == "fsr1" && layerFor(ctx, entry) == null

    private fun fsrLiveFile(ctx: Context) = File(ctx.filesDir, "fsr.live")

    /** "off" or the sharpness, read by the games renderer while it runs (gpu/host/fsr_show). */
    fun writeFsrLive(ctx: Context) {
        val entry = stack(ctx).firstOrNull { it.id == "fsr1" } ?: return
        val value = if (!entry.on) "off" else LayerSettings.environment(ctx, entry)["VK_HYPERWIN_FSR1_SHARPNESS"] ?: "1.0"
        val next = File(ctx.filesDir, "fsr.live.tmp")
        runCatching { next.writeText(value); check(next.renameTo(fsrLiveFile(ctx))) }
            .onFailure { Log.w(TAG, "could not write the FSR setting", it) }
    }

    /** Switches [id] on as the driver; the other drivers go off. */
    fun useDriver(ctx: Context, id: String) {
        saveStack(ctx, stack(ctx).map { if (it.isLayer) it else it.copy(on = it.id == id) })
    }

    /** Drops a driver added from a file. The phone's driver takes over if it was the one on. */
    fun deleteDriver(ctx: Context, id: String) {
        File(driverDir(ctx), id).delete()
        saveStack(ctx, stack(ctx))
    }

    // ---- Direct3D: which DXVK the phone runs (d3d/README.md, "Choosing the DXVK version") ----

    const val DXVK_SHIPPED = "shipped"
    /** The HwD3D ABI a DXVK zip must have been built for: dxvk-android.patch's hwd3d_abi_version. */
    const val DXVK_ABI = 1
    private const val DXVK_CHOICE = "dxvkChoice"
    const val DXVK_SHIPPED_NAME = "DXVK-Sarek 1.14.1"

    data class Dxvk(val id: String, val name: String, val builtIn: Boolean)

    fun dxvkDir(ctx: Context) = File(ctx.filesDir, "dxvk").apply { mkdirs() }

    private fun hasDxvkLib(dir: File, prefix: String): Boolean =
        dir.listFiles()?.any { it.isFile && it.name.startsWith(prefix) && it.name.endsWith(".so") } == true

    private fun dxvkMeta(dir: File): org.json.JSONObject? =
        runCatching { org.json.JSONObject(File(dir, "meta.json").readText()) }.getOrNull()
            ?.takeIf { it.optInt("abi") == DXVK_ABI && hasDxvkLib(dir, "libdxvk_dxgi") && hasDxvkLib(dir, "libdxvk_d3d11") }

    /** The shipped DXVK, then every one added from a zip, by name. */
    fun dxvkList(ctx: Context): List<Dxvk> = listOf(Dxvk(DXVK_SHIPPED, DXVK_SHIPPED_NAME, true)) +
        dxvkDir(ctx).listFiles { f -> f.isDirectory }.orEmpty().sortedBy { it.name }
            .mapNotNull { d -> dxvkMeta(d)?.let { Dxvk(d.name, it.optString("name", d.name), false) } }

    /** The one in use; the shipped one when the chosen one is gone. */
    fun dxvkChoice(ctx: Context): String =
        prefs(ctx).getString(DXVK_CHOICE, DXVK_SHIPPED)!!.takeIf { id -> dxvkList(ctx).any { it.id == id } } ?: DXVK_SHIPPED

    fun dxvkName(ctx: Context): String = dxvkList(ctx).first { it.id == dxvkChoice(ctx) }.name

    fun useDxvk(ctx: Context, id: String) {
        prefs(ctx).edit().putString(DXVK_CHOICE, id).apply()
    }

    fun deleteDxvk(ctx: Context, id: String) {
        if (id != DXVK_SHIPPED) File(dxvkDir(ctx), id).deleteRecursively()
    }

    /**
     * Unpacks a DXVK archive (.zip, .tar.gz, .tgz, or .tar): meta.json (name, abi) and libdxvk_*.so.
     * Returns its id, or an error to show. A build for another HwD3D ABI is refused: its libraries
     * would call into the renderer wrongly.
     */
    fun importDxvk(ctx: Context, uri: Uri): Pair<String?, String?> {
        val tmp = File(dxvkDir(ctx), ".incoming").apply { deleteRecursively(); mkdirs() }
        try {
            val raw = ctx.contentResolver.openInputStream(uri) ?: return null to "That file could not be opened."
            var libs = 0
            var hasDlls = false
            fun handleEntry(name: String, isDir: Boolean, writeTo: (File) -> Unit) {
                if (isDir) return
                val base = name.substringAfterLast('/')
                if (base.endsWith(".dll", ignoreCase = true)) hasDlls = true
                if (!(base == "meta.json" || (base.startsWith("libdxvk_") && base.endsWith(".so")))) return
                writeTo(File(tmp, base))
                if (base != "meta.json") libs++
            }
            BufferedInputStream(raw).use { buf ->
                buf.mark(4)
                val b0 = buf.read()
                val b1 = buf.read()
                buf.reset()
                if (b0 == 0x50 && b1 == 0x4b) {
                    ZipInputStream(buf).use { zip ->
                        while (true) {
                            val entry = zip.nextEntry ?: break
                            handleEntry(entry.name, entry.isDirectory) { dest ->
                                dest.outputStream().use { zip.copyTo(it) }
                            }
                        }
                    }
                } else {
                    val tarStream: InputStream = if (b0 == 0x1f && b1 == 0x8b) GZIPInputStream(buf) else buf
                    tarStream.use { tar ->
                        val hdr = ByteArray(512)
                        var longName: String? = null
                        while (readFully(tar, hdr)) {
                            if (hdr.all { it == 0.toByte() }) break
                            val type = hdr[156].toInt().toChar()
                            val sizeStr = String(hdr, 124, 12, Charsets.US_ASCII).trim { it <= ' ' || it == '\u0000' }
                            val size = if (sizeStr.isEmpty()) 0L else sizeStr.toLong(8)
                            val rawName = readCString(hdr, 0, 100)
                            val prefix = readCString(hdr, 345, 155)
                            val entryName = longName ?: if (prefix.isNotEmpty()) "$prefix/$rawName" else rawName
                            longName = null
                            if (type == 'L') {
                                val data = ByteArray(size.toInt())
                                readFully(tar, data)
                                longName = String(data, Charsets.UTF_8).trimEnd('\u0000')
                            } else {
                                var consumed = 0L
                                handleEntry(entryName, type == '5' || entryName.endsWith("/")) { dest ->
                                    dest.outputStream().use { out ->
                                        copyExact(tar, out, size)
                                        consumed = size
                                    }
                                }
                                if (consumed < size) skipExact(tar, size - consumed)
                            }
                            val pad = (512L - (size % 512L)) % 512L
                            if (pad > 0) skipExact(tar, pad)
                        }
                    }
                }
            }
            val meta = runCatching { org.json.JSONObject(File(tmp, "meta.json").readText()) }.getOrNull()
                ?: return null to if (hasDlls) {
                    "That archive contains Windows DLLs, not an Android HwD3D build (libdxvk_*.so). Build one with gpu/host/hwd3d/build.sh."
                } else {
                    "No meta.json in that archive. Make one with gpu/host/hwd3d/build.sh."
                }
            if (meta.optInt("abi") != DXVK_ABI)
                return null to "Built for HwD3D ABI ${meta.optInt("abi")}; this app speaks $DXVK_ABI. Build it again with the app's patch."
            if (libs == 0 || dxvkMeta(tmp) == null) return null to "That archive has no libdxvk_dxgi.so and libdxvk_d3d11.so."
            val id = meta.optString("name", "dxvk").lowercase().replace(Regex("[^a-z0-9.]+"), "-").trim('-').ifEmpty { "dxvk" }
            val dest = File(dxvkDir(ctx), id)
            dest.deleteRecursively()
            tmp.renameTo(dest)
            return id to null
        } finally {
            tmp.deleteRecursively()
        }
    }

    private fun readCString(buf: ByteArray, off: Int, maxLen: Int): String {
        var len = 0
        while (len < maxLen && buf[off + len] != 0.toByte()) len++
        return String(buf, off, len, Charsets.UTF_8)
    }

    private fun readFully(input: InputStream, dst: ByteArray): Boolean {
        var off = 0
        while (off < dst.size) {
            val n = input.read(dst, off, dst.size - off)
            if (n < 0) return false
            off += n
        }
        return true
    }

    private fun copyExact(input: InputStream, out: java.io.OutputStream, bytes: Long) {
        val buf = ByteArray(16384)
        var left = bytes
        while (left > 0) {
            val n = input.read(buf, 0, minOf(buf.size.toLong(), left).toInt())
            if (n < 0) break
            out.write(buf, 0, n)
            left -= n
        }
    }

    private fun skipExact(input: InputStream, bytes: Long) {
        val buf = ByteArray(8192)
        var left = bytes
        while (left > 0) {
            val n = input.read(buf, 0, minOf(buf.size.toLong(), left).toInt())
            if (n < 0) break
            left -= n
        }
    }

    private var ctx: Context? = null
    private var window: AvfPlan.SharedWindow? = null
    private var width = 0
    private var height = 0
    @Volatile var running = false
        private set

    // The compositor layers GPU frames go on (SGPU_CMD_SCANOUT), above the CPU-drawn desktop. This
    // process owns them and lends them to each renderer, so they outlive a renderer that is replaced.
    private var layer: SurfaceControl? = null
    private var d3dLayer: SurfaceControl? = null
    private var gameUnder: SurfaceControl? = null
    private var gameOver: SurfaceControl? = null
    private data class DebugTintLayer(val parent: SurfaceControl, val control: SurfaceControl, val surface: Surface, val width: Int, val height: Int)
    @Volatile private var debugGameTintEnabled = false
    @Volatile private var debugGameTintTarget = "under"
    private var debugTintUnder: DebugTintLayer? = null
    private var debugTintOver: DebugTintLayer? = null
    private var pointer: SurfaceControl? = null
    private var layerWidth = 0
    private var layerHeight = 0
    @Volatile private var frameRate = 0f
    @Volatile var windowsLocked = true
        private set

    const val VSYNC = "scanout_vsync"

    fun setWindowsLocked(locked: Boolean) {
        windowsLocked = locked
        Log.i(TAG, "propagating Windows session lock=$locked to ${renderers.size} renderers")
        for (r in renderers) r.send(GpuService.SESSION_LOCK, Bundle().apply { putBoolean("locked", locked) })
    }

    /** Whether GPU frames wait for the phone's screen ("Limit to screen refresh"). On by default. */
    fun vsync(ctx: Context) = prefs(ctx).getBoolean(VSYNC, true)

    fun setVsync(ctx: Context, on: Boolean) {
        prefs(ctx).edit().putBoolean(VSYNC, on).apply()
        for (r in renderers) r.send(GpuService.SET_VSYNC, Bundle().apply { putBoolean("vsync", on) })
    }

    fun setFrameRate(hz: Float) {
        frameRate = hz
        for (r in renderers) r.send(GpuService.SET_FRAME_RATE, Bundle().apply { putFloat("frameRate", hz) })
    }

    @Volatile private var boost = true

    /** Whether the games renderer may ask for faster cores for a frame's threads. Not while frames are capped. */
    fun setBoost(on: Boolean) {
        if (on == boost) return
        boost = on
        for (r in renderers) r.send(GpuService.SET_BOOST, Bundle().apply { putBoolean("boost", on) })
    }

    const val FAST_CORES = "fastCores"

    /** "Use the fastest cores for games": the games renderer pins its frame threads. Off by default. */
    fun fastCores(ctx: Context) = prefs(ctx).getBoolean(FAST_CORES, false)

    fun setFastCores(ctx: Context, on: Boolean) {
        prefs(ctx).edit().putBoolean(FAST_CORES, on).apply()
        games.send(GpuService.SET_PIN, Bundle().apply { putBoolean("pin", on) })
    }

    const val FAST_SUBMIT_CORE = "fastSubmitCore"

    /** Experimental: pins native Vulkan's channel thread and DXVK's vkQueueSubmit worker to the fastest CPU core. */
    fun fastSubmitCore(ctx: Context) = prefs(ctx).getBoolean(FAST_SUBMIT_CORE, false)

    fun setFastSubmitCore(ctx: Context, on: Boolean) {
        prefs(ctx).edit().putBoolean(FAST_SUBMIT_CORE, on).apply()
        for (r in renderers) r.send(GpuService.SET_SUBMIT_PIN, Bundle().apply { putBoolean("pin", on) })
    }

    @Volatile private var hudMode = 0

    /** Live toggle for DXVK's native Vulkan HUD on game frames. */
    fun setHud(ctx: Context, on: Boolean) {
        hudMode = if (on) 1 else 0
        for (r in renderers) r.send(GpuService.SET_HUD, Bundle().apply { putInt("hud", hudMode) })
    }

    /** Debug-only route marker; the caller is compiled only in the debug source set. */
    @Synchronized fun setDebugGameTint(enabled: Boolean, target: String = "under") {
        require(target == "under" || target == "over" || target == "both")
        debugGameTintEnabled = enabled
        debugGameTintTarget = target
        updateDebugGameTint()
    }

    private fun removeDebugTintLayer(layer: DebugTintLayer?) {
        if (layer == null) return
        runCatching { SurfaceControl.Transaction().setVisibility(layer.control, false).apply() }
        runCatching { layer.surface.release() }
        runCatching { layer.control.release() }
    }

    private fun createDebugTintLayer(parent: SurfaceControl, name: String): DebugTintLayer? = runCatching {
        val w = layerWidth.coerceAtLeast(1)
        val h = layerHeight.coerceAtLeast(1)
        val sc = SurfaceControl.Builder()
            .setName(name)
            .setParent(parent)
            .setBufferSize(w, h)
            .setFormat(PixelFormat.RGBA_8888)
            .setOpaque(false)
            .setHidden(true)
            .build()
        val surface = Surface(sc)
        try {
            val canvas = surface.lockCanvas(null)
            canvas.drawColor(Color.argb(72, 255, 0, 0))
            surface.unlockCanvasAndPost(canvas)
            SurfaceControl.Transaction().setLayer(sc, 10_000).setVisibility(sc, true).apply()
        } catch (e: Throwable) {
            surface.release()
            sc.release()
            throw e
        }
        DebugTintLayer(parent, sc, surface, w, h)
    }.onFailure { Log.w(TAG, "could not create debug tint layer $name", it) }.getOrNull()

    @Synchronized private fun updateDebugGameTint() {
        fun update(parent: SurfaceControl?, name: String, old: DebugTintLayer?): DebugTintLayer? {
            if (!debugGameTintEnabled || parent == null || layerWidth <= 0 || layerHeight <= 0) {
                removeDebugTintLayer(old)
                return null
            }
            if (old?.parent === parent && old.width == layerWidth && old.height == layerHeight) return old
            removeDebugTintLayer(old)
            return createDebugTintLayer(parent, name)
        }
        debugTintUnder = update(gameUnder.takeIf { debugGameTintTarget == "under" || debugGameTintTarget == "both" },
            "hyperwin-debug-game-under-tint", debugTintUnder)
        debugTintOver = update(gameOver.takeIf { debugGameTintTarget == "over" || debugGameTintTarget == "both" },
            "hyperwin-debug-game-over-tint", debugTintOver)
    }

    /** Debug ADB inspection after a lazy DXVK load, from inside each renderer's own process. */
    fun dumpVulkanMappings() {
        for (r in renderers) r.send(GpuService.DUMP_VK_MAPS)
    }

    /**
     * One renderer process. The desktop one serves the rings, DWM and the screen driver. It hands
     * every other Direct3D program to the games one, so a game that crashes its process leaves the
     * desktop drawing. Each is told the other's messenger and talks to it straight.
     */
    private class Renderer(val cls: Class<out GpuService>, val games: Boolean) {
        var service: Messenger? = null
        var bound = false

        fun send(what: Int, data: Bundle? = null) {
            val m = service ?: return
            runCatching { m.send(Message.obtain(null, what).apply { data?.let { this.data = it } }) }
        }

        fun layerBundle() = Bundle().apply {
            if (games) {
                putParcelable("layer", gameOver)
                putParcelable("underLayer", gameUnder)
                putParcelable("d3dLayer", d3dLayer)
            } else {
                putParcelable("layer", layer)
                putParcelable("pointerLayer", pointer)
            }
            putInt("layerWidth", layerWidth)
            putInt("layerHeight", layerHeight)
            putFloat("frameRate", frameRate)
            putBoolean("boost", boost)
        }

        val connection = object : ServiceConnection {
            override fun onServiceConnected(name: ComponentName, binder: IBinder) {
                val w = window ?: return
                val c = ctx ?: return
                service = Messenger(binder)
                if (!games) {
                    val staleFlag = w.withBuffer { WindowBridge.nativeScanoutVisible(it) } == true
                    w.withBuffer { WindowBridge.nativeClearScanoutVisible(it) }
                    onScanoutHidden?.invoke()
                    Log.i(TAG, "desktop renderer connected; cleared scanout handoff flag (was=$staleFlag)")
                }
                send(GpuService.START, layerBundle().apply {
                    putParcelable("window", w.memory)
                    putParcelable("heap", w.heap)
                    putInt("width", width)
                    putInt("height", height)
                    putBundle("env", env(c, games).apply { if (games) putString("HWGPU_ROLE", "games") })
                    putBoolean("windowsLocked", windowsLocked)
                    putBoolean("vsync", vsync(c))
                    putBoolean("pin", games && fastCores(c))
                    putBoolean("submitPin", fastSubmitCore(c))
                    putInt("hud", hudMode)
                })
                introduce()
                if (!games) running = true
                Log.i(TAG, "${if (games) "games" else "desktop"} renderer process connected: ${if (games) describe(c) else "Phone default (no add-ons)"}")
            }

            override fun onServiceDisconnected(name: ComponentName) {
                // Died, most likely in the driver. The system would start it again only after a growing
                // delay, so bind afresh at once; Windows programs waiting on the GPU then get errors
                // instead of hanging.
                service = null
                if (games) {
                    // The desktop drops the channels it had handed over, and keeps drawing.
                    resetGamesState()
                    Log.w(TAG, "games renderer process ended, starting another")
                } else {
                    running = false
                    // Its last frame would stay up over the desktop; the next renderer shows the layer
                    // again with its first frame.
                    hideLayer()
                    Log.w(TAG, "renderer process ended, starting another")
                }
                Handler(Looper.getMainLooper()).postDelayed({ if (window != null) { unbind(); bind() } }, 500)
            }

            override fun onBindingDied(name: ComponentName) {
                if (window != null) { unbind(); bind() }
            }
        }

        fun bind() {
            val c = ctx ?: return
            if (bound) return
            bound = c.bindService(Intent(c, cls), connection, Context.BIND_AUTO_CREATE or Context.BIND_IMPORTANT)
            if (!bound) Log.e(TAG, "could not start the ${if (games) "games " else ""}renderer process")
        }

        fun unbind() {
            if (!bound) return
            bound = false
            service = null
            runCatching { ctx?.unbindService(connection) }
        }
    }

    private val desktop = Renderer(GpuService::class.java, false)
    private val games = Renderer(GameGpuService::class.java, true)
    private val renderers = listOf(desktop, games)

    /** Tells each renderer where the other one is, or that it is gone. */
    private fun introduce() {
        desktop.send(GpuService.PEER, Bundle().apply { putParcelable("peer", games.service) })
        games.send(GpuService.PEER, Bundle().apply { putParcelable("peer", desktop.service) })
    }

    /** The layers scanout and HwD3D frames go on and the size they cover, or nulls when the view
     *  has none. Games draw under the desktop when windowed, and over it when full screen. */
    fun setLayer(sc: SurfaceControl?, d3d: SurfaceControl?, under: SurfaceControl?, over: SurfaceControl?,
                 pointerLayer: SurfaceControl?, width: Int, height: Int) {
        val sameLayer = sc != null && sc === layer
        val changed = sc !== layer
        pointer = pointerLayer
        layer = sc
        d3dLayer = d3d
        gameUnder = under
        gameOver = over
        layerWidth = width
        layerHeight = height
        if (changed) {
            Log.i(TAG, "layer ${if (sc != null) "set (${width}x${height})" else "cleared"} (renderers connected=${renderers.count { it.service != null }})")
        }
        updateDebugGameTint()
        for (r in renderers) r.send(if (sameLayer) GpuService.LAYER_SIZE else GpuService.LAYER, r.layerBundle())
    }

    /** Clears the global layer only if it is still [expected] (a dying display must not clobber a newer one). */
    fun clearLayer(expected: SurfaceControl) {
        if (layer !== expected) {
            Log.i(TAG, "layer clear ignored (stale display; current=${layer != null})")
            return
        }
        setLayer(null, null, null, null, null, 0, 0)
    }

    @Volatile var onRecreateGameContainers: (() -> Unit)? = null

    fun updateGameContainers(under: SurfaceControl?, over: SurfaceControl?) {
        gameUnder = under
        gameOver = over
        updateDebugGameTint()
        games.send(GpuService.LAYER, games.layerBundle())
    }

    private fun resetGamesState() {
        desktop.send(GpuService.GAMES_DIED)
        introduce()
        hideGameLayers()
        onRecreateGameContainers?.invoke()
    }

    private fun hideGameLayers() {
        d3dLayer?.let { sc -> runCatching { SurfaceControl.Transaction().setVisibility(sc, false).apply() } }
    }

    /** Takes the GPU's frame off the screen, for when nobody will replace it (renderer or VM gone). */
    fun hideLayer() {
        for (sc in listOfNotNull(layer, pointer)) runCatching { SurfaceControl.Transaction().setVisibility(sc, false).apply() }
        hideGameLayers()
        window?.withBuffer { WindowBridge.nativeClearScanoutVisible(it) }
        onScanoutHidden?.invoke()
    }

    fun start(context: Context, window: AvfPlan.SharedWindow, width: Int, height: Int) {
        ctx = context.applicationContext
        this.window = window
        this.width = width
        this.height = height
        desktop.bind()
        games.bind()
    }

    fun stop() {
        hideLayer()
        window = null
        for (r in renderers) r.unbind()
        running = false
    }

    /** Game driver/DXVK settings are per-game; keep DWM's renderer and last valid desktop frame alive. */
    fun restartGames() {
        if (window == null) return
        games.unbind()
        resetGamesState()
        games.bind()
    }

    // ---- layers added from files: Vulkan wrappers (gpu/host/icd/wrap.cpp's chain), such as another MaliVK ----

    /** One added layer: files/layers/<name>/<library> and layer.json (name, version, sha1). */
    data class Layer(
        val library: String,
        val file: File,
        val name: String,
        val version: String,
        val sha1: String,
        val manifestFile: File? = null,
        /** A standard Vulkan layer (loaded through its manifest), not one of HyperWin's wrappers. */
        val standard: Boolean = false,
    )

    private const val LAYER_MAX = 64L shl 20
    private val RESERVED_LIBS = setOf("libvulkan.so", "libvulkan_passthrough.so", "libvulkan_vkcap.so", "libvulkan_fsr1.so", "libbcn_layer.so")

    private fun layersDir(ctx: Context) = File(ctx.filesDir, "layers").apply { mkdirs() }

    fun layers(ctx: Context): List<Layer> = layersDir(ctx).listFiles { f -> f.isDirectory && !f.name.startsWith(".") }.orEmpty()
        .sortedBy { it.name }.mapNotNull { d ->
            val meta = runCatching { org.json.JSONObject(File(d, "layer.json").readText()) }.getOrNull() ?: return@mapNotNull null
            val file = File(d, d.name + ".so").takeIf { it.isFile } ?: return@mapNotNull null
            Layer(file.name, file, meta.optString("name", d.name), meta.optString("version"),
                meta.optString("sha1"), File(d, "manifest.json").takeIf { it.isFile }, meta.optBoolean("standard"))
        }

    /** The added layer that stands for stack entry [e], if any. */
    fun layerFor(ctx: Context, e: Entry): Layer? = e.library?.let { name -> layers(ctx).firstOrNull { it.library == name } }

    fun removeLayer(ctx: Context, library: String) {
        File(layersDir(ctx), library.removeSuffix(".so")).deleteRecursively()
        saveStack(ctx, stack(ctx))
    }

    /** A wrapper may take libbcn_layer.so from its own folder (wrap.cpp): the app's is linked there. */
    private fun layerPath(ctx: Context, layer: Layer): String {
        val bcn = File(ctx.applicationInfo.nativeLibraryDir, "libbcn_layer.so")
        val link = File(layer.file.parentFile, "libbcn_layer.so")
        if (bcn.isFile && !link.isFile) runCatching { link.delete(); android.system.Os.symlink(bcn.absolutePath, link.absolutePath) }
        return layer.file.absolutePath
    }

    private fun displayName(ctx: Context, uri: Uri): String =
        ctx.contentResolver.query(uri, null, null, null, null)?.use { c ->
            if (c.moveToFirst()) c.getString(c.getColumnIndexOrThrow(android.provider.OpenableColumns.DISPLAY_NAME)) else null
        } ?: uri.lastPathSegment ?: "file"

    private fun readLimited(input: InputStream): ByteArray? {
        val out = java.io.ByteArrayOutputStream()
        val buf = ByteArray(1 shl 16)
        while (true) {
            val n = input.read(buf)
            if (n < 0) return out.toByteArray()
            out.write(buf, 0, n)
            if (out.size() > LAYER_MAX) return null
        }
    }

    /** The names an arm64 shared library exports, or null when [bytes] is not one. */
    private fun arm64Exports(bytes: ByteArray): Set<String>? = runCatching {
        val b = java.nio.ByteBuffer.wrap(bytes).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        // ELF magic, 64-bit, little endian, ET_DYN, EM_AARCH64
        if (b.getInt(0) != 0x464c457f || bytes[4].toInt() != 2 || bytes[5].toInt() != 1 ||
            b.getShort(16).toInt() != 3 || b.getShort(18).toInt() != 183) return null
        val shoff = b.getLong(40).toInt()
        val shent = b.getShort(58).toInt() and 0xffff
        val shnum = b.getShort(60).toInt() and 0xffff
        val names = mutableSetOf<String>()
        for (i in 0 until shnum) {
            val sh = shoff + i * shent
            if (b.getInt(sh + 4) != 11) continue  // SHT_DYNSYM
            val off = b.getLong(sh + 24).toInt()
            val size = b.getLong(sh + 32).toInt()
            val str = b.getLong(shoff + b.getInt(sh + 40) * shent + 24).toInt()
            for (s in off until off + size step 24) {
                if ((b.getShort(s + 6).toInt() and 0xffff) == 0) continue  // undefined: imported, not exported
                var at = str + b.getInt(s)
                val start = at
                while (bytes[at] != 0.toByte()) at++
                names += String(bytes, start, at - start, Charsets.US_ASCII)
            }
        }
        names
    }.getOrNull()

    /** True for a wrapper: it reads HWGPU_VK_CHAIN to find the next link. */
    private fun isWrapper(bytes: ByteArray): Boolean {
        val key = "HWGPU_VK_CHAIN".toByteArray()
        outer@ for (i in 0..bytes.size - key.size) {
            for (j in key.indices) if (bytes[i + j] != key[j]) continue@outer
            return true
        }
        return false
    }

    /**
     * Whether an added file is a layer rather than a driver: it holds a wrapper (reads HWGPU_VK_CHAIN) with no Android
     * HAL entry (HMI), which a driver may have. One button adds both; this picks which.
     */
    fun isLayerFile(ctx: Context, uri: Uri): Boolean {
        fun wrapper(so: ByteArray) = isWrapper(so) && arm64Exports(so)?.contains("HMI") != true
        val bytes = ctx.contentResolver.openInputStream(uri)?.use { readLimited(it) } ?: return false
        if (bytes.size <= 4 || bytes[0] != 0x50.toByte() || bytes[1] != 0x4b.toByte()) return wrapper(bytes)
        // A zip with a layer manifest is a layer too: a standard one need not be a wrapper.
        ZipInputStream(bytes.inputStream()).use { zip ->
            while (true) {
                val e = zip.nextEntry ?: return false
                if (e.isDirectory) continue
                if (e.name.endsWith(".so") && readLimited(zip)?.let { wrapper(it) } == true) return true
                if (e.name.endsWith(".json") && readLimited(zip)?.let { standardManifest(it) } != null) return true
            }
        }
    }

    /** The manifest of a standard Vulkan layer: a "layer" object that names its library. */
    private fun standardManifest(bytes: ByteArray): org.json.JSONObject? = runCatching {
        org.json.JSONObject(bytes.decodeToString())
            .takeIf { it.optJSONObject("layer")?.optString("library_path").orEmpty().isNotEmpty() }
    }.getOrNull()

    /**
     * Copies a Vulkan layer in: a .so, or a .zip holding one (with an optional meta.json: name, version). Its file name
     * is its role: the app's own library name (libvulkan_malivk.so, ...) takes that one's place; another name adds a
     * layer of its own. Returns its stack id, or one line saying why not.
     */
    fun importLayer(ctx: Context, uri: Uri): Pair<String?, String?> {
        val shown = displayName(ctx, uri)
        val bytes = ctx.contentResolver.openInputStream(uri)?.use { readLimited(it) } ?: return null to "That file could not be read."
        var library = File(shown).name
        var so = bytes
        var meta: org.json.JSONObject? = null
        var manifestBytes: ByteArray? = null
        if (bytes.size > 4 && bytes[0] == 0x50.toByte() && bytes[1] == 0x4b.toByte()) {
            val found = linkedMapOf<String, ByteArray>()
            ZipInputStream(bytes.inputStream()).use { zip ->
                while (true) {
                    val e = zip.nextEntry ?: break
                    val base = e.name.substringAfterLast('/')
                    if (e.isDirectory) continue
                    if (base == "meta.json") meta = runCatching { org.json.JSONObject(zip.readBytes().decodeToString()) }.getOrNull()
                    else if (base.endsWith(".json", ignoreCase = true)) {
                        val candidate = readLimited(zip) ?: return null to "That zip is too big."
                        val isManifest = runCatching {
                            org.json.JSONObject(candidate.decodeToString()).optJSONObject("layer") != null
                        }.getOrDefault(false)
                        if (isManifest) manifestBytes = if (manifestBytes == null) candidate else null
                    }
                    else if (base.endsWith(".so")) found[base] = readLimited(zip) ?: return null to "That zip is too big."
                }
            }
            val pick = found.keys.filter { it.startsWith("libvulkan_") }.ifEmpty { found.keys.toList() }
            if (pick.size != 1) return null to if (pick.isEmpty()) "That zip has no .so file." else "That zip holds more than one layer."
            library = pick[0]
            so = found.getValue(library)
        }
        if (!Regex("[A-Za-z0-9._-]+\\.so").matches(library)) return null to "A layer is a .so file."
        if (library in RESERVED_LIBS) return null to "$library is a name the app keeps for itself."
        if (drivers(ctx).any { it.name == library }) return null to "A driver file already has the name $library."
        val exports = arm64Exports(so) ?: return null to "That is not an arm64 Android library."
        // Either one of HyperWin's wrappers, or a standard layer described by a manifest in the zip.
        val standard = if (isWrapper(so)) null else manifestBytes?.let { standardManifest(it) }
        if (standard == null) {
            if ("vk_icdGetInstanceProcAddr" !in exports) return null to "That library has no vk_icdGetInstanceProcAddr."
            if (!isWrapper(so)) return null to "That library does not follow HyperWin's layer chain."
        } else {
            val layer = standard.getJSONObject("layer")
            val functions = layer.optJSONObject("functions")
            for (name in listOf("vkGetInstanceProcAddr", "vkGetDeviceProcAddr")) {
                val symbol = functions?.optString(name)?.ifEmpty { null } ?: name
                if (symbol !in exports) return null to "That layer library does not export $symbol."
            }
            // Stored under this name, whatever the manifest called it. No "./": the text written back escapes slashes,
            // and the wrapper reads the value as it stands.
            layer.put("library_path", library)
            manifestBytes = standard.toString().toByteArray()
        }
        val sha1 = java.security.MessageDigest.getInstance("SHA-1").digest(so).joinToString("") { "%02x".format(it) }
        val stem = library.removeSuffix(".so")
        val tmp = File(layersDir(ctx), ".incoming").apply { deleteRecursively(); mkdirs() }
        File(tmp, library).apply { writeBytes(so); setReadOnly() }
        File(tmp, "layer.json").writeText(org.json.JSONObject()
            .put("name", meta?.optString("name")?.ifEmpty { null } ?: stem)
            .put("version", meta?.optString("version") ?: "")
            .put("sha1", sha1)
            .put("standard", standard != null).toString())
        manifestBytes?.let { File(tmp, "manifest.json").writeBytes(it) }
        val dest = File(layersDir(ctx), stem)
        dest.deleteRecursively()
        if (!tmp.renameTo(dest)) return null to "The layer could not be stored."
        val id = LAYER_LIBS.entries.firstOrNull { it.value == library }?.key ?: (ADDED + library)
        saveStack(ctx, stack(ctx).map { if (it.id == id) it.copy(on = true) else it })
        return id to null
    }

    fun driverDir(ctx: Context) = File(ctx.filesDir, "drivers").apply { mkdirs() }

    /** Vulkan drivers added from files, such as Turnip builds for Adreno GPUs. */
    fun drivers(ctx: Context) = driverDir(ctx).listFiles { f -> f.name.endsWith(".so") }.orEmpty().sortedBy { it.name }

    /**
     * Copies a driver in: a .so, or a .zip holding one (the AdrenoTools layout, where meta.json's
     * libraryName names it). Returns the file name, or null when there was no driver in it.
     */
    fun importDriver(ctx: Context, uri: Uri): String? {
        val name = ctx.contentResolver.query(uri, null, null, null, null)?.use { c ->
            if (c.moveToFirst()) c.getString(c.getColumnIndexOrThrow(android.provider.OpenableColumns.DISPLAY_NAME)) else null
        } ?: uri.lastPathSegment ?: "driver"
        val dir = driverDir(ctx)
        if (name.endsWith(".so")) {
            val out = File(dir, File(name).name)
            ctx.contentResolver.openInputStream(uri)!!.use { i -> out.outputStream().use { i.copyTo(it) } }
            return out.name
        }
        // A zip: read meta.json first if present, else take the first .so.
        var wanted: String? = null
        ZipInputStream(ctx.contentResolver.openInputStream(uri)!!).use { z ->
            generateSequence { z.nextEntry }.firstOrNull { it.name.endsWith("meta.json") }?.let {
                wanted = Regex("\"libraryName\"\\s*:\\s*\"([^\"]+)\"").find(z.readBytes().decodeToString())?.groupValues?.get(1)
            }
        }
        ZipInputStream(ctx.contentResolver.openInputStream(uri)!!).use { z ->
            val entry = generateSequence { z.nextEntry }.firstOrNull { e ->
                !e.isDirectory && e.name.endsWith(".so") && (wanted == null || File(e.name).name == wanted)
            } ?: return null
            val base = name.removeSuffix(".zip").replace(Regex("[^A-Za-z0-9._-]"), "_")
            val out = File(dir, "$base.so")
            out.outputStream().use { z.copyTo(it) }
            return out.name
        }
    }

    /** "Vortek over Phone default": the layers that are on, top first, then the driver. */
    fun describe(ctx: Context): String {
        val on = stack(ctx).filter { it.on }
        val layers = on.filter { it.isLayer }.joinToString(" + ") { it.label }
        val driver = on.first { !it.isLayer }.label
        return if (layers.isEmpty()) driver else "$layers over $driver"
    }

    /** Where the driver wrapper keeps compiled shaders, one cache file per driver and game. */
    fun shaderCacheDir(ctx: Context) = File(ctx.cacheDir, "shaders")

    /** Per-game caches plus the legacy Shared cache for programs without a reported Windows path. */
    fun shaderCacheEntries(ctx: Context): List<ShaderCacheEntry> {
        val root = shaderCacheDir(ctx)
        val entries = mutableListOf<ShaderCacheEntry>()
        fun cacheBytes(dir: File): Long = dir.walkTopDown().filter { it.isFile && shaderCacheFileName.matches(it.name) }
            .sumOf { it.length() }

        val sharedBytes = root.listFiles()?.filter { it.isFile && shaderCacheFileName.matches(it.name) }?.sumOf { it.length() } ?: 0L
        if (sharedBytes > 0) entries += ShaderCacheEntry("shared", "Shared", sharedBytes, shared = true)

        File(root, "games").listFiles()?.filter { it.isDirectory && it.name.matches(Regex("[0-9a-f]{64}")) }
            ?.forEach { dir ->
                val bytes = cacheBytes(dir)
                if (bytes == 0L) return@forEach
                val info = File(File(ctx.filesDir, "games"), dir.name)
                val name = runCatching { File(info, "name").takeIf { it.length() in 1L..256L }?.readText() }
                    .getOrNull()?.trim()?.takeIf { it.isNotEmpty() }
                    ?: runCatching { File(info, "path").readText().substringAfterLast('\\').substringAfterLast('/') }
                        .getOrNull()?.takeIf { it.isNotEmpty() }
                    ?: dir.name
                entries += ShaderCacheEntry(dir.name, name, bytes, shared = false)
            }
        return entries.sortedWith(compareByDescending<ShaderCacheEntry> { it.bytes }.thenBy { it.shared })
    }

    /** Summary includes every per-game cache and the Shared cache. */
    fun shaderCacheSummary(ctx: Context): String? {
        val entries = shaderCacheEntries(ctx)
        if (entries.isEmpty()) return null
        val mb = entries.sumOf { it.bytes } / (1 shl 20)
        val size = if (mb > 0) "$mb MB" else "under 1 MB"
        val games = entries.count { !it.shared }
        val shared = entries.any { it.shared }
        val parts = mutableListOf(size)
        if (games > 0) parts += "$games ${if (games == 1) "game" else "games"}"
        if (shared) parts += "Shared"
        return parts.joinToString(" · ")
    }

    /** Deletes one cache. Call only while Windows is off so a renderer cannot write it back. */
    fun deleteShaderCache(ctx: Context, id: String): Boolean {
        val root = shaderCacheDir(ctx)
        if (id == "shared") {
            var ok = true
            root.listFiles()?.filter { it.isFile && (shaderCacheFileName.matches(it.name) ||
                shaderCacheTempName.matches(it.name) || it.name == "stats.txt") }
                ?.forEach { if (it.exists() && !it.delete()) ok = false }
            return ok
        }
        if (!id.matches(Regex("[0-9a-f]{64}"))) return false
        val dir = File(File(root, "games"), id)
        return !dir.exists() || dir.deleteRecursively()
    }

    /** Deletes only our pipeline-cache files and preserves DXVK caches/logs in the same XDG folder. */
    fun clearShaderCache(ctx: Context): Boolean {
        val root = shaderCacheDir(ctx)
        var ok = true
        root.listFiles()?.forEach { file ->
            if (file.isFile && (shaderCacheFileName.matches(file.name) ||
                    shaderCacheTempName.matches(file.name) || file.name == "stats.txt")) {
                if (!file.delete()) ok = false
            } else if (file.isDirectory && file.name == "games") {
                file.listFiles()?.filter { it.isDirectory && it.name.matches(Regex("[0-9a-f]{64}")) }
                    ?.forEach { game -> if (!game.deleteRecursively()) ok = false }
            }
        }
        return ok
    }

    /** Vulkan wrapper and driver environment used by the direct HwD3D channel. */
    private fun env(ctx: Context, games: Boolean): Bundle {
        val on = if (games) stack(ctx).filter { it.on } else emptyList()
        val layers = on.filter { it.isLayer }.map { it.library!! }.toMutableList()
        // Triggered Vulkan capture: when debug.hwgpu.vkcap names a game (e.g. "borderlands"),
        // insert libvulkan_vkcap.so at the top of the chain (right below DXVK, above MaliVK).
        val vkcap = if (games) runCatching {
            Class.forName("android.os.SystemProperties").getMethod("get", String::class.java, String::class.java)
                .invoke(null, "debug.hwgpu.vkcap", "") as String
        }.getOrDefault("") else ""
        if (vkcap.isNotEmpty()) layers.add(0, "libvulkan_vkcap.so")
        val driver = if (games) on.first { !it.isLayer }.id.let { if (it == PHONE) null else File(driverDir(ctx), it) } else null
        return Bundle().apply {
            // The Vulkan wrapper opens the next one in the chain
            // in HWGPU_VK_CHAIN, and the last opens HWGPU_VK_DRIVER, or the phone's libvulkan.so.
            // With no layers the plain wrapper still goes in, for the shader cache it keeps.
            // Each wrapper finds the next by its own file name, so a name is in the chain once, and never under the
            // driver's name (it would open itself). A layer added from a file takes the place of the app's own.
            val added = if (games) layers(ctx).associateBy { it.library } else emptyMap()
            // Standard layers are not links of the chain: the bottom wrapper loads them from their manifests.
            val standard = layers.mapNotNull { added[it]?.takeIf { l -> l.standard }?.manifestFile?.absolutePath }
            if (standard.isNotEmpty()) putString("HWGPU_VK_APP_LAYERS", standard.joinToString(":"))
            val chain = layers.distinct().filter { added[it]?.standard != true }.filter { name ->
                (name != driver?.name).also { if (!it) Log.e(TAG, "layer $name has the driver's file name; left out of the chain") }
            }
            if (chain.isNotEmpty()) {
                val paths = chain.map { name ->
                    added[name]?.let { layerPath(ctx, it) } ?: bundledLibraryPath(ctx, name, if (games) "games" else "desktop")
                }
                putString("ANDROID_EMU_VK_LOADER_PATH", paths.first())
                putString("HWGPU_VK_CHAIN", paths.joinToString(":"))
            } else {
                putString("ANDROID_EMU_VK_LOADER_PATH", bundledLibraryPath(ctx, "libvulkan_passthrough.so", if (games) "games" else "desktop"))
            }
            // The game renderer must never silently load a different Vulkan stack if its selected
            // wrapper cannot be opened. The desktop renderer remains on Android's stock driver.
            if (games) {
                putString("HWGPU_VK_STRICT", "1")
                // OpenGL selection is scoped to :games, never DWM's desktop renderer.
                putString("HWGPU_OPENGL_BACKEND", openGlBackend(ctx))
                val openGlIcd = runCatching {
                    Class.forName("android.os.SystemProperties").getMethod("get", String::class.java, String::class.java)
                        .invoke(null, "debug.hwgpu.opengl_icd", "") as String
                }.getOrDefault("")
                if (openGlIcd.isNotEmpty()) putString("HWGPU_OPENGL_ICD", openGlIcd)
                writeFsrLive(ctx)
                putString("HWGPU_FSR_LIVE", fsrLiveFile(ctx).absolutePath)
            }
            // The DXVK HwD3D draws Direct3D with: the shipped one is found by name, an added one by folder.
            val dxvk = dxvkChoice(ctx)
            if (games && dxvk != DXVK_SHIPPED) putString("HWD3D_DXVK_DIR", File(dxvkDir(ctx), dxvk).absolutePath)
            // Compiled shaders, kept between runs by the bottom wrapper (shader-cache/README.md).
            putString("HWGPU_VK_CACHE_DIR", shaderCacheDir(ctx).absolutePath)
            putString("HWGPU_GAME_INFO_DIR", File(ctx.filesDir, "games").absolutePath)
            // Touched while Windows' screen reaches the scanout layer; DisplayWatchdog reads its time.
            putString("HWGPU_SCREEN_FLAG", DisplayWatchdog.flagFile(ctx).absolutePath)
            if (driver != null) putString("HWGPU_VK_DRIVER", driver.absolutePath)
            if (games) on.filter { it.isLayer }.forEach { entry ->
                LayerSettings.environment(ctx, entry).forEach { (name, value) -> putString(name, value) }
            }
            // adb shell setprop log.tag.hwgpu DEBUG: the server logs every guest request.
            if (Log.isLoggable("hwgpu", Log.DEBUG)) putString("HWGPU_TRACE", "1")
        }
    }

}

/** The renderer process. It lives while the app is bound to it, and exits when unbound. */
open class GpuService : Service() {
    companion object {
        const val START = 1
        const val LAYER = 2       // a new scanout layer, or none
        const val LAYER_SIZE = 3  // the same layer, another size
        const val SET_VSYNC = 4
        const val PEER = 5        // the other renderer's messenger, or none
        const val ADOPT = 6       // games: serve this channel the desktop read the program of
        const val SET_HOLE = 7    // desktop: where a windowed game shows through
        const val GAMES_DIED = 8  // desktop: the games renderer ended
        const val SET_FRAME_RATE = 9
        const val DUMP_VK_MAPS = 10 // debug builds: list this renderer's currently loaded Vulkan libraries
        const val SET_BOOST = 11    // games: faster cores for a frame's threads allowed, or not (HwGpu.setBoost)
        const val SET_PIN = 12      // games: the "fastest cores" switch (HwGpu.setFastCores)
        const val SET_HUD = 13      // games: native DXVK HUD on/off (HwGpu.setHud)
        const val SET_SUBMIT_PIN = 14 // games: experimental DXVK submit-thread pin
        const val SESSION_LOCK = 15
        private const val TAG = "HwGpu"
        /** Legacy stream-renderer flags retained in the JNI ABI. */
        private const val USE_SURFACELESS = 1 shl 3
        private const val USE_VK = 1 shl 5
    }

    private var memory: SharedMemory? = null
    // Held for the life of the process: the mapping goes away when its buffer is collected.
    private var mapped: java.nio.ByteBuffer? = null
    private var heapMemory: SharedMemory? = null
    private var mappedHeap: java.nio.ByteBuffer? = null
    private var started = false
    private val peerLock = Object()
    @Volatile private var peer: Messenger? = null

    private fun logVulkanMappings(stage: String) {
        if (applicationInfo.flags and android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE == 0) return
        val paths = runCatching {
            File("/proc/self/maps").useLines { lines ->
                lines.mapNotNull { line ->
                    val path = line.substringAfterLast(' ', "")
                    val lower = path.lowercase()
                    path.takeIf { lower.contains("vulkan") || lower.contains("malivk") || lower.contains("vortek") ||
                        lower.contains("turnip") || lower.contains("panvk") || lower.contains("bcn") }
                }.distinct().toList()
            }
        }.getOrDefault(emptyList())
        val libraries: List<String> = runCatching { nativeLoadedLibraries().filter { path ->
            val lower = path.lowercase()
            lower.contains("vulkan") || lower.contains("malivk") || lower.contains("base.apk")
        } }.getOrDefault(emptyList())
        val loader = System.getenv("ANDROID_EMU_VK_LOADER_PATH") ?: "<unset>"
        val chain = System.getenv("HWGPU_VK_CHAIN") ?: "<unset>"
        Log.i(TAG, "Vulkan mappings $stage role=${System.getenv("HWGPU_ROLE") ?: "desktop"} envLoader=$loader chain=$chain " +
            "maps=${paths.joinToString(" | ").ifEmpty { "none" }} loaded=${libraries.joinToString(" | ").ifEmpty { "none" }}")
    }

    private val messenger = Messenger(Handler(Looper.getMainLooper()) { msg ->
        when (msg.what) {
            START -> if (!started) start(msg.data)
            LAYER -> if (started) setLayer(msg.data)
            LAYER_SIZE -> if (started) nativeSetLayerSize(msg.data.getInt("layerWidth"), msg.data.getInt("layerHeight"))
            SET_VSYNC -> if (started) nativeSetVsync(msg.data.getBoolean("vsync", true))
            SET_FRAME_RATE -> if (started) nativeSetFrameRate(msg.data.getFloat("frameRate", 0f))
            SET_BOOST -> if (started) nativeSetBoost(msg.data.getBoolean("boost", true))
            SET_PIN -> if (started) nativeSetPin(msg.data.getBoolean("pin", false))
            SET_HUD -> if (started) nativeSetHud(msg.data.getInt("hud", 0))
            SET_SUBMIT_PIN -> if (started) nativeSetSubmitPin(msg.data.getBoolean("pin", false))
            SESSION_LOCK -> if (started) nativeSetSessionLocked(msg.data.getBoolean("locked", true))
            DUMP_VK_MAPS -> if (started) logVulkanMappings("debug-request")
            PEER -> synchronized(peerLock) {
                peer = msg.data.getParcelable("peer", Messenger::class.java)
                peerLock.notifyAll()
            }
            ADOPT -> if (started) msg.data.let { d ->
                if (!nativeAdopt(d.getInt("slot"), d.getInt("generation"), d.getString("exe") ?: "", d.getString("conf") ?: ""))
                    Log.e(TAG, "could not take channel ${d.getInt("slot")}")
            }
            SET_HOLE -> if (started) msg.data.let { d ->
                nativeSetHole(d.getBoolean("on"), d.getInt("l"), d.getInt("t"), d.getInt("r"), d.getInt("b"))
            }
            GAMES_DIED -> if (started) nativeGamesDied()
        }
        true
    })

    private fun start(data: Bundle) {
        val shm = data.getParcelable("window", SharedMemory::class.java) ?: return
        val env = data.getBundle("env")
        env?.let { values -> values.keySet().forEach { android.system.Os.setenv(it, values.getString(it), true) } }
        if (applicationInfo.flags and android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE != 0) {
            val keys = listOf("ANDROID_EMU_VK_LOADER_PATH", "HWGPU_VK_CHAIN", "HWGPU_VK_DRIVER", "HWGPU_VK_STRICT", "HWD3D_DXVK_DIR")
            Log.i(TAG, "renderer Vulkan env role=${env?.getString("HWGPU_ROLE") ?: "desktop"}: " +
                keys.mapNotNull { key -> env?.getString(key)?.let { "$key=$it" } }.joinToString(" "))
        }
        val loaded = runCatching {
            System.loadLibrary("hwgpu")
        }.onFailure { Log.e(TAG, "GPU service library missing from this build", it) }.isSuccess
        if (!loaded) return
        logVulkanMappings("after-load")
        memory = shm
        val map = shm.mapReadWrite().also { mapped = it }
        val heap = data.getParcelable("heap", SharedMemory::class.java)
        heapMemory = heap
        val heapMap = heap?.let { runCatching { it.mapReadWrite() }.onFailure { e -> Log.e(TAG, "GPU heap not mapped", e) }.getOrNull() }
        mappedHeap = heapMap
        val rc = nativeStart(map, heapMap, USE_VK or USE_SURFACELESS, data.getInt("width"), data.getInt("height"))
        if (rc != 0) {
            Log.e(TAG, "nativeStart failed ($rc)")
            return
        }
        logVulkanMappings("after-nativeStart")
        nativeSetCallbacks()
        started = true
        nativeSetSessionLocked(data.getBoolean("windowsLocked", true))
        nativeSetVsync(data.getBoolean("vsync", true))
        nativeSetHud(data.getInt("hud", 0))
        nativeSetSubmitPin(data.getBoolean("submitPin", false))
        setLayer(data)
        Log.i(TAG, "renderer started ${data.getInt("width")}x${data.getInt("height")}, " +
            "loader ${System.getenv("ANDROID_EMU_VK_LOADER_PATH") ?: "phone"}, driver ${System.getenv("HWGPU_VK_DRIVER") ?: "phone"}")
    }

    // HwD3D's layer and the Surface its swap chains draw into, made here so the buffers come from this process.
    private var d3dSurface: Surface? = null

    private fun setLayer(data: Bundle) {
        val sc = data.getParcelable("layer", SurfaceControl::class.java)
        val w = data.getInt("layerWidth")
        val h = data.getInt("layerHeight")
        Log.i(TAG, "renderer setLayer role=${System.getenv("HWGPU_ROLE") ?: "desktop"} hasLayer=${sc != null} ${w}x${h}")
        nativeSetLayer(sc, w, h)
        if (data.containsKey("underLayer")) nativeSetUnderLayer(data.getParcelable("underLayer", SurfaceControl::class.java))
        if (data.containsKey("pointerLayer")) nativeSetPointerLayer(data.getParcelable("pointerLayer", SurfaceControl::class.java))
        val d3d = data.getParcelable("d3dLayer", SurfaceControl::class.java)
        val surface = d3d?.let { runCatching { Surface(it) }.onFailure { e -> Log.e(TAG, "no HwD3D surface", e) }.getOrNull() }
        nativeSetD3dLayer(d3d, surface)
        d3dSurface?.release()
        d3dSurface = surface
        nativeSetFrameRate(data.getFloat("frameRate", 0f))
        nativeSetBoost(data.getBoolean("boost", true))
        // LAYER bundles carry no "pin": leave it as it is.
        if (data.containsKey("pin")) nativeSetPin(data.getBoolean("pin"))
    }

    override fun onBind(intent: Intent): IBinder = messenger.binder

    /** Desktop, from a channel thread: gives a Direct3D program's channel to the games renderer. */
    @Suppress("unused")  // called from hwgpu_jni.cpp
    private fun handoff(slot: Int, generation: Int, exe: String, conf: String): Boolean {
        val deadline = SystemClock.uptimeMillis() + 10_000L
        while (true) {
            val m = synchronized(peerLock) {
                while (peer == null) {
                    val remaining = deadline - SystemClock.uptimeMillis()
                    if (remaining <= 0L) return@synchronized null
                    try {
                        peerLock.wait(remaining)
                    } catch (_: InterruptedException) {
                        Thread.currentThread().interrupt()
                        return@synchronized null
                    }
                }
                peer
            } ?: run {
                Log.e(TAG, "game channel $slot handoff timed out: games renderer is not connected")
                return false
            }
            val data = Bundle().apply {
                putInt("slot", slot)
                putInt("generation", generation)
                putString("exe", exe)
                putString("conf", conf)
            }
            try {
                m.send(Message.obtain(null, ADOPT).apply { this.data = data })
                return true
            } catch (e: android.os.RemoteException) {
                synchronized(peerLock) {
                    if (peer === m) peer = null
                    peerLock.notifyAll()
                }
                Log.w(TAG, "game channel $slot handoff peer died; waiting for renderer restart", e)
            }
        }
    }

    /** Games, from a channel thread: where the desktop must let a windowed game show through. */
    @Suppress("unused")  // called from hwgpu_jni.cpp
    private fun hole(on: Boolean, l: Int, t: Int, r: Int, b: Int) {
        val m = peer ?: return
        val data = Bundle().apply {
            putBoolean("on", on); putInt("l", l); putInt("t", t); putInt("r", r); putInt("b", b)
        }
        runCatching { m.send(Message.obtain(null, SET_HOLE).apply { this.data = data }) }
    }

    override fun onDestroy() {
        if (started) nativeStop()
        Log.i(TAG, "renderer stopped")
        // Native Vulkan drivers cannot be unloaded safely from this process.
        Process.killProcess(Process.myPid())
    }

    private external fun nativeStart(window: java.nio.ByteBuffer, heap: java.nio.ByteBuffer?, flags: Int, width: Int, height: Int): Int
    private external fun nativeStop()
    private external fun nativeSetLayer(layer: SurfaceControl?, width: Int, height: Int)
    private external fun nativeSetLayerSize(width: Int, height: Int)
    private external fun nativeSetVsync(on: Boolean)
    private external fun nativeSetFrameRate(hz: Float)
    private external fun nativeSetBoost(on: Boolean)
    private external fun nativeSetPin(on: Boolean)
    private external fun nativeSetSubmitPin(on: Boolean)
    private external fun nativeSetSessionLocked(locked: Boolean)
    private external fun nativeSetHud(mode: Int)
    private external fun nativeSetD3dLayer(layer: SurfaceControl?, surface: Surface?)
    private external fun nativeSetCallbacks()
    private external fun nativeAdopt(slot: Int, generation: Int, exe: String, conf: String): Boolean
    private external fun nativeSetHole(on: Boolean, l: Int, t: Int, r: Int, b: Int)
    private external fun nativeGamesDied()
    private external fun nativeSetUnderLayer(layer: SurfaceControl?)
    private external fun nativeSetPointerLayer(layer: SurfaceControl?)
    private external fun nativeLoadedLibraries(): Array<String>
}

/** The games renderer: Direct3D programs that are not part of the desktop, in a process of their own. */
class GameGpuService : GpuService()

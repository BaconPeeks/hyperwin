package dev.hyperwin.app

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.pm.ApplicationInfo
import android.media.MediaCodec
import android.media.MediaCodecList
import android.media.MediaExtractor
import android.media.MediaFormat
import android.os.SystemClock
import android.util.Log
import java.io.File

/** ADB-only controls for repeatable renderer setting tests. Kept out of release source sets. */
class DebugSettingsReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) {
        if (context.applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE == 0) return
        if (intent.action != ACTION) return

        val app = context.applicationContext
        runCatching { execute(app, intent) }
            .onSuccess { Log.i(TAG, "OK $it") }
            .onFailure { Log.e(TAG, "ERROR ${it.message ?: it.javaClass.simpleName}") }
    }

    private fun execute(context: Context, intent: Intent): String = when (intent.getStringExtra("command")) {
        "status" -> status(context)
        "set-driver" -> setDriver(context, required(intent, "id"))
        "set-layer" -> setLayer(context, required(intent, "id"), requiredBoolean(intent, "enabled"))
        "set-dxvk" -> setDxvk(context, required(intent, "id"))
        "dump-maps" -> {
            HwGpu.dumpVulkanMappings()
            "requested Vulkan maps from running renderers; read tag HwGpu"
        }
        "game-tint" -> {
            val enabled = requiredBoolean(intent, "enabled")
            val target = intent.getStringExtra("target") ?: "under"
            HwGpu.setDebugGameTint(enabled, target)
            "games-layer red tint=${if (enabled) "on" else "off"} target=$target; this marks the host game-layer route, not GPU execution by itself"
        }
        "restart-games" -> {
            val wasRunning = HwGpu.running
            HwGpu.restartGames()
            "games renderer restart requested; running=$wasRunning"
        }
        "video-decode-probe" -> {
            startVideoDecodeProbe(context)
            "started hardware AVC decode probe in the app process"
        }
        "video-native-probe" -> {
            startVideoNativeProbe(context)
            "started native hardware AVC decode probe in the app process"
        }
        "video-guest-probe" -> {
            startVideoGuestProbe(requiredBoolean(intent, "decode"))
            "started Windows D3D11 video probe; its result will be logged after it exits"
        }
        "video-mf-probe" -> {
            startVideoMfProbe()
            "started Windows Media Foundation video probe; its result will be logged after it exits"
        }
        else -> throw IllegalArgumentException("command must be status, set-driver, set-layer, set-dxvk, dump-maps, game-tint, restart-games, or video-decode-probe")
    }

    /** Debug-only proof that a device hardware AVC decoder can process the packaged clip in an app process. */
    private fun startVideoDecodeProbe(context: Context) {
        val app = context.applicationContext
        Thread({
            val path = File(app.cacheDir, "hyperwin-video-probe.mp4")
            val extractor = MediaExtractor()
            var codec: MediaCodec? = null
            try {
                app.assets.open("hyperwin_video_probe.mp4").use { input ->
                    path.outputStream().use { output -> input.copyTo(output) }
                }
                extractor.setDataSource(path.absolutePath)
                val track = (0 until extractor.trackCount).firstOrNull { index ->
                    extractor.getTrackFormat(index).getString(MediaFormat.KEY_MIME)?.startsWith("video/") == true
                } ?: error("sample has no video track")
                val format = extractor.getTrackFormat(track)
                val mime = format.getString(MediaFormat.KEY_MIME) ?: error("sample MIME is missing")
                val info = MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos.firstOrNull { candidate ->
                    !candidate.isEncoder && candidate.isHardwareAccelerated &&
                        candidate.supportedTypes.any { it.equals(mime, ignoreCase = true) }
                } ?: error("no hardware decoder for $mime")
                format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1)
                codec = MediaCodec.createByCodecName(info.name)
                extractor.selectTrack(track)
                codec.configure(format, null, null, 0)
                codec.start()

                var inputDone = false
                var outputDone = false
                var frames = 0
                var bytes = 0L
                var firstPts = -1L
                var lastPts = -1L
                val started = SystemClock.elapsedRealtime()
                val bufferInfo = MediaCodec.BufferInfo()
                while (!outputDone && SystemClock.elapsedRealtime() - started < 20_000) {
                    if (!inputDone) {
                        val inputIndex = codec.dequeueInputBuffer(10_000)
                        if (inputIndex >= 0) {
                            val buffer = codec.getInputBuffer(inputIndex) ?: error("decoder input buffer is null")
                            buffer.clear()
                            val size = extractor.readSampleData(buffer, 0)
                            if (size < 0) {
                                codec.queueInputBuffer(inputIndex, 0, 0, 0, MediaCodec.BUFFER_FLAG_END_OF_STREAM)
                                inputDone = true
                            } else {
                                codec.queueInputBuffer(inputIndex, 0, size, extractor.sampleTime, extractor.sampleFlags)
                                extractor.advance()
                            }
                        }
                    }

                    val outputIndex = codec.dequeueOutputBuffer(bufferInfo, 10_000)
                    if (outputIndex == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                        val outputFormat = codec.outputFormat
                        Log.i(TAG, "video probe format codec=${info.name} format=$outputFormat")
                    } else if (outputIndex >= 0) {
                        if (bufferInfo.size > 0) {
                            if (firstPts < 0) firstPts = bufferInfo.presentationTimeUs
                            lastPts = bufferInfo.presentationTimeUs
                            frames++
                            bytes += bufferInfo.size
                        }
                        outputDone = bufferInfo.flags and MediaCodec.BUFFER_FLAG_END_OF_STREAM != 0
                        codec.releaseOutputBuffer(outputIndex, false)
                    }
                }
                Log.i(TAG, "video probe result codec=${info.name} hardware=${info.isHardwareAccelerated} frames=$frames bytes=$bytes firstPts=$firstPts lastPts=$lastPts eos=$outputDone elapsedMs=${SystemClock.elapsedRealtime() - started}")
            } catch (error: Throwable) {
                Log.e(TAG, "video probe failed", error)
            } finally {
                runCatching { codec?.stop() }
                runCatching { codec?.release() }
                runCatching { extractor.release() }
                path.delete()
            }
        }, "video-decode-probe").apply { isDaemon = true; start() }
    }

    /** Runs the same native decoder implementation linked into libhwgpu.so against a small Annex-B clip. */
    private fun startVideoNativeProbe(context: Context) {
        val app = context.applicationContext
        Thread({
            try {
                System.loadLibrary("hyperwin_video_probe")
                val stream = app.assets.open("hyperwin_video_probe.h264").use { it.readBytes() }
                Log.i(TAG, "native video probe input bytes=${stream.size} result=${nativeDecodeAvc(stream)}")
            } catch (error: Throwable) {
                Log.e(TAG, "native video probe failed", error)
            }
        }, "video-native-probe").apply { isDaemon = true; start() }
    }

    /** Invokes the debug-only ARM64 Windows guest probe through the connected guest agent. */
    private fun startVideoGuestProbe(decode: Boolean) {
        check(GuestAgent.connected) { "Windows guest agent is not connected" }
        val exe = "C:\\HyperWin\\gpu\\probe\\video_decode_probe.exe"
        val log = "C:\\HyperWin\\gpu\\probe\\video-ddi-result.txt"
        val umdLog = "C:\\HyperWin\\gpu\\probe\\video-ddi-umd.log"
        val commandOutput = StringBuilder()
        val command = "cmd /c \"del /q $umdLog 2>nul & set HWD3D_UMDLOG=$umdLog & set HWD3D_UMDCALLS=1 & $exe${if (decode) " --decode" else ""}\""
        GuestAgent.exec(command, capture = commandOutput) { code ->
            val result = StringBuilder()
            GuestAgent.exec("cmd /c type \"$log\" & findstr /i \"CreateResource texture2d phone refused\" \"$umdLog\"", capture = result) { readCode ->
                Log.i(TAG, "guest D3D11 video probe exit=$code output=${commandOutput.toString().trim()} readExit=$readCode result=${result.toString().trim()}")
            }
        }
    }

    /** Runs a Media Foundation Source Reader with a D3D11 device manager and requires DXGI NV12 samples. */
    private fun startVideoMfProbe() {
        check(GuestAgent.connected) { "Windows guest agent is not connected" }
        val exe = "C:\\HyperWin\\gpu\\probe\\video_mf_probe.exe"
        val umdLog = "C:\\HyperWin\\gpu\\probe\\video-mf-umd.log"
        val output = StringBuilder()
        val command = "cmd /c \"del /q $umdLog 2>nul & set HWD3D_UMDLOG=$umdLog & set HWD3D_UMDCALLS=1 & $exe\""
        GuestAgent.exec(command, capture = output) { code ->
            val umdOutput = StringBuilder()
            GuestAgent.exec("cmd /c type $umdLog", capture = umdOutput) { logCode ->
                Log.i(TAG, "guest Media Foundation video probe exit=$code output=${output.toString().trim()} " +
                    "umdLogExit=$logCode umdLog=${umdOutput.toString().trim()}")
            }
        }
    }

    private fun status(context: Context): String {
        val stack = HwGpu.stack(context).joinToString(",") { entry ->
            "${if (entry.on) "on" else "off"}:${entry.id}"
        }
        return "gamesStack=[$stack] gamesSelection='${HwGpu.describe(context)}' " +
            "dxvk=${HwGpu.dxvkChoice(context)}(${HwGpu.dxvkName(context)}) running=${HwGpu.running}; desktop Vulkan remains stock"
    }

    private fun setDriver(context: Context, id: String): String {
        require(id == HwGpu.PHONE || HwGpu.drivers(context).any { it.name == id }) {
            "unknown driver '$id'; use phone or an installed driver .so name"
        }
        HwGpu.useDriver(context, id)
        HwGpu.restartGames()
        return "games driver=$id; selected=${HwGpu.describe(context)}; games renderer restarted if running"
    }

    private fun setLayer(context: Context, id: String, enabled: Boolean): String {
        require(HwGpu.Entry(id, enabled).isLayer) { "unknown built-in layer '$id'" }
        val stack = HwGpu.stack(context)
        require(stack.any { it.id == id && it.isLayer }) { "layer '$id' is unavailable" }
        HwGpu.saveStack(context, stack.map { if (it.id == id) it.copy(on = enabled) else it })
        HwGpu.restartGames()
        return "games layer $id=${if (enabled) "on" else "off"}; selected=${HwGpu.describe(context)}; games renderer restarted if running"
    }

    private fun setDxvk(context: Context, id: String): String {
        val choice = HwGpu.dxvkList(context).firstOrNull { it.id == id }
            ?: throw IllegalArgumentException("unknown DXVK '$id'; use an id from status")
        HwGpu.useDxvk(context, choice.id)
        HwGpu.restartGames()
        return "games DXVK=${choice.id} (${choice.name}); games renderer restarted if running"
    }

    private fun required(intent: Intent, key: String): String =
        intent.getStringExtra(key)?.takeIf { it.isNotBlank() }
            ?: throw IllegalArgumentException("missing --es $key")

    private fun requiredBoolean(intent: Intent, key: String): Boolean {
        require(intent.hasExtra(key)) { "missing --ez $key true|false" }
        return intent.getBooleanExtra(key, false)
    }

    companion object {
        @JvmStatic private external fun nativeDecodeAvc(stream: ByteArray): String
        private const val ACTION = "dev.hyperwin.app.DEBUG_SETTINGS"
        private const val TAG = "HyperWinDebugControl"
    }
}

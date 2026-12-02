package dev.hyperwin.app

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ApplicationInfo
import android.os.ParcelFileDescriptor
import android.util.Log
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.atomic.AtomicInteger

/**
 * Link to hwagent.exe in the guest over virtio-vsock (HW_VSOCK_PORT_AGENT). Carries the guest's
 * network packets to [GuestNet], runs commands in Windows and copies files in.
 * Frames: u32 payload length, u8 type, payload (include/hw_abi.h).
 */
object GuestAgent {
    private const val TAG = "HyperWinAgent"
    private const val PORT = 5651L
    private const val PACKET = 1
    private const val EXEC = 2
    private const val EXEC_OUT = 3
    private const val EXEC_DONE = 4
    private const val FILE_OPEN = 5
    private const val FILE_DATA = 6
    private const val FILE_CLOSE = 7
    private const val FILE_RESULT = 8
    private const val HELLO = 9
    private const val NET_CONFIG = 10
    private const val PORTS = 11
    private const val TOUCH = 12
    private const val CPU_MHZ = 13
    private const val CURSOR = 14
    private const val KEYBOARD = 15
    private const val SESSION_LOCK = 16
    private const val VERSION = 8
    const val ACTION_EXEC = "dev.hyperwin.app.EXEC"
    const val ACTION_SHAPE = "dev.hyperwin.app.SHAPE"
    const val ACTION_PUSH = "dev.hyperwin.app.PUSH"
    /** Debug builds: --ei dx, dy, buttons, wheel, n (repeats, 2 ms apart) as relative mouse input. */
    const val ACTION_MOUSE = "dev.hyperwin.app.MOUSE"
    /** Debug builds: --ei slot, buttons, lx, --ez connected: a made-up controller; --es kind xbox|ds4: player 1's kind. */
    const val ACTION_PAD = "dev.hyperwin.app.PAD"
    /** Debug builds: --es zip /sdcard/Download/x.zip adds a DXVK and switches to it; --es use shipped|<id> switches. */
    const val ACTION_DXVK = "dev.hyperwin.app.DXVK"
    /** Debug builds: --es backend zink|gladio switches the phone-side OpenGL backend and restarts :games. */
    const val ACTION_OPENGL = "dev.hyperwin.app.OPENGL"

    private val writeLock = Any()
    @Volatile private var vm: Any? = null
    @Volatile private var out: FileOutputStream? = null
    @Volatile private var net: GuestNet? = null
    @Volatile private var lan = false
    private var appContext: Context? = null
    private var receiver: BroadcastReceiver? = null
    private val nextId = AtomicInteger(1)

    @Volatile var connected = false
        private set
    @Volatile var gameMode = false
        private set
    @Volatile var onGameModeChanged: ((Boolean) -> Unit)? = null
    @Volatile var onGameModeRejected: (() -> Unit)? = null
    private val gameModeWatchGen = java.util.concurrent.atomic.AtomicInteger(0)
    /** Told when a game in Windows starts or stops wanting mouse-look (HW_AGENT_CURSOR). */
    @Volatile var onCursor: ((Boolean) -> Unit)? = null
    /** Where Windows' touch keyboard is (HW_AGENT_KEYBOARD), in 0..65535 of the desktop; null while hidden. */
    @Volatile var windowsKeyboard: android.graphics.Rect? = null
        private set
    /** Told when a post-patch PnP driver update needs a Windows restart to take effect. */
    @Volatile var onGuestRebootNeeded: (() -> Unit)? = null
    @Volatile var guestRebootNeeded = false
        private set
    @Volatile var agentVersion = 0
        private set
    private var updateSent = false
    /** True when Windows takes touch screen contacts ([touch]). */
    val touchReady get() = connected && agentVersion >= 2

    /** One HW_AGENT_TOUCH frame: the contacts on the screen right now. */
    fun touch(frame: ByteArray): Boolean {
        if (!touchReady) return false
        send(TOUCH, frame, frame.size)
        return true
    }
    /** True when the guest carries the phone's own LAN address. */
    val lanActive get() = net?.lanActive == true

    fun start(ctx: Context, machine: Any, lanMode: Boolean) {
        appContext = ctx.applicationContext
        lan = lanMode
        vm = machine
        updateSent = false
        guestRebootNeeded = false
        registerDebugCommands(ctx.applicationContext)
        Thread({ connectLoop(machine) }, "hw-agent").apply { isDaemon = true; start() }
    }

    fun stop() {
        vm = null
        connected = false
        ExperimentalCpuPerformance.disconnected()
        guestRebootNeeded = false
        doneWatchers.keys.toList().forEach { doneWatchers.remove(it)?.invoke(-1) }
        fileResultOk = false
        fileResultLatch?.countDown()
        runCatching { out?.close() }
        out = null
        net?.close()
        net = null
    }

    /** Switches between the NAT address and the phone's LAN address while Windows runs. */
    fun setLanMode(on: Boolean) {
        lan = on
        if (connected) startNet()
    }

    private fun startNet() {
        val ctx = appContext ?: return
        net?.close()
        val n = GuestNet(ctx, lan) { p, len -> send(PACKET, p, len) }
        net = n
        val cfg = n.config().toByteArray()
        send(NET_CONFIG, cfg, cfg.size)
        Log.i(TAG, "network ${if (n.lanActive) "LAN" else "NAT"} ${n.config()}")
    }

    private fun connectLoop(machine: Any) {
        var lastConnectError = 0L
        while (vm === machine) {
            val pfd = try {
                machine.javaClass.getMethod("connectVsock", Long::class.javaPrimitiveType)
                    .invoke(machine, PORT) as ParcelFileDescriptor
            } catch (e: Exception) {
                val now = android.os.SystemClock.elapsedRealtime()
                if (now - lastConnectError >= 10_000) {
                    Log.w(TAG, "vsock connect to guest agent failed: ${e.cause?.message ?: e.message}")
                    lastConnectError = now
                }
                null
            }
            if (pfd == null) { Thread.sleep(1000); continue }
            try {
                out = FileOutputStream(pfd.fileDescriptor)
                connected = true
                Log.i(TAG, "connected")
                startNet()
                read(FileInputStream(pfd.fileDescriptor))
            } catch (e: Exception) {
                Log.i(TAG, "link dropped: ${e.message}")
            } finally {
                connected = false
                // Once the guest link is gone its session state is unknowable. Hide app GPU
                // surfaces until the next agent connection reports the active console state.
                HwGpu.setWindowsLocked(true)
                if (gameMode) {
                    gameMode = false
                    onGameModeChanged?.invoke(false)
                }
                ExperimentalCpuPerformance.disconnected()
                agentVersion = 0
                windowsKeyboard = null
                out = null
                doneWatchers.keys.toList().forEach { doneWatchers.remove(it)?.invoke(-1) }
                fileResultOk = false
                fileResultLatch?.countDown()
                net?.close()
                net = null
                runCatching { pfd.close() }
            }
            Thread.sleep(1000)
        }
    }

    private fun read(input: FileInputStream) {
        // Own buffering: BufferedInputStream asks available(), which a vsock socket refuses.
        val buf = ByteArray((1 shl 20) + (1 shl 16))
        var have = 0
        while (true) {
            val n = input.read(buf, have, buf.size - have)
            if (n < 0) throw IllegalStateException("closed by guest")
            have += n
            var pos = 0
            while (have - pos >= 5) {
                val len = le32(buf, pos)
                if (len < 0 || len > 1 shl 20) throw IllegalStateException("bad frame $len")
                if (have - pos - 5 < len) break
                frame(buf[pos + 4].toInt(), buf.copyOfRange(pos + 5, pos + 5 + len), len)
                pos += 5 + len
            }
            if (pos > 0) { System.arraycopy(buf, pos, buf, 0, have - pos); have -= pos }
        }
    }

    private fun frame(type: Int, buf: ByteArray, len: Int) {
        when (type) {
            PACKET -> net?.fromGuest(buf, len)
            EXEC_OUT -> String(buf, 4, len - 4).let { text ->
                outCapture[le32(buf, 0)]?.append(text)
                    ?: text.lines().forEach { if (it.isNotBlank()) Log.i(TAG, "out| ${it.trimEnd()}") }
            }
            EXEC_DONE -> {
                val cmdId = le32(buf, 0)
                val code = le32(buf, 4)
                Log.i(TAG, "exit $code (command $cmdId)")
                doneWatchers.remove(cmdId)?.invoke(code)
            }
            FILE_RESULT -> {
                val ok = le32(buf, 0) == 1
                Log.i(TAG, if (ok) "file written" else "file write failed")
                fileResultOk = ok
                fileResultLatch?.countDown()
            }
            HELLO -> {
                agentVersion = buf[0].toInt()
                Log.i(TAG, "agent version ${buf[0]}, network adapter ${if (buf[1].toInt() == 1) "ready" else "missing"}")
                if (agentVersion < VERSION) updateAgent()
                appContext?.let { DisplayWatchdog.agentUp(it); ExperimentalCpuPerformance.sync(it) }
                UsbBridge.agentUp()
                // A boot cut short (the app closed, the phone low on memory) must not send Windows
                // into its recovery screens, which this VM cannot run. Cheap to repeat each start.
                exec("cmd /c bcdedit /set {current} recoveryenabled no & bcdedit /set {current} bootstatuspolicy ignoreallfailures")
                val mhz = ByteBuffer.allocate(4).order(ByteOrder.LITTLE_ENDIAN).putInt(AvfPlan.hostCpuMhz()).array()
                if (agentVersion >= 3 && AvfPlan.hostCpuMhz() > 0) send(CPU_MHZ, mhz, 4)
                // Windows' HyperWin files follow this app: checked at every start, installed in Windows.
                val ctx = appContext
                if (agentVersion >= VERSION && ctx != null && syncing.compareAndSet(false, true)) {
                    Thread({ try { syncDrivers(ctx) } finally { syncing.set(false) } }, "hw-driver-sync").apply { isDaemon = true; start() }
                }
            }
            CURSOR -> if (len >= 1) onCursor?.invoke(buf[0].toInt() != 0)
            KEYBOARD -> if (len >= 8) {
                val b = ByteBuffer.wrap(buf, 0, 8).order(ByteOrder.LITTLE_ENDIAN)
                val r = android.graphics.Rect(b.short.toInt() and 0xffff, b.short.toInt() and 0xffff,
                    b.short.toInt() and 0xffff, b.short.toInt() and 0xffff)
                windowsKeyboard = if (r.isEmpty) null else r
            }
            SESSION_LOCK -> if (len >= 1) {
                val locked = buf[0].toInt() != 0
                Log.i(TAG, "Windows console session locked=$locked")
                HwGpu.setWindowsLocked(locked)
            }
            PORTS -> {
                val b = ByteBuffer.wrap(buf, 0, len).order(ByteOrder.LITTLE_ENDIAN)
                val tcp = (0 until (b.short.toInt() and 0xffff)).map { b.short.toInt() and 0xffff }.toSet()
                val udp = (0 until (b.short.toInt() and 0xffff)).map { b.short.toInt() and 0xffff }.toSet()
                net?.mirrorPorts(tcp, udp)
            }
        }
    }

    private fun le32(b: ByteArray, o: Int) = ByteBuffer.wrap(b, o, 4).order(ByteOrder.LITTLE_ENDIAN).int

    private fun send(type: Int, payload: ByteArray, len: Int) {
        val o = out ?: return
        val frame = ByteArray(5 + len)
        ByteBuffer.wrap(frame).order(ByteOrder.LITTLE_ENDIAN).putInt(len).put(type.toByte())
        System.arraycopy(payload, 0, frame, 5, len)
        synchronized(writeLock) {
            try { o.write(frame) } catch (e: Exception) { runCatching { o.close() } }
        }
    }

    /** Runs a command line in Windows: as SYSTEM with output in logcat, or on the user's desktop. */
    fun exec(command: String, desktop: Boolean = false, hidden: Boolean = false, capture: StringBuilder? = null,
             onExit: ((Int) -> Unit)? = null): Int {
        val id = nextId.getAndIncrement()
        if (capture != null) outCapture[id] = capture
        val cmd = command.toByteArray()
        val mode = if (hidden) 2 else if (desktop) 1 else 0     // HW_AGENT_EXEC_*
        val p = ByteBuffer.allocate(5 + cmd.size).order(ByteOrder.LITTLE_ENDIAN).putInt(id).put(mode.toByte()).put(cmd).array()
        if (onExit != null) doneWatchers[id] = onExit
        send(EXEC, p, p.size)
        return id
    }

    private val doneWatchers = java.util.concurrent.ConcurrentHashMap<Int, (Int) -> Unit>()
    private val outCapture = java.util.concurrent.ConcurrentHashMap<Int, StringBuilder>()
    private val syncing = java.util.concurrent.atomic.AtomicBoolean(false)

    /** Runs a command as SYSTEM and waits for it: its exit code (-1 when it never finished) and what it printed. */
    private fun run(command: String, seconds: Long = 120): Pair<Int, String> {
        val done = java.util.concurrent.CountDownLatch(1)
        val text = StringBuilder()
        var code = -1
        val id = exec(command, capture = text) { code = it; done.countDown() }
        done.await(seconds, java.util.concurrent.TimeUnit.SECONDS)
        outCapture.remove(id)
        doneWatchers.remove(id)
        return code to text.toString()
    }

    private fun sha256(input: java.io.InputStream): String = input.use {
        val md = java.security.MessageDigest.getInstance("SHA-256")
        val buf = ByteArray(1 shl 16)
        while (true) { val n = it.read(buf); if (n <= 0) break; md.update(buf, 0, n) }
        md.digest().joinToString("") { b -> "%02X".format(b) }
    }

    /** Windows takes a phone USB device the app now offers (usbip-win2). Asked once, when it is plugged in. */
    fun attachUsb(busId: String) {
        Thread({
            // The network to the phone comes up a little after Windows does.
            repeat(8) {
                if (!connected) return@Thread
                if (run("\"C:\\Program Files\\USBip\\usbip.exe\" attach -r 10.0.2.2 -b $busId", 30).first == 0) return@Thread
                Thread.sleep(3000)
            }
        }, "hw-usb-attach").apply { isDaemon = true; start() }
    }

    /** Settings, Advanced: off leaves Windows' HyperWin files alone, for someone who installs their own drivers. */
    const val PREF_UPDATES = "manager_updates"
    /** Plus a machine's id: its disk image grew and C: has not taken the room yet (AvfLaunch). */
    const val PREF_GROW = "grow_disk_"
    /** Settings, Advanced: off leaves the Windows display size alone. */
    const val PREF_SCREEN = "manager_screen"

    /**
     * Tells HyperWin Manager what the user turned off, in marker files it reads (guest/manager/hwmanager.c).
     * Both switches take effect at the next start of Windows. The markers are also written when a switch changes,
     * so they are there before the Manager starts next time.
     */
    fun applyManagerSettings(ctx: Context) {
        if (!connected) return
        val p = ctx.getSharedPreferences("hyperwin", Context.MODE_PRIVATE)
        fun marker(name: String, on: Boolean) =
            if (on) "del /q C:\\HyperWin\\gpu\\$name 2>nul" else "(echo 1> C:\\HyperWin\\gpu\\$name)"
        // Without wanted.txt the Manager has nothing to call out of date.
        val wanted = if (p.getBoolean(PREF_UPDATES, true)) "" else " & del /q C:\\HyperWin\\gpu\\wanted.txt 2>nul"
        // Windows takes the phone's virtual disk for a hard drive and tidies it by moving files about: work and heat
        // for nothing, and a risk if the power goes. Off at every start (an update of Windows may bring it back);
        // TRIM of deleted files stays on. `schtasks /change /tn \\Microsoft\\Windows\\Defrag\\ScheduledDefrag /enable` undoes it.
        // Windows now sees the phone's battery. "On battery" it would blank the screen and try to sleep: never.
        val stayAwake = "powercfg /change monitor-timeout-dc 0 & powercfg /change standby-timeout-dc 0 & " +
            "powercfg /change hibernate-timeout-dc 0"
        val noTidy = "schtasks /change /tn \\Microsoft\\Windows\\Defrag\\ScheduledDefrag /disable >nul 2>&1"
        exec("cmd /c ${marker("updates.off", p.getBoolean(PREF_UPDATES, true))} & ${marker("screen.off", p.getBoolean(PREF_SCREEN, true))} & del /q C:\\HyperWin\\gpu\\gamemode.on 2>nul$wanted & $noTidy & $stayAwake")
    }

    private val gameModeServices = listOf(
        "Spooler", "WSearch", "SysMain", "DiagTrack", "wuauserv", "UsoSvc", "BITS", "DoSvc",
        "DPS", "WerSvc", "PcaSvc", "MapsBroker", "lfsvc", "WbioSrvc", "bthserv", "Fax",
        "CDPSvc", "gupdate", "gupdatem", "edgeupdate", "edgeupdatem",
        "GoogleUpdaterService", "GoogleUpdaterInternalService",
    )

    private val gameModeSystemUpdaters = listOf(
        "GoogleUpdate.exe", "GoogleCrashHandler.exe", "GoogleCrashHandler64.exe",
        "MicrosoftEdgeUpdate.exe", "OfficeClickToRun.exe",
    )

    /**
     * Toggles Game Mode inside Windows: writes or removes C:\HyperWin\gpu\gamemode.on so HyperWin
     * Manager gracefully exits explorer.exe and trims all non-protected user processes (protecting
     * the focused app's process tree), and pauses/restores non-essential Windows services.
     * While active, watches for hwmanager.exe clearing gamemode.on (no game focused, or game exited)
     * so the Android pill bar and paused services automatically restore.
     */
    fun setGameMode(on: Boolean): Boolean {
        if (!connected) return false
        val gen = gameModeWatchGen.incrementAndGet()
        gameMode = on
        onGameModeChanged?.invoke(on)
        val svcs = gameModeServices.joinToString(" ")
        if (on) {
            val kills = gameModeSystemUpdaters.joinToString(" & ") { "taskkill /f /im $it >nul 2>&1" }
            val cmd = "cmd /c (echo 1> C:\\HyperWin\\gpu\\gamemode.on) & " +
                "del /q C:\\HyperWin\\gpu\\gamemode.svcs 2>nul & " +
                "for %s in ($svcs) do (sc query %s 2>nul | find /i \"RUNNING\" >nul && (echo %s>> C:\\HyperWin\\gpu\\gamemode.svcs & net stop %s /y >nul 2>&1)) & " +
                kills
            exec(cmd, hidden = true)
            Thread({
                var first = true
                while (connected && gameMode && gameModeWatchGen.get() == gen) {
                    Thread.sleep(if (first) 1200L else 2500L)
                    if (!connected || !gameMode || gameModeWatchGen.get() != gen) break
                    val (exit, _) = run("cmd /c if exist C:\\HyperWin\\gpu\\gamemode.on (exit /b 0) else (exit /b 1)", 5)
                    if (exit == 1 && gameMode && gameModeWatchGen.get() == gen) {
                        gameMode = false
                        onGameModeChanged?.invoke(false)
                        if (first) onGameModeRejected?.invoke()
                        restoreGameModeServices()
                        break
                    }
                    first = false
                }
            }, "hw-gamemode-watch").apply { isDaemon = true; start() }
        } else {
            exec("cmd /c del /q C:\\HyperWin\\gpu\\gamemode.on 2>nul", hidden = true)
            restoreGameModeServices()
        }
        return true
    }

    private fun restoreGameModeServices() {
        val cmd = "cmd /c if exist C:\\HyperWin\\gpu\\gamemode.svcs (" +
            "for /f \"usebackq delims=\" %s in (\"C:\\HyperWin\\gpu\\gamemode.svcs\") do net start %s >nul 2>&1" +
            ") & del /q C:\\HyperWin\\gpu\\gamemode.svcs 2>nul"
        exec(cmd, hidden = true)
    }

    /** After the disk image grew: C: is the last partition, so Windows extends it in place. */
    private fun growSystemDrive(ctx: Context) {
        val machine = Machine.active(ctx) ?: return
        val prefs = ctx.getSharedPreferences("hyperwin", Context.MODE_PRIVATE)
        if (!prefs.getBoolean(PREF_GROW + machine.dir.name, false)) return
        val script = "\$ErrorActionPreference='Stop'; Update-Disk 0; \$max=(Get-PartitionSupportedSize -DriveLetter C).SizeMax; " +
            "if (\$max - (Get-Partition -DriveLetter C).Size -gt 64MB) { Resize-Partition -DriveLetter C -Size \$max }"
        val (rc, out) = run("powershell -NoProfile -EncodedCommand " +
            android.util.Base64.encodeToString(script.toByteArray(Charsets.UTF_16LE), android.util.Base64.NO_WRAP), 300)
        if (rc == 0) prefs.edit().remove(PREF_GROW + machine.dir.name).apply()
        else Log.w(TAG, "could not extend C: (exit $rc): $out")
    }

    /**
     * Brings C:\\HyperWin in step with this app's machine/guest files and installs what changed, inside
     * Windows (HyperWin Manager in the notification area shows the state). Files go over this link, so
     * nothing writes to the Windows disk from outside; the offline copy stays as a manual repair in settings.
     * Checked at every start against the files themselves, not only the stamp: files someone changed by
     * hand, and a display driver Windows went back to, are put right as well.
     * Each file arrives beside the old one and replaces it by rename, so one in use (the Manager itself)
     * can be replaced. pending.install marks an update under way: one cut short starts again at the next boot.
     */
    private fun syncDrivers(ctx: Context) {
        val root = "C:\\HyperWin"
        val stamp = MachinePrep.gpuStamp(ctx)
        applyManagerSettings(ctx)
        growSystemDrive(ctx)
        run("$root\\gpu\\hwmanager.exe gpu-install-pending", 900)
        if (!ctx.getSharedPreferences("hyperwin", Context.MODE_PRIVATE).getBoolean(PREF_UPDATES, true)) {
            Log.i(TAG, "driver update: turned off in settings; Windows keeps the files it has")
            return
        }
        val stampSame = run("cmd /c (echo $stamp)> $root\\gpu\\wanted.txt & findstr /x /c:\"$stamp\" $root\\gpu\\stamp.txt >nul").first == 0
        // The Manager lists what Windows has. A Windows made by an older app has none, or one that cannot: PowerShell does it then.
        var (rc, listing) = run("$root\\gpu\\hwmanager.exe files", 30)
        if (rc != 0 || listing.isBlank()) {
            run("taskkill /f /fi \"SESSION eq 0\" /im hwmanager.exe")
            val script = "\$r='$root'; @(Get-ChildItem \$r -File) + @(Get-ChildItem \$r\\gpu -Recurse -File) | " +
                "% { (Get-FileHash \$_.FullName).Hash + ' ' + \$_.FullName.Substring(\$r.Length + 1) }"
            val r = run("powershell -NoProfile -EncodedCommand " +
                android.util.Base64.encodeToString(script.toByteArray(Charsets.UTF_16LE), android.util.Base64.NO_WRAP), 600)
            rc = r.first; listing = r.second
            if (rc != 0) { Log.w(TAG, "driver update: could not list Windows' files (exit $rc)"); return }
        }
        val have = listing.lines().mapNotNull { l ->
            l.trim().split(' ', limit = 2).takeIf { it.size == 2 && it[0].length == 64 }?.let { it[1].lowercase() to it[0] }
        }.toMap()
        fun walk(path: String): List<String> = ctx.assets.list(path).orEmpty().let { names ->
            if (names.isEmpty()) listOf(path) else names.flatMap { walk("$path/$it") }
        }
        // hwagent.exe replaces itself (updateAgent); the stamp goes last, after a good install.
        val changed = walk("machine/guest").map { it.removePrefix("machine/guest/") }
            .filter { it != "hwagent.exe" && it != "gpu/stamp.txt" }
            .filter { have[it.replace('/', '\\').lowercase()] != sha256(ctx.assets.open("machine/guest/$it")) }
        // The driver on the HyperWin GPU, as gpu-install chooses it. Not told by the PowerShell listing.
        val wantDisplay = if (ctx.assets.list("machine/guest/gpu/hwtriton").orEmpty().isNotEmpty()) "hwtriton" else "hwgpuw"
        val display = listing.lines().firstOrNull { it.startsWith("display ") }?.substring(8)?.trim()
        val wrongDisplay = display != null && !display.equals(wantDisplay, ignoreCase = true)
        // A driver build installed by hand (a test while Windows ran) is not this app's: the next start puts ours back.
        val staleInstall = have.keys.any { it.startsWith("installed\\") } &&
            ctx.assets.list("machine/guest/gpu/$wantDisplay").orEmpty().any {
                have["installed\\${it.lowercase()}"] != sha256(ctx.assets.open("machine/guest/gpu/$wantDisplay/$it"))
            }
        if (changed.isNotEmpty() || !stampSame || wrongDisplay || staleInstall) {
            Log.i(TAG, "driver update: stamp $stamp ${if (stampSame) "same" else "differs"}, display driver ${display ?: "unknown"} " +
                "(wanted $wantDisplay${if (staleInstall) ", installed build is not this app's" else ""}), ${changed.size} files differ: ${changed.take(40).joinToString(" ")}")
            run("cmd /c echo 1> $root\\gpu\\pending.install" +
                // the installer skips a package whose folder it has already installed; this makes it install again
                if (staleInstall) " & del /q $root\\gpu\\$wantDisplay\\installed.sha" else "")
            fun replace(rel: String): Boolean {
                val path = "$root\\${rel.replace('/', '\\')}"
                run("cmd /c mkdir \"${path.substringBeforeLast('\\')}\" 2>nul & del /q \"$path.new\" \"$path.old\" 2>nul")
                return push(ctx.assets.open("machine/guest/$rel"), "$path.new") &&
                    run("cmd /c (move /y \"$path\" \"$path.old\" >nul 2>nul) & move /y \"$path.new\" \"$path\" >nul").first == 0
            }
            changed.firstOrNull { !replace(it) }?.let { Log.e(TAG, "driver update stopped at $it"); return }
            // The .old copies must be gone before the installer hashes its package folders.
            val (irc, out) = run("$root\\gpu\\hwmanager.exe gpu-install", 900)
            out.lines().forEach { if (it.isNotBlank()) Log.i(TAG, "install| ${it.trimEnd()}") }
            if (irc != 0) { Log.e(TAG, "driver update: gpu-install exit $irc; it runs again at the next start"); return }
            if (!replace("gpu/stamp.txt")) return
            run("$root\\gpu\\hwmanager.exe cleanup")
            Machine.active(ctx)?.let { it.guestStamp = stamp; it.save() }
            Log.i(TAG, "driver update installed, stamp $stamp")
            val stop = if ("gpu/hwmanager.exe" in changed) "taskkill /f /im hwmanager.exe >nul 2>&1 & " else ""
            exec("cmd /c ${stop}start \"\" $root\\gpu\\hwmanager.exe", hidden = true)   // a second one leaves at once
        }
        // HyperWin Manager keeps showing this until Windows restarts; the app asks once.
        if (run("cmd /c if exist $root\\gpu\\reboot.needed (exit 0) else (exit 1)").first == 0) {
            guestRebootNeeded = true
            onGuestRebootNeeded?.invoke()
        }
    }
    @Volatile private var fileResultLatch: java.util.concurrent.CountDownLatch? = null
    @Volatile private var fileResultOk = false

    fun forgetCompletion(id: Int) { doneWatchers.remove(id) }

    /** Calls [onExit] with the exit code when command [id] (from [exec]) finishes. */
    fun onceDone(id: Int, onExit: (Int) -> Unit) { doneWatchers[id] = onExit }
    private val pushLock = Any()

    fun clearRebootNeeded() { guestRebootNeeded = false }

    /** A machine made by an older app has an older agent: send ours and swap it in. Once per boot. */
    private fun updateAgent() {
        val ctx = appContext ?: return
        if (updateSent) return
        updateSent = true
        Thread {
            runCatching {
                push(ctx.assets.open("machine/guest/hwagent.exe"), "C:\\HyperWin\\hwagent.new.exe")
                exec("cmd /c start /b cmd /c \"ping -n 3 127.0.0.1 >nul & sc stop HyperWinAgent & ping -n 3 127.0.0.1 >nul & " +
                    "copy /y C:\\HyperWin\\hwagent.new.exe C:\\HyperWin\\hwagent.exe & sc start HyperWinAgent\"")
                Log.i(TAG, "sent agent version $VERSION to replace $agentVersion")
            }.onFailure { Log.e(TAG, "agent update failed", it) }
        }.start()
    }

    fun push(local: File, guestPath: String): Boolean = push(local.inputStream(), guestPath)

    fun push(source: java.io.InputStream, guestPath: String): Boolean = synchronized(pushLock) {
        val latch = java.util.concurrent.CountDownLatch(1)
        fileResultOk = false
        fileResultLatch = latch
        val path = guestPath.toByteArray()
        send(FILE_OPEN, path, path.size)
        source.use { input ->
            val buf = ByteArray(1 shl 16)
            while (true) {
                val n = input.read(buf)
                if (n <= 0) break
                send(FILE_DATA, buf, n)
            }
        }
        send(FILE_CLOSE, ByteArray(0), 0)
        val got = latch.await(120, java.util.concurrent.TimeUnit.SECONDS)
        fileResultLatch = null
        got && fileResultOk
    }

    /**
     * Debug builds take commands from adb:
     *   am broadcast -a dev.hyperwin.app.EXEC --es cmd "ipconfig /all" [--ez desktop true]
     *   am broadcast -a dev.hyperwin.app.PUSH --es src /data/local/tmp/x.exe --es dst "C:\\HyperWin\\x.exe"
     *   am broadcast -a dev.hyperwin.app.SHAPE --es shape 16:9      (phone, 16:9, 16:10, 4:3)
     */
    private fun registerDebugCommands(ctx: Context) {
        if (receiver != null || ctx.applicationInfo.flags and ApplicationInfo.FLAG_DEBUGGABLE == 0) return
        receiver = object : BroadcastReceiver() {
            override fun onReceive(c: Context, intent: Intent) {
                Thread {
                    when (intent.action) {
                        ACTION_EXEC -> intent.getStringExtra("cmd")?.let {
                            Log.i(TAG, "command ${exec(it, intent.getBooleanExtra("desktop", false))}: $it")
                        }
                        ACTION_PUSH -> runCatching {
                            push(File(intent.getStringExtra("src")!!), intent.getStringExtra("dst")!!)
                        }.onFailure { Log.e(TAG, "push failed", it) }
                        ACTION_DXVK -> {
                            val id = intent.getStringExtra("zip")?.let { path ->
                                val (id, error) = HwGpu.importDxvk(c, android.net.Uri.fromFile(File(path)))
                                Log.i(TAG, "dxvk zip $path: ${id ?: error}")
                                id
                            } ?: intent.getStringExtra("use")
                            if (id != null) {
                                HwGpu.useDxvk(c, id)
                                HwGpu.restartGames()
                                Log.i(TAG, "dxvk now ${HwGpu.dxvkName(c)}; have ${HwGpu.dxvkList(c).map { it.id }}")
                            }
                        }
                        ACTION_OPENGL -> intent.getStringExtra("backend")?.let { backend ->
                            if (backend == HwGpu.OPENGL_ZINK || backend == HwGpu.OPENGL_GLADIO) {
                                HwGpu.setOpenGlBackend(c, backend)
                                Log.i(TAG, "opengl backend now ${HwGpu.openGlBackend(c)}")
                            } else {
                                Log.w(TAG, "ignoring unknown opengl backend: $backend")
                            }
                        }
                        ACTION_SHAPE -> intent.getStringExtra("shape")?.takeIf { it in AvfPlan.SHAPES }?.let { shape ->
                            Machine.active(c)?.let { Log.i(TAG, "shape $shape: Windows told ${AvfLaunch.setShape(c, it, shape)}") }
                        }
                        ACTION_PAD -> if (intent.hasExtra("kind")) {
                            c.getSharedPreferences("hyperwin", Context.MODE_PRIVATE).edit()
                                .putString(GamepadInput.PLAYER1, intent.getStringExtra("kind")).apply()
                            GamepadInput.player1Changed()
                        } else GamepadInput.fake(intent.getIntExtra("slot", 0), intent.getBooleanExtra("connected", true),
                            intent.getIntExtra("buttons", 0), intent.getIntExtra("lx", 0))
                        ACTION_MOUSE -> repeat(intent.getIntExtra("n", 1)) {
                            VsockInput.relative(intent.getIntExtra("dx", 0), intent.getIntExtra("dy", 0),
                                intent.getIntExtra("buttons", 0), intent.getIntExtra("wheel", 0), intent.getIntExtra("hwheel", 0))
                            Thread.sleep(2)
                        }
                    }
                }.start()
            }
        }
        ctx.registerReceiver(receiver, IntentFilter().apply { addAction(ACTION_EXEC); addAction(ACTION_PUSH); addAction(ACTION_MOUSE); addAction(ACTION_PAD); addAction(ACTION_DXVK); addAction(ACTION_OPENGL); addAction(ACTION_SHAPE) }, Context.RECEIVER_EXPORTED)
    }
}

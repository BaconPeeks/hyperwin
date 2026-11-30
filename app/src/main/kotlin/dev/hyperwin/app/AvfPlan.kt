package dev.hyperwin.app

import android.content.Context
import android.os.ParcelFileDescriptor
import android.os.SharedMemory
import android.system.Os
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.lang.reflect.InvocationTargetException
import java.lang.reflect.Proxy

/** What an AVF launch uses. QEMU's nvdimm plus virtio-gpu-pci is the same shape. */
object AvfPlan {
    const val WINDOW_SIZE = 128 * 1024 * 1024
    const val WINDOW_SIZE_MIB = WINDOW_SIZE / (1024 * 1024)
    const val RAM_BASE_PA = 0x8000_0000L
    const val WINDOWS_MEMORY_MIB = 3072
    /**
     * GPU memory Windows programs map directly, shared with the renderer (include/hw_abi.h,
     * HW_HEAP_*): a second region right below the window. The VM gets this much more memory, so
     * Windows keeps what the machine asks for.
     */
    const val HEAP_SIZE_MIB = 512
    const val HEAP_SIZE = HEAP_SIZE_MIB * 1024 * 1024
    /** USB passthrough (include/hw_usb.h, usb/README.md): a third region right below the heap. */
    const val USB_SIZE_MIB = 64
    const val USB_SIZE = USB_SIZE_MIB * 1024 * 1024
    /** Memory the VM needs beyond what Windows itself gets: the window, the GPU heap and the USB region. */
    const val SHARED_MIB = WINDOW_SIZE_MIB + HEAP_SIZE_MIB + USB_SIZE_MIB
    const val WINDOWS_VM_MEMORY_MIB = WINDOWS_MEMORY_MIB + SHARED_MIB
    const val WINDOW_GUARD_BELOW_TOP_MIB = 16
    /** Default guest frame size. A machine may ask for another; see include/hw_abi.h for the limits. */
    const val FRAME_WIDTH = 1280
    const val FRAME_HEIGHT = 720
    /** Frame size of the window made last, which is the running guest's. */
    @Volatile var frameWidth = FRAME_WIDTH
        private set
    @Volatile var frameHeight = FRAME_HEIGHT
        private set
    val frameBytes get() = frameWidth * frameHeight * 4
    /** hw_frame_off(h, 0): big frames start past the audio ring. */
    val frameOffset get() = if (2 * frameBytes > 0x800000 - 0x10000) 0x1000000 else 0x10000

    fun validFrame(width: Int, height: Int) =
        width in 640..4096 && height in 480..2304 && 0x1000000L + 2L * width * height * 4 <= 0x7f00000L

    fun setFrameSize(width: Int, height: Int) {
        if (!validFrame(width, height)) return
        frameWidth = width
        frameHeight = height
    }

    /** Shapes a machine's screen can have: this phone's own, then the usual ones. */
    val SHAPES = listOf("phone", "16:9", "16:10", "4:3")

    /** A shape as width to height; the phone's is its screen in pixels. */
    fun shapeRatio(aspect: String): Pair<Int, Int> = when (aspect) {
        "16:9" -> 16 to 9
        "16:10" -> 16 to 10
        "4:3" -> 4 to 3
        else -> nativeScreen()
    }

    /** The shape of a size: the phone's when within 1 %, else the nearest of the others. */
    fun shapeOf(width: Int, height: Int): String {
        val r = width.toDouble() / height
        fun ratio(s: String) = shapeRatio(s).let { it.first.toDouble() / it.second }
        if (kotlin.math.abs(r / ratio("phone") - 1) <= 0.01) return "phone"
        return SHAPES.drop(1).minBy { kotlin.math.abs(r - ratio(it)) }
    }

    private val MODE_HEIGHTS = intArrayOf(480, 540, 600, 720, 768, 900, 1080, 1200, 1440, 1600, 2160)

    /**
     * The sizes Windows offers for a shape, smallest first: the usual heights up to the phone's own, the phone's
     * height itself, and [keep] (a machine's size from before shapes existed). Widths are whole multiples of 8,
     * of 2 for the phone's shape.
     */
    fun modeList(aspect: String, keep: Pair<Int, Int>? = null): List<Pair<Int, Int>> {
        val (sw, sh) = shapeRatio(aspect)
        val top = nativeScreen().second
        val step = if (aspect == "phone") 2 else 8
        val made = (MODE_HEIGHTS.filter { it <= top } + top).map { h -> h * sw / sh / step * step to h }
        return (made + listOfNotNull(keep))
            .filter { (w, h) -> validFrame(w, h) && w % 2 == 0 && h % 2 == 0 }
            .distinct().sortedBy { it.first * it.second }.take(16)
    }

    /** Of a shape's sizes, the one nearest in area to [width] x [height]. */
    fun nearestMode(aspect: String, width: Int, height: Int): Pair<Int, Int> =
        modeList(aspect).minBy { kotlin.math.abs(it.first.toLong() * it.second - width.toLong() * height) }

    /** Writes a machine's sizes and the rate into the window (hw_abi.h, mode block). */
    fun writeModes(buffer: ByteBuffer, aspect: String, size: Pair<Int, Int>, refreshHz: Int) {
        val list = modeList(aspect, size)
        val (sw, sh) = shapeRatio(aspect)
        WindowBridge.nativeSetModes(buffer, refreshHz, sw, sh, list.indexOf(size).coerceAtLeast(0),
            list.map { it.first }.toIntArray(), list.map { it.second }.toIntArray())
        val b = buffer.duplicate().order(ByteOrder.LITTLE_ENDIAN)
        android.util.Log.i("HyperWin", "screen modes: magic 0x%x, %d Hz, shape %s, default %d, %s".format(
            b.getInt(2848), b.getShort(2852).toInt(), aspect, b.getShort(2856).toInt(),
            (0 until b.getShort(2854).toInt()).joinToString(" ") { "${b.getShort(2864 + 4 * it)}x${b.getShort(2866 + 4 * it)}" }))
    }
    /** Keep the ring inside UEFI conventional RAM, with room below its top boundary. */
    const val WINDOW_PA = RAM_BASE_PA + (WINDOWS_MEMORY_MIB - WINDOW_SIZE_MIB - WINDOW_GUARD_BELOW_TOP_MIB).toLong() * 1024 * 1024
    const val HEAP_PA = WINDOW_PA - HEAP_SIZE.toLong()
    const val USB_PA = HEAP_PA - USB_SIZE.toLong()
    const val VSOCK_PORT = 5601
    const val USB_SLOTS = 8
    /** (USB_SIZE - 64 KiB global area) / slots, as HW_USB_SLOT_STRIDE. */
    const val USB_SLOT_STRIDE = (USB_SIZE - 0x10000) / USB_SLOTS

    fun stageUnattended(ctx: Context): File {
        val root = File(ctx.filesDir, "oem").apply { mkdirs() }
        val bin = File(root, "hyperwin").apply { mkdirs() }
        ctx.assets.open("autounattend.xml").use { input ->
            File(root, "autounattend.xml").outputStream().use { input.copyTo(it) }
        }
        File(root, "hyperwin.id").writeText("hyperwin\n")
        ctx.assets.list("hyperwin")?.forEach { name ->
            ctx.assets.open("hyperwin/$name").use { input ->
                File(bin, name).outputStream().use { input.copyTo(it) }
            }
        }
        return root
    }

    /** ashmem region crosvm maps with --file-backed-mapping. Same hook SweetCider uses. */
    fun createWindow(
        seed: ByteArray,
        width: Int = FRAME_WIDTH,
        height: Int = FRAME_HEIGHT,
        cpuCount: Int = 1,
        aspect: String = "",
        refreshHz: Int = 60,
    ): SharedWindow {
        val shm = SharedMemory.create("hyperwin", WINDOW_SIZE)
        val map = shm.mapReadWrite().order(ByteOrder.LITTLE_ENDIAN)
        WindowBridge.nativeInit(map, seed)
        val valid = validFrame(width, height)
        frameWidth = if (valid) width else FRAME_WIDTH
        frameHeight = if (valid) height else FRAME_HEIGHT
        // Windows shows these as the computer and processor instead of the firmware's "Gunyah" text.
        val soc = listOf(android.os.Build.SOC_MANUFACTURER, android.os.Build.SOC_MODEL)
            .filter { it.isNotBlank() && it != android.os.Build.UNKNOWN }
        val topo = hostCpuTopology()
        val topMhz = topo?.maxMhz?.maxOrNull() ?: hostCpuMhz()
        WindowBridge.nativeConfigure(
            map, frameWidth, frameHeight, topMhz,
            android.os.Build.MANUFACTURER, android.os.Build.MODEL,
            soc.firstOrNull().orEmpty(), soc.joinToString(" "),
        )
        if (cpuCount > 1) {
            if (topo != null && topo.maxMhz.size > 1) {
                WindowBridge.nativeConfigureCpuTopology(map, topo.maxMhz, topo.minMhz, topo.capacity, topo.effClass)
            }
            WindowBridge.nativeSetCpuMask(map, cpuEnableMask(cpuCount, topo))
        }
        val native = nativeScreen()
        WindowBridge.nativeSetScreen(map, frameWidth, frameHeight, native.first, native.second, false)
        if (aspect.isNotEmpty()) writeModes(map, aspect, frameWidth to frameHeight, refreshHz)
        val pfd = fdOf(shm)
        val link = runCatching { Os.readlink("/proc/self/fd/${pfd.fd}") }.getOrDefault("?")
        // Zero until the renderer hands parts of it out; pages are only real once touched.
        val heap = SharedMemory.create("hyperwin-gpu", HEAP_SIZE)
        // The USB region starts with its global page (include/hw_usb.h): magic, version, slot count and stride,
        // host_state = 1. The rest is zero; slots fill as devices are offered.
        val usb = SharedMemory.create("hyperwin-usb", USB_SIZE)
        val usbMap = usb.mapReadWrite().order(ByteOrder.LITTLE_ENDIAN)
        usbMap.position(0)
        usbMap.put("HWUSBRNG".toByteArray())
        usbMap.putInt(8, 1)                       // version
        usbMap.putInt(12, USB_SLOTS)              // slots
        usbMap.putInt(16, 1)                      // host_state
        usbMap.putInt(28, USB_SLOT_STRIDE)        // slot_stride
        return SharedWindow(shm, map, pfd, link, heap, fdOf(heap), usb, usbMap, fdOf(usb))
    }

    private fun fdOf(shm: SharedMemory): ParcelFileDescriptor {
        val parcel = android.os.Parcel.obtain()
        shm.writeToParcel(parcel, 0)
        parcel.setDataPosition(0)
        val pfd = parcel.readFileDescriptor()
        parcel.recycle()
        return pfd
    }

    class HostCpuTopology(
        val maxMhz: IntArray,
        val minMhz: IntArray,
        val capacity: IntArray,
        val effClass: ByteArray,
    )

    /**
     * Dynamically reads each host CPU's frequency bounds, Linux scheduler capacity, and relative
     * efficiency tier (0 = lowest, higher = faster). Never assumes a fixed core layout.
     */
    fun hostCpuTopology(): HostCpuTopology? {
        val cpuDir = File("/sys/devices/system/cpu")
        val cores = (cpuDir.listFiles { f -> f.name.matches(Regex("cpu\\d+")) } ?: return null)
            .mapNotNull { f -> f.name.removePrefix("cpu").toIntOrNull()?.let { it to f } }
            .sortedBy { it.first }
        if (cores.isEmpty()) return null
        val n = cores.size.coerceAtMost(64)
        val maxMhz = IntArray(n)
        val minMhz = IntArray(n)
        val rawCap = IntArray(n)
        for (i in 0 until n) {
            val dir = cores[i].second
            maxMhz[i] = runCatching { File(dir, "cpufreq/cpuinfo_max_freq").readText().trim().toInt() / 1000 }.getOrDefault(0)
            minMhz[i] = runCatching { File(dir, "cpufreq/cpuinfo_min_freq").readText().trim().toInt() / 1000 }.getOrDefault(0)
            rawCap[i] = runCatching { File(dir, "cpu_capacity").readText().trim().toInt() }.getOrDefault(0)
        }
        val topMhz = maxMhz.maxOrNull() ?: 0
        if (topMhz <= 0) return null
        val capacity = IntArray(n) { i ->
            when {
                rawCap[i] > 0 -> rawCap[i]
                maxMhz[i] > 0 -> ((maxMhz[i].toLong() * 1024L) / topMhz).toInt().coerceAtLeast(1)
                else -> 1024
            }
        }
        for (i in 0 until n) {
            if (maxMhz[i] <= 0) maxMhz[i] = topMhz
            if (minMhz[i] <= 0 || minMhz[i] >= maxMhz[i]) minMhz[i] = (maxMhz[i] / 10).coerceAtLeast(1)
        }
        // Rank distinct performance tiers ascending: lowest tier = 0, highest = tiers.size - 1.
        val tiers = (0 until n).map { capacity[it] to maxMhz[it] }.distinct().sortedWith(compareBy({ it.first }, { it.second }))
        val effClass = ByteArray(n) { i ->
            tiers.indexOf(capacity[i] to maxMhz[i]).coerceIn(0, 255).toByte()
        }
        return HostCpuTopology(maxMhz, minMhz, capacity, effClass)
    }

    /**
     * Bitmask of host CPUs to expose to Windows when [cpuCount] is between 2 and hostCores - 1.
     * Always keeps CPU 0 (UEFI BSP), then picks the fastest remaining cores (big/mid first) so
     * Windows gets high performance while leaving the remaining cores free for Android/HyperWin.
     * Returns 0 when all host cores should be enabled.
     */
    fun cpuEnableMask(cpuCount: Int, topo: HostCpuTopology?): Long {
        val hostCores = (topo?.maxMhz?.size ?: Runtime.getRuntime().availableProcessors()).coerceIn(1, 64)
        if (cpuCount <= 1 || cpuCount >= hostCores) return 0L
        var mask = 1L // CPU 0 (BSP) is always enabled
        val rest = (1 until hostCores).sortedWith(
            compareByDescending<Int> { topo?.effClass?.getOrNull(it)?.toInt()?.and(0xFF) ?: 0 }
                .thenByDescending { topo?.maxMhz?.getOrNull(it) ?: 0 }
                .thenByDescending { it },
        )
        for (i in 0 until (cpuCount - 1).coerceAtMost(rest.size)) {
            mask = mask or (1L shl rest[i])
        }
        return mask
    }

    /** Top clock of the phone's fastest core, in MHz. */
    fun hostCpuMhz(): Int =
        (File("/sys/devices/system/cpu").listFiles { f -> f.name.matches(Regex("cpu\\d+")) } ?: emptyArray())
            .mapNotNull { runCatching { File(it, "cpufreq/cpuinfo_max_freq").readText().trim().toInt() / 1000 }.getOrNull() }
            .maxOrNull() ?: 0

    /**
     * The public Java custom-image builder currently serializes no custom memory backing files.
     * The framework still builds the normal raw AVF config internally, so intercept its
     * IVirtualizationService.createVm call and add the backing memfd immediately before parceling.
     * The hook is scoped to the synchronous VM creation call and then restored.
     */
    fun installWindowBackingHook(window: SharedWindow): AutoCloseable {
        val serviceClass = Class.forName("android.system.virtualmachine.VirtualizationService")
        val getInstance = serviceClass.getDeclaredMethod("getInstance").apply { isAccessible = true }
        val service = getInstance.invoke(null)
        val binderField = serviceClass.getDeclaredField("mBinder").apply { isAccessible = true }
        val original = requireNotNull(binderField.get(service)) { "AVF service binder is null" }
        val serviceInterface = Class.forName("android.system.virtualizationservice.IVirtualizationService")
        val proxy = Proxy.newProxyInstance(
            serviceInterface.classLoader,
            arrayOf(serviceInterface),
        ) { proxyObject, method, args ->
            when (method.name) {
                "toString" -> "HyperWin(${original})"
                "hashCode" -> System.identityHashCode(proxyObject)
                "equals" -> proxyObject === args?.firstOrNull()
                "createVm" -> {
                    val vmConfig = requireNotNull(args?.firstOrNull())
                    val rawConfig = vmConfig.javaClass.getMethod("getRawConfig").invoke(vmConfig)
                    val backingClass = Class.forName("android.system.virtualizationservice.CustomMemoryBackingFile")
                    val backings = java.lang.reflect.Array.newInstance(backingClass, 3)
                    fun backing(fd: ParcelFileDescriptor, start: Long, size: Long) = backingClass.getDeclaredConstructor().newInstance().also {
                        backingClass.getField("file").set(it, fd.dup())
                        backingClass.getField("rangeStart").setLong(it, start)
                        backingClass.getField("size").setLong(it, size)
                    }
                    java.lang.reflect.Array.set(backings, 0, backing(window.fd, WINDOW_PA, WINDOW_SIZE.toLong()))
                    java.lang.reflect.Array.set(backings, 1, backing(window.heapFd, HEAP_PA, HEAP_SIZE.toLong()))
                    java.lang.reflect.Array.set(backings, 2, backing(window.usbFd, USB_PA, USB_SIZE.toLong()))
                    rawConfig.javaClass.getField("customMemoryBackingFiles").set(rawConfig, backings)
                    invokeBinderMethod(method, original, args)
                }
                else -> invokeBinderMethod(method, original, args)
            }
        }
        binderField.set(service, proxy)
        return AutoCloseable {
            runCatching { binderField.set(service, original) }
        }
    }

    private fun invokeBinderMethod(
        method: java.lang.reflect.Method,
        target: Any,
        args: Array<out Any?>?,
    ): Any? = try {
        method.invoke(target, *(args ?: emptyArray()))
    } catch (e: InvocationTargetException) {
        throw e.targetException
    }

    fun gpuBuilder(): Any {
        val cls = Class.forName("android.system.virtualmachine.VirtualMachineCustomImageConfig\$GpuConfig\$Builder")
        val g = cls.getDeclaredConstructor().newInstance()
        fun call(name: String, arg: Any) {
            val m = cls.methods.first { it.name == name && it.parameterTypes.size == 1 }
            m.invoke(g, arg)
        }
        call("setBackend", "gfxstream")
        call("setContextTypes", arrayOf("gfxstream-vulkan"))
        call("setRendererUseVulkan", true)
        call("setRendererUseEgl", false)
        call("setRendererUseGles", false)
        call("setRendererUseSurfaceless", true)
        return cls.getMethod("build").invoke(g)!!
    }

    /** The phone's screen in pixels, landscape. */
    fun nativeScreen(): Pair<Int, Int> {
        val m = android.content.res.Resources.getSystem().displayMetrics
        return maxOf(m.widthPixels, m.heightPixels) to minOf(m.widthPixels, m.heightPixels)
    }

    class SharedWindow(
        val memory: SharedMemory,
        val buffer: ByteBuffer,
        val fd: ParcelFileDescriptor,
        val link: String,
        val heap: SharedMemory,
        val heapFd: ParcelFileDescriptor,
        val usb: SharedMemory,
        val usbBuffer: ByteBuffer,
        val usbFd: ParcelFileDescriptor,
    ) {
        private val lock = java.util.concurrent.locks.ReentrantReadWriteLock()
        @Volatile private var closed = false
        val isOpen get() = !closed

        fun <T> withBuffer(block: (ByteBuffer) -> T): T? {
            val rl = lock.readLock()
            rl.lock()
            return try {
                if (closed) null else block(buffer)
            } finally {
                rl.unlock()
            }
        }

        fun close() {
            val wl = lock.writeLock()
            wl.lock()
            try {
                if (closed) return
                closed = true
                FileShare.stop()   // its threads read the window
                BatteryBridge.stop()   // it writes the window
                UsbBridge.stop()   // and so do the USB workers
                GuestAudio.stop()  // so do its streams
                runCatching { SharedMemory.unmap(buffer) }
                runCatching { fd.close() }
                runCatching { memory.close() }
                runCatching { heapFd.close() }
                runCatching { heap.close() }
                runCatching { SharedMemory.unmap(usbBuffer) }
                runCatching { usbFd.close() }
                runCatching { usb.close() }
            } finally {
                wl.unlock()
            }
        }
    }
}

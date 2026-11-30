package dev.hyperwin.app

import java.nio.ByteBuffer

object WindowBridge {
    init { System.loadLibrary("hyperwin") }

    external fun nativeInit(buffer: ByteBuffer, seed: ByteArray)
    external fun nativeConfigure(
        buffer: ByteBuffer,
        width: Int,
        height: Int,
        cpuMhz: Int,
        systemMaker: String,
        systemModel: String,
        cpuMaker: String,
        cpuName: String,
    )
    external fun nativeConfigureCpuTopology(
        buffer: ByteBuffer,
        maxMhz: IntArray,
        minMhz: IntArray,
        capacity: IntArray,
        effClass: ByteArray,
    )
    /** Bitmask of host CPUs enabled for Windows in MATCH_HOST VMs (0 = all). */
    external fun nativeSetCpuMask(buffer: ByteBuffer, mask: Long)
    /** The Windows screen size for the indirect display: the app's choice and the phone's own size. */
    external fun nativeSetScreen(buffer: ByteBuffer, width: Int, height: Int, nativeWidth: Int, nativeHeight: Int, ask: Boolean)
    /** The sizes Windows is offered and the rate they run at (hw_abi.h, mode block); read when Windows starts. */
    external fun nativeSetModes(buffer: ByteBuffer, refreshHz: Int, shapeW: Int, shapeH: Int, defaultIndex: Int,
                                widths: IntArray, heights: IntArray)
    external fun nativePoll(buffer: ByteBuffer): Int
    external fun nativeCopyFrame(buffer: ByteBuffer, frame: ByteBuffer): Int
    /** Where [nativePresent] draws. Null stops drawing and waits for a draw in flight. */
    external fun nativeSetSurface(surface: android.view.Surface?)
    /** Shows the guest frame if it changed: 1 drew, 0 unchanged, -1 nothing to show yet. */
    external fun nativePresent(buffer: ByteBuffer): Int
    external fun nativeScanoutVisible(buffer: ByteBuffer): Boolean
    external fun nativeClearScanoutVisible(buffer: ByteBuffer)
    /** The brightest colour channel in the guest frame (0..255), or -1 when there is none. */
    external fun nativeFramePeak(buffer: ByteBuffer): Int
}

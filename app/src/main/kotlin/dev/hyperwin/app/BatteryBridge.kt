package dev.hyperwin.app

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import java.nio.ByteBuffer
import java.nio.ByteOrder

/** The phone's battery for Windows: eight words in the shared window that guest/efi/battery_ssdt.asl reads. */
object BatteryBridge {
    private const val OFFSET = 0xC00000          // HW_BATTERY (include/hw_abi.h)
    private const val MAGIC = 0x54414248         // "HBAT"
    private const val NOMINAL_VOLTS = 3.85
    private var receiver: BroadcastReceiver? = null
    private var context: Context? = null

    /** Writes the battery now, so Windows finds it as it boots, and again on every change until [stop]. */
    fun start(ctx: Context, window: ByteBuffer) {
        stop()
        val app = ctx.applicationContext
        val words = window.duplicate().order(ByteOrder.LITTLE_ENDIAN)
        val r = object : BroadcastReceiver() {
            override fun onReceive(c: Context, intent: Intent) = write(c, words, intent)
        }
        // A sticky broadcast: the current state comes back at once.
        app.registerReceiver(r, IntentFilter(Intent.ACTION_BATTERY_CHANGED))?.let { write(app, words, it) }
        receiver = r
        context = app
    }

    fun stop() {
        receiver?.let { r -> runCatching { context?.unregisterReceiver(r) } }
        receiver = null
        context = null
    }

    private fun write(ctx: Context, words: ByteBuffer, intent: Intent) {
        val scale = intent.getIntExtra(BatteryManager.EXTRA_SCALE, 100).coerceAtLeast(1)
        val percent = (intent.getIntExtra(BatteryManager.EXTRA_LEVEL, 0) * 100 / scale).coerceIn(0, 100)
        val status = intent.getIntExtra(BatteryManager.EXTRA_STATUS, 0)
        val plugged = intent.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0) != 0
        val millivolts = intent.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 3850)
        val manager = ctx.getSystemService(BatteryManager::class.java)
        // Full capacity from what is in it now and the level; a phone that does not say gets a usual 18 Wh.
        val microAmpHours = manager.getIntProperty(BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER)
        val full = if (microAmpHours > 0 && percent >= 5) (microAmpHours / 1000.0 * 100 / percent * NOMINAL_VOLTS).toInt() else 18_500
        val microAmps = manager.getIntProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW)
        val milliwatts = if (microAmps == Int.MIN_VALUE || microAmps == 0) -1     // unknown
            else (kotlin.math.abs(microAmps.toLong()) * millivolts / 1_000_000L).toInt()
        val state = when {
            status == BatteryManager.BATTERY_STATUS_CHARGING -> 2
            !plugged || status == BatteryManager.BATTERY_STATUS_DISCHARGING -> if (percent <= 5) 1 or 4 else 1
            else -> 0
        }
        val values = intArrayOf(state, (full.toLong() * percent / 100).toInt(), milliwatts, millivolts, full, full, if (plugged) 1 else 0)
        values.forEachIndexed { i, v -> words.putInt(OFFSET + 4 * (i + 1), v) }
        words.putInt(OFFSET, MAGIC)
    }
}

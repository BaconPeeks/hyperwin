package dev.hyperwin.app

import android.os.ParcelFileDescriptor
import android.util.Log
import android.view.KeyEvent
import android.view.MotionEvent
import java.io.FileOutputStream
import java.io.IOException

/**
 * Keyboard and absolute pointer for the guest over virtio-vsock. The guest's hwvsinput.sys listens
 * on HW_VSOCK_PORT_INPUT. Each message is one length byte, then:
 *   1, make code (u16), flags (1 break, 2 E0)           a set 1 scan code
 *   2, x (u16), y (u16), buttons, wheel, wheel (s16), hwheel (s16)   absolute pointer, 0..65535
 *   3, buttons (u16), lt, rt, lx ly rx ry (s16), connected   gamepad, XInput layout, player 1
 *   5, slot, then as 3                                       gamepad for players 1 to 4
 *   8, slot, gyro x y z (s16), accel x y z (s16)           motion, DualShock 4 units
 *   9, kind                                                  player 1 is 0 an Xbox 360 controller, 1 a DualShock 4
 * A second connection, to HW_VSOCK_PORT_INPUT_BACK, brings messages back from the driver:
 *   6, slot, left motor, right motor, n, n bytes              rumble
 *   4, dx (s16), dy (s16), buttons, wheel (s16), hwheel (s16)       relative pointer, mouse counts
 * Buttons: 1 left, 2 right, 4 middle, 8 back, 16 forward. Wheels in 1/120 steps; the u8 wheel in
 * message 2 is whole steps, for drivers from before the s16 ones.
 */
object VsockInput {
    private const val TAG = "HyperWin"
    private const val PORT = 5650L
    private const val BACK_PORT = 5653L
    private const val KEYBOARD = 1
    private const val POINTER = 2
    private const val RELATIVE = 4
    private const val AXIS_MAX = 65535

    private val lock = Any()
    @Volatile private var vm: Any? = null
    private var pfd: ParcelFileDescriptor? = null
    private var out: FileOutputStream? = null
    private var thread: Thread? = null
    private var buttons = 0
    private var lastX = AXIS_MAX / 2
    private var lastY = AXIS_MAX / 2

    @Volatile var connected = false
        private set
    /** Where the user last pointed, as a fraction of the guest's height. The keyboard pans to keep it in view. */
    @Volatile var focusY = 0.5f
        private set

    fun start(machine: Any) {
        synchronized(lock) {
            // Always a new thread: the previous VM's loop may still be in its sleep and exits on its own.
            vm = machine
            closeLocked()
            thread = Thread({ connectLoop(machine) }, "hw-vsock-input").apply { isDaemon = true; start() }
            Thread({ backLoop(machine) }, "hw-vsock-input-back").apply { isDaemon = true; start() }
        }
    }

    fun stop() {
        synchronized(lock) {
            vm = null
            closeLocked()
        }
    }

    private fun connectLoop(machine: Any) {
        var attempts = 0
        while (vm === machine) {
            if (!connected) {
                val socket = runCatching {
                    machine.javaClass.getMethod("connectVsock", Long::class.javaPrimitiveType)
                        .invoke(machine, PORT) as ParcelFileDescriptor
                }.getOrNull()
                if (socket != null) {
                    synchronized(lock) {
                        pfd = socket
                        out = FileOutputStream(socket.fileDescriptor)
                        connected = true
                        buttons = 0
                    }
                    Log.i(TAG, "vsock input connected after $attempts attempts")
                    GamepadInput.resend()  // a controller already plugged in shows up at once
                } else {
                    attempts++
                }
            }
            Thread.sleep(1000)
        }
    }

    private fun closeLocked() {
        connected = false
        runCatching { out?.close() }
        runCatching { pfd?.close() }
        out = null
        pfd = null
    }

    private fun send(report: ByteArray): Boolean = synchronized(lock) {
        val o = out ?: return false
        try {
            val msg = ByteArray(report.size + 1)
            msg[0] = report.size.toByte()
            System.arraycopy(report, 0, msg, 1, report.size)
            o.write(msg)
            true
        } catch (e: IOException) {
            Log.i(TAG, "vsock input dropped: ${e.message}")
            closeLocked()
            false
        }
    }

    /**
     * One player's whole state, in XInput's terms; the guest shows it as an Xbox controller. Player 1
     * also goes as message 3, for a driver from before message 5 (it loads at Windows' next start).
     */
    fun pad(slot: Int, connected: Boolean, buttons: Int, lt: Int, rt: Int, lx: Int, ly: Int, rx: Int, ry: Int): Boolean {
        val b = java.nio.ByteBuffer.allocate(15).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        b.put(5).put(slot.toByte()).putShort(buttons.toShort()).put(lt.toByte()).put(rt.toByte())
            .putShort(lx.toShort()).putShort(ly.toShort()).putShort(rx.toShort()).putShort(ry.toShort())
            .put(if (connected) 1 else 0)
        val sent = send(b.array())
        if (slot == 0) send(byteArrayOf(3) + b.array().copyOfRange(2, 15))
        return sent
    }

    /** What player 1 shows Windows: an Xbox 360 controller, or a DualShock 4 with motion. */
    fun padKind(ds4: Boolean): Boolean = send(byteArrayOf(9, if (ds4) 1 else 0))

    /** A player's motion: gyro in 1/16 degree a second, accel in 1/8192 g, DualShock 4 axes. */
    fun motion(slot: Int, v: ShortArray): Boolean {
        val b = java.nio.ByteBuffer.allocate(14).order(java.nio.ByteOrder.LITTLE_ENDIAN)
        b.put(8).put(slot.toByte())
        v.forEach { b.putShort(it) }
        return send(b.array())
    }

    /** Reads what the driver sends back: rumble. Reconnects while the VM runs. */
    private fun backLoop(machine: Any) {
        while (vm === machine) {
            val socket = runCatching {
                machine.javaClass.getMethod("connectVsock", Long::class.javaPrimitiveType)
                    .invoke(machine, BACK_PORT) as ParcelFileDescriptor
            }.getOrNull()
            if (socket == null) { Thread.sleep(1000); continue }
            Log.i(TAG, "input back channel connected")
            try {
                val input = java.io.FileInputStream(socket.fileDescriptor)
                val buf = ByteArray(512)
                var have = 0
                while (vm === machine) {
                    val n = input.read(buf, have, buf.size - have)
                    if (n <= 0) break
                    have += n
                    var pos = 0
                    while (have - pos >= 1 && have - pos >= 1 + (buf[pos].toInt() and 0xff)) {
                        val len = buf[pos].toInt() and 0xff
                        if (len >= 4 && buf[pos + 1].toInt() == 6) {
                            val raw = (0 until (buf[pos + 5].toInt() and 0xff).coerceAtMost(len - 5))
                                .joinToString(" ") { "%02x".format(buf[pos + 6 + it]) }
                            Log.d(TAG, "rumble player ${buf[pos + 2] + 1}: ${buf[pos + 3].toInt() and 0xff} " +
                                "${buf[pos + 4].toInt() and 0xff} ($raw)")
                            GamepadInput.rumble(buf[pos + 2].toInt(), buf[pos + 3].toInt() and 0xff, buf[pos + 4].toInt() and 0xff)
                        }
                        pos += 1 + len
                        if (len == 0) { pos = have; break }
                    }
                    System.arraycopy(buf, pos, buf, 0, have - pos)
                    have -= pos
                }
            } catch (e: IOException) {
                Log.i(TAG, "input back channel dropped: ${e.message}")
            } finally {
                runCatching { socket.close() }
                GamepadInput.stopAllRumble()
            }
            Thread.sleep(1000)
        }
    }

    fun key(event: KeyEvent): Boolean = synchronized(lock) {
        if (!connected) return false
        val up = when (event.action) {
            KeyEvent.ACTION_DOWN -> false
            KeyEvent.ACTION_UP -> true
            else -> return false
        }
        val evdev = if (event.scanCode != 0) event.scanCode else evdevCode(event.keyCode) ?: return false
        val (make, e0) = setOne(evdev) ?: return false
        send(byteArrayOf(KEYBOARD.toByte(), (make and 0xff).toByte(), (make shr 8).toByte(),
            ((if (up) 1 else 0) or (if (e0) 2 else 0)).toByte()))
    }

    /** Sends a virtual keyboard press/release from on-screen touch controls. */
    fun virtualKey(keyCode: Int, down: Boolean): Boolean =
        key(KeyEvent(if (down) KeyEvent.ACTION_DOWN else KeyEvent.ACTION_UP, keyCode))

    /** Sends a virtual mouse button press/release from on-screen touch controls. */
    fun virtualMouseButton(mask: Int, down: Boolean): Boolean = synchronized(lock) {
        val next = if (down) buttons or mask else buttons and mask.inv()
        relative(0, 0, next)
    }

    /** Sends relative mouse movement or wheel steps from on-screen touch controls. */
    fun virtualMouseMove(dx: Int, dy: Int, wheel: Int = 0): Boolean = synchronized(lock) {
        relative(dx, dy, buttons, wheel)
    }

    /** What fingers on the guest view do. */
    enum class TouchMode { TOUCH, TRACKPAD }
    @Volatile var touchMode = TouchMode.TOUCH

    private const val TAP_MS = 250L
    private const val TAP_SLOP_PX = 24f
    private const val SCROLL_STEP_PX = 36f
    private const val PAD_SPEED = 1.4f
    private var gesture = 0                 // which path took this gesture: 0 pointer, 1 touch, 2 trackpad
    private var padX = 0f
    private var padY = 0f
    private var padTravel = 0f
    private var padFingers = 0
    private var padDownAt = 0L
    private var padDragging = false
    private var padLastTap = 0L
    private var padScroll = 0f
    private val tapHandler = android.os.Handler(android.os.Looper.getMainLooper())
    private val pendingTap = Runnable { relative(0, 0, 1); relative(0, 0, 0) }

    /**
     * Finger on the guest view. Touch mode sends every finger to Windows as a touch screen contact
     * when the guest agent is up, else one finger as the pointer. Trackpad mode moves the pointer,
     * except on Windows' touch keyboard, whose keys take touches in both modes.
     */
    fun touch(event: MotionEvent, viewWidth: Int, viewHeight: Int): Boolean {
        if (event.actionMasked == MotionEvent.ACTION_DOWN) gesture = when {
            touchMode == TouchMode.TRACKPAD && !onWindowsKeyboard(event.getX(0), event.getY(0), viewWidth, viewHeight) -> 2
            HidInput.connected || GuestAgent.touchReady -> 1
            else -> 0
        }
        return when (gesture) {
            // Windows' own touch screen and Precision Touchpad when hwhid.sys is there (HidInput).
            1 -> {
                guestPosition(event.getX(0), event.getY(0), viewWidth, viewHeight, clamp = true)?.let { focusY = it.second / AXIS_MAX.toFloat() }
                HidInput.screen(event) { x, y -> guestPosition(x, y, viewWidth, viewHeight, clamp = true) } ||
                    contacts(event, viewWidth, viewHeight)
            }
            // A relative mouse, not Windows' touchpad: games that read the mouse turn with it too.
            2 -> trackpad(event, viewWidth, viewHeight)
            else -> finger(event, viewWidth, viewHeight)
        }
    }

    private fun onWindowsKeyboard(x: Float, y: Float, viewWidth: Int, viewHeight: Int): Boolean {
        val keys = GuestAgent.windowsKeyboard ?: return false
        val (gx, gy) = guestPosition(x, y, viewWidth, viewHeight) ?: return false
        return keys.contains(gx, gy)
    }

    /** All fingers still down, as HW_AGENT_TOUCH: count, then id, x, y per contact. */
    private fun contacts(event: MotionEvent, viewWidth: Int, viewHeight: Int): Boolean {
        val gone = when (event.actionMasked) {
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> -1
            MotionEvent.ACTION_POINTER_UP -> event.actionIndex
            else -> -2
        }
        val out = java.io.ByteArrayOutputStream()
        out.write(0)
        var n = 0
        for (i in 0 until event.pointerCount) {
            if (gone == -1 || i == gone || n == 10) continue
            val (x, y) = guestPosition(event.getX(i), event.getY(i), viewWidth, viewHeight, clamp = true) ?: continue
            if (n == 0) focusY = y / AXIS_MAX.toFloat()
            out.write(event.getPointerId(i)); out.write(x and 0xff); out.write(x shr 8); out.write(y and 0xff); out.write(y shr 8)
            n++
        }
        return GuestAgent.touch(out.toByteArray().also { it[0] = n.toByte() })
    }

    /**
     * Laptop trackpad as a relative mouse: drag moves, tap clicks, two fingers scroll or right-click,
     * tap then drag holds. Movement goes as mouse counts, so games that hide the cursor still turn.
     */
    private fun trackpad(event: MotionEvent, viewWidth: Int, viewHeight: Int): Boolean {
        val skip = if (event.actionMasked == MotionEvent.ACTION_POINTER_UP) event.actionIndex else -1
        val live = (0 until event.pointerCount).filter { it != skip }
        val x = live.map { event.getX(it) }.average().toFloat()
        val y = live.map { event.getY(it) }.average().toFloat()
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                padTravel = 0f; padScroll = 0f; padFingers = 1; padDownAt = event.eventTime
                restX = 0f; restY = 0f
                // A touch right after a tap: the tap's click has not gone yet (pendingTap), so this is
                // tap-and-drag: the button goes down and stays down until this finger lifts.
                padDragging = event.eventTime - padLastTap < TAP_MS && tapHandler.hasCallbacks(pendingTap)
                if (padDragging) {
                    tapHandler.removeCallbacks(pendingTap)
                    relative(0, 0, 1)
                }
            }
            MotionEvent.ACTION_POINTER_DOWN -> padFingers = maxOf(padFingers, event.pointerCount)
            MotionEvent.ACTION_MOVE -> {
                val dx = x - padX
                val dy = y - padY
                padTravel += kotlin.math.abs(dx) + kotlin.math.abs(dy)
                if (event.pointerCount >= 2) {
                    padScroll += dy
                    val steps = (padScroll / SCROLL_STEP_PX).toInt()
                    if (steps != 0) { padScroll -= steps * SCROLL_STEP_PX; relative(0, 0, buttons, steps * 120) }
                } else if (padTravel > TAP_SLOP_PX) {
                    // Phone pixels to Windows pixels, so a drag across the view crosses Windows' screen.
                    val scale = minOf(viewWidth.toFloat() / AvfPlan.frameWidth, viewHeight.toFloat() / AvfPlan.frameHeight)
                    val mx = restX + dx * PAD_SPEED * gameSpeed / scale
                    val my = restY + dy * PAD_SPEED * gameSpeed / scale
                    val ix = mx.toInt()
                    val iy = my.toInt()
                    restX = mx - ix
                    restY = my - iy
                    relative(ix, iy, buttons)
                }
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val tapped = event.actionMasked == MotionEvent.ACTION_UP && padTravel <= TAP_SLOP_PX &&
                    event.eventTime - padDownAt < TAP_MS
                if (padDragging) {
                    relative(0, 0, 0)
                    // Two quick taps with no drag: a double click.
                    if (tapped) { relative(0, 0, 1); relative(0, 0, 0) }
                } else if (tapped && padFingers >= 2) {
                    relative(0, 0, 2)
                    relative(0, 0, 0)
                } else if (tapped) {
                    // The click waits a moment: another touch in that time turns it into a drag instead.
                    padLastTap = event.eventTime
                    tapHandler.postDelayed(pendingTap, TAP_MS)
                }
                padDragging = false
            }
        }
        padX = x
        padY = y
        return true
    }

    /** One finger as the pointer: absolute position, primary button while touching, two fingers right-click. */
    private fun finger(event: MotionEvent, viewWidth: Int, viewHeight: Int): Boolean {
        val ending = event.actionMasked == MotionEvent.ACTION_UP || event.actionMasked == MotionEvent.ACTION_CANCEL ||
            event.actionMasked == MotionEvent.ACTION_POINTER_UP
        val pos = guestPosition(event.getX(0), event.getY(0), viewWidth, viewHeight)
            ?: if (ending) lastX to lastY else return true
        return when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> pointer(pos, 1)
            MotionEvent.ACTION_MOVE -> pointer(pos, if (event.pointerCount > 1) buttons else 1)
            MotionEvent.ACTION_POINTER_DOWN -> pointer(pos, 2)
            MotionEvent.ACTION_POINTER_UP, MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> pointer(pos, 0)
            else -> true
        }
    }

    /**
     * A mouse held by the app (View.requestPointerCapture, MainActivity.updateCapture): Android's own pointer is
     * gone and every movement comes as counts, sent on as a relative mouse like a PC's. Wheels too.
     */
    fun captured(event: MotionEvent): Boolean {
        if (event.actionMasked == MotionEvent.ACTION_SCROLL) {
            val (v, h) = wheels(event)
            return relative(0, 0, buttons, v, h)
        }
        var dx = restX
        var dy = restY
        for (i in 0 until event.historySize) {
            dx += event.getHistoricalAxisValue(MotionEvent.AXIS_X, i) * gameSpeed
            dy += event.getHistoricalAxisValue(MotionEvent.AXIS_Y, i) * gameSpeed
        }
        dx += event.getAxisValue(MotionEvent.AXIS_X) * gameSpeed
        dy += event.getAxisValue(MotionEvent.AXIS_Y) * gameSpeed
        val ix = dx.toInt()
        val iy = dy.toInt()
        restX = dx - ix
        restY = dy - iy
        return relative(ix, iy, mouseButtons(event))
    }

    /** Hardware mouse: hover moves, buttons follow the Android button state, wheels scroll. */
    fun mouse(event: MotionEvent, viewWidth: Int, viewHeight: Int): Boolean {
        if (event.actionMasked == MotionEvent.ACTION_SCROLL) {
            val (v, h) = wheels(event)
            return (v == 0 && h == 0) || relative(0, 0, buttons, v, h)
        }
        // Movement as mouse counts, as a mouse on a PC sends: games that hold the pointer still turn.
        if (event.actionMasked == MotionEvent.ACTION_HOVER_MOVE || event.actionMasked == MotionEvent.ACTION_MOVE) {
            var dx = restX
            var dy = restY
            for (i in 0 until event.historySize) {
                dx += event.getHistoricalAxisValue(MotionEvent.AXIS_RELATIVE_X, i) * gameSpeed
                dy += event.getHistoricalAxisValue(MotionEvent.AXIS_RELATIVE_Y, i) * gameSpeed
            }
            dx += event.getAxisValue(MotionEvent.AXIS_RELATIVE_X) * gameSpeed
            dy += event.getAxisValue(MotionEvent.AXIS_RELATIVE_Y) * gameSpeed
            val ix = dx.toInt()
            val iy = dy.toInt()
            restX = dx - ix
            restY = dy - iy
            return relative(ix, iy, mouseButtons(event))
        }
        return relative(0, 0, mouseButtons(event))
    }

    private fun mouseButtons(event: MotionEvent): Int {
        var state = 0
        if (event.buttonState and MotionEvent.BUTTON_PRIMARY != 0) state = state or 1
        if (event.buttonState and MotionEvent.BUTTON_SECONDARY != 0) state = state or 2
        if (event.buttonState and MotionEvent.BUTTON_TERTIARY != 0) state = state or 4
        if (event.buttonState and MotionEvent.BUTTON_BACK != 0) state = state or 8
        if (event.buttonState and MotionEvent.BUTTON_FORWARD != 0) state = state or 16
        return state
    }

    // Wheel fractions left over from rounding to 1/120 steps, carried into the next event.
    private var wheelRest = 0f
    private var hwheelRest = 0f

    /** The event's wheels in 1/120 steps, history included: a smooth wheel or touchpad keeps its fractions. */
    private fun wheels(event: MotionEvent): Pair<Int, Int> {
        var v = wheelRest
        var h = hwheelRest
        for (i in 0 until event.historySize) {
            v += event.getHistoricalAxisValue(MotionEvent.AXIS_VSCROLL, i) * 120
            h += event.getHistoricalAxisValue(MotionEvent.AXIS_HSCROLL, i) * 120
        }
        v += event.getAxisValue(MotionEvent.AXIS_VSCROLL) * 120
        h += event.getAxisValue(MotionEvent.AXIS_HSCROLL) * 120
        val vi = v.toInt().coerceIn(-32767, 32767)
        val hi = h.toInt().coerceIn(-32767, 32767)
        wheelRest = v - vi
        hwheelRest = h - hi
        return vi to hi
    }

    /** "Mouse speed", 0.25 to 4: the trackpad and a plugged-in mouse. */
    @Volatile var gameSpeed = 1f
    private var restX = 0f
    private var restY = 0f

    /** Relative movement in mouse counts, split into messages that fit 16 bits. */
    fun relative(dx: Int, dy: Int, state: Int, wheel: Int = 0, hwheel: Int = 0): Boolean = synchronized(lock) {
        if (!connected) return false
        if (dx == 0 && dy == 0 && wheel == 0 && hwheel == 0 && state == buttons) return true
        buttons = state
        var x = dx
        var y = dy
        do {
            val sx = x.coerceIn(-32767, 32767)
            val sy = y.coerceIn(-32767, 32767)
            x -= sx
            y -= sy
            val last = x == 0 && y == 0
            val w = if (last) wheel else 0
            val h = if (last) hwheel else 0
            if (!send(byteArrayOf(RELATIVE.toByte(), sx.toByte(), (sx shr 8).toByte(), sy.toByte(), (sy shr 8).toByte(),
                    state.toByte(), w.toByte(), (w shr 8).toByte(), h.toByte(), (h shr 8).toByte()))) return false
        } while (!last)
        true
    }

    private fun pointer(pos: Pair<Int, Int>, state: Int, wheel: Int = 0, hwheel: Int = 0): Boolean = synchronized(lock) {
        if (!connected) return false
        buttons = state
        lastX = pos.first
        lastY = pos.second
        focusY = lastY / AXIS_MAX.toFloat()
        send(byteArrayOf(
            POINTER.toByte(),
            (lastX and 0xff).toByte(), (lastX shr 8).toByte(),
            (lastY and 0xff).toByte(), (lastY shr 8).toByte(),
            state.toByte(), (wheel / 120).coerceIn(-127, 127).toByte(),
            wheel.toByte(), (wheel shr 8).toByte(), hwheel.toByte(), (hwheel shr 8).toByte(),
        ))
    }

    /** Same letterboxing as GuestDisplay.fitRect. Touches on the black bars are ignored. */
    private fun guestPosition(x: Float, y: Float, width: Int, height: Int, clamp: Boolean = false): Pair<Int, Int>? {
        if (width <= 0 || height <= 0) return null
        val scale = minOf(width.toFloat() / AvfPlan.frameWidth, height.toFloat() / AvfPlan.frameHeight)
        val w = AvfPlan.frameWidth * scale
        val h = AvfPlan.frameHeight * scale
        val fx = (x - (width - w) / 2f) / w
        val fy = (y - (height - h) / 2f) / h
        if (!clamp && (fx < -0.02f || fx > 1.02f || fy < -0.02f || fy > 1.02f)) return null
        return (fx.coerceIn(0f, 1f) * AXIS_MAX).toInt() to (fy.coerceIn(0f, 1f) * AXIS_MAX).toInt()
    }

    /** Linux evdev codes below 89 are the PC set 1 make codes; the navigation block needs E0. */
    private fun setOne(evdev: Int): Pair<Int, Boolean>? = when (evdev) {
        in 1..88 -> evdev to false
        96 -> 0x1C to true
        97 -> 0x1D to true
        98 -> 0x35 to true
        100 -> 0x38 to true
        102 -> 0x47 to true
        103 -> 0x48 to true
        104 -> 0x49 to true
        105 -> 0x4B to true
        106 -> 0x4D to true
        107 -> 0x4F to true
        108 -> 0x50 to true
        109 -> 0x51 to true
        110 -> 0x52 to true
        111 -> 0x53 to true
        125 -> 0x5B to true
        126 -> 0x5C to true
        127 -> 0x5D to true
        else -> null
    }

    private val letterEvdev = intArrayOf(
        30, 48, 46, 32, 18, 33, 34, 35, 23, 36, 37, 38, 50,
        49, 24, 25, 16, 19, 31, 20, 22, 47, 17, 45, 21, 44,
    )
    private val digitEvdev = intArrayOf(11, 2, 3, 4, 5, 6, 7, 8, 9, 10)

    /** Soft keyboards report scanCode 0; map the Android key code to its evdev code. */
    private fun evdevCode(keyCode: Int): Int? {
        if (keyCode in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z) return letterEvdev[keyCode - KeyEvent.KEYCODE_A]
        if (keyCode in KeyEvent.KEYCODE_0..KeyEvent.KEYCODE_9) return digitEvdev[keyCode - KeyEvent.KEYCODE_0]
        if (keyCode in KeyEvent.KEYCODE_F1..KeyEvent.KEYCODE_F10) return 59 + keyCode - KeyEvent.KEYCODE_F1
        return when (keyCode) {
            KeyEvent.KEYCODE_ESCAPE -> 1
            KeyEvent.KEYCODE_MINUS -> 12
            KeyEvent.KEYCODE_EQUALS -> 13
            KeyEvent.KEYCODE_DEL -> 14
            KeyEvent.KEYCODE_TAB -> 15
            KeyEvent.KEYCODE_LEFT_BRACKET -> 26
            KeyEvent.KEYCODE_RIGHT_BRACKET -> 27
            KeyEvent.KEYCODE_ENTER -> 28
            KeyEvent.KEYCODE_CTRL_LEFT -> 29
            KeyEvent.KEYCODE_SEMICOLON -> 39
            KeyEvent.KEYCODE_APOSTROPHE -> 40
            KeyEvent.KEYCODE_GRAVE -> 41
            KeyEvent.KEYCODE_SHIFT_LEFT -> 42
            KeyEvent.KEYCODE_BACKSLASH -> 43
            KeyEvent.KEYCODE_COMMA -> 51
            KeyEvent.KEYCODE_PERIOD -> 52
            KeyEvent.KEYCODE_SLASH -> 53
            KeyEvent.KEYCODE_SHIFT_RIGHT -> 54
            KeyEvent.KEYCODE_ALT_LEFT -> 56
            KeyEvent.KEYCODE_SPACE -> 57
            KeyEvent.KEYCODE_CAPS_LOCK -> 58
            KeyEvent.KEYCODE_F11 -> 87
            KeyEvent.KEYCODE_F12 -> 88
            KeyEvent.KEYCODE_NUMPAD_ENTER -> 96
            KeyEvent.KEYCODE_CTRL_RIGHT -> 97
            KeyEvent.KEYCODE_ALT_RIGHT -> 100
            KeyEvent.KEYCODE_MOVE_HOME -> 102
            KeyEvent.KEYCODE_DPAD_UP -> 103
            KeyEvent.KEYCODE_PAGE_UP -> 104
            KeyEvent.KEYCODE_DPAD_LEFT -> 105
            KeyEvent.KEYCODE_DPAD_RIGHT -> 106
            KeyEvent.KEYCODE_MOVE_END -> 107
            KeyEvent.KEYCODE_DPAD_DOWN -> 108
            KeyEvent.KEYCODE_PAGE_DOWN -> 109
            KeyEvent.KEYCODE_INSERT -> 110
            KeyEvent.KEYCODE_FORWARD_DEL -> 111
            KeyEvent.KEYCODE_META_LEFT -> 125
            KeyEvent.KEYCODE_META_RIGHT -> 126
            KeyEvent.KEYCODE_MENU -> 127
            else -> null
        }
    }
}

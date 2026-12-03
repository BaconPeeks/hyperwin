package dev.hyperwin.app

import android.content.ClipData
import android.content.ClipboardManager
import android.graphics.drawable.GradientDrawable
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.util.Log
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import androidx.lifecycle.Lifecycle
import androidx.activity.OnBackPressedCallback
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import com.google.android.material.card.MaterialCardView
import com.google.android.material.color.DynamicColors
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import com.google.android.material.progressindicator.CircularProgressIndicator
import dev.hyperwin.app.Ui.dp
import dev.hyperwin.app.Ui.fill
import dev.hyperwin.app.Ui.spaced
import dev.hyperwin.app.Ui.themeColor
import com.google.android.material.R as M

/**
 * One activity, three screens: the first-run setup slides, the settings (home) screen, and Windows
 * itself with a small pull-down toolbar. Settings are kept in the machine's machine.json and in
 * the app's preferences, so they are there again on the next launch.
 */
class MainActivity : AppCompatActivity(), HomeScreen.Actions {
    private enum class Screen { SETUP, HOME, WINDOWS }

    private val console = StringBuilder()
    private val prefs by lazy { getSharedPreferences("hyperwin", MODE_PRIVATE) }
    private val ui = Handler(Looper.getMainLooper())
    private var screen = Screen.HOME
    private var status = "Ready to start."
    private var replaceOldMachines = false
    private var keyboardHeight = 0
    private var starting = false

    private lateinit var root: FrameLayout
    private lateinit var guest: GuestView
    private lateinit var guestDisplay: GuestDisplay
    private lateinit var guestLayer: FrameLayout
    private lateinit var booting: LinearLayout
    private lateinit var bootingText: TextView
    private lateinit var toolbar: FrameLayout
    private lateinit var handle: View
    private lateinit var bar: View
    private lateinit var modalCard: View
    private lateinit var fpsHud: TextView
    private lateinit var fpsPing: View
    private var fpsHudOn = false
    private var lastGamePresents = -1L
    private var lastFpsSampleNs = 0L
    private var lastPingPresents = -1L
    private var lastPingActiveNs = 0L
    private var pingToggle = false
    private var pingRunning = false
    private lateinit var homeLayer: FrameLayout
    private lateinit var setupLayer: FrameLayout
    private lateinit var home: HomeScreen
    private var setup: SetupFlow? = null

    private val pickIso = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) setup?.onIsoPicked(uri)
    }
    private val pickDxvk = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri == null) return@registerForActivityResult
        Thread {
            val (id, error) = runCatching { HwGpu.importDxvk(this, uri) }.getOrElse { null to (it.message ?: "Could not read that file.") }
            runOnUiThread {
                if (id == null) {
                    MaterialAlertDialogBuilder(this).setTitle("Not a DXVK for this app")
                        .setMessage(error).setPositiveButton("OK", null).show()
                    return@runOnUiThread
                }
                HwGpu.useDxvk(this, id)
                HwGpu.restartGames()
                home.refreshGraphics()
            }
        }.start()
    }
    /** One picker for both: a file that is a wrapper becomes a layer, anything else a driver. */
    private val pickDriver = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri == null) return@registerForActivityResult
        Thread {
            var title = "No driver found"
            var error: String? = "Choose a Vulkan driver or HyperWin layer: a .so, or a .zip that holds one."
            val ok = runCatching {
                if (HwGpu.isLayerFile(this, uri)) {
                    title = "Not a layer for this app"
                    val (id, why) = HwGpu.importLayer(this, uri)
                    error = why
                    id != null
                } else {
                    HwGpu.importDriver(this, uri)?.also { HwGpu.useDriver(this, it) } != null
                }
            }.getOrElse { error = it.message ?: "Could not read that file."; false }
            runOnUiThread {
                if (!ok) {
                    MaterialAlertDialogBuilder(this).setTitle(title).setMessage(error).setPositiveButton("OK", null).show()
                    return@runOnUiThread
                }
                HwGpu.restartGames()
                if (screen == Screen.HOME) home.refresh(AvfLaunch.machine != null, status)
            }
        }.start()
    }
    private val requestMic = registerForActivityResult(ActivityResultContracts.RequestPermission()) {
        GuestAudio.micChanged(this)
    }
    private val requestNotifications = registerForActivityResult(ActivityResultContracts.RequestPermission()) {
        if (it) WindowsService.refresh(this)
    }
    private var micAsked = false
    private var notificationsAsked = false
    private val controls by lazy { InputControlsView(this).apply { visibility = View.GONE } }

    private fun toggleControls(edit: Boolean) {
        if (controls.visibility == View.VISIBLE && controls.editMode == edit) {
            controls.editMode = false; controls.visibility = View.GONE; return
        }
        TouchControlsManager.ensureDefaults(this)
        val all = TouchControlsManager.listProfiles(this)
        controls.profile = TouchControlsManager.getProfile(this, TouchControlsManager.activeProfileId(this)) ?: all.firstOrNull()
        controls.overlayOpacity = TouchControlsManager.overlayOpacity(this)
        controls.blockOutsideTouch = TouchControlsManager.blockOutsideTouch(this)
        controls.onProfileChanged = { controls.profile?.let { TouchControlsManager.saveProfile(this, it) } }
        controls.editMode = edit
        controls.visibility = View.VISIBLE
    }

    private val importIcp = registerForActivityResult(androidx.activity.result.contract.ActivityResultContracts.GetContent()) { uri ->
        if (uri != null) try {
            val text = contentResolver.openInputStream(uri)!!.use { it.readBytes().decodeToString() }
            val p = TouchControlsManager.importProfile(this, text)
            TouchControlsManager.setActiveProfileId(this, p.id)
            controls.profile = p
            Toast.makeText(this, "Imported ${p.name}", Toast.LENGTH_SHORT).show()
        } catch (e: Exception) { Toast.makeText(this, "Not a Winlator controls file", Toast.LENGTH_SHORT).show() }
    }

    private fun menu(anchor: View, vararg actions: Pair<String, () -> Unit>) {
        ui.removeCallbacks(collapseToolbar)
        android.widget.PopupMenu(this, anchor).apply {
            actions.forEachIndexed { i, a -> menu.add(0, i, i, a.first) }
            setOnMenuItemClickListener { actions[it.itemId].second(); true }
            setOnDismissListener { nudgeToolbar() }
        }.show()
    }

    private fun controlsMenu(anchor: View) {
        val shown = controls.visibility == View.VISIBLE && !controls.editMode
        menu(anchor,
            (if (shown) "Hide touch controls" else "Show touch controls") to { toggleControls(false) },
            "Edit touch controls" to { toggleControls(true) },
            "Profiles…" to { pickProfile() })
    }

    private fun pickProfile() {
        TouchControlsManager.ensureDefaults(this)
        val all = TouchControlsManager.listProfiles(this)
        val apply = { p: ControlsProfile ->
            TouchControlsManager.setActiveProfileId(this, p.id)
            controls.profile = p
        }
        MaterialAlertDialogBuilder(this).setTitle("Controls profile")
            .setItems((all.map { it.name } + listOf("New copy of current", "Rename current", "Copy current to clipboard", "Import from clipboard", "Import Winlator .icp file")).toTypedArray()) { _, i ->
                val cur = controls.profile ?: all.firstOrNull()
                val cm = getSystemService(android.content.ClipboardManager::class.java)
                if (i < all.size) apply(all[i])
                else when (i - all.size) {
                    0 -> cur?.let { apply(TouchControlsManager.duplicateProfile(this, it)) }
                    1 -> cur?.let { p ->
                        val input = android.widget.EditText(this).apply { setText(p.name) }
                        MaterialAlertDialogBuilder(this).setTitle("Rename").setView(input)
                            .setPositiveButton("Save") { _, _ -> TouchControlsManager.renameProfile(this, p, input.text.toString()) }
                            .setNegativeButton("Cancel", null).show()
                    }
                    2 -> cur?.let {
                        cm.setPrimaryClip(android.content.ClipData.newPlainText("controls", TouchControlsManager.exportProfileJson(it)))
                        Toast.makeText(this, "Copied", Toast.LENGTH_SHORT).show()
                    }
                    4 -> importIcp.launch("*/*")
                    else -> try {
                        apply(TouchControlsManager.importProfile(this, cm.primaryClip?.getItemAt(0)?.text.toString()))
                    } catch (e: Exception) { Toast.makeText(this, "Clipboard has no controls profile", Toast.LENGTH_SHORT).show() }
                }
            }
            .setNegativeButton("Delete current") { _, _ ->
                controls.profile?.let { TouchControlsManager.deleteProfile(this, it.id) }
                controls.profile = TouchControlsManager.listProfiles(this).firstOrNull()
            }
            .setPositiveButton("Close", null).show()
    }

    private val collapseToolbar = Runnable { showBar(false) }
    private val hideBooting = Runnable { booting.visibility = View.GONE }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (screen == Screen.WINDOWS && GamepadInput.onKey(event)) return true
        if (screen == Screen.WINDOWS && event.keyCode !in HOST_KEYS &&
            (event.action == KeyEvent.ACTION_DOWN || event.action == KeyEvent.ACTION_UP) && AvfLaunch.key(event)
        ) return true
        return super.dispatchKeyEvent(event)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        DynamicColors.applyToActivityIfAvailable(this)
        super.onCreate(savedInstanceState)
        WindowCompat.setDecorFitsSystemWindows(window, false)
        VsockInput.touchMode = if (prefs.getBoolean(TRACKPAD, false)) VsockInput.TouchMode.TRACKPAD else VsockInput.TouchMode.TOUCH
        VsockInput.gameSpeed = prefs.getFloat(GAME_SPEED, 1f)
        GamepadInput.register(this)
        // A mouse plugged in or taken out: Windows takes it over, or lets it go.
        getSystemService(android.hardware.input.InputManager::class.java).registerInputDeviceListener(
            object : android.hardware.input.InputManager.InputDeviceListener {
                override fun onInputDeviceAdded(id: Int) = updateCapture()
                override fun onInputDeviceRemoved(id: Int) = updateCapture()
                override fun onInputDeviceChanged(id: Int) = updateCapture()
            }, ui)
        // A fresh process holds no VM, so one still running from an earlier session cannot be resumed.
        if (AvfLaunch.machine == null && VmAccess.granted(this)) Thread { AvfLaunch.killStale(this) }.start()

        guest = GuestView(this).apply {
            contentDescription = "Windows display. Touch works as a touch screen, or as a trackpad in trackpad mode. " +
                "A hardware keyboard and mouse also work."
            isFocusable = true
            isFocusableInTouchMode = true
            requestUnbufferedDispatch(InputDevice.SOURCE_ANY)
            setOnTouchListener { view, event ->
                if (event.actionMasked == MotionEvent.ACTION_DOWN) view.requestFocus()
                if (event.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE) VsockInput.mouse(event, view.width, view.height)
                else VsockInput.touch(event, view.width, view.height)
                if (event.actionMasked == MotionEvent.ACTION_UP) {
                    view.performClick()
                    if (keyboardHeight > 0) panForKeyboard()
                }
                true
            }
            // Windows draws the pointer; the phone's own would sit beside it.
            pointerIcon = android.view.PointerIcon.getSystemIcon(this@MainActivity, android.view.PointerIcon.TYPE_NULL)
            setOnCapturedPointerListener { _, event -> VsockInput.captured(event) }
            setOnGenericMotionListener { view, event ->
                if (GamepadInput.isGamepad(event.source)) GamepadInput.onMotion(event)
                else if ((event.source and InputDevice.SOURCE_MOUSE) == InputDevice.SOURCE_MOUSE) VsockInput.mouse(event, view.width, view.height)
                else false
            }
        }
        guestLayer = FrameLayout(this).apply {
            setBackgroundColor(0xff000000.toInt())
            addView(guest, FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH, Gravity.CENTER))
            addView(controls, FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH))
        }
        guestDisplay = GuestDisplay(guest) {
            // The first changed frame after the firmware's blank one is Windows drawing.
            runOnUiThread { ui.removeCallbacks(hideBooting); hideBooting.run() }
            GameSettings.loading(this, false)
        }
        bootingText = Ui.text(this, M.attr.textAppearanceTitleMedium).apply { setTextColor(0xffffffff.toInt()) }
        booting = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER
            visibility = View.GONE
            addView(CircularProgressIndicator(this@MainActivity).apply { isIndeterminate = true },
                LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP))
            addView(bootingText.spaced(20, Ui.WRAP))
        }
        buildToolbar()
        // The layers carry the surface colour, so it also fills behind the system bars and cutout.
        homeLayer = FrameLayout(this).apply { setBackgroundColor(themeColor(M.attr.colorSurface)) }
        setupLayer = FrameLayout(this).apply { setBackgroundColor(themeColor(M.attr.colorSurface)) }
        home = HomeScreen(this, prefs, this)
        homeLayer.fill(home.view)

        root = FrameLayout(this).apply {
            setBackgroundColor(0xff000000.toInt())
            fill(guestLayer)
            fill(booting)
            fill(toolbar)
            fill(homeLayer)
            fill(setupLayer)
        }
        setContentView(root)
        ViewCompat.setOnApplyWindowInsetsListener(root) { _, insets ->
            val bars = insets.getInsets(WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout())
            val keyboard = insets.getInsets(WindowInsetsCompat.Type.ime()).bottom
            listOf(homeLayer, setupLayer).forEach { it.setPadding(bars.left, bars.top, bars.right, maxOf(bars.bottom, keyboard)) }
            keyboardHeight = keyboard
            panForKeyboard()
            (handle.layoutParams as FrameLayout.LayoutParams).topMargin = bars.top
            handle.requestLayout()
            (fpsHud.layoutParams as FrameLayout.LayoutParams).apply {
                topMargin = bars.top + dp(6)
                marginStart = bars.left + dp(8)
            }
            fpsHud.requestLayout()
            insets
        }
        // Run the phone's screen at its fastest rate, so Windows frames are shown as soon as they change,
        // or at 60 Hz in the Game Dashboard's Battery mode or while the phone is hot.
        applyDisplayMode()
        GameSettings.onChange = {
            applyDisplayMode()
            if (GameSettings.hot && screen == Screen.WINDOWS)
                // With "Keep the phone cool" off nothing is limited: say only what is true.
                android.widget.Toast.makeText(this,
                    if (GameSettings.capped(this)) "Phone is hot, limiting to 60 fps" else "Phone is hot. Games may slow down.",
                    android.widget.Toast.LENGTH_LONG).show()
        }
        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                when {
                    screen == Screen.SETUP && setup?.back() == true -> Unit
                    screen == Screen.SETUP && preparedMachine() != null -> {
                        replaceOldMachines = false
                        show(Screen.HOME)
                    }
                    screen == Screen.HOME && AvfLaunch.machine != null -> show(Screen.WINDOWS)
                    screen == Screen.WINDOWS -> showBar(true)       // never drop out of a running Windows
                    else -> finish()
                }
            }
        })

        val isoExtra = intent.getStringExtra(EXTRA_PREPARE_ISO)
        when {
            AvfLaunch.machine != null -> {                          // the activity was rebuilt under a running VM
                show(Screen.WINDOWS)
                guestDisplay.vmStarted(AvfLaunch.sharedWindow)
            }
            savedInstanceState == null && isoExtra != null -> {
                // Unattended setup (adb): am start -n dev.hyperwin.app/.MainActivity --es prepareIso <uri>
                val machine = Machine.create(this).apply {
                    source = isoExtra
                    sourceName = isoExtra.substringAfterLast('/')
                    save()
                }
                openSetup().showWorking()
                runPrep(machine)
            }
            preparedMachine() == null -> openSetup()                // first launch: the setup slides
            intent.getBooleanExtra("windows", false) || prefs.getBoolean(BOOT_ON_LAUNCH, false) -> startWindows()
            else -> show(Screen.HOME)
        }
    }

    // crosvm pins one of Windows' processors to a small core. Cool, the pins help; on a warm phone, with every core
    // slowed, that one holds Windows back. So let go of the pins once the phone warms up. They stay off until Windows
    // restarts. `setprop debug.hyperwin.keeppins 1` keeps them.
    private val freeHotCores = object : Runnable {
        override fun run() {
            if (AvfLaunch.machine == null) return
            val warm = getSystemService(android.os.PowerManager::class.java).currentThermalStatus >=
                android.os.PowerManager.THERMAL_STATUS_LIGHT
            if (warm && lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED)) CorePinReleaseActivity.start(this@MainActivity)
            else root.postDelayed(this, 30_000)
        }
    }

    override fun onResume() {
        setGameFpsPing(true)
        super.onResume()
        FileShare.publish(this)   // the all-files permission may have just been granted
        GuestAudio.micChanged(this)   // so may the microphone
        GuestAudio.askMic = { runOnUiThread { askMic() } }
        if (GuestAudio.micWanted) askMic()
        GuestAgent.onGuestRebootNeeded = { runOnUiThread { askGuestReboot() } }
        if (GuestAgent.guestRebootNeeded) askGuestReboot()
        GamepadInput.resume()
        if (AvfLaunch.machine != null) guestDisplay.vmStarted(AvfLaunch.sharedWindow)
        followSize.run()
        if (screen == Screen.WINDOWS) immersive(true)
        applyDisplayMode()   // the Game Dashboard mode may have changed meanwhile
    }

    private fun applyDisplayMode() {
        val modeId = if (screen == Screen.WINDOWS || GameSettings.capped(this)) {
            GameSettings.displayMode(this, display)?.modeId ?: 0
        } else 0
        if (window.attributes.preferredDisplayModeId != modeId)
            window.attributes = window.attributes.also { it.preferredDisplayModeId = modeId }
        if (::guestDisplay.isInitialized) guestDisplay.updateFrameRate()
    }

    override fun onPause() {
        setGameFpsPing(false)
        super.onPause()
        root.removeCallbacks(followSize)
        GuestAudio.askMic = null
        GuestAgent.onGuestRebootNeeded = null
        GamepadInput.pause()
    }

    // ---- a plugged-in mouse belongs to Windows ----
    // While the Windows screen is up, a mouse is held by the app (pointer capture): Android's pointer is hidden
    // and cannot click the app around Windows, and Windows gets relative counts, as from a PC's mouse, so it
    // works across several Windows screens and in games. Touch the screen for the app's own controls.

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        updateCapture()
    }

    private fun mousePresent() = android.view.InputDevice.getDeviceIds().any { id ->
        val d = android.view.InputDevice.getDevice(id) ?: return@any false
        !d.isVirtual && d.supportsSource(android.view.InputDevice.SOURCE_MOUSE) &&
            !d.supportsSource(android.view.InputDevice.SOURCE_TOUCHPAD)
    }

    private fun updateCapture() {
        if (!::guest.isInitialized) return
        val want = screen == Screen.WINDOWS && hasWindowFocus() && mousePresent()
        if (want && !guest.hasPointerCapture()) {
            guest.requestFocus()
            guest.requestPointerCapture()
        } else if (!want && guest.hasPointerCapture()) {
            guest.releasePointerCapture()
        }
    }

    /** Once per launch, when Windows has opened the microphone. */
    private fun askMic() {
        if (micAsked || GuestAudio.micPermitted(this)) return
        micAsked = true
        requestMic.launch(android.Manifest.permission.RECORD_AUDIO)
    }

    /** Once per launch on Android 13+, so WindowsService's ongoing notification stays visible. */
    private fun askNotifications() {
        if (notificationsAsked || android.os.Build.VERSION.SDK_INT < 33) return
        if (checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS) == android.content.pm.PackageManager.PERMISSION_GRANTED) return
        notificationsAsked = true
        requestNotifications.launch(android.Manifest.permission.POST_NOTIFICATIONS)
    }

    private fun preparedMachine(): Machine? =
        Machine.active(this)?.takeIf { it.prepared }
            ?: Machine.all(this).firstOrNull { it.prepared }?.also { Machine.setActive(this, it) }

    private fun show(next: Screen) {
        screen = next
        setupLayer.visibility = if (next == Screen.SETUP) View.VISIBLE else View.GONE
        homeLayer.visibility = if (next == Screen.HOME) View.VISIBLE else View.GONE
        toolbar.visibility = if (next == Screen.WINDOWS) View.VISIBLE else View.GONE
        if (next == Screen.HOME) {
            home.refresh(AvfLaunch.machine != null, status)
            // At most once a day, and never over the Windows screen.
            Updater.check(this, manual = false) { screen == Screen.HOME }
        }
        if (next == Screen.WINDOWS) {
            showBar(false)
            guest.requestFocus()
            window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
            askNotifications()
        } else {
            guest.hideKeyboard()
            window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        }
        immersive(next == Screen.WINDOWS)
        updateCapture()
        if (next == Screen.WINDOWS) GameSettings.watchHeat(this) else GameSettings.stopHeat()
        if (next != Screen.WINDOWS) GamepadInput.stopAllRumble()
    }

    private fun immersive(on: Boolean) {
        val controller = WindowCompat.getInsetsController(window, root)
        controller.systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        if (on) controller.hide(WindowInsetsCompat.Type.systemBars()) else controller.show(WindowInsetsCompat.Type.systemBars())
    }

    // ---- toolbar over Windows: a top grabber pill that expands into a centered semi-transparent modal ----

    private fun buildToolbar() {
        handle = FrameLayout(this).apply {
            contentDescription = "Show HyperWin controls"
            isClickable = true
            isFocusable = true
            addView(View(this@MainActivity).apply {
                background = GradientDrawable().apply {
                    cornerRadius = dp(8).toFloat()
                    setColor(0xb0ffffff.toInt())
                    setStroke(dp(1), 0x80000000.toInt())
                }
            }, FrameLayout.LayoutParams(dp(44), dp(7), Gravity.CENTER))
            setOnClickListener { showBar(true) }
        }

        val cardBg = androidx.core.graphics.ColorUtils.setAlphaComponent(handle.themeColor(M.attr.colorSurfaceContainerHigh), 0xB8)
        val railBg = androidx.core.graphics.ColorUtils.setAlphaComponent(handle.themeColor(M.attr.colorSurfaceContainer), 0xCC)
        val rowBg = handle.themeColor(M.attr.colorSurfaceContainerHighest)
        val activeBg = handle.themeColor(M.attr.colorPrimaryContainer)
        val activeFg = handle.themeColor(M.attr.colorOnPrimaryContainer)
        val normalFg = handle.themeColor(M.attr.colorOnSurface)
        val subFg = handle.themeColor(M.attr.colorOnSurfaceVariant)
        val dividerColor = androidx.core.graphics.ColorUtils.setAlphaComponent(normalFg, 0x24)

        data class ActionCard(
            val root: MaterialCardView,
            val icon: android.widget.ImageView,
            val title: TextView,
            val desc: TextView,
            val badge: TextView,
        )

        fun actionCard(
            titleText: String,
            descText: String,
            iconRes: Int,
            closeOnTap: Boolean = true,
            onClick: (View) -> Unit,
        ): ActionCard {
            val iconView = android.widget.ImageView(this).apply {
                setImageResource(iconRes)
                imageTintList = android.content.res.ColorStateList.valueOf(normalFg)
            }
            val titleView = Ui.text(this, M.attr.textAppearanceTitleSmall, M.attr.colorOnSurface, titleText).apply {
                setTextColor(normalFg)
            }
            val descView = Ui.text(this, M.attr.textAppearanceBodySmall, M.attr.colorOnSurfaceVariant, descText).apply {
                setTextColor(subFg)
            }
            val badgeView = Ui.text(this, M.attr.textAppearanceLabelMedium, M.attr.colorOnPrimaryContainer, "").apply {
                visibility = View.GONE
                setPadding(dp(8), dp(2), dp(8), dp(2))
            }
            val textCol = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                addView(titleView, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
                addView(descView, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP).apply { topMargin = dp(2) })
            }
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(dp(12), dp(10), dp(12), dp(10))
                addView(iconView, LinearLayout.LayoutParams(dp(22), dp(22)).apply { marginEnd = dp(12) })
                addView(textCol, LinearLayout.LayoutParams(0, Ui.WRAP, 1f))
                addView(badgeView, LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP).apply { marginStart = dp(8) })
            }
            val card = MaterialCardView(this).apply {
                radius = dp(14).toFloat()
                cardElevation = 0f
                strokeWidth = 0
                setCardBackgroundColor(rowBg)
                isClickable = true
                isFocusable = true
                contentDescription = "$titleText. $descText"
                addView(row, FrameLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
                setOnClickListener { v ->
                    onClick(v)
                    if (closeOnTap) showBar(false)
                }
            }
            return ActionCard(card, iconView, titleView, descView, badgeView)
        }

        fun setCardActive(c: ActionCard, on: Boolean, badgeLabel: String = "Active") {
            c.root.setCardBackgroundColor(if (on) activeBg else rowBg)
            val fg = if (on) activeFg else normalFg
            c.title.setTextColor(fg)
            c.icon.imageTintList = android.content.res.ColorStateList.valueOf(fg)
            c.desc.setTextColor(if (on) activeFg else subFg)
            c.badge.text = if (on) badgeLabel else ""
            c.badge.setTextColor(fg)
            c.badge.visibility = if (on) View.VISIBLE else View.GONE
        }

        fun pageList(vararg views: View) = ScrollView(this).apply {
            isVerticalScrollBarEnabled = false
            addView(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                views.forEachIndexed { idx, v ->
                    addView(v, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP).apply {
                        if (idx > 0) topMargin = dp(8)
                    })
                }
            }, FrameLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
        }

        // ---- Page 0: Input ----
        fun compactToggle(titleText: String, descText: String, iconRes: Int, onClick: () -> Unit): ActionCard {
            val iconView = android.widget.ImageView(this).apply {
                setImageResource(iconRes)
                imageTintList = android.content.res.ColorStateList.valueOf(normalFg)
            }
            val titleView = Ui.text(this, M.attr.textAppearanceTitleSmall, M.attr.colorOnSurface, titleText).apply {
                setTextColor(normalFg)
            }
            val descView = Ui.text(this, M.attr.textAppearanceBodySmall, M.attr.colorOnSurfaceVariant, descText).apply {
                setTextColor(subFg)
            }
            val badgeView = Ui.text(this, M.attr.textAppearanceLabelSmall, M.attr.colorOnPrimaryContainer, "").apply {
                visibility = View.GONE
            }
            val topRow = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                addView(iconView, LinearLayout.LayoutParams(dp(18), dp(18)).apply { marginEnd = dp(8) })
                addView(titleView, LinearLayout.LayoutParams(0, Ui.WRAP, 1f))
                addView(badgeView, LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP))
            }
            val col = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(12), dp(10), dp(12), dp(10))
                addView(topRow, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
                addView(descView, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP).apply { topMargin = dp(2) })
            }
            val card = MaterialCardView(this).apply {
                radius = dp(14).toFloat()
                cardElevation = 0f
                strokeWidth = 0
                setCardBackgroundColor(rowBg)
                isClickable = true
                isFocusable = true
                contentDescription = "$titleText. $descText"
                addView(col, FrameLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
                setOnClickListener { onClick() }
            }
            return ActionCard(card, iconView, titleView, descView, badgeView)
        }

        lateinit var touchCard: ActionCard
        lateinit var padCard: ActionCard
        fun refreshMouseCards() {
            val pad = VsockInput.touchMode == VsockInput.TouchMode.TRACKPAD
            setCardActive(touchCard, !pad, "✓")
            setCardActive(padCard, pad, "✓")
        }
        fun setMouseMode(trackpad: Boolean) {
            VsockInput.touchMode = if (trackpad) VsockInput.TouchMode.TRACKPAD else VsockInput.TouchMode.TOUCH
            prefs.edit().putBoolean(TRACKPAD, trackpad).apply()
            refreshMouseCards()
        }
        touchCard = compactToggle("Touch", "Direct multi-touch", R.drawable.ic_drag) { setMouseMode(false) }
        padCard = compactToggle("Trackpad", "Drag mouse cursor", R.drawable.ic_drag) { setMouseMode(true) }
        refreshMouseCards()
        val mouseRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(touchCard.root, LinearLayout.LayoutParams(0, Ui.WRAP, 1f).apply { marginEnd = dp(4) })
            addView(padCard.root, LinearLayout.LayoutParams(0, Ui.WRAP, 1f).apply { marginStart = dp(4) })
        }
        val inputPage = pageList(
            actionCard("Android keyboard", "Show or hide your phone's on-screen keyboard.", R.drawable.ic_keyboard) { togglePhoneKeyboard() }.root,
            actionCard("Windows keyboard", "Open Windows' built-in touch keyboard.", R.drawable.ic_keyboard) { showWindowsKeyboard() }.root,
            mouseRow,
        )

        // ---- Page 1: Game ----
        fun toggleGameModeAction(closeWhenOn: Boolean) {
            if (!GuestAgent.connected) {
                Toast.makeText(this@MainActivity, "Windows is still starting. Try again in a moment.", Toast.LENGTH_SHORT).show()
            } else {
                val next = !GuestAgent.gameMode
                GuestAgent.setGameMode(next)
                Toast.makeText(
                    this@MainActivity,
                    if (next) "Game Mode on — desktop shell paused" else "Game Mode off — restoring desktop",
                    Toast.LENGTH_SHORT,
                ).show()
                if (next && closeWhenOn) showBar(false)
            }
        }

        val fpsCard = actionCard(
            "FPS HUD",
            "Show real game FPS and frame time in the top-left corner.",
            R.drawable.ic_monitor,
            closeOnTap = false,
        ) {
            setFpsHud(!fpsHudOn)
        }
        fpsHudOn = prefs.getBoolean(FPS_HUD, false)
        setCardActive(fpsCard, fpsHudOn, "ON")
        fpsCard.root.setOnClickListener {
            setFpsHud(!fpsHudOn)
            setCardActive(fpsCard, fpsHudOn, "ON")
        }

        // Expandable On-screen controls parent container (slides out options below it).
        var controlsExpanded = false
        val ctrlChevron = android.widget.ImageView(this).apply {
            setImageResource(R.drawable.ic_chevron)
            imageTintList = android.content.res.ColorStateList.valueOf(subFg)
        }
        fun subOption(label: String, onClick: () -> Unit) =
            com.google.android.material.button.MaterialButton(this, null, M.attr.borderlessButtonStyle).apply {
                text = label
                gravity = Gravity.START or Gravity.CENTER_VERTICAL
                cornerRadius = dp(10)
                insetTop = dp(2)
                insetBottom = dp(2)
                minimumHeight = dp(38)
                minHeight = dp(38)
                setPadding(dp(12), dp(4), dp(12), dp(4))
                setTextColor(normalFg)
                backgroundTintList = android.content.res.ColorStateList.valueOf(
                    androidx.core.graphics.ColorUtils.setAlphaComponent(normalFg, 0x10),
                )
                setOnClickListener { onClick() }
            }
        lateinit var showHideCtrlBtn: com.google.android.material.button.MaterialButton
        fun refreshControlsSub() {
            val shown = controls.visibility == View.VISIBLE && !controls.editMode
            showHideCtrlBtn.text = if (shown) "Hide touch controls" else "Show touch controls"
        }
        showHideCtrlBtn = subOption("Show touch controls") {
            toggleControls(false)
            refreshControlsSub()
            showBar(false)
        }
        refreshControlsSub()
        val ctrlOptions = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            visibility = View.GONE
            setPadding(dp(12), dp(0), dp(12), dp(10))
            addView(View(this@MainActivity).apply { setBackgroundColor(dividerColor) },
                LinearLayout.LayoutParams(Ui.MATCH, dp(1)).apply { bottomMargin = dp(8) })
            addView(showHideCtrlBtn, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
            addView(subOption("Edit touch controls") {
                showBar(false)
                toggleControls(true)
            }, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP).apply { topMargin = dp(4) })
            addView(subOption("Profiles…") {
                showBar(false)
                pickProfile()
            }, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP).apply { topMargin = dp(4) })
        }
        val ctrlHeader = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            isClickable = true
            isFocusable = true
            setPadding(dp(12), dp(10), dp(12), dp(10))
            addView(android.widget.ImageView(this@MainActivity).apply {
                setImageResource(R.drawable.ic_gamepad)
                imageTintList = android.content.res.ColorStateList.valueOf(normalFg)
            }, LinearLayout.LayoutParams(dp(22), dp(22)).apply { marginEnd = dp(12) })
            addView(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                addView(Ui.text(this@MainActivity, M.attr.textAppearanceTitleSmall, M.attr.colorOnSurface, "On-screen controls").apply {
                    setTextColor(normalFg)
                })
                addView(Ui.text(this@MainActivity, M.attr.textAppearanceBodySmall, M.attr.colorOnSurfaceVariant, "Show, hide, edit, or switch gamepad profiles.").apply {
                    setTextColor(subFg)
                }, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP).apply { topMargin = dp(2) })
            }, LinearLayout.LayoutParams(0, Ui.WRAP, 1f))
            addView(ctrlChevron, LinearLayout.LayoutParams(dp(20), dp(20)).apply { marginStart = dp(8) })
        }
        val controlsContainer = MaterialCardView(this).apply {
            radius = dp(14).toFloat()
            cardElevation = 0f
            strokeWidth = 0
            setCardBackgroundColor(rowBg)
            addView(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                addView(ctrlHeader, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
                addView(ctrlOptions, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
            }, FrameLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
        }
        val gamePage = pageList(
            controlsContainer,
            fpsCard.root,
            actionCard("Reset graphics driver", "Send Win + Ctrl + Shift + B if the display freezes.", R.drawable.ic_monitor) {
                AvfLaunch.shortcut(KeyEvent.KEYCODE_META_LEFT, KeyEvent.KEYCODE_CTRL_LEFT, KeyEvent.KEYCODE_SHIFT_LEFT, KeyEvent.KEYCODE_B)
            }.root,
        )
        ctrlHeader.setOnClickListener {
            controlsExpanded = !controlsExpanded
            refreshControlsSub()
            android.transition.TransitionManager.beginDelayedTransition(
                gamePage,
                android.transition.AutoTransition().setDuration(180),
            )
            ctrlOptions.visibility = if (controlsExpanded) View.VISIBLE else View.GONE
            ctrlChevron.animate().rotation(if (controlsExpanded) 90f else 0f).setDuration(180).start()
            if (controlsExpanded) {
                gamePage.post { gamePage.smoothScrollTo(0, controlsContainer.top) }
            }
        }

        // ---- Page 2: System ----
        val systemPage = pageList(
            actionCard("Task Manager", "Open Windows Task Manager (Ctrl + Shift + Esc).", R.drawable.ic_shortcuts) {
                AvfLaunch.shortcut(KeyEvent.KEYCODE_CTRL_LEFT, KeyEvent.KEYCODE_SHIFT_LEFT, KeyEvent.KEYCODE_ESCAPE)
            }.root,
            actionCard("Switch window", "Cycle between open Windows apps (Alt + Tab).", R.drawable.ic_shortcuts) {
                AvfLaunch.shortcut(KeyEvent.KEYCODE_ALT_LEFT, KeyEvent.KEYCODE_TAB)
            }.root,
            actionCard("Close window", "Close the active Windows app (Alt + F4).", R.drawable.ic_shortcuts) {
                AvfLaunch.shortcut(KeyEvent.KEYCODE_ALT_LEFT, KeyEvent.KEYCODE_F4)
            }.root,
            actionCard("Escape", "Press Esc: back out of menus and dialogs.", R.drawable.ic_shortcuts) {
                AvfLaunch.shortcut(KeyEvent.KEYCODE_ESCAPE)
            }.root,
            actionCard("Full screen", "Press F11: switch the app in and out of full screen.", R.drawable.ic_shortcuts) {
                AvfLaunch.shortcut(KeyEvent.KEYCODE_F11)
            }.root,
        )

        data class ModalPage(val title: String, val icon: Int, val view: View)
        val pages = listOf(
            ModalPage("Input", R.drawable.ic_keyboard, inputPage),
            ModalPage("Game", R.drawable.ic_bolt, gamePage),
            ModalPage("System", R.drawable.ic_shortcuts, systemPage),
        )

        val pageTitle = Ui.text(this, M.attr.textAppearanceTitleMedium, M.attr.colorOnSurface, pages[0].title).apply {
            setTextColor(normalFg)
        }
        val pageContainer = FrameLayout(this).apply {
            pages.forEachIndexed { idx, p ->
                p.view.visibility = if (idx == 0) View.VISIBLE else View.GONE
                addView(p.view, FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH))
            }
        }

        val tabButtons = mutableListOf<com.google.android.material.button.MaterialButton>()
        fun selectPage(index: Int) {
            pageTitle.text = pages[index].title
            pages.forEachIndexed { idx, p -> p.view.visibility = if (idx == index) View.VISIBLE else View.GONE }
            tabButtons.forEachIndexed { idx, tb ->
                val sel = idx == index
                tb.backgroundTintList = android.content.res.ColorStateList.valueOf(if (sel) activeBg else android.graphics.Color.TRANSPARENT)
                val fg = if (sel) activeFg else normalFg
                tb.setTextColor(fg)
                tb.iconTint = android.content.res.ColorStateList.valueOf(fg)
            }
        }

        fun railButton(label: String, iconRes: Int, onClick: () -> Unit) =
            com.google.android.material.button.MaterialButton(this, null, M.attr.borderlessButtonStyle).apply {
                text = label
                setIconResource(iconRes)
                iconGravity = com.google.android.material.button.MaterialButton.ICON_GRAVITY_START
                iconPadding = dp(10)
                gravity = Gravity.START or Gravity.CENTER_VERTICAL
                cornerRadius = dp(12)
                insetTop = dp(2)
                insetBottom = dp(2)
                minimumHeight = dp(42)
                minHeight = dp(42)
                setPadding(dp(12), dp(6), dp(12), dp(6))
                setTextColor(normalFg)
                iconTint = android.content.res.ColorStateList.valueOf(normalFg)
                setOnClickListener { onClick() }
            }

        fun bottomBarButton(label: String, iconRes: Int, desc: String, onClick: () -> Unit) =
            com.google.android.material.button.MaterialButton(this, null, M.attr.materialButtonStyle).apply {
                text = label
                setIconResource(iconRes)
                iconPadding = dp(8)
                contentDescription = desc
                backgroundTintList = android.content.res.ColorStateList.valueOf(rowBg)
                setTextColor(normalFg)
                iconTint = android.content.res.ColorStateList.valueOf(normalFg)
                cornerRadius = dp(14)
                insetTop = dp(2)
                insetBottom = dp(2)
                minimumHeight = dp(40)
                minHeight = dp(40)
                setPadding(dp(16), dp(4), dp(16), dp(4))
                setOnClickListener { onClick() }
            }

        val barGmBtn = bottomBarButton("Game Mode", R.drawable.ic_bolt, "Toggle Game Mode") {
            toggleGameModeAction(closeWhenOn = true)
        }
        val barRestartBtn = bottomBarButton("Restart", R.drawable.ic_power, "Restart Windows") {
            if (!GuestAgent.connected) {
                Toast.makeText(this@MainActivity, "Windows is still starting. Try again in a moment.", Toast.LENGTH_SHORT).show()
            } else {
                MaterialAlertDialogBuilder(this@MainActivity)
                    .setTitle("Restart Windows?")
                    .setMessage("Unsaved work in Windows will be lost.")
                    .setNegativeButton("Cancel", null)
                    .setPositiveButton("Restart") { _, _ ->
                        showBar(false)
                        GuestAgent.exec("shutdown /r /t 0")
                    }
                    .show()
            }
        }
        val barSettingsBtn = bottomBarButton("Settings", R.drawable.ic_settings, "Open HyperWin Settings") {
            showBar(false)
            show(Screen.HOME)
        }

        fun syncGameModeUi(on: Boolean) {
            barGmBtn.text = if (on) "✓ Game Mode" else "Game Mode"
            barGmBtn.backgroundTintList = android.content.res.ColorStateList.valueOf(if (on) activeBg else rowBg)
            val fg = if (on) activeFg else normalFg
            barGmBtn.setTextColor(fg)
            barGmBtn.iconTint = android.content.res.ColorStateList.valueOf(fg)
        }
        syncGameModeUi(GuestAgent.gameMode)
        GuestAgent.onGameModeChanged = { on -> ui.post { syncGameModeUi(on) } }
        GuestAgent.onGameModeRejected = {
            ui.post { Toast.makeText(this@MainActivity, "Focus a game or app first to use Game Mode", Toast.LENGTH_SHORT).show() }
        }

        val sidebar = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundColor(railBg)
            setPadding(dp(8), dp(12), dp(8), dp(10))
            addView(Ui.text(this@MainActivity, M.attr.textAppearanceLabelMedium, M.attr.colorOnSurfaceVariant, "HyperWin").apply {
                setTextColor(subFg)
                setPadding(dp(12), dp(0), dp(8), dp(8))
            })
            pages.forEachIndexed { idx, p ->
                val tb = railButton(p.title, p.icon) { selectPage(idx) }
                tabButtons.add(tb)
                addView(tb, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP).apply {
                    if (idx > 0) topMargin = dp(4)
                })
            }
        }
        selectPage(0)

        val contentHeader = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dp(16), dp(8), dp(6), dp(6))
            addView(pageTitle, LinearLayout.LayoutParams(0, Ui.WRAP, 1f))
            addView(Ui.iconButton(this@MainActivity, R.drawable.ic_close, "Close menu") { showBar(false) }.apply {
                iconTint = android.content.res.ColorStateList.valueOf(normalFg)
            })
        }

        val contentPane = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            addView(contentHeader, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
            addView(pageContainer, LinearLayout.LayoutParams(Ui.MATCH, 0, 1f).apply {
                setMargins(dp(12), dp(2), dp(12), dp(10))
            })
        }

        val bodyRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            addView(sidebar, LinearLayout.LayoutParams(dp(132), Ui.MATCH))
            addView(View(this@MainActivity).apply { setBackgroundColor(dividerColor) },
                LinearLayout.LayoutParams(dp(1), Ui.MATCH))
            addView(contentPane, LinearLayout.LayoutParams(0, Ui.MATCH, 1f))
        }

        // Full-width bottom bar spanning below both sidebar and content pane, horizontally centered.
        val bottomBar = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_HORIZONTAL or Gravity.CENTER_VERTICAL
            setBackgroundColor(railBg)
            setPadding(dp(12), dp(8), dp(12), dp(8))
            addView(barGmBtn, LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP).apply { marginEnd = dp(10) })
            addView(barRestartBtn, LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP).apply { marginEnd = dp(10) })
            addView(barSettingsBtn, LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP))
        }

        val dm = resources.displayMetrics
        val modalW = minOf(dp(560), (dm.widthPixels * 0.90f).toInt())
        val modalH = minOf(dp(360), (dm.heightPixels * 0.86f).toInt())

        modalCard = MaterialCardView(this, null, M.attr.materialCardViewElevatedStyle).apply {
            radius = dp(24).toFloat()
            cardElevation = 0f
            strokeWidth = dp(1)
            strokeColor = 0x44FFFFFF
            setCardBackgroundColor(cardBg)
            isClickable = true   // absorb taps inside card so scrim doesn't dismiss
            addView(LinearLayout(this@MainActivity).apply {
                orientation = LinearLayout.VERTICAL
                addView(bodyRow, LinearLayout.LayoutParams(Ui.MATCH, 0, 1f))
                addView(View(this@MainActivity).apply { setBackgroundColor(dividerColor) },
                    LinearLayout.LayoutParams(Ui.MATCH, dp(1)))
                addView(bottomBar, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
            }, FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH))
        }

        // Full-screen translucent scrim: tap outside the modal card to collapse back to the top pill.
        bar = FrameLayout(this).apply {
            setBackgroundColor(0x55000000)
            isClickable = true
            isFocusable = true
            visibility = View.GONE
            setOnClickListener { showBar(false) }
            addView(modalCard, FrameLayout.LayoutParams(modalW, modalH, Gravity.CENTER))
        }

        fpsHud = TextView(this).apply {
            typeface = android.graphics.Typeface.MONOSPACE
            textSize = 11f
            setTextColor(0xFFEDEDED.toInt())
            setLineSpacing(dp(1).toFloat(), 1f)
            text = "D3D  -- FPS"
            background = GradientDrawable().apply {
                cornerRadius = dp(8).toFloat()
                setColor(0xAA000000.toInt())
            }
            setPadding(dp(10), dp(6), dp(10), dp(6))
            visibility = View.GONE
            isClickable = false
            isFocusable = false
        }

        fpsPing = View(this).apply {
            setBackgroundColor(0x01000000)
            isClickable = false
            isFocusable = false
        }

        toolbar = FrameLayout(this).apply {
            addView(fpsPing, FrameLayout.LayoutParams(1, 1, Gravity.BOTTOM or Gravity.END))
            addView(fpsHud, FrameLayout.LayoutParams(Ui.WRAP, Ui.WRAP, Gravity.TOP or Gravity.START).apply {
                setMargins(dp(8), dp(6), 0, 0)
            })
            addView(bar, FrameLayout.LayoutParams(Ui.MATCH, Ui.MATCH))
            addView(handle, FrameLayout.LayoutParams(dp(88), dp(30), Gravity.TOP or Gravity.CENTER_HORIZONTAL))
        }
        setFpsHud(fpsHudOn)
    }

    /**
     * Touches a 1x1 pixel tucked into the bottom-right rounded corner whenever hwd3d reports a new
     * game frame, so Android's Game Dashboard FPS overlay reflects real game frames instead of
     * undercounting frames presented from the :games process. Drops to a 500 ms idle check after
     * 1 s with no game frames so desktop idle keeps full LTPO/battery efficiency.
     */
    private val gameFpsIdlePoll = Runnable {
        if (pingRunning) android.view.Choreographer.getInstance().postFrameCallback(gameFpsPingCallback)
    }

    private val gameFpsPingCallback: android.view.Choreographer.FrameCallback = object : android.view.Choreographer.FrameCallback {
        override fun doFrame(frameTimeNanos: Long) {
            if (!pingRunning) return
            var active = false
            if (screen == Screen.WINDOWS) {
                val count = AvfLaunch.sharedWindow?.withBuffer { raw ->
                    raw.duplicate().order(java.nio.ByteOrder.LITTLE_ENDIAN).getInt(3128).toLong() and 0xFFFFFFFFL
                }
                if (count != null && lastPingPresents >= 0 && count != lastPingPresents) {
                    pingToggle = !pingToggle
                    fpsPing.setBackgroundColor(if (pingToggle) 0x01000001 else 0x01000000)
                    lastPingActiveNs = frameTimeNanos
                    active = true
                }
                if (count != null) lastPingPresents = count
            }
            val savePower = HwGpu.vsync(this@MainActivity)
            if (!savePower || active || (lastPingActiveNs != 0L && frameTimeNanos - lastPingActiveNs < 1_000_000_000L)) {
                android.view.Choreographer.getInstance().postFrameCallback(this)
            } else {
                ui.postDelayed(gameFpsIdlePoll, 500L)
            }
        }
    }

    private fun setGameFpsPing(on: Boolean) {
        if (pingRunning == on) return
        pingRunning = on
        ui.removeCallbacks(gameFpsIdlePoll)
        android.view.Choreographer.getInstance().removeFrameCallback(gameFpsPingCallback)
        if (on) {
            lastPingPresents = -1L
            lastPingActiveNs = 0L
            ui.postDelayed(gameFpsIdlePoll, 500L)
        }
    }

    private val fpsTicker: Runnable = object : Runnable {
        private fun cstr(b: java.nio.ByteBuffer, off: Int, cap: Int): String {
            val bytes = ByteArray(cap)
            val dup = b.duplicate()
            dup.position(off)
            dup.get(bytes)
            val end = bytes.indexOf(0).let { if (it < 0) cap else it }
            return String(bytes, 0, end, Charsets.UTF_8).trim()
        }

        override fun run() {
            if (!fpsHudOn) return
            val now = System.nanoTime()
            var count: Long? = null
            var api = 0
            var gpuName = ""
            var gpuDriver = ""
            AvfLaunch.sharedWindow?.withBuffer { raw ->
                val b = raw.duplicate().order(java.nio.ByteOrder.LITTLE_ENDIAN)
                count = b.getInt(3128).toLong() and 0xFFFFFFFFL
                api = b.getInt(3132)
                if (b.getInt(2928) == 0x49475748) {
                    gpuName = cstr(b, 2960, 64)
                    gpuDriver = cstr(b, 3056, 64)
                }
            }
            val apiTag = when (api) {
                9 -> "D3D9"
                11 -> "D3D11"
                else -> "Desktop"
            }
            val fpsLine = if (count != null && lastGamePresents >= 0 && lastFpsSampleNs > 0) {
                val dtSec = (now - lastFpsSampleNs) / 1e9
                val df = (count!! - lastGamePresents).coerceAtLeast(0L)
                if (dtSec > 0.05 && df > 0L) {
                    val fps = df / dtSec
                    val ms = 1000.0 / fps
                    "%-7s %5.1f FPS  (%4.1f ms)".format(apiTag, fps, ms)
                } else {
                    "%-7s    -- FPS".format(apiTag)
                }
            } else {
                "%-7s    -- FPS".format(apiTag)
            }
            val dxvkLabel = HwGpu.dxvkName(this@MainActivity)
            val devLine = buildString {
                if (gpuName.isNotEmpty()) append(gpuName)
                if (dxvkLabel.isNotEmpty()) {
                    if (isNotEmpty()) append(" · ")
                    append(dxvkLabel)
                }
            }
            val drvLine = buildString {
                if (gpuDriver.isNotEmpty()) append(gpuDriver)
                if (GuestAgent.gameMode) {
                    if (isNotEmpty()) append(" · ")
                    append("Game Mode")
                }
            }
            fpsHud.text = buildString {
                append(fpsLine)
                if (devLine.isNotEmpty()) { append('\n'); append(devLine) }
                if (drvLine.isNotEmpty()) { append('\n'); append(drvLine) }
            }
            if (count != null) {
                lastGamePresents = count!!
                lastFpsSampleNs = now
            }
            ui.postDelayed(this, 500L)
        }
    }

    private fun setFpsHud(on: Boolean) {
        fpsHudOn = on
        prefs.edit().putBoolean(FPS_HUD, on).apply()
        HwGpu.setHud(this, on)
        ui.removeCallbacks(fpsTicker)
        lastGamePresents = -1L
        lastFpsSampleNs = 0L
        // Native DXVK HUD renders directly onto the game frame; keep the fallback TextView hidden.
        fpsHud.visibility = View.GONE
    }

    private fun showBar(open: Boolean) {
        ui.removeCallbacks(collapseToolbar)
        val interp = androidx.interpolator.view.animation.FastOutSlowInInterpolator()
        val startOffsetY = -((resources.displayMetrics.heightPixels * 0.38f).coerceAtLeast(dp(120).toFloat()))
        if (open) {
            if (bar.visibility == View.VISIBLE) return
            handle.visibility = View.GONE
            bar.animate().cancel()
            modalCard.animate().cancel()
            bar.alpha = 0f
            bar.visibility = View.VISIBLE
            modalCard.alpha = 0f
            modalCard.scaleX = 0.28f
            modalCard.scaleY = 0.14f
            modalCard.translationY = startOffsetY
            bar.animate().alpha(1f).setDuration(180).start()
            modalCard.animate()
                .alpha(1f).scaleX(1f).scaleY(1f).translationY(0f)
                .setDuration(220).setInterpolator(interp).start()
        } else {
            if (bar.visibility != View.VISIBLE) {
                handle.visibility = View.VISIBLE
                return
            }
            bar.animate().cancel()
            modalCard.animate().cancel()
            bar.animate().alpha(0f).setDuration(150).start()
            modalCard.animate()
                .alpha(0f).scaleX(0.28f).scaleY(0.14f).translationY(startOffsetY)
                .setDuration(170).setInterpolator(interp)
                .withEndAction {
                    bar.visibility = View.GONE
                    handle.visibility = View.VISIBLE
                }.start()
        }
    }

    /** Kept for compatibility; the centered modal stays open until dismissed. */
    private fun nudgeToolbar() {
        ui.removeCallbacks(collapseToolbar)
    }

    /**
     * The phone's keyboard covers the lower part of the screen. Windows keeps its size and slides
     * up just far enough that the place last touched (or the pointer) sits in the part still visible.
     */
    private fun panForKeyboard() {
        val visible = root.height - keyboardHeight
        val focus = guest.top + VsockInput.focusY * guest.height
        val most = (guest.bottom - visible).coerceAtLeast(0).toFloat()
        val shift = if (keyboardHeight == 0) 0f else (focus - visible / 2f).coerceIn(0f, most)
        guest.animate().translationY(-shift).setDuration(150).start()
    }

    private fun togglePhoneKeyboard() {
        val shown = ViewCompat.getRootWindowInsets(root)?.isVisible(WindowInsetsCompat.Type.ime()) == true
        if (shown) guest.hideKeyboard() else guest.showKeyboard()
    }

    private fun showWindowsKeyboard() {
        // Windows' touch keyboard, docked along the bottom. Older agents can only open the classic one.
        if (GuestAgent.connected && GuestAgent.agentVersion >= 4) GuestAgent.exec("C:\\HyperWin\\hwagent.exe keyboard", hidden = true)
        else if (GuestAgent.connected) GuestAgent.exec("explorer.exe C:\\Windows\\System32\\osk.exe", desktop = true)
        else Toast.makeText(this, "Windows is still starting. Try again in a moment.", Toast.LENGTH_SHORT).show()
    }

    // ---- setup ----

    private fun openSetup(): SetupFlow {
        val flow = SetupFlow(this, pickIso = { pickIso.launch(arrayOf("application/x-iso9660-image", "application/octet-stream", "*/*")) }) {
            runPrep(it)
        }
        setup = flow
        setupLayer.removeAllViews()
        setupLayer.fill(flow.view)
        show(Screen.SETUP)
        return flow
    }

    /** Builds the machine's disk, then boots it. */
    private fun runPrep(machine: Machine) {
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        Thread {
            val report = runCatching {
                MachinePrep.prepare(this, machine) { percent, message ->
                    Log.i("HyperWinPrep", "$percent% $message")
                    runOnUiThread { setup?.showProgress(percent, message) }
                }
            }.getOrElse { it.message ?: "Windows could not be set up." }
            Log.i("HyperWinPrep", report)
            runOnUiThread {
                if (isFinishing) return@runOnUiThread
                if (!machine.prepared) {
                    window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                    setup?.showFailure(report)
                    return@runOnUiThread
                }
                // A reinstall the user confirmed: the Windows it replaces goes now that the new one exists.
                if (replaceOldMachines) Machine.all(this).filter { it.dir != machine.dir }.forEach { it.dir.deleteRecursively() }
                replaceOldMachines = false
                setup = null
                setupLayer.removeAllViews()
                if (AvfLaunch.machine == null) startWindows() else show(Screen.HOME)
            }
        }.start()
    }

    // ---- Windows ----

    private fun startWindows(restart: Boolean = false, attempt: Int = 1) {
        if (starting || AvfLaunch.machine != null) return     // one Windows at a time: they share a disk
        GameSettings.loading(this, true)
        if (!VmAccess.granted(this)) { VmAccess.ensure(this) { startWindows(restart, attempt) }; return }
        starting = true
        show(Screen.WINDOWS)
        bootingText.text = if (restart) "Windows is restarting" else "Starting Windows"
        booting.visibility = View.VISIBLE
        ui.removeCallbacks(hideBooting)
        ui.postDelayed(hideBooting, 60_000)
        Thread {
            var retryable = true
            val report = runCatching {
                AvfLaunch.bootWindows(
                    this,
                    onVmStarted = {
                        DisplayWatchdog.vmStarted(); guestDisplay.vmStarted(AvfLaunch.sharedWindow); root.post(followSize)
                        root.removeCallbacks(freeHotCores)
                        root.postDelayed(freeHotCores, 30_000)   // by then crosvm has pinned its processor threads
                    },
                    onVmStopped = {
                        guestDisplay.vmStopped()
                        runOnUiThread {
                            // A stop while still starting is reported, and handled, by the start below.
                            if (isFinishing || starting) return@runOnUiThread
                            if (AvfLaunch.lastStopWasReboot) {
                                startWindows(restart = true)
                            } else {
                                status = "Windows is off."
                                booting.visibility = View.GONE
                                show(Screen.HOME)
                            }
                        }
                    },
                ) { chunk ->
                    synchronized(console) {
                        console.append(chunk)
                        if (console.length > 12000) console.delete(0, console.length - 12000)
                    }
                }
            }.getOrElse { t ->
                val root = generateSequence(t) { it.cause }.last()
                if (root is ReflectiveOperationException || root is SecurityException || root is UnsupportedOperationException) {
                    retryable = false
                }
                t.message ?: "Windows could not start."
            }
            runOnUiThread {
                if (isFinishing) return@runOnUiThread
                starting = false
                if (report == AvfLaunch.BUSY) {
                    // Another screen of this app is starting it already; show that one's Windows.
                    status = "Windows is running."
                } else if (report.startsWith("VM running;")) {
                    status = "Windows is running."
                } else if (report.startsWith("stopped") && AvfLaunch.lastStopWasReboot) {
                    startWindows(restart = true)
                } else if (retryable && attempt < 4) {
                    // The firmware sometimes faults at power-on (ArmCpuDxe, splitting a live page
                    // table entry under KVM), and sometimes twice running. A try costs about a second.
                    synchronized(console) { console.append("\n").append(report).append("\nTrying once more.\n") }
                    startWindows(restart, attempt + 1)
                } else {
                    synchronized(console) { console.append("\n").append(report) }
                    status = "Windows could not start. The log under Advanced has the details."
                    booting.visibility = View.GONE
                    show(Screen.HOME)
                }
            }
        }.start()
    }

    override fun startOrReturn() {
        if (AvfLaunch.machine != null) show(Screen.WINDOWS) else startWindows()
    }

    private var followedSize = ""

    /** Follows the size Windows uses (hw_header offsets 24/28), whether picked in the app or in Windows' display
     *  settings, once a second while Windows runs. A size of the machine's shape becomes the one it starts at. */
    private val followSize = object : Runnable {
        override fun run() {
            root.removeCallbacks(this)
            if (AvfLaunch.machine == null) {
                // Windows stopped under a screen that did not start it (the activity was rebuilt): the stop
                // callback belongs to the old one, so this one leaves the Windows screen itself.
                if (screen == Screen.WINDOWS && !starting && !isFinishing) {
                    if (AvfLaunch.lastStopWasReboot) {
                        startWindows(restart = true)
                    } else {
                        status = "Windows is off."
                        booting.visibility = View.GONE
                        show(Screen.HOME)
                    }
                }
                return
            }
            root.postDelayed(this, 1000L)
            val (w, h) = AvfLaunch.sharedWindow?.withBuffer { raw ->
                val b = raw.duplicate().order(java.nio.ByteOrder.LITTLE_ENDIAN)
                b.getInt(24) to b.getInt(28)
            } ?: return
            if (!AvfPlan.validFrame(w, h)) return
            if (w != AvfPlan.frameWidth || h != AvfPlan.frameHeight) {
                AvfPlan.setFrameSize(w, h)
                guestDisplay.refit()
            }
            val size = "${w}x$h"
            if (size == followedSize) return
            followedSize = size
            val m = Machine.active(this@MainActivity) ?: return
            if (size != m.screenSize && (w to h) in AvfPlan.modeList(m.shape(), m.frameSize())) {
                m.screenSize = size
                m.save()
            }
        }
    }

    override fun onScreenSizeChanged() = followSize.run()

    /** Asks Windows to shut down by itself; the screen comes back here when it has. */
    override fun shutDown() {
        if (!GuestAgent.connected) {
            MaterialAlertDialogBuilder(this)
                .setTitle("Windows is not answering yet")
                .setMessage("It may still be starting. You can wait, or force it off. Forcing loses anything not saved.")
                .setNegativeButton("Wait", null)
                .setPositiveButton("Force stop") { _, _ -> forceStop() }
                .show()
            return
        }
        GuestAgent.exec("shutdown /s /t 0")
        status = "Windows is shutting down."
        home.setStatus(status)
    }

    override fun forceStop() {
        Thread {
            AvfLaunch.stopWindows { guestDisplay.vmStopped() }
            runOnUiThread {
                status = "Windows is off."
                booting.visibility = View.GONE
                show(Screen.HOME)
            }
        }.start()
    }

    override fun showLogs() {
        val text = synchronized(console) { console.toString() }.ifBlank { "Nothing yet. The log fills when Windows starts." }
        MaterialAlertDialogBuilder(this)
            .setTitle("Logs")
            .setView(ScrollView(this).apply {
                addView(TextView(this@MainActivity).apply {
                    this.text = text
                    typeface = android.graphics.Typeface.MONOSPACE
                    textSize = 12f
                    setTextIsSelectable(true)
                    setPadding(dp(24), dp(8), dp(24), dp(8))
                })
            })
            .setNeutralButton("Copy") { _, _ ->
                getSystemService(ClipboardManager::class.java).setPrimaryClip(ClipData.newPlainText("HyperWin log", text))
            }
            .setPositiveButton("Close", null)
            .show()
    }

    override fun importDxvk() = pickDxvk.launch(arrayOf("application/zip", "application/gzip", "application/x-gzip", "application/x-tar", "application/octet-stream", "*/*"))

    override fun importDriver() = pickDriver.launch(arrayOf("application/octet-stream", "application/zip", "application/x-sharedlib", "*/*"))

    private var guestPatchDialog: AlertDialog? = null
    private var offlinePatchRunning = false

    private fun askGuestReboot() {
        if (isFinishing || isDestroyed || guestPatchDialog?.isShowing == true) return
        GuestAgent.clearRebootNeeded()
        guestPatchDialog = MaterialAlertDialogBuilder(this)
            .setTitle("Windows drivers updated")
            .setMessage("Restart Windows for the new drivers to take effect.")
            .setNegativeButton("Later", null)
            .setPositiveButton("Restart now") { _, _ -> GuestAgent.exec("shutdown /r /t 0") }
            .show()
    }

    override fun updateGuestDrivers() {
        val m = preparedMachine() ?: return
        if (AvfLaunch.machine != null) {
            MaterialAlertDialogBuilder(this)
                .setTitle("Shut down Windows first")
                .setMessage("The repair copies files into Windows while it is off.")
                .setPositiveButton("OK", null)
                .show()
            return
        }
        MaterialAlertDialogBuilder(this)
            .setTitle("Repair HyperWin drivers?")
            .setMessage("HyperWin copies its drivers and tools into Windows while it is off. Use this when Windows does not start or its drivers are broken. Updates otherwise install by themselves when Windows starts.")
            .setNegativeButton("Cancel", null)
            .setPositiveButton("Repair") { _, _ -> runOfflinePatch(m) }
            .show()
    }

    private fun runOfflinePatch(machine: Machine) {
        if (offlinePatchRunning) return
        offlinePatchRunning = true
        val progress = MaterialAlertDialogBuilder(this)
            .setTitle("Repairing HyperWin drivers")
            .setMessage("Preparing update files…")
            .setCancelable(false)
            .show()
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        Thread {
            val report = runCatching {
                MachinePrep.patchGuest(this, machine) { percent, message ->
                    runOnUiThread {
                        if (!isFinishing && !isDestroyed) {
                            progress.setMessage(if (percent > 0) "$message $percent%" else message)
                        }
                    }
                }
            }.getOrElse { it.message ?: "Something went wrong." }
            runOnUiThread {
                offlinePatchRunning = false
                runCatching { progress.dismiss() }
                if (AvfLaunch.machine == null) window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
                if (isFinishing || isDestroyed) return@runOnUiThread
                if (screen == Screen.HOME) home.refresh(AvfLaunch.machine != null, status)
                if (report == "ok") Toast.makeText(this, "HyperWin drivers are repaired. They install when Windows starts.", Toast.LENGTH_LONG).show()
                else MaterialAlertDialogBuilder(this).setTitle("The repair did not finish").setMessage(report).setPositiveButton("OK", null).show()
            }
        }.start()
    }

    override fun reinstall() {
        replaceOldMachines = true
        openSetup()
    }

    companion object {
        const val BOOT_ON_LAUNCH = "bootOnLaunch"
        const val TRACKPAD = "trackpadMode"
        const val GAME_SPEED = "gameMouseSpeed"
        const val FPS_HUD = "fpsHud"
        private const val EXTRA_PREPARE_ISO = "prepareIso"
        private val HOST_KEYS = setOf(
            KeyEvent.KEYCODE_BACK,
            KeyEvent.KEYCODE_HOME,
            KeyEvent.KEYCODE_POWER,
            KeyEvent.KEYCODE_VOLUME_UP,
            KeyEvent.KEYCODE_VOLUME_DOWN,
            KeyEvent.KEYCODE_VOLUME_MUTE,
        )
    }
}

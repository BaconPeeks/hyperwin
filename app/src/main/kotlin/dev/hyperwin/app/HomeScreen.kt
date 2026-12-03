package dev.hyperwin.app

import android.app.ActivityManager
import android.content.Context
import android.content.SharedPreferences
import android.content.res.ColorStateList
import android.view.Gravity
import android.view.MotionEvent
import android.view.View
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import com.google.android.material.button.MaterialButton
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import dev.hyperwin.app.Ui.dp
import dev.hyperwin.app.Ui.setSummary
import dev.hyperwin.app.Ui.spaced
import dev.hyperwin.app.Ui.themeColor
import com.google.android.material.R as M

/** The settings screen: start Windows on the left, what can be changed on the right. */
class HomeScreen(
    private val ctx: Context,
    private val prefs: SharedPreferences,
    private val actions: Actions,
) {
    private val liveOptionTag = "hyperwin.settings.liveOption"

    interface Actions {
        fun startOrReturn()
        fun shutDown()
        fun forceStop()
        fun showLogs()
        fun reinstall()
        fun importDriver()
        fun importDxvk()
        fun updateGuestDrivers()
        fun onScreenSizeChanged()
    }

    private val title = Ui.text(ctx, M.attr.textAppearanceDisplaySmall)
    private val status = Ui.text(ctx, M.attr.textAppearanceBodyLarge, M.attr.colorOnSurfaceVariant).apply {
        accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
    }
    private val specs = Ui.text(ctx, M.attr.textAppearanceBodyMedium, M.attr.colorOnSurfaceVariant)
    private val primary: MaterialButton = Ui.button(ctx, "Start Windows", icon = R.drawable.ic_play) { actions.startOrReturn() }
    private val shutDown: MaterialButton = Ui.button(ctx, "Shut down", M.attr.materialButtonOutlinedStyle, R.drawable.ic_power) { actions.shutDown() }
    private val restartNote = Ui.text(ctx, M.attr.textAppearanceBodySmall, M.attr.colorOnSurfaceVariant,
        "Cores and memory apply the next time Windows starts. Screen size changes at once with the HyperWin screen driver, otherwise at the next start.")
    private val settings = Ui.column(ctx)

    val view: View = LinearLayout(ctx).apply {
        orientation = LinearLayout.HORIZONTAL
        setBackgroundColor(themeColor(M.attr.colorSurface))
        val left = Ui.column(ctx,
            Ui.text(ctx, M.attr.textAppearanceLabelLarge, M.attr.colorPrimary, "HYPERWIN").apply { letterSpacing = 0.12f },
            title.spaced(8),
            status.spaced(4),
            specs.spaced(12),
            primary.spaced(28),
            shutDown.spaced(8),
        ).apply {
            gravity = Gravity.CENTER_VERTICAL
            setPadding(ctx.dp(32), ctx.dp(16), ctx.dp(24), ctx.dp(16))
        }
        addView(left, LinearLayout.LayoutParams(0, Ui.MATCH, 0.38f))
        addView(ScrollView(ctx).apply {
            isFillViewport = true
            clipToPadding = false
            addView(settings.apply { setPadding(ctx.dp(8), ctx.dp(8), ctx.dp(24), ctx.dp(32)) })
        }, LinearLayout.LayoutParams(0, Ui.MATCH, 0.62f))
    }

    /** Rebuilds the settings for the active machine and the VM's state. */
    fun refresh(running: Boolean, statusText: String) {
        val machine = Machine.active(ctx)
        title.text = machine?.name ?: "Windows"
        status.text = statusText
        primary.text = if (running) "Return to Windows" else "Start Windows"
        primary.isEnabled = machine?.prepared == true
        shutDown.visibility = if (running) View.VISIBLE else View.GONE
        settings.removeAllViews()
        if (machine == null) return
        showSpecs(machine)
        listOf(
            "display" to display(machine),
            "graphics" to graphics(),
            "input" to input(),
            "debloat" to debloat(machine),
            "network" to network(machine),
            "files" to files(),
            "performance" to performance(machine),
            "startup" to startup(),
            "advanced" to advanced(running, machine),
            "about" to about(),
        ).map { (key, section) ->
            preserveLiveOptions(section, key)
        }.forEach {
            settings.addView(it, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
        }
        restartNote.visibility = if (running) View.VISIBLE else View.GONE
        settings.addView(restartNote.apply { setPadding(ctx.dp(20), ctx.dp(16), ctx.dp(20), 0) })
    }

    fun setStatus(text: String) { status.text = text }

    /** Hides non-live details behind a clear action; live controls stay in the section body. */
    private fun preserveLiveOptions(section: View, key: String): View {
        val sectionColumn = section as? LinearLayout ?: return section
        if (sectionColumn.childCount < 2) return section
        val titleView = sectionColumn.getChildAt(0) as? android.widget.TextView ?: return section
        val card = sectionColumn.getChildAt(1) as? android.view.ViewGroup ?: return section
        val rowsColumn = card.getChildAt(0) as? LinearLayout ?: return section
        val rows = (0 until rowsColumn.childCount).map { rowsColumn.getChildAt(it) }
        val liveRows = rows.filter { it.tag == liveOptionTag }
        val detailRows = rows.filterNot { it.tag == liveOptionTag }
        // A disclosure only helps when it hides a real group, not one lone row.
        if (detailRows.size < 2) return section

        val title = titleView.text.toString()
        val stateKey = "settings.section.$key.expanded"
        var expanded = prefs.getBoolean(stateKey, false)
        rowsColumn.removeAllViews()
        card.removeView(rowsColumn)
        val details = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            detailRows.forEach { addView(it, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP)) }
            visibility = if (expanded) View.VISIBLE else View.GONE
        }
        val toggle = MaterialButton(ctx, null, M.attr.materialButtonOutlinedStyle).apply {
            isAllCaps = false
            cornerRadius = ctx.dp(14)
            minimumHeight = ctx.dp(52)
            minHeight = ctx.dp(52)
            setPadding(ctx.dp(16), ctx.dp(8), ctx.dp(16), ctx.dp(8))
            text = sectionToggleLabel(title, expanded)
            contentDescription = text
        }
        val body = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, ctx.dp(4), 0, ctx.dp(4))
            liveRows.forEach { addView(it, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP)) }
            addView(details, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
            addView(toggle, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP).apply {
                marginStart = ctx.dp(16)
                marginEnd = ctx.dp(16)
                topMargin = ctx.dp(8)
                bottomMargin = ctx.dp(4)
            })
        }
        card.addView(body, android.view.ViewGroup.LayoutParams(Ui.MATCH, Ui.WRAP))
        toggle.setOnClickListener {
            expanded = !expanded
            android.transition.TransitionManager.beginDelayedTransition(
                sectionColumn,
                android.transition.AutoTransition().setDuration(180),
            )
            details.visibility = if (expanded) View.VISIBLE else View.GONE
            toggle.text = sectionToggleLabel(title, expanded)
            toggle.contentDescription = toggle.text
            prefs.edit().putBoolean(stateKey, expanded).apply()
        }
        return section
    }

    private fun sectionToggleLabel(title: String, expanded: Boolean) =
        if (expanded) "Show fewer ${title.lowercase()} settings" else "Show more ${title.lowercase()} settings"

    private fun <T : View> T.keepVisibleWhenCollapsed(): T = apply { tag = liveOptionTag }

    private fun showSpecs(machine: Machine) {
        val hostCores = Runtime.getRuntime().availableProcessors().coerceAtLeast(1)
        val count = machine.cpuCount.coerceIn(1, hostCores)
        val cores = if (count == 1) "1 core" else "$count cores"
        specs.text = "${machine.screenSize.replace("x", " × ")}  ·  $cores  ·  ${gb(machine.memoryMb)} memory"
    }

    private fun gb(mb: Int) = if (mb % 1024 == 0) "${mb / 1024} GB" else "%.1f GB".format(mb / 1024f)

    private fun display(machine: Machine): View {
        lateinit var row: LinearLayout
        row = Ui.row(ctx, "Aspect ratio", sizeLabel(machine), Ui.chevron(ctx)) {
            val shapes = AvfPlan.SHAPES
            MaterialAlertDialogBuilder(ctx)
                .setTitle("Windows screen shape")
                .setSingleChoiceItems(shapes.map { shapeName(it) }.toTypedArray(), shapes.indexOf(machine.shape())) { dialog, which ->
                    if (AvfLaunch.setShape(ctx, machine, shapes[which])) actions.onScreenSizeChanged()
                    row.setSummary(sizeLabel(machine))
                    showSpecs(machine)
                    dialog.dismiss()
                }
                .setNegativeButton("Cancel", null)
                .show()
        }.keepVisibleWhenCollapsed()
        val vsync = Ui.switchRow(ctx, "Limit to screen refresh",
            "Fullscreen games draw one frame per refresh of the phone's screen. Smoother and cooler. Off: games choose, and may draw frames nobody sees.",
            HwGpu.vsync(ctx)) { on -> HwGpu.setVsync(ctx, on) }.keepVisibleWhenCollapsed()
        val cool = Ui.switchRow(ctx, "Keep the phone cool",
            "When the phone gets hot, the screen drops to 60 Hz until it cools down. Windows keeps the rate it started with until it restarts. Off: it only says so.",
            prefs.getBoolean(GameSettings.KEEP_COOL, true)) { on ->
            prefs.edit().putBoolean(GameSettings.KEEP_COOL, on).apply()
            GameSettings.onChange?.invoke()
        }.keepVisibleWhenCollapsed()
        val fast = Ui.switchRow(ctx, "Use the fastest cores for games",
            "Pins Windows' frame thread to the fastest CPU core and DXVK/driver graphics workers to middle cores. Can help when the phone is limiting, but uses more power. Pauses while hot or in Battery mode. Works at once.",
            HwGpu.fastCores(ctx)) { on -> HwGpu.setFastCores(ctx, on) }.keepVisibleWhenCollapsed()
        val fastSubmit = Ui.switchRow(ctx, "Pin Vulkan/DXVK submit thread to fastest core (experimental)",
            "Pins the host Vulkan service thread and DXVK's GPU-submit worker to the fastest detected CPU core. May help CPU-limited games, but can use more power. Pauses while hot or in Battery mode. Off by default.",
            HwGpu.fastSubmitCore(ctx)) { on -> HwGpu.setFastSubmitCore(ctx, on) }.keepVisibleWhenCollapsed()
        return Ui.section(ctx, "Display", row, vsync, cool, fast, fastSubmit)
    }

    private fun sizeLabel(machine: Machine) =
        "${shapeName(machine.shape())}  ·  ${machine.screenSize.replace("x", " × ")}\n" +
            "Pick other sizes in Windows' display settings. A new shape takes effect in Windows within a second."

    private fun shapeName(aspect: String) = if (aspect == "phone") AvfPlan.nativeScreen().let { (w, h) ->
        val g = gcd(w, h)
        "This phone (${w / g}:${h / g})"
    } else aspect

    private tailrec fun gcd(a: Int, b: Int): Int = if (b == 0) a else gcd(b, a % b)

    /**
     * The games' Vulkan stack, top first: layers, which stack and can be reordered, over the one
     * driver that is on. The desktop stays on the phone's Vulkan driver. Changes restart games only.
     */
    private fun graphics(): View {
        val list = HwGpu.stack(ctx).toMutableList()
        fun signature() = list.filter { it.on && !HwGpu.isLiveFsr(ctx, it) }.map { it.id }
        var applied = signature()
        fun apply() {
            HwGpu.saveStack(ctx, list)
            if (signature() == applied) return
            applied = signature()
            HwGpu.restartGames()
            if (HwGpu.running) setStatus("Games now use ${HwGpu.describe(ctx)}. Restart games using the GPU stack; the desktop stays on the phone's driver.")
        }
        val box = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL }
        lateinit var render: () -> Unit

        fun removeEntry(e: HwGpu.Entry, layer: HwGpu.Layer?) {
            MaterialAlertDialogBuilder(ctx)
                .setTitle(if (layer != null && e.builtIn) "Use the app's own ${e.label}?" else "Remove ${e.label}?")
                .setMessage("You can add it again from its file later.")
                .setNegativeButton("Cancel", null)
                .setPositiveButton(if (layer != null && e.builtIn) "Use the app's own" else "Remove") { _, _ ->
                    if (layer != null) HwGpu.removeLayer(ctx, layer.library) else HwGpu.deleteDriver(ctx, e.id)
                    list.clear()
                    list += HwGpu.stack(ctx)
                    render()
                    if (layer != null) {
                        HwGpu.saveStack(ctx, list)
                        applied = signature()
                        HwGpu.restartGames()
                    } else apply()
                }
                .show()
        }

        fun row(e: HwGpu.Entry): LinearLayout = LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = ctx.dp(64)
            setPadding(ctx.dp(8), ctx.dp(6), ctx.dp(8), ctx.dp(6))
            setBackgroundColor(themeColor(M.attr.colorSurfaceContainer))
            val row = this
            addView(ImageView(ctx).apply {
                setImageResource(R.drawable.ic_drag)
                imageTintList = ColorStateList.valueOf(themeColor(M.attr.colorOnSurfaceVariant))
                contentDescription = "Drag ${e.label} up or down"
                setPadding(ctx.dp(12), ctx.dp(12), ctx.dp(12), ctx.dp(12))
                setOnTouchListener(dragHandle(row, box, list) { apply() })
            }, LinearLayout.LayoutParams(ctx.dp(48), ctx.dp(48)))
            val layer = HwGpu.layerFor(ctx, e)
            val manifest = if (e.isLayer) LayerSettings.manifest(ctx, e) else null
            val label = if (layer != null && e.builtIn) "${e.label} (added file)" else e.label
            val summary = when {
                layer != null -> "${layer.name} ${layer.version}".trim() + ", sha1 ${layer.sha1.take(12)}. " +
                    if (e.builtIn) "Used instead of the app's own." else "A layer added from a file."
                e.id == "vortek" -> "Winlator's Vulkan compatibility layer. DXVK and vkd3d-proton need it on Mali and some other GPUs. Includes BC texture decoding."
                e.id == "bcn" -> "Decodes compressed BC textures the driver lacks."
                e.id == "fsr1" -> "AMD FSR 1.0. Sharpens games, full screen or in many windows, as they are scaled up to the screen. A lower resolution in the game is faster."
                e.id == "malivk" -> "MaliVK, as built into the app."
                e.id == HwGpu.PHONE -> "This phone's own driver."
                else -> "A driver added from a file."
            }
            addView(Ui.column(ctx,
                Ui.text(ctx, M.attr.textAppearanceBodyLarge, value = label),
                Ui.text(ctx, M.attr.textAppearanceBodyMedium, M.attr.colorOnSurfaceVariant, (if (e.isLayer) "Layer. " else "Driver. ") + summary),
            ), LinearLayout.LayoutParams(0, Ui.WRAP, 1f).apply { marginStart = ctx.dp(4); marginEnd = ctx.dp(8) })
            val action = if (manifest?.settings?.any { it.view != "HIDDEN" } == true) {
                Ui.iconButton(ctx, R.drawable.ic_build, "Configure ${e.label}") {
                    LayerSettingsDialog.show(
                        ctx, e, manifest, LayerSettings.values(ctx, e, manifest),
                        AvfLaunch.machine != null && !HwGpu.isLiveFsr(ctx, e),
                        onApply = { values ->
                            val changed = LayerSettings.save(ctx, e, manifest, values)
                            if (HwGpu.isLiveFsr(ctx, e)) HwGpu.writeFsrLive(ctx)
                            else if (changed && e.on) {
                                HwGpu.restartGames()
                                if (HwGpu.running) setStatus("${e.label} settings applied. Games using the GPU stack were restarted; the desktop stays running.")
                            }
                        },
                        onRemove = if (layer != null) ({ removeEntry(e, layer) }) else null,
                    )
                }
            } else if (e.builtIn && layer == null) {
                View(ctx)
            } else {
                Ui.iconButton(ctx, R.drawable.ic_close, "Remove $label") { removeEntry(e, layer) }
            }
            addView(action, LinearLayout.LayoutParams(ctx.dp(48), ctx.dp(48)))
            addView(Ui.switch(ctx, e.on) { on ->
                val at = list.indexOfFirst { it.id == e.id }
                when {
                    e.isLayer -> list[at] = list[at].copy(on = on)
                    on -> list.replaceAll { if (it.isLayer) it else it.copy(on = it.id == e.id) }
                    // A driver must stay on: the phone's takes over, and stays on by itself.
                    else -> list.replaceAll { if (it.isLayer) it else it.copy(on = it.id == HwGpu.PHONE) }
                }
                post { render() }
                apply()
            }.apply { contentDescription = "${e.label} on" })
        }
        render = {
            box.removeAllViews()
            list.forEach { box.addView(row(it), LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP)) }
        }
        render()
        return Ui.section(ctx, "Graphics",
            openGlBackend(),
            Ui.text(ctx, M.attr.textAppearanceBodySmall, M.attr.colorOnSurfaceVariant,
                "These Vulkan layers and drivers apply to games. The Windows desktop stays on the phone's own driver.").apply {
                setPadding(ctx.dp(20), ctx.dp(14), ctx.dp(20), ctx.dp(8))
            },
            box,
            Ui.row(ctx, "Add a layer or driver", "A .so, or a .zip with one: a Vulkan driver such as Turnip, or a layer such as MaliVK. A layer with the app's file name takes its place.", Ui.chevron(ctx)) {
                actions.importDriver()
            },
            direct3d(),
            Ui.row(ctx, "Add a DXVK file", "A Direct3D layer built for HyperWin: a .zip with meta.json and libdxvk_*.so (gpu/host/hwd3d/build.sh makes one).", Ui.chevron(ctx)) {
                actions.importDxvk()
            },
            shaderCacheRow(),
            Ui.text(ctx, M.attr.textAppearanceBodySmall, M.attr.colorOnSurfaceVariant,
                "Layers that are on run top first, over the one driver that is on. Drag to reorder. " +
                    "Changes restart games using the GPU stack; the desktop keeps running.").apply {
                setPadding(ctx.dp(20), ctx.dp(4), ctx.dp(20), ctx.dp(12))
            })
    }

    /** OpenGL renderer choice applies to game channels only; changing it replaces :games, not DWM. */
    private fun openGlBackend(): View {
        val selected = HwGpu.openGlBackend(ctx)
        val picker = Ui.segmented(
            ctx,
            listOf("Zink", "Gladio"),
            if (selected == HwGpu.OPENGL_GLADIO) 1 else 0,
        ) { choice ->
            val backend = if (choice == 1) HwGpu.OPENGL_GLADIO else HwGpu.OPENGL_ZINK
            if (backend == HwGpu.openGlBackend(ctx)) return@segmented
            HwGpu.setOpenGlBackend(ctx, backend)
            if (HwGpu.running) {
                setStatus("Phone OpenGL backend set to ${if (backend == HwGpu.OPENGL_GLADIO) "Gladio (GLES)" else "Zink (Vulkan)"} with no Windows changes. Restart OpenGL apps to use it; the desktop is unchanged.")
            }
        }
        return LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            minimumHeight = ctx.dp(64)
            setPadding(ctx.dp(20), ctx.dp(10), ctx.dp(16), ctx.dp(10))
            addView(Ui.text(ctx, M.attr.textAppearanceBodyLarge, value = "OpenGL renderer"))
            addView(Ui.text(ctx, M.attr.textAppearanceBodyMedium, M.attr.colorOnSurfaceVariant,
                "Windows uses HyperWin's single OpenGL ICD while the phone runs either Zink over Vulkan or Gladio over GLES. Switch cleanly on the phone; restart OpenGL apps to apply."))
            addView(picker, LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP).apply { topMargin = ctx.dp(10) })
        }
    }

    private var direct3dBox: LinearLayout? = null

    /** Which DXVK draws Direct3D: exactly one on. Switching restarts the renderer, like a driver swap. */
    private fun direct3d(): View {
        val box = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL }
        direct3dBox = box
        fillDirect3d()
        return box
    }

    fun refreshGraphics() = fillDirect3d()

    private fun fillDirect3d() {
        val box = direct3dBox ?: return
        box.removeAllViews()
        // Desktop always stays on the built-in DXVK-Sarek (shown, not changeable).
        box.addView(LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            minimumHeight = ctx.dp(64)
            setPadding(ctx.dp(20), ctx.dp(6), ctx.dp(20), ctx.dp(6))
            setBackgroundColor(themeColor(M.attr.colorSurfaceContainer))
            addView(Ui.column(ctx,
                Ui.text(ctx, M.attr.textAppearanceBodyLarge, value = "Desktop: ${HwGpu.DXVK_SHIPPED_NAME}, built in"),
                Ui.text(ctx, M.attr.textAppearanceBodyMedium, M.attr.colorOnSurfaceVariant,
                    "Phone's own driver, no add-ons"),
            ), LinearLayout.LayoutParams(0, Ui.WRAP, 1f))
        }, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
        val choice = HwGpu.dxvkChoice(ctx)
        for (d in HwGpu.dxvkList(ctx)) {
            box.addView(LinearLayout(ctx).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                minimumHeight = ctx.dp(64)
                setPadding(ctx.dp(20), ctx.dp(6), ctx.dp(8), ctx.dp(6))
                setBackgroundColor(themeColor(M.attr.colorSurfaceContainer))
                addView(Ui.column(ctx,
                    Ui.text(ctx, M.attr.textAppearanceBodyLarge, value = "Games: ${d.name}"),
                    Ui.text(ctx, M.attr.textAppearanceBodyMedium, M.attr.colorOnSurfaceVariant,
                        if (d.builtIn) "Default for games (built in)." else "Added from a file. Only affects games."),
                ), LinearLayout.LayoutParams(0, Ui.WRAP, 1f).apply { marginEnd = ctx.dp(8) })
                addView(Ui.switch(ctx, d.id == choice) { on ->
                    if (on && d.id != choice) {
                        HwGpu.useDxvk(ctx, d.id)
                        HwGpu.restartGames()
                        if (HwGpu.running) setStatus("Games now use ${d.name}. Desktop stays on ${HwGpu.DXVK_SHIPPED_NAME}.")
                    }
                    post { fillDirect3d() }
                }.apply { contentDescription = "Games ${d.name} on" })
                if (d.builtIn) addView(View(ctx), LinearLayout.LayoutParams(ctx.dp(48), ctx.dp(48)))
                else addView(Ui.iconButton(ctx, R.drawable.ic_close, "Remove ${d.name}") {
                    MaterialAlertDialogBuilder(ctx)
                        .setTitle("Remove ${d.name}?")
                        .setMessage("You can add it again from its file later.")
                        .setNegativeButton("Cancel", null)
                        .setPositiveButton("Remove") { _, _ ->
                            val was = d.id == choice
                            HwGpu.deleteDxvk(ctx, d.id)
                            if (was) HwGpu.restartGames()
                            fillDirect3d()
                        }
                        .show()
                }, LinearLayout.LayoutParams(ctx.dp(48), ctx.dp(48)))
            }, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
        }
    }

    /** Compiled shader caches, listed by game and deletable individually when Windows is off. */
    private fun shaderCacheRow(): View {
        fun summary() = HwGpu.shaderCacheSummary(ctx) ?: "Empty. Games build their shader cache as they play."
        lateinit var row: LinearLayout
        val manage = Ui.button(ctx, "Manage", M.attr.borderlessButtonStyle) { showShaderCacheDialog(row) }
        row = Ui.row(ctx, "Shader cache", summary(), manage)
        return row
    }

    private fun showShaderCacheDialog(summaryRow: LinearLayout) {
        val entries = HwGpu.shaderCacheEntries(ctx)
        val windowsRunning = AvfLaunch.machine != null
        var managerDialog: androidx.appcompat.app.AlertDialog? = null
        val content = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(ctx.dp(8), ctx.dp(4), ctx.dp(8), ctx.dp(4))
        }
        content.addView(Ui.text(
            ctx, M.attr.textAppearanceBodyMedium, M.attr.colorOnSurfaceVariant,
            if (windowsRunning) "Shut Windows down before deleting a cache; the renderer may still write to it."
            else "Each game has its own cache. Shared is used when Windows has not reported a program path."
        ).apply { setPadding(ctx.dp(16), ctx.dp(12), ctx.dp(16), ctx.dp(12)) })

        if (entries.isEmpty()) {
            content.addView(Ui.text(ctx, M.attr.textAppearanceBodyMedium, M.attr.colorOnSurfaceVariant,
                "No compiled shader caches yet.").apply {
                setPadding(ctx.dp(16), ctx.dp(18), ctx.dp(16), ctx.dp(18))
            })
        } else entries.forEachIndexed { index, entry ->
            val item = LinearLayout(ctx).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(ctx.dp(12), ctx.dp(8), ctx.dp(4), ctx.dp(8))
                minimumHeight = ctx.dp(68)
            }
            val icon = ImageView(ctx).apply {
                setImageResource(if (entry.shared) R.drawable.ic_folder else R.drawable.ic_gamepad)
                imageTintList = ColorStateList.valueOf(themeColor(M.attr.colorOnSurfaceVariant))
                contentDescription = null
            }
            item.addView(icon, LinearLayout.LayoutParams(ctx.dp(32), ctx.dp(32)).apply { marginEnd = ctx.dp(12) })
            val labels = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL }
            labels.addView(Ui.text(ctx, M.attr.textAppearanceBodyLarge, value = if (entry.shared) "Shared" else entry.name))
            labels.addView(Ui.text(ctx, M.attr.textAppearanceBodySmall, M.attr.colorOnSurfaceVariant,
                if (entry.shared) "Programs without a known path" else "Per-game shader cache"))
            item.addView(labels, LinearLayout.LayoutParams(0, Ui.WRAP, 1f))
            item.addView(Ui.text(ctx, M.attr.textAppearanceLabelMedium, value = cacheSizeLabel(entry.bytes)).apply {
                gravity = Gravity.CENTER_VERTICAL
                setPadding(ctx.dp(8), 0, ctx.dp(4), 0)
            })
            val delete = Ui.iconButton(ctx, R.drawable.ic_delete, "Delete ${entry.name} shader cache") {
                if (windowsRunning) return@iconButton
                MaterialAlertDialogBuilder(ctx)
                    .setTitle("Delete ${if (entry.shared) "Shared" else entry.name} cache?")
                    .setMessage("The next run will compile these shaders again.")
                    .setNegativeButton("Cancel", null)
                    .setPositiveButton("Delete") { _, _ ->
                        HwGpu.deleteShaderCache(ctx, entry.id)
                        summaryRow.setSummary(HwGpu.shaderCacheSummary(ctx) ?: "Empty. Games build their shader cache as they play.")
                        managerDialog?.dismiss()
                        showShaderCacheDialog(summaryRow)
                    }
                    .show()
            }.apply { isEnabled = !windowsRunning }
            item.addView(delete, LinearLayout.LayoutParams(ctx.dp(48), ctx.dp(48)))
            content.addView(item, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
            if (index != entries.lastIndex) {
                content.addView(View(ctx).apply { setBackgroundColor(themeColor(M.attr.colorOutlineVariant)) },
                    LinearLayout.LayoutParams(Ui.MATCH, ctx.dp(1)))
            }
        }

        val scroll = ScrollView(ctx).apply {
            isFillViewport = true
            addView(content, android.widget.FrameLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
        }
        val dialog = MaterialAlertDialogBuilder(ctx)
            .setTitle("Shader caches")
            .setView(scroll)
            .setNegativeButton("Close", null)
            .apply { if (entries.isNotEmpty() && !windowsRunning) setPositiveButton("Delete all", null) }
            .create()
        dialog.setOnShowListener {
            if (entries.isNotEmpty() && !windowsRunning) {
                dialog.getButton(androidx.appcompat.app.AlertDialog.BUTTON_POSITIVE).setOnClickListener {
                    MaterialAlertDialogBuilder(ctx)
                        .setTitle("Delete all shader caches?")
                        .setMessage("Every game's cache and the Shared cache will be removed. The next run will compile shaders again.")
                        .setNegativeButton("Cancel", null)
                        .setPositiveButton("Delete all") { _, _ ->
                            HwGpu.clearShaderCache(ctx)
                            summaryRow.setSummary("Empty. Games build their shader cache as they play.")
                            dialog.dismiss()
                            showShaderCacheDialog(summaryRow)
                        }
                        .show()
                }
            }
        }
        managerDialog = dialog
        dialog.show()
    }

    private fun cacheSizeLabel(bytes: Long): String = when {
        bytes < (1L shl 20) -> "under 1 MB"
        else -> "${bytes / (1L shl 20)} MB"
    }

    /**
     * Drag by the handle: the row follows the finger and trades places with a neighbour once past
     * its middle. Layers only trade with layers and drivers with drivers, since layers always run on top.
     */
    private fun dragHandle(row: View, box: LinearLayout, list: MutableList<HwGpu.Entry>, done: () -> Unit): View.OnTouchListener {
        var lastY = 0f
        return View.OnTouchListener { handle, ev ->
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    handle.parent.requestDisallowInterceptTouchEvent(true)
                    row.elevation = ctx.dp(6).toFloat()
                    lastY = ev.rawY
                }
                MotionEvent.ACTION_MOVE -> {
                    row.translationY += ev.rawY - lastY
                    lastY = ev.rawY
                    val at = box.indexOfChild(row)
                    val next = box.getChildAt(at + 1)
                    val prev = box.getChildAt(at - 1)
                    fun same(i: Int) = i in list.indices && list[i].isLayer == list[at].isLayer
                    if (next != null && same(at + 1) && row.translationY > next.height / 2f) {
                        java.util.Collections.swap(list, at, at + 1)
                        box.removeView(next)
                        box.addView(next, at)
                        row.translationY -= next.height
                    } else if (prev != null && same(at - 1) && row.translationY < -prev.height / 2f) {
                        java.util.Collections.swap(list, at, at - 1)
                        box.removeView(prev)
                        box.addView(prev, at)
                        row.translationY += prev.height
                    }
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    row.animate().translationY(0f).withEndAction { row.elevation = 0f }.start()
                    done()
                }
            }
            true
        }
    }

    private fun input() = Ui.section(ctx, "Touch and mouse",
        Ui.switchRow(ctx, "Trackpad mode",
            "The screen works as a laptop touchpad that moves the mouse, in games too: tap to click, tap and drag, two fingers to scroll. " +
                "Windows' touch keyboard still takes taps. Off: it is a touch screen.",
            prefs.getBoolean(MainActivity.TRACKPAD, false)) { on ->
            prefs.edit().putBoolean(MainActivity.TRACKPAD, on).apply()
            VsockInput.touchMode = if (on) VsockInput.TouchMode.TRACKPAD else VsockInput.TouchMode.TOUCH
        }.keepVisibleWhenCollapsed(),
        Ui.switchRow(ctx, "Rumble", "Games' rumble reaches the controllers, and the phone as set below. Off: no rumble at all.",
            prefs.getBoolean(GamepadInput.RUMBLE, true)) { on ->
            prefs.edit().putBoolean(GamepadInput.RUMBLE, on).apply()
            if (!on) GamepadInput.stopAllRumble()
        }.keepVisibleWhenCollapsed(),
        Ui.row(ctx, "Player 1 rumble on the phone",
            "Auto: when player 1's controller has no motors, like most clip-on ones. Uses the media vibration strength.").keepVisibleWhenCollapsed(),
        Ui.segmented(ctx, listOf("Auto", "Phone", "Controller only"),
            GamepadInput.PHONE_RUMBLE_MODES.indexOf(prefs.getString(GamepadInput.PHONE_RUMBLE, "auto")).coerceAtLeast(0)) { i ->
            prefs.edit().putString(GamepadInput.PHONE_RUMBLE, GamepadInput.PHONE_RUMBLE_MODES[i]).apply()
        }.keepVisibleWhenCollapsed(),
        Ui.row(ctx, "Player 1 controller",
            "Xbox works with the most games. DualShock 4 adds gyro aiming: tilt the phone to aim in Steam, " +
                "SDL games and emulators that read a DualShock 4's motion. Other players are always Xbox.").keepVisibleWhenCollapsed(),
        Ui.segmented(ctx, listOf("Xbox", "DualShock 4"),
            if (prefs.getString(GamepadInput.PLAYER1, "xbox") == "ds4") 1 else 0) { i ->
            prefs.edit().putString(GamepadInput.PLAYER1, if (i == 1) "ds4" else "xbox").apply()
            GamepadInput.player1Changed()
        }.keepVisibleWhenCollapsed(),
        Ui.row(ctx, "Mouse speed", "The trackpad and a plugged-in mouse. 1x is a mouse's own counts.").keepVisibleWhenCollapsed(),
        Ui.slider(ctx, 0.25f, 4f, 0.25f, prefs.getFloat(MainActivity.GAME_SPEED, 1f), { "%.2fx".format(it) }) { v ->
            prefs.edit().putFloat(MainActivity.GAME_SPEED, v).apply()
            VsockInput.gameSpeed = v
        }.keepVisibleWhenCollapsed())

    private fun network(machine: Machine) = Ui.section(ctx, "Network",
        Ui.switchRow(ctx, "Use this phone's Wi-Fi address",
            "Other devices on your network can reach Windows directly. Turn on for LAN games.",
            machine.lanMode) { on ->
            machine.lanMode = on
            machine.save()
            GuestAgent.setLanMode(on)
        }.keepVisibleWhenCollapsed())

    /**
     * Debloat toggles: things a gaming VM does not need. Applied at first boot by hwmanager,
     * which reads C:\HyperWin\debloat.cfg written during machine prep. Changes here are saved
     * to the machine and take effect the next time Windows is installed from an ISO.
     */
    private fun debloat(machine: Machine): View {
        fun db(label: String, summary: String, get: () -> Boolean, set: (Boolean) -> Unit) =
            Ui.switchRow(ctx, label, summary, get()) { on -> set(on); machine.save() }
        return Ui.section(ctx, "Windows setup",
            Ui.text(ctx, M.attr.textAppearanceBodySmall, M.attr.colorOnSurfaceVariant,
                "Applied when Windows is first installed. Change these before building a new machine from an ISO.").apply {
                setPadding(ctx.dp(20), ctx.dp(14), ctx.dp(20), ctx.dp(8))
            },
            db("Disable Windows Defender",
                "Turns off real-time scanning. Files from the phone's drives won't be blocked or slowed down.",
                { machine.dbDefender }) { machine.dbDefender = it },
            db("Disable Windows Update",
                "Stops automatic updates. Saves disk, CPU and network in a VM that gets its drivers from the app.",
                { machine.dbUpdates }) { machine.dbUpdates = it },
            db("Remove OneDrive",
                "Uninstalls OneDrive at first boot.",
                { machine.dbOneDrive }) { machine.dbOneDrive = it },
            db("Disable telemetry",
                "Stops the diagnostic data service and its scheduled tasks.",
                { machine.dbTelemetry }) { machine.dbTelemetry = it },
            db("Disable Cortana and Copilot",
                "Turns off Cortana search and Windows Copilot.",
                { machine.dbCortana }) { machine.dbCortana = it },
            db("Disable Superfetch",
                "Stops the SysMain service. Saves disk I/O in a virtual machine.",
                { machine.dbSuperfetch }) { machine.dbSuperfetch = it },
            db("Disable search indexing",
                "Stops the Windows Search indexer. Saves disk I/O.",
                { machine.dbSearch }) { machine.dbSearch = it },
            db("Disable background apps",
                "Prevents Store apps from running in the background.",
                { machine.dbBackground }) { machine.dbBackground = it },
            db("Disable Game Bar",
                "Turns off Xbox Game Bar and game recording. Saves a little overhead.",
                { machine.dbGameBar }) { machine.dbGameBar = it },
            db("Disable tips and suggestions",
                "Stops Windows from showing tips, app suggestions and lock screen ads.",
                { machine.dbTips }) { machine.dbTips = it },
        )
    }

    private fun files() = Ui.section(ctx, "Files",
        Ui.switchRow(ctx, "Phone storage in Windows",
            if (FileShare.permitted()) "Internal storage, SD cards and USB drives show up as drives in Windows."
            else "Shows internal storage, SD cards and USB drives as drives in Windows. Needs access to all files.",
            FileShare.enabled(ctx) && FileShare.permitted()) { on ->
            prefs.edit().putBoolean(FileShare.PREF, on).apply()
            if (on && !FileShare.permitted()) FileShare.askPermission(ctx)
            FileShare.publish(ctx)
        }.keepVisibleWhenCollapsed(),
        Ui.row(ctx, "Fast drive (F:)",
            "Kept inside the app, so games load from it faster. Its files are deleted if you uninstall HyperWin."))

    private fun coreLabel(count: Int, hostCores: Int): String = when {
        count <= 1 -> "1 core"
        count >= hostCores -> "$hostCores cores (all)"
        hostCores >= 4 && count == hostCores / 2 -> "$count cores (half)"
        else -> "$count cores"
    }

    private fun performance(machine: Machine): View {
        val hostCores = Runtime.getRuntime().availableProcessors().coerceAtLeast(1)
        val clampedCores = machine.cpuCount.coerceIn(1, hostCores)
        val coreValue = Ui.text(ctx, M.attr.textAppearanceBodyLarge, M.attr.colorPrimary, coreLabel(clampedCores, hostCores))
        val coreSlider = Ui.slider(ctx, 1f, maxOf(2, hostCores).toFloat(), 1f, clampedCores.toFloat(), { coreLabel(it.toInt(), hostCores) }) {
            machine.cpuCount = it.toInt().coerceIn(1, hostCores)
            machine.save()
            coreValue.text = coreLabel(machine.cpuCount, hostCores)
            showSpecs(machine)
        }.apply {
            contentDescription = "Processor cores for Windows"
            isEnabled = hostCores > 1
        }
        val cores = Ui.column(ctx,
            Ui.row(ctx, "Processor cores", "", coreValue).apply { minimumHeight = ctx.dp(40) },
            coreSlider.apply { setPadding(ctx.dp(12), 0, ctx.dp(12), ctx.dp(4)) },
        )
        val value = Ui.text(ctx, M.attr.textAppearanceBodyLarge, M.attr.colorPrimary, gb(machine.memoryMb))
        val slider = Ui.slider(ctx, Machine.MIN_MEMORY_MB.toFloat(), maxMemoryMb(ctx).toFloat(), 512f, machine.memoryMb.toFloat(), { gb(it.toInt()) }) {
            machine.memoryMb = it.toInt()
            machine.save()
            value.text = gb(machine.memoryMb)
            showSpecs(machine)
        }.apply { contentDescription = "Memory for Windows" }
        val memory = Ui.column(ctx,
            Ui.row(ctx, "Memory", "", value).apply { minimumHeight = ctx.dp(40) },
            slider.apply { setPadding(ctx.dp(12), 0, ctx.dp(12), ctx.dp(8)) },
        )
        // The disk only grows: shrinking would cut off Windows' files.
        val diskNow = (machine.disk.length() shr 30).toInt()
        val diskMax = diskNow + ((machine.dir.usableSpace shr 30).toInt() - 4).coerceAtLeast(0) / 8 * 8
        val diskValue = Ui.text(ctx, M.attr.textAppearanceBodyLarge, M.attr.colorPrimary, "${machine.diskSizeGb} GB")
        val disk = Ui.column(ctx,
            Ui.row(ctx, "Disk size", "Can only grow. Applies the next time Windows starts.", diskValue).apply { minimumHeight = ctx.dp(40) },
        )
        if (diskNow > 0 && diskMax > diskNow) disk.addView(
            Ui.slider(ctx, diskNow.toFloat(), diskMax.toFloat(), 8f,
                machine.diskSizeGb.coerceIn(diskNow, diskMax).let { diskNow + (it - diskNow) / 8 * 8 }.toFloat(), { "${it.toInt()} GB" }) {
                machine.diskSizeGb = it.toInt()
                machine.save()
                diskValue.text = "${machine.diskSizeGb} GB"
            }.apply { contentDescription = "Disk size for Windows"; setPadding(ctx.dp(12), 0, ctx.dp(12), ctx.dp(8)) })
        val cpuStatus = Ui.text(ctx, M.attr.textAppearanceBodySmall, M.attr.colorOnSurfaceVariant,
            if (ExperimentalCpuPerformance.enabled(ctx) && !GuestAgent.connected) "Will apply when Windows connects" else ExperimentalCpuPerformance.status).apply {
            tag = liveOptionTag
        }
        val listener: (String) -> Unit = { cpuStatus.text = if (ExperimentalCpuPerformance.enabled(ctx) && !GuestAgent.connected) "Will apply when Windows connects" else it }
        cpuStatus.addOnAttachStateChangeListener(object : View.OnAttachStateChangeListener {
            override fun onViewAttachedToWindow(v: View) { ExperimentalCpuPerformance.listen(listener) }
            override fun onViewDetachedFromWindow(v: View) { ExperimentalCpuPerformance.unlisten(listener) }
        })
        val experimental = Ui.switchRow(ctx, "Experimental CPU topology",
            "An experimental attempt to pass this phone's CPU topology into Windows, so it can see the little, mid, and big cores. Can increase heat and battery use. Applies now, or when Windows next connects.",
            ExperimentalCpuPerformance.enabled(ctx)) { on -> ExperimentalCpuPerformance.setEnabled(ctx, on) }.keepVisibleWhenCollapsed()
        experimental.gravity = Gravity.TOP
        (experimental.getChildAt(1).layoutParams as LinearLayout.LayoutParams).topMargin = ctx.dp(2)
        cpuStatus.setPadding(ctx.dp(20), 0, ctx.dp(20), ctx.dp(12))
        return Ui.section(ctx, "Performance", cores, memory, disk, experimental, cpuStatus)
    }

    private fun startup() = Ui.section(ctx, "When HyperWin opens",
        Ui.row(ctx, "Open to", "", Ui.segmented(ctx, listOf("Settings", "Windows"),
            if (prefs.getBoolean(MainActivity.BOOT_ON_LAUNCH, false)) 1 else 0) {
            prefs.edit().putBoolean(MainActivity.BOOT_ON_LAUNCH, it == 1).apply()
        }))

    private fun advanced(running: Boolean, machine: Machine): View {
        val rows = mutableListOf<View>(
            Ui.row(ctx, "Logs", "What the virtual machine printed while starting.", Ui.chevron(ctx)) { actions.showLogs() }
                .keepVisibleWhenCollapsed(),
            Ui.switchRow(ctx, "Update HyperWin drivers",
                "Keeps the HyperWin drivers and tools in Windows the same as this app's. No other Windows driver is touched. Turn off to use your own. Takes effect the next time Windows starts.",
                prefs.getBoolean(GuestAgent.PREF_UPDATES, true)) { on ->
                prefs.edit().putBoolean(GuestAgent.PREF_UPDATES, on).apply()
                GuestAgent.applyManagerSettings(ctx)
            },
            Ui.switchRow(ctx, "Adjust to selected HyperWin aspect ratio",
                "HyperWin Manager sets the Windows display to the size chosen under Aspect ratio whenever you change it here. A size you pick in Windows stays until then. Turn off to set it in Windows yourself. Takes effect the next time Windows starts.",
                prefs.getBoolean(GuestAgent.PREF_SCREEN, true)) { on ->
                prefs.edit().putBoolean(GuestAgent.PREF_SCREEN, on).apply()
                GuestAgent.applyManagerSettings(ctx)
            },
        )
        if (running) {
            rows += Ui.row(ctx, "Force stop", "Turns Windows off at once, like pulling the plug.", Ui.chevron(ctx)) {
                MaterialAlertDialogBuilder(ctx)
                    .setTitle("Force stop Windows?")
                    .setMessage("Anything not saved in Windows is lost. Use Shut down when Windows still responds.")
                    .setNegativeButton("Cancel", null)
                    .setPositiveButton("Force stop") { _, _ -> actions.forceStop() }
                    .show()
            }.keepVisibleWhenCollapsed()
        } else {
            rows += Ui.row(
                ctx,
                "Repair HyperWin drivers",
                "For a Windows that does not start. Updates install by themselves when Windows starts.",
                Ui.chevron(ctx),
            ) { actions.updateGuestDrivers() }
            rows += Ui.row(ctx, "Reinstall Windows", "Builds a fresh Windows from an ISO. The current one is erased when the new one is ready.", Ui.chevron(ctx)) {
                MaterialAlertDialogBuilder(ctx)
                    .setTitle("Reinstall Windows?")
                    .setMessage("You will choose an ISO and settings again. Your current Windows, with its files and programs, is erased once the new one is ready.")
                    .setNegativeButton("Cancel", null)
                    .setPositiveButton("Continue") { _, _ -> actions.reinstall() }
                    .show()
            }
        }
        if (Updater.enabled(ctx)) {
            val skipped = Updater.declined(ctx)
            val summary = if (skipped == null) "HyperWin ${Updater.current(ctx)}"
            else "HyperWin ${Updater.current(ctx)}. Skipped $skipped. A newer GitHub release will ask again."
            rows += Ui.row(ctx, "Check for updates", summary, Ui.chevron(ctx)) {
                (ctx as? android.app.Activity)?.let { Updater.check(it, manual = true) }
            }
        }
        return Ui.section(ctx, "Advanced", *rows.toTypedArray())
    }

    /** The projects whose code ships in the app, each with its own license text (assets/licenses). */
    private fun about() = Ui.section(ctx, "About",
        Ui.row(ctx, "Open source licenses", "The projects HyperWin is built with.", Ui.chevron(ctx)) {
            // index.txt: file|name|what it does here|license
            val entries = ctx.assets.open("licenses/index.txt").bufferedReader().readLines().map { it.split('|') }.filter { it.size == 4 }
            MaterialAlertDialogBuilder(ctx)
                .setTitle("Open source licenses")
                .setItems(entries.map { "${it[1]}\n${it[2]} · ${it[3]}" }.toTypedArray()) { _, i ->
                    MaterialAlertDialogBuilder(ctx)
                        .setTitle(entries[i][1])
                        .setMessage(ctx.assets.open("licenses/${entries[i][0]}").bufferedReader().readText())
                        .setPositiveButton("Close", null)
                        .show()
                }
                .setPositiveButton("Close", null)
                .show()
        })

    companion object {
        /** Most memory a machine may ask for: two thirds of the phone's, in 512 MB steps. */
        fun maxMemoryMb(ctx: Context): Int {
            val info = ActivityManager.MemoryInfo()
            (ctx.getSystemService(Context.ACTIVITY_SERVICE) as ActivityManager).getMemoryInfo(info)
            val twoThirds = (info.totalMem / (1024 * 1024) * 2 / 3).toInt() / 512 * 512
            return maxOf(twoThirds, Machine.MIN_MEMORY_MB)
        }
    }
}

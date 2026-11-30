package dev.hyperwin.app

import android.content.Context
import android.text.InputType
import android.text.TextWatcher
import android.text.Editable
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.HorizontalScrollView
import android.widget.LinearLayout
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.ScrollView
import com.google.android.material.dialog.MaterialAlertDialogBuilder
import dev.hyperwin.app.Ui.dp
import dev.hyperwin.app.Ui.themeColor
import com.google.android.material.R as M
import java.util.Locale

/** Dialog for a layer manifest. Controls edit a draft; only Apply writes preferences. */
internal object LayerSettingsDialog {
    fun show(
        ctx: Context,
        entry: HwGpu.Entry,
        manifest: LayerSettings.Manifest,
        valuesNow: Map<String, String>,
        windowsRunning: Boolean,
        onApply: (Map<String, String>) -> Unit,
        onRemove: (() -> Unit)?,
    ) {
        val draft = valuesNow.toMutableMap()
        val setters = mutableMapOf<String, (String) -> Unit>()
        val root = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(ctx.dp(24), ctx.dp(8), ctx.dp(24), ctx.dp(8))
        }
        val scroll = ScrollView(ctx).apply {
            isFillViewport = false
            addView(root, ViewGroup.LayoutParams(Ui.MATCH, Ui.WRAP))
        }
        val standard = manifest.settings.filter { it.view != "HIDDEN" && it.view != "ADVANCED" && it.view != "DEBUG" }
        val advanced = manifest.settings.filter { it.view == "ADVANCED" || it.view == "DEBUG" }

        fun text(appearance: Int, value: String, color: Int = M.attr.colorOnSurface) =
            Ui.text(ctx, appearance, color, value)

        if (manifest.presets.isNotEmpty()) {
            root.addView(text(M.attr.textAppearanceLabelLarge, "Presets", M.attr.colorOnSurfaceVariant))
            val choices = LinearLayout(ctx).apply { orientation = LinearLayout.HORIZONTAL }
            for (preset in manifest.presets) {
                choices.addView(Ui.button(ctx, preset.label, M.attr.materialButtonOutlinedStyle) {
                    preset.values.forEach { (key, value) -> setters[key]?.invoke(value) }
                }, LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP).apply { marginEnd = ctx.dp(8) })
            }
            root.addView(HorizontalScrollView(ctx).apply {
                isHorizontalScrollBarEnabled = false
                addView(choices)
            }, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP).apply { topMargin = ctx.dp(8) })
            if (manifest.presets.any { it.description.isNotEmpty() }) {
                root.addView(text(M.attr.textAppearanceBodySmall,
                    manifest.presets.joinToString("  •  ") { "${it.label}: ${it.description}" }, M.attr.colorOnSurfaceVariant)
                    .apply { setPadding(0, ctx.dp(4), 0, 0) })
            }
        }

        fun addSetting(setting: LayerSettings.Setting, target: LinearLayout) {
            val block = LinearLayout(ctx).apply {
                orientation = LinearLayout.VERTICAL
                if (target.childCount > 0) setPadding(0, ctx.dp(16), 0, 0)
            }
            block.addView(text(M.attr.textAppearanceBodyLarge, setting.label))
            if (setting.description.isNotEmpty()) block.addView(text(M.attr.textAppearanceBodySmall,
                setting.description, M.attr.colorOnSurfaceVariant).apply { setPadding(0, ctx.dp(2), 0, ctx.dp(6)) })
            val current = draft[setting.key] ?: setting.defaultValue
            when (setting.type) {
                "BOOL" -> {
                    val toggle = Ui.switch(ctx, current == "true") { draft[setting.key] = it.toString() }
                    block.addView(toggle, LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP).apply { gravity = Gravity.END })
                    setters[setting.key] = { value -> toggle.isChecked = value == "true" }
                }
                "ENUM" -> {
                    if (setting.options.size <= 3) {
                        val selectedDescription = text(M.attr.textAppearanceBodySmall, "", M.attr.colorOnSurfaceVariant)
                        val selector = Ui.segmented(ctx, setting.options.map { it.label },
                            setting.options.indexOfFirst { it.key == current }.coerceAtLeast(0)) { index ->
                            val option = setting.options[index]
                            draft[setting.key] = option.key
                            selectedDescription.text = option.description
                        }
                        block.addView(selector, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP).apply { topMargin = ctx.dp(8) })
                        block.addView(selectedDescription.apply {
                            text = setting.options.firstOrNull { it.key == current }?.description.orEmpty()
                            setPadding(0, ctx.dp(4), 0, 0)
                        })
                        setters[setting.key] = { value ->
                            val i = setting.options.indexOfFirst { it.key == value }.coerceAtLeast(0)
                            selector.check(selector.getChildAt(i).id)
                        }
                    } else {
                        val ids = setting.options.map { View.generateViewId() }
                        val radios = RadioGroup(ctx).apply { orientation = RadioGroup.VERTICAL }
                        setting.options.forEachIndexed { index, option ->
                            radios.addView(RadioButton(ctx).apply {
                                id = ids[index]
                                text = option.label
                                isChecked = option.key == current
                            })
                            if (option.description.isNotEmpty()) radios.addView(text(M.attr.textAppearanceBodySmall,
                                option.description, M.attr.colorOnSurfaceVariant).apply {
                                setPadding(ctx.dp(36), 0, 0, ctx.dp(4))
                            })
                        }
                        radios.setOnCheckedChangeListener { _, id ->
                            val index = ids.indexOf(id)
                            if (index >= 0) draft[setting.key] = setting.options[index].key
                        }
                        block.addView(radios)
                        setters[setting.key] = { value ->
                            val i = setting.options.indexOfFirst { it.key == value }
                            if (i >= 0) radios.check(ids[i])
                        }
                    }
                }
                "INT", "FLOAT" -> {
                    val range = setting.range
                    val step = LayerSettings.sliderStep(setting)
                    if (range?.min != null && range.max != null && step != null) {
                        val from = range.min.toFloat()
                        val to = range.max.toFloat()
                        fun format(value: Float): String = if (setting.type == "INT")
                            value.toLong().toString()
                        else String.format(Locale.ROOT, "%.${(range.precision ?: 2).coerceIn(0, 6)}f", value)
                        val slider = Ui.slider(ctx, from, to, step, current.toFloatOrNull() ?: from,
                            { format(it) }) { value -> draft[setting.key] = format(value) }
                        block.addView(slider, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP).apply { topMargin = ctx.dp(6) })
                        setters[setting.key] = { value ->
                            value.toFloatOrNull()?.let { slider.value = it.coerceIn(from, to) }
                        }
                    } else {
                        val type = InputType.TYPE_CLASS_NUMBER or InputType.TYPE_NUMBER_FLAG_SIGNED or
                            if (setting.type == "FLOAT") InputType.TYPE_NUMBER_FLAG_DECIMAL else 0
                        val (field, edit) = Ui.field(ctx, setting.label, current, type)
                        field.setPadding(0, ctx.dp(6), 0, 0)
                        edit.addTextChangedListener(object : TextWatcher {
                            override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) = Unit
                            override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) = Unit
                            override fun afterTextChanged(s: Editable?) { draft[setting.key] = s?.toString().orEmpty() }
                        })
                        block.addView(field)
                        setters[setting.key] = { value -> if (edit.text?.toString() != value) edit.setText(value) }
                    }
                }
            }
            target.addView(block, LinearLayout.LayoutParams(Ui.MATCH, Ui.WRAP))
        }

        standard.forEach { addSetting(it, root) }
        if (advanced.isNotEmpty()) {
            val more = Ui.button(ctx, "Show more settings", M.attr.materialButtonOutlinedStyle) { }
            val advancedBox = LinearLayout(ctx).apply { orientation = LinearLayout.VERTICAL; visibility = View.GONE }
            advanced.forEach { addSetting(it, advancedBox) }
            more.setOnClickListener {
                val showing = advancedBox.visibility != View.VISIBLE
                advancedBox.visibility = if (showing) View.VISIBLE else View.GONE
                more.text = if (showing) "Show fewer settings" else "Show more settings"
            }
            root.addView(more, LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP).apply { topMargin = ctx.dp(8) })
            root.addView(advancedBox)
        }
        if (windowsRunning) root.addView(text(M.attr.textAppearanceBodySmall,
            "Applying changes restarts the games graphics service and interrupts games using it.",
            M.attr.colorOnSurfaceVariant).apply { setPadding(0, ctx.dp(16), 0, 0) })
        if (onRemove != null) root.addView(Ui.button(ctx, "Remove layer", M.attr.materialButtonOutlinedStyle) {
            onRemove()
        }, LinearLayout.LayoutParams(Ui.WRAP, Ui.WRAP).apply { topMargin = ctx.dp(16) })

        val dialog = MaterialAlertDialogBuilder(ctx)
            .setTitle(entry.label)
            .setView(scroll)
            .setNegativeButton("Cancel", null)
            .setNeutralButton("Reset", null)
            .setPositiveButton("Apply", null)
            .create()
        dialog.setOnShowListener {
            dialog.getButton(android.app.Dialog.BUTTON_NEUTRAL).setOnClickListener {
                manifest.settings.forEach { setters[it.key]?.invoke(it.defaultValue) }
            }
            dialog.getButton(android.app.Dialog.BUTTON_POSITIVE).setOnClickListener {
                onApply(draft.toMap())
                dialog.dismiss()
            }
        }
        dialog.show()
    }
}

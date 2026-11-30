package dev.hyperwin.app

import android.content.Context
import android.content.Context.MODE_PRIVATE
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.util.Locale
import kotlin.math.ceil
import kotlin.math.pow

/** A small, defensive reader for the Vulkan layer settings described by a layer manifest. */
internal object LayerSettings {
    private const val MAX_MANIFEST_BYTES = 512 * 1024
    private const val MAX_SETTINGS = 64
    private const val MAX_GROUP_DEPTH = 16
    private const val MAX_OPTIONS = 32
    private const val MAX_PRESETS = 12
    private const val MAX_TEXT = 512
    private const val PREF_PREFIX = "vk.layer."

    data class Option(val key: String, val label: String, val description: String)
    data class Range(val min: Double?, val max: Double?, val precision: Int?)
    data class Setting(
        val key: String,
        val env: String,
        val label: String,
        val description: String,
        val type: String,
        val defaultValue: String,
        val range: Range?,
        val options: List<Option>,
        val view: String,
    )
    data class Preset(val label: String, val description: String, val values: Map<String, String>)
    data class Manifest(val name: String, val settings: List<Setting>, val presets: List<Preset>)

    fun manifest(ctx: Context, entry: HwGpu.Entry): Manifest? {
        if (!entry.isLayer || entry.library == null) return null
        val layer = HwGpu.layerFor(ctx, entry)
        val json = runCatching {
            when {
                layer?.manifestFile?.isFile == true -> {
                    if (layer.manifestFile.length() > MAX_MANIFEST_BYTES) return null
                    JSONObject(layer.manifestFile.readText())
                }
                entry.id == "fsr1" -> ctx.assets.open("vulkan-layers/fsr1.json").use { input ->
                    val bytes = input.readBytes()
                    if (bytes.size > MAX_MANIFEST_BYTES) return null
                    JSONObject(bytes.toString(Charsets.UTF_8))
                }
                else -> return null
            }
        }.getOrNull() ?: return null
        val layerJson = json.optJSONObject("layer") ?: return null
        val layerName = bounded(layerJson.optString("name"), 128).ifEmpty { entry.label }
        val features = layerJson.optJSONObject("features") ?: return null
        val settings = ArrayList<Setting>()
        parseSettings(features.optJSONArray("settings"), layerName, settings)
        val parsed = settings.distinctBy { it.key }.take(MAX_SETTINGS)
        if (parsed.isEmpty()) return null

        val byKey = parsed.associateBy { it.key }
        val presets = ArrayList<Preset>()
        val sourcePresets = features.optJSONArray("presets")
        if (sourcePresets != null) for (i in 0 until minOf(sourcePresets.length(), MAX_PRESETS)) {
            val p = sourcePresets.optJSONObject(i) ?: continue
            val label = bounded(p.optString("label"), 96)
            if (label.isEmpty()) continue
            val values = linkedMapOf<String, String>()
            val items = p.optJSONArray("settings") ?: continue
            for (j in 0 until minOf(items.length(), MAX_SETTINGS)) {
                val item = items.optJSONObject(j) ?: continue
                val key = bounded(item.optString("key"), 128)
                val setting = byKey[key] ?: continue
                val value = primitive(item.opt("value")) ?: continue
                if (valid(setting, value)) values[key] = value
            }
            if (values.isNotEmpty()) presets += Preset(label, bounded(p.optString("description"), MAX_TEXT), values)
        }
        return Manifest(layerName, parsed, presets)
    }

    private fun parseSettings(array: JSONArray?, layerName: String, out: MutableList<Setting>, depth: Int = 0) {
        if (array == null || out.size >= MAX_SETTINGS) return
        for (i in 0 until array.length()) {
            if (out.size >= MAX_SETTINGS) break
            val raw = array.optJSONObject(i) ?: continue
            val type = raw.optString("type").uppercase(Locale.ROOT)
            if (type == "GROUP") {
                if (depth < MAX_GROUP_DEPTH)
                    parseSettings(raw.optJSONArray("settings"), layerName, out, depth + 1)
                continue
            }
            if (type !in setOf("BOOL", "INT", "FLOAT", "ENUM")) continue
            val key = bounded(raw.optString("key"), 128)
            val label = bounded(raw.optString("label"), 96)
            val description = bounded(raw.optString("description"), MAX_TEXT)
            if (key.isEmpty() || label.isEmpty()) continue
            val env = bounded(raw.optString("env").ifEmpty { defaultEnv(layerName, key) }, 128)
            if (!env.matches(Regex("VK_[A-Z0-9_]{1,124}"))) continue
            val options = ArrayList<Option>()
            if (type == "ENUM") {
                val flags = raw.optJSONArray("flags") ?: continue
                for (j in 0 until minOf(flags.length(), MAX_OPTIONS)) {
                    val flag = flags.optJSONObject(j) ?: continue
                    val optionKey = bounded(flag.optString("key"), 128)
                    val optionLabel = bounded(flag.optString("label"), 96)
                    if (optionKey.isNotEmpty() && optionLabel.isNotEmpty()) {
                        options += Option(optionKey, optionLabel, bounded(flag.optString("description"), MAX_TEXT))
                    }
                }
                if (options.isEmpty() || options.map { it.key }.distinct().size != options.size) continue
            }
            val default = primitive(raw.opt("default")) ?: continue
            val rangeObj = raw.optJSONObject("range")
            val range = if (type == "INT" || type == "FLOAT") {
                val min = rangeObj?.let { numeric(it, "min", type) }
                val max = rangeObj?.let { numeric(it, "max", type) }
                if (rangeObj?.has("min") == true && min == null) continue
                if (rangeObj?.has("max") == true && max == null) continue
                if (min != null && max != null && max <= min) continue
                Range(min, max, rangeObj?.takeIf { it.has("precision") }?.optInt("precision")?.takeIf { it in 0..6 })
            } else null
            val setting = Setting(key, env, label, description, type, default, range, options,
                raw.optString("view", "STANDARD").uppercase(Locale.ROOT))
            if (valid(setting, default)) out += setting
        }
    }

    private fun defaultEnv(layerName: String, key: String): String {
        val owner = layerName.removePrefix("VK_LAYER_").uppercase(Locale.ROOT)
            .replace(Regex("[^A-Z0-9]+"), "_").trim('_')
        val suffix = key.uppercase(Locale.ROOT).replace(Regex("[^A-Z0-9]+"), "_").trim('_')
        return "VK_${owner}_$suffix"
    }

    private fun numeric(json: JSONObject, name: String, type: String): Double? {
        if (!json.has(name)) return null
        val n = json.opt(name) as? Number ?: return null
        val d = n.toDouble()
        if (!d.isFinite() || kotlin.math.abs(d) > 1_000_000_000.0) return null
        if (type == "INT" && d % 1.0 != 0.0) return null
        return d
    }

    private fun primitive(value: Any?): String? = when (value) {
        is String -> bounded(value, MAX_TEXT).takeIf { it.isNotEmpty() }
        is Boolean -> value.toString()
        is Number -> value.toString().takeIf { value.toDouble().isFinite() }
        else -> null
    }

    private fun bounded(value: String, max: Int): String = value.trim().take(max).filter { it >= ' ' && it != '\u007f' }

    fun valid(setting: Setting, value: String): Boolean = when (setting.type) {
        "BOOL" -> value == "true" || value == "false"
        "ENUM" -> setting.options.any { it.key == value }
        "INT" -> value.toLongOrNull()?.let { n ->
            val range = setting.range
            (range?.min == null || n.toDouble() >= range.min) && (range?.max == null || n.toDouble() <= range.max)
        } ?: false
        "FLOAT" -> value.toDoubleOrNull()?.let { n ->
            n.isFinite() && (setting.range?.min == null || n >= setting.range.min) &&
                (setting.range?.max == null || n <= setting.range.max)
        } ?: false
        else -> false
    }

    private fun prefPrefix(entry: HwGpu.Entry) = "$PREF_PREFIX${entry.library}."
    private fun prefKey(entry: HwGpu.Entry, setting: Setting) = prefPrefix(entry) + setting.key
    private fun preferences(ctx: Context) = ctx.getSharedPreferences("hyperwin", MODE_PRIVATE)

    fun values(ctx: Context, entry: HwGpu.Entry, manifest: Manifest): Map<String, String> {
        val prefs = preferences(ctx)
        val known = manifest.settings.associateBy { it.key }
        val prefix = prefPrefix(entry)
        val stale = prefs.all.keys.filter { it.startsWith(prefix) && it.removePrefix(prefix) !in known }
        if (stale.isNotEmpty()) prefs.edit().also { e -> stale.forEach(e::remove) }.apply()
        return manifest.settings.associate { setting ->
            val stored = runCatching { prefs.getString(prefKey(entry, setting), null) }.getOrNull()
            val value = stored?.takeIf { valid(setting, it) } ?: setting.defaultValue
            if (stored != null && !valid(setting, stored)) prefs.edit().remove(prefKey(entry, setting)).apply()
            setting.key to value
        }
    }

    /** Returns true only when an effective value changed. Defaults are represented by no saved key. */
    fun save(ctx: Context, entry: HwGpu.Entry, manifest: Manifest, values: Map<String, String>): Boolean {
        val old = values(ctx, entry, manifest)
        val edit = preferences(ctx).edit()
        for (setting in manifest.settings) {
            val value = values[setting.key]?.takeIf { valid(setting, it) } ?: setting.defaultValue
            if (value == setting.defaultValue) edit.remove(prefKey(entry, setting))
            else edit.putString(prefKey(entry, setting), value)
        }
        edit.apply()
        return manifest.settings.any { old[it.key] != (values[it.key]?.takeIf { value -> valid(it, value) } ?: it.defaultValue) }
    }

    fun environment(ctx: Context, entry: HwGpu.Entry): Map<String, String> {
        val manifest = manifest(ctx, entry) ?: return emptyMap()
        val values = values(ctx, entry, manifest)
        return manifest.settings.associate { it.env to values.getValue(it.key) }
    }

    fun numericStep(setting: Setting): Float {
        val range = setting.range ?: return 1f
        val min = range.min?.toFloat() ?: 0f
        val max = range.max?.toFloat() ?: min + 1f
        val span = max - min
        if (!span.isFinite() || span <= 0f) return 1f
        // A whole number moves one at a time, or in bigger whole steps when the range is wider than 1000.
        if (setting.type == "INT") return ceil(span / 1_000f).coerceAtLeast(1f)
        val increments = (span * 10.0.pow((range.precision ?: 2).coerceIn(0, 6))).toInt().coerceIn(1, 1000)
        return span / increments
    }

    /** Material Slider requires a finite, positive step that divides its float range exactly. */
    fun sliderStep(setting: Setting): Float? {
        val range = setting.range ?: return null
        val from = range.min?.toFloat() ?: return null
        val to = range.max?.toFloat() ?: return null
        if (!from.isFinite() || !to.isFinite() || to <= from) return null
        val step = numericStep(setting)
        if (!step.isFinite() || step <= 0f) return null
        val span = to - from
        val count = span / step
        if (!count.isFinite() || count < 1f || count != count.toInt().toFloat()) return null
        val effectiveTo = maxOf(to, from + step)
        val effectiveCount = (effectiveTo - from) / step
        if (!effectiveCount.isFinite() || effectiveCount != effectiveCount.toInt().toFloat()) return null
        return step
    }
}

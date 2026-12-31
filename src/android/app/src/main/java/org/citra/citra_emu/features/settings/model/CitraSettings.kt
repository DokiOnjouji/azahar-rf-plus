// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

package org.citra.citra_emu.features.settings.model

import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.features.input.Input
import org.citra.citra_emu.features.input.InputMappingManager

class CitraSettings {
    private val globalValues = HashMap<String, Any>()
    private val perAppOverrides = HashMap<String, Any>()

    private fun legacyLevel(map: Map<String, Any>): Int {
        val own = map[LEGACY_HD] as? Int ?: 0
        if (own in 1..6) return own
        val gp = map[LEGACY_GP_HD] as? Int ?: 0
        return if (gp in 1..6) gp else 0
    }

    private fun Map<String, Any>.hasLegacySampling() =
        LEGACY_SMART in this || legacyLevel(this) in 1..6

    internal fun hasLegacySampling() =
        (if (isPerApp()) perAppOverrides else globalValues).hasLegacySampling()

    private fun MutableMap<String, Any>.clearLegacySampling() {
        remove(LEGACY_SMART)
        remove(LEGACY_HD)
        remove(LEGACY_GP_HD)
    }

    private fun Map<String, Any>.rawSampling(): Int {
        val key = IntSetting.TEXTURE_SAMPLING.key
        (this[key] as? Int)?.let { return it }
        val global = globalValues[key] as? Int ?: IntSetting.TEXTURE_SAMPLING.defaultValue
        if (global == IntSetting.GP_ENHANCED) {
            return (this[IntSetting.GP_BASE_SAMPLING.key] as? Int)
                ?: (globalValues[IntSetting.GP_BASE_SAMPLING.key] as? Int) ?: 3
        }
        return global
    }

    // A filter-only game override can activate or suppress a legacy manual level.
    // Never persist that derived choice as a sampler override.
    private fun sampling(includeGame: Boolean, filter: Int): Int {
        val layer = if (includeGame && hasOverride(IntSetting.TEXTURE_SAMPLING)) {
            perAppOverrides
        } else globalValues
        val raw = layer.rawSampling()
        val manual = legacyLevel(layer) in 1..6 && filter == 0
        return if (raw != 1 && (layer[LEGACY_SMART] == true || manual)) {
            IntSetting.GP_ENHANCED
        } else raw
    }

    // The old HD level was independent of sampling. Only the global explicit GP
    // choice takes precedence over an otherwise unaccompanied positive level.
    private fun inheritsExplicitGp() =
        globalValues[IntSetting.TEXTURE_SAMPLING.key] == IntSetting.GP_ENHANCED &&
            IntSetting.TEXTURE_SAMPLING.key !in perAppOverrides &&
            IntSetting.TEXTURE_FILTER.key !in perAppOverrides &&
            LEGACY_SMART !in perAppOverrides &&
            legacyLevel(perAppOverrides) in 1..6

    // Never serialize inferred values when the user edits an unrelated setting.
    private fun Map<String, Any>.legacyValue(setting: AbstractSetting<*>): Int? {
        if (!hasLegacySampling() || setting !is IntSetting) return null
        if (this[LEGACY_SMART] == true) {
            if (setting != IntSetting.GP_BASE_SAMPLING) return null
            val sampler = rawSampling()
            return if (sampler == 1) null else if (sampler in 2..4) sampler else 3
        }
        val level = legacyLevel(this)
        if (level !in 1..6) return null
        return when (setting) {
            IntSetting.GP_BASE_SAMPLING -> rawSampling().let { if (it == 1) 3 else it }
            IntSetting.GP_FONT_MODE -> if (level < 3) 1 else 3
            IntSetting.GP_SPRITE_MODE -> when (level) {
                1, 2 -> 0
                3 -> 2
                4 -> 4
                else -> 1
            }
            IntSetting.GP_AI_MODE -> if (level >= 5) level - 3 else 0
            else -> null
        }
    }

    private fun MutableMap<String, Any>.replaceLegacySampling(value: Any?) {
        if (!hasLegacySampling()) return
        if (value == IntSetting.GP_ENHANCED) {
            // An explicit conversion to GP keeps the previously visible sub-options.
            for (setting in listOf(
                IntSetting.GP_BASE_SAMPLING,
                IntSetting.GP_FONT_MODE,
                IntSetting.GP_SPRITE_MODE,
                IntSetting.GP_AI_MODE
            )) {
                legacyValue(setting)?.let { putIfAbsent(setting.key, it) }
            }
        }
        clearLegacySampling()
    }

    var gameId: String? = null

    fun isPerApp(): Boolean = (gameId != null && gameId != "")

    /**
     * Returns the value of a setting. It prioritizes the override, then the global setting, the the default.
     */
    fun <T> get(setting: AbstractSetting<T>): T {
        if (setting == IntSetting.TEXTURE_SAMPLING) {
            @Suppress("UNCHECKED_CAST")
            return sampling(true, get(IntSetting.TEXTURE_FILTER)) as T
        }
        @Suppress("UNCHECKED_CAST")
        return (
            perAppOverrides[setting.key]
                ?: perAppOverrides.legacyValue(setting)
                ?: getGlobalOrDefault(setting)
            ) as T
    }

    /** Returns the global value, or the default value if it does not exist. */
    fun <T> getGlobalOrDefault(setting: AbstractSetting<T>): T {
        if (setting == IntSetting.TEXTURE_SAMPLING) {
            @Suppress("UNCHECKED_CAST")
            return sampling(false, getGlobalOrDefault(IntSetting.TEXTURE_FILTER)) as T
        }
        @Suppress("UNCHECKED_CAST")
        return (globalValues[setting.key] ?: globalValues.legacyValue(setting)
            ?: setting.defaultValue) as T
    }

    /** Returns the global value or null if the setting does not exist. */
    fun <T> getGlobalOrNull(setting: AbstractSetting<T>): T? {
        @Suppress("UNCHECKED_CAST")
        return (globalValues[setting.key]) as T?
    }

    fun <T> setGlobal(setting: AbstractSetting<T>, value: T?) {
        if (setting == IntSetting.TEXTURE_SAMPLING) globalValues.replaceLegacySampling(value)
        if (value == null) {
            globalValues.remove(setting.key)
        } else {
            globalValues[setting.key] = value as Any
        }
        if (this == activeSettings && !hasOverride(setting) && setting is InputMappingSetting) {
            InputMappingManager.rebind(setting, value as Input?)
        }
    }

    fun <T> setOverride(setting: AbstractSetting<T>, value: T?) {
        if (setting == IntSetting.TEXTURE_SAMPLING) perAppOverrides.replaceLegacySampling(value)
        if (value == null) {
            // interpret as clear
            perAppOverrides.remove(setting.key)
        } else {
            perAppOverrides[setting.key] = value as Any
        }
        if (this == activeSettings && setting is InputMappingSetting) {
            InputMappingManager.rebind(setting, value as Input?)
        }
    }

    /**
     * This updates a setting based on the Settings object scope. If the settings object is
     * applied to a specific game either because a game is running or using a per-game settings menu,
     * this will update the override for that game. Otherwise it will update the global value.
     *
     * This should be used by the Settings menus.
     */
    fun <T> setBySettingsContext(setting: AbstractSetting<T>, value: T) {
        if (isPerApp()) setOverride(setting, value) else setGlobal(setting, value)
    }

    /**
     * Updates an existing setting in place. If this setting is currently a per-game setting,
     * this changes the per-game value. If it is currently global, it will change the global value.
     *
     * This should be used by the Quick Menu, hotkeys, and other "instant" settings changes
     */
    fun <T> setByCurrentState(setting: AbstractSetting<T>, value: T) {
        if (hasOverride(setting)) setOverride(setting, value) else setGlobal(setting, value)
    }

    /**
     * Replace the global values in the current settings with those from the argument.
     * Do the same for per-app settings if they are the same gameID.
     */
    fun mergeSettings(other: CitraSettings) {
        // clear the globals, the incoming one should replace, including cleared values
        globalValues.clear()
        other.globalValues.forEach { (key, value) ->
            globalValues[key] = value
        }

        if (gameId == other.gameId) {
            perAppOverrides.clear()
            other.perAppOverrides.forEach { (key, value) ->
                perAppOverrides[key] = value
            }
        }

        if (this == activeSettings) {
            InputMappingManager.rebuild()
        }
    }

    fun <T> clearOverride(setting: AbstractSetting<T>) {
        if (setting == IntSetting.TEXTURE_SAMPLING) perAppOverrides.clearLegacySampling()
        perAppOverrides.remove(setting.key)
        if (this == activeSettings && setting is InputMappingSetting) {
            InputMappingManager.rebind(setting, get(setting) as Input?)
        }
    }

    fun <T> clearGlobal(setting: AbstractSetting<T>) {
        if (setting == IntSetting.TEXTURE_SAMPLING) globalValues.clearLegacySampling()
        globalValues.remove(setting.key)
        if (this == activeSettings && setting is InputMappingSetting) {
            InputMappingManager.rebind(setting, get(setting) as Input?)
        }
    }

    fun hasOverride(setting: AbstractSetting<*>): Boolean =
        perAppOverrides.containsKey(setting.key) ||
            (setting == IntSetting.TEXTURE_SAMPLING && perAppOverrides.hasLegacySampling() &&
                !inheritsExplicitGp())

    fun getAllOverrides(): Map<String, Any> = perAppOverrides.toMap()

    fun getAllGlobal(): Map<String, Any> = globalValues.toMap()

    fun clearAll() {
        globalValues.clear()
        perAppOverrides.clear()
        if (this == activeSettings) {
            InputMappingManager.clear()
        }
    }

    fun changeToGlobalContext() {
        gameId = null
        clearAllOverrides()
    }

    fun clearAllOverrides() {
        perAppOverrides.clear()
        if (this == activeSettings) {
            InputMappingManager.rebuild()
        }
    }

    companion object {
        internal const val LEGACY_SMART = "gp_smart_2d"
        internal const val LEGACY_HD = "ui_hd_level"
        internal const val LEGACY_GP_HD = "gp_ui_hd_level"
        const val SECTION_CORE = "Core"
        const val SECTION_SYSTEM = "System"
        const val SECTION_CAMERA = "Camera"
        const val SECTION_CONTROLS = "Controls"
        const val SECTION_RENDERER = "Renderer"
        const val SECTION_LAYOUT = "Layout"
        const val SECTION_UTILITY = "Utility"
        const val SECTION_NETWORK = "WebService"
        const val SECTION_AUDIO = "Audio"
        const val SECTION_DEBUG = "Debugging"
        const val SECTION_THEME = "Theme"
        const val SECTION_CUSTOM_LANDSCAPE = "Custom Landscape Layout"
        const val SECTION_CUSTOM_PORTRAIT = "Custom Portrait Layout"
        const val SECTION_PERFORMANCE_OVERLAY = "Performance Overlay"
        const val SECTION_STORAGE = "Storage"
        const val SECTION_MISC = "Miscellaneous"
        const val SECTION_MODS = "Mods"

        // TODO: Move these in with the other setting keys in GenerateSettingKeys.cmake
        const val PREF_FIRST_APP_LAUNCH = "FirstApplicationLaunch"
        const val PREF_MATERIAL_YOU = "MaterialYouTheme"
        const val PREF_THEME_MODE = "ThemeMode"
        const val PREF_BLACK_BACKGROUNDS = "BlackBackgrounds"
        const val PREF_SHOW_HOME_APPS = "ShowHomeApps"
        const val PREF_STATIC_THEME_COLOR = "StaticThemeColor"

        private val configFileSectionsMap: MutableMap<String, List<String>> = HashMap()

        /** The settings (global and per-game overrides) that are active right now.*/
        val activeSettings = CitraSettings()

        fun syncDefaultsToNative() {
            val allSettings: List<AbstractSetting<*>> by lazy {
                BooleanSetting.values().toList() +
                    IntSetting.values().toList() +
                    FloatSetting.values().toList() +
                    StringSetting.values().toList() +
                    IntListSetting.values().toList()
            }
            for (setting in allSettings) {
                NativeLibrary.addDefaultSetting(
                    setting.key,
                    setting.defaultValueToString()
                )
            }
            defaultsSynced = true
        }

        var defaultsSynced: Boolean = false
    }
}

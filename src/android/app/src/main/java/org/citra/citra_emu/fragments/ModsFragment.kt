// Copyright Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.fragments

import android.os.Bundle
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.updatePadding
import androidx.fragment.app.Fragment
import androidx.fragment.app.activityViewModels
import androidx.navigation.findNavController
import androidx.navigation.fragment.navArgs
import com.google.android.material.checkbox.MaterialCheckBox
import com.google.android.material.textview.MaterialTextView
import com.google.android.material.transition.MaterialSharedAxis
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.R
import org.citra.citra_emu.databinding.FragmentModsBinding
import org.citra.citra_emu.features.settings.model.BooleanSetting
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.StringSetting
import org.citra.citra_emu.features.settings.utils.SettingsFile
import org.citra.citra_emu.utils.BundledMods
import org.citra.citra_emu.viewmodel.HomeViewModel

/**
 * A game's mods: the app's built-in ones (BundledMods), one list, each mod ticked on or off. The
 * frame-rate mods exclude each other (a game has one frame rate); an add-on (the free camera) goes
 * with any of them. What is ticked is kept in the game's own settings, the mods' folders joined by
 * '+' ("fps60+freecam"), and put into the game when it next starts.
 */
class ModsFragment : Fragment() {
    private var _binding: FragmentModsBinding? = null
    private val binding get() = _binding!!

    private val homeViewModel: HomeViewModel by activityViewModels()
    private val args by navArgs<ModsFragmentArgs>()

    private val gameId get() = String.format("%016X", args.titleId)

    /** The game's built-in mods: frame-rate mods and add-ons (see BundledMods.Mod.addon) */
    private var mods: List<BundledMods.Mod> = emptyList()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        enterTransition = MaterialSharedAxis(MaterialSharedAxis.X, true)
        returnTransition = MaterialSharedAxis(MaterialSharedAxis.X, false)
        reenterTransition = MaterialSharedAxis(MaterialSharedAxis.X, false)
    }

    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup?,
        savedInstanceState: Bundle?
    ): View {
        _binding = FragmentModsBinding.inflate(inflater)
        return binding.root
    }

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        super.onViewCreated(view, savedInstanceState)
        homeViewModel.setNavigationVisibility(visible = false, animated = true)
        homeViewModel.setStatusBarShadeVisibility(visible = false)

        binding.toolbarMods.subtitle = args.gameTitle
        binding.toolbarMods.setNavigationOnClickListener {
            binding.root.findNavController().popBackStack()
        }

        mods = BundledMods.modsFor(requireContext(), args.titleId)
        if (mods.isEmpty()) {
            binding.groupMods.visibility = View.GONE
            binding.textNoMods.visibility = View.VISIBLE
        } else {
            showMods()
        }

        setInsets()
    }

    override fun onDestroyView() {
        super.onDestroyView()
        _binding = null
    }

    /** The frame-rate mod ("" for none) and the add-ons a setting's value names ("fps60+freecam") */
    private fun split(value: String): Pair<String, Set<String>> {
        val parts = value.split('+').filter { it.isNotEmpty() }
        val fps = parts.firstOrNull { part -> mods.any { it.id == part && !it.addon } } ?: ""
        val addons = parts.filter { part -> mods.any { it.id == part && it.addon } }.toSet()
        return fps to addons
    }

    /** The setting's value for a frame-rate mod and add-ons ("" for none) */
    private fun join(fps: String, addons: Set<String>): String =
        (listOf(fps).filter { it.isNotEmpty() } + addons.sorted()).joinToString("+")

    /** The list: the frame-rate mods, slowest first, then the add-ons */
    private fun showMods() {
        val settings = loadGameSettings()
        val (fps, addons) = split(settings.get(StringSetting.FPS_MOD))
        val wideOn = settings.get(BooleanSetting.WIDE_TOP_SCREEN)
        val does120 = BundledMods.screenDoes120Hz(requireActivity())
        val group = binding.groupMods
        group.removeAllViews()

        for (mod in mods.sortedBy { it.addon }) {
            val on = when {
                mod.wide -> wideOn
                mod.addon -> mod.id in addons
                else -> mod.id == fps
            }
            // What ticking or unticking it would choose
            val after = when {
                mod.wide && on -> join(fps, addons - mod.id)
                mod.wide -> join(fps, addons + mod.id)
                mod.addon && on -> join(fps, addons - mod.id)
                mod.addon -> join(fps, addons + mod.id)
                on -> join("", addons)
                else -> join(mod.id, addons)
            }
            val needs120 = mod.refresh > 1
            val possible = on || !needs120 || does120

            group.addView(
                MaterialCheckBox(requireContext()).apply {
                    text = mod.name
                    isChecked = on
                    isEnabled = possible
                    setOnCheckedChangeListener { _, checked ->
                        if (checked != on) {
                            save(after, if (mod.wide) checked else null)
                            binding.root.post { if (_binding != null) showMods() }
                        }
                    }
                }
            )

            val lines = mutableListOf<String>()
            if (mod.description.isNotEmpty()) {
                lines += mod.description
            }
            if (mod.version.isNotEmpty()) {
                lines += getString(R.string.mods_for_version, mod.version)
            }
            if (mod.credit.isNotEmpty()) {
                lines += getString(R.string.mods_credit, mod.credit)
            }
            if (needs120 && !does120) {
                lines += getString(R.string.mods_needs_120hz)
            }
            group.addView(
                MaterialTextView(requireContext()).apply {
                    text = lines.joinToString("\n")
                    setTextAppearance(
                        com.google.android.material.R.style.TextAppearance_Material3_BodySmall
                    )
                    isEnabled = possible
                    alpha = if (possible) 0.8f else 0.5f
                    val indent = (32 * resources.displayMetrics.density).toInt()
                    val gap = (8 * resources.displayMetrics.density).toInt()
                    updatePadding(left = indent, bottom = gap)
                }
            )
        }
    }

    /** Global settings with this game's own overrides layered on top */
    private fun loadGameSettings(): CitraSettings {
        val settings = CitraSettings()
        SettingsFile.loadGlobalSettings(settings)
        SettingsFile.loadCustomSettings(settings, gameId)
        return settings
    }

    private fun save(modId: String, wideToggle: Boolean? = null) {
        val settings = loadGameSettings()
        if (modId.isEmpty()) {
            settings.clearOverride(StringSetting.FPS_MOD)
        } else {
            settings.setOverride(StringSetting.FPS_MOD, modId)
        }
        if (wideToggle != null) {
            settings.setOverride(BooleanSetting.WIDE_TOP_SCREEN, wideToggle)
        }
        SettingsFile.saveCustomFile(settings)
        // (And the active settings, if they are this game's)
        if (CitraSettings.activeSettings.gameId == gameId) {
            if (modId.isEmpty()) {
                CitraSettings.activeSettings.clearOverride(StringSetting.FPS_MOD)
            } else {
                CitraSettings.activeSettings.setOverride(StringSetting.FPS_MOD, modId)
            }
            if (wideToggle != null) {
                CitraSettings.activeSettings.setOverride(BooleanSetting.WIDE_TOP_SCREEN, wideToggle)
                NativeLibrary.reloadSettings()
            }
        }
    }

    private fun setInsets() = ViewCompat.setOnApplyWindowInsetsListener(
        binding.root
    ) { _: View, windowInsets: WindowInsetsCompat ->
        val barInsets = windowInsets.getInsets(WindowInsetsCompat.Type.systemBars())
        val cutoutInsets = windowInsets.getInsets(WindowInsetsCompat.Type.displayCutout())
        val leftInsets = barInsets.left + cutoutInsets.left
        val rightInsets = barInsets.right + cutoutInsets.right

        val mlpAppBar = binding.toolbarMods.layoutParams as ViewGroup.MarginLayoutParams
        mlpAppBar.leftMargin = leftInsets
        mlpAppBar.rightMargin = rightInsets
        binding.toolbarMods.layoutParams = mlpAppBar

        val mlpList = binding.scrollMods.layoutParams as ViewGroup.MarginLayoutParams
        mlpList.leftMargin = leftInsets
        mlpList.rightMargin = rightInsets
        binding.scrollMods.layoutParams = mlpList

        binding.scrollMods.updatePadding(bottom = barInsets.bottom)
        windowInsets
    }
}

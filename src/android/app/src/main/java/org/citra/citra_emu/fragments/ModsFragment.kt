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
import com.google.android.material.radiobutton.MaterialRadioButton
import com.google.android.material.textview.MaterialTextView
import com.google.android.material.transition.MaterialSharedAxis
import org.citra.citra_emu.R
import org.citra.citra_emu.databinding.FragmentModsBinding
import org.citra.citra_emu.features.settings.model.CitraSettings
import org.citra.citra_emu.features.settings.model.StringSetting
import org.citra.citra_emu.features.settings.utils.SettingsFile
import org.citra.citra_emu.utils.BundledMods
import org.citra.citra_emu.viewmodel.HomeViewModel

/**
 * A game's mods: the app's built-in ones (BundledMods), chosen here. The frame rate is one choice
 * (off, or one of the game's frame-rate mods); it is kept in the game's own settings and put into
 * the game when it next starts.
 */
class ModsFragment : Fragment() {
    private var _binding: FragmentModsBinding? = null
    private val binding get() = _binding!!

    private val homeViewModel: HomeViewModel by activityViewModels()
    private val args by navArgs<ModsFragmentArgs>()

    private val gameId get() = String.format("%016X", args.titleId)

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

        val mods = BundledMods.modsFor(requireContext(), args.titleId)
        if (mods.isEmpty()) {
            binding.textFrameRate.visibility = View.GONE
            binding.groupFps.visibility = View.GONE
            binding.textNoMods.visibility = View.VISIBLE
        } else {
            showFrameRate(mods)
        }

        setInsets()
    }

    override fun onDestroyView() {
        super.onDestroyView()
        _binding = null
    }

    private fun showFrameRate(mods: List<BundledMods.Mod>) {
        val chosen = loadGameSettings().get(StringSetting.FPS_MOD)
        val does120 = BundledMods.screenDoes120Hz(requireActivity())
        val group = binding.groupFps
        group.removeAllViews()

        fun addOption(modId: String, title: String, description: String, enabled: Boolean) {
            val button = MaterialRadioButton(requireContext()).apply {
                id = View.generateViewId()
                text = title
                isEnabled = enabled
                isChecked = modId == chosen || (modId.isEmpty() && mods.none { it.id == chosen })
                setOnCheckedChangeListener { _, checked ->
                    if (checked) {
                        save(modId)
                    }
                }
            }
            group.addView(button)
            if (description.isNotEmpty()) {
                group.addView(
                    MaterialTextView(requireContext()).apply {
                        text = description
                        setTextAppearance(
                            com.google.android.material.R.style.TextAppearance_Material3_BodySmall
                        )
                        isEnabled = enabled
                        alpha = if (enabled) 0.8f else 0.5f
                        val indent = (32 * resources.displayMetrics.density).toInt()
                        val gap = (8 * resources.displayMetrics.density).toInt()
                        updatePadding(left = indent, bottom = gap)
                    }
                )
            }
        }

        addOption("", getString(R.string.mods_off), getString(R.string.mods_off_description), true)
        for (mod in mods) {
            val needs120 = mod.refresh > 1
            val lines = mutableListOf<String>()
            if (mod.description.isNotEmpty()) {
                lines += mod.description
            }
            if (mod.version.isNotEmpty()) {
                lines += getString(R.string.mods_for_version, mod.version)
            }
            if (needs120 && !does120) {
                lines += getString(R.string.mods_needs_120hz)
            }
            addOption(mod.id, mod.name, lines.joinToString("\n"), !needs120 || does120)
        }
    }

    /** The game's own settings (its overrides) */
    private fun loadGameSettings(): CitraSettings {
        val settings = CitraSettings()
        SettingsFile.loadCustomSettings(settings, gameId)
        return settings
    }

    private fun save(modId: String) {
        val settings = loadGameSettings()
        if (modId.isEmpty()) {
            settings.clearOverride(StringSetting.FPS_MOD)
        } else {
            settings.setOverride(StringSetting.FPS_MOD, modId)
        }
        SettingsFile.saveCustomFile(settings)
        // (And the active settings, if they are this game's)
        if (CitraSettings.activeSettings.gameId == gameId) {
            if (modId.isEmpty()) {
                CitraSettings.activeSettings.clearOverride(StringSetting.FPS_MOD)
            } else {
                CitraSettings.activeSettings.setOverride(StringSetting.FPS_MOD, modId)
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

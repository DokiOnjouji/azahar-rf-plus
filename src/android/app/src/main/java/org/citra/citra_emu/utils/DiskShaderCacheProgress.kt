// Copyright 2023-2026 Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the misc/licenses/gplv2.txt file included.

package org.citra.citra_emu.utils

import androidx.annotation.Keep
import androidx.lifecycle.ViewModelProvider
import org.citra.citra_emu.NativeLibrary
import org.citra.citra_emu.R
import org.citra.citra_emu.viewmodel.EmulationViewModel

@Keep
object DiskShaderCacheProgress {
    @JvmStatic
    fun loadProgress(stage: LoadCallbackStage, progress: Int, max: Int, obj: String) {
        val emulationActivity = NativeLibrary.sEmulationActivity.get()
        if (emulationActivity == null) {
            Log.error("[DiskShaderCacheProgress] EmulationActivity not present")
            return
        }

        emulationActivity.runOnUiThread {
            if (emulationActivity.isFinishing || emulationActivity.isDestroyed) {
                return@runOnUiThread
            }

            when (stage) {
                LoadCallbackStage.Prepare -> Unit

                LoadCallbackStage.Decompile -> {
                    val emulationViewModel =
                        ViewModelProvider(emulationActivity)[EmulationViewModel::class.java]
                    emulationViewModel.updateProgress(
                        emulationActivity.getString(R.string.preparing_shaders),
                        progress,
                        max
                    )
                }

                LoadCallbackStage.Build -> {
                    val emulationViewModel =
                        ViewModelProvider(emulationActivity)[EmulationViewModel::class.java]
                    emulationViewModel.updateProgress(
                        emulationActivity.getString(R.string.building_shaders, obj),
                        progress,
                        max
                    )
                }

                LoadCallbackStage.Complete -> emulationActivity.onEmulationStarted()
            }
        }
    }

    // Equivalent to VideoCore::LoadCallbackStage
    enum class LoadCallbackStage {
        Prepare,
        Decompile,
        Build,
        Complete
    }
}

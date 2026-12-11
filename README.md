# Azahar RF

**Azahar RF is an experimental fork of Azahar, the Nintendo 3DS emulator. It targets Adreno GPUs only.**

中文说明见 [README.zh-CN.md](README.zh-CN.md)。

- **Adreno only:** it is made for Android devices with a Qualcomm Adreno GPU. Other GPUs are neither supported nor tested.
- **Experimental:** expect bugs, and things that change from one build to the next.
- **Not an official Azahar release:** please don't report problems with it to the Azahar project.

Builds are on the [Releases](https://github.com/rfandango/azahar-rf/releases) page. They come with a Vulkan driver for Adreno GPUs, based on Mesa's Turnip, and install next to Azahar.

## Package names

Two variants are built from this tree, and they can be installed next to each other:

| Variant | Application id | App name |
| --- | --- | --- |
| `vanilla` | `io.github.rfandango.azahar` | Azahar RF |
| `rfplus` | `io.github.dokionjouji.azaharplus` | Azahar RF+ |

## Built-in Mods

Available per game from the **Mods** screen (long-press a game in the library).

| Game | Mods | Regions |
| --- | --- | --- |
| Dragon Quest VIII: Journey of the Cursed King | 60 FPS, 120 FPS | EUR, USA, JPN |
| Fire Emblem: Awakening | 60 FPS, 120 FPS, 16:9 | EUR, USA, JPN |
| Kid Icarus: Uprising | 60 FPS, 120 FPS | EUR, USA |
| Kirby: Planet Robobot | 120 FPS | EUR, USA, JPN, KOR |
| Mario Kart 7 | 120 FPS, 16:9 | EUR, USA, JPN, KOR, TWN |
| Metroid: Samus Returns | 60 FPS, 120 FPS | EUR, USA, JPN |
| New Super Mario Bros. 2 | 120 FPS | EUR, USA, JPN, KOR |
| Super Mario 3D Land | 60 FPS, 120 FPS, 16:9 | EUR, USA, JPN, KOR, TWN |
| The Legend of Zelda: A Link Between Worlds | 120 FPS | EUR, USA |
| The Legend of Zelda: Majora's Mask 3D | 60 FPS, 120 FPS | EUR, USA, KOR |
| The Legend of Zelda: Ocarina of Time 3D | 60 FPS, 120 FPS, Free camera | EUR, USA, KOR |
| Xenoblade Chronicles 3D | High detail models | EUR, JPN |

*Azahar RF is not affiliated with or endorsed by Nintendo or the Azahar project.*

## Encrypted games

Games that are still encrypted can be played directly, without being decrypted beforehand:

- Encrypted NCCH based images (`.cxi`, `.cci`/`.3ds`, `.zcci`, or an NCCH inside a bundle) are
  decrypted while they are read: the extended header, ExeFS and RomFS are decrypted on the fly.
- Seed crypto titles work as well, the seeds are built into the emulator, so no `seeddb.bin`
  dumped from a real 3DS is needed.
- Encrypted CIA files can be installed with **File -> Install CIA...** as long as their ticket
  contains the title key of the contents.
- Images whose extended header keeps the "code is compressed" bit while the code is already
  decompressed (tools that decrypt or trim a game do not always clear it) are loaded as they are
  instead of being rejected; images with normal LZSS compressed code are decompressed as usual.

The AES keys and the title seeds are the ones Azahar already ships with (they are embedded in the
binary, see `ENABLE_BUILTIN_KEYBLOB`), so no `aes_keys.txt` is required either. If a title cannot
be decrypted, the emulator logs which key or seed is missing.

## Custom fonts

The 3DS system font can be replaced without touching the files the emulator keeps for itself. A font
profile is a folder with 3DS shared font data, kept in the `fonts` folder of the user folder, which
the emulator creates the first time it starts (it also puts a `README.txt` in there):

```
<user folder>/fonts/MyFont/sysdata/shared_font.bin   header + CFNT/CFNU, as dumped from a console
<user folder>/fonts/MyFont/shared_font.bin           the same, without the sysdata level
<user folder>/fonts/MyFont/font.bin                  a bare BCFNT, or LZ11 compressed BCFNT
<user folder>/fonts/MyFont/*.bcfnt                   a bare BCFNT
<user folder>/fonts/MyFont/*.bcfnt.lz                an LZ11 compressed BCFNT
```

Any number of profiles can be added, and a new folder shows up in the list without rebuilding the
app. The global default is picked in **Settings -> General -> Font profile** (remembered in
`<user folder>/fonts/current.txt`); a single game can override it from the sheet that a long press on
the game opens, which writes `[Core] font_profile` into that game's own ini
(`config/custom/<title id>.ini`) and also offers "use the global setting" and "use the system font".
Restart the game for a change to take effect. The selected profile is loaded instead of the system
font; if it cannot be read, the emulator falls back to the system font and logs why.

Font packs that were already put directly in the user folder are still found, so the packs that were
set up that way do not have to be moved.

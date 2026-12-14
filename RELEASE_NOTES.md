# Azahar RF+ v0.02 — 加密镜像支持与自定义字库

基于 [rfandango/azahar-rf](https://github.com/rfandango/azahar-rf) 的 `experimental` 分支
`32ffb276`（2026-12-10），在其之上加入加密镜像支持、自定义字库与 `rfplus` 变体。

| | 版本 |
| --- | --- |
| 本 fork | **v0.02**（沿用上游不带 rc 的版本号习惯） |
| 上一版 | `v0.01-rc4`（最后一个带 rc 的测试版） |
| 对应 RF 上游 | **`32ffb276`**（RF `experimental`，2026-12-10） |
| 上一次整合包基于 | `9399f2793`（RF `9399f2793`） |

## 相比 v0.01-rc4 的改动

- **同步 RF `32ffb276`**（"Bundled mods: match decompressed .code hash across dump formats"）：
  内置 Mod 原先按 exheader 的 SHA-256 匹配游戏版本，不同 dump 格式（压缩/解压、不同打包工具）
  即使内容一致也匹配不上；现在额外支持按**解压后 `.code` 的 SHA-256** 匹配（`mod.ini` 新增
  `code_hash` 键，`BundledMods::Begin()` 多了一个 `code` 参数），所以 60/120 FPS 等 Mod 能跨
  dump 格式生效。
- 版本号改为 **v0.02**（与上游发布风格一致，不再带 `-rc`）。

## 相比 v0.01-rc3 的改动

- **修复闪退**：选择用户文件夹后立刻崩溃。原因是新增的 `font_profile` 设置键没有在
  `default_ini.h` 里声明，而 `Config::Reload()` 有一条断言要求每个键都必须声明，于是
  `createConfigFile()` 阶段直接 abort（日志：`Assertion Failed: Missing declaration for key
  'font_profile'`）。已在 `[Core]` 段补上 `font_profile =` 声明。
- **移除无意义的加固**：回退了上一版为排查该闪退而加的「按需创建 fonts 目录」改动——那是基于
  错误判断写的代码，闪退与它无关。
- **构建加速**：只构建 arm64-v8a（原先 arm64 + x86_64）、CI 只出 `rfplus` 一个 flavor（原先两个）、
  不再打 AAB、CI 关闭 R8 压缩、原生编译启用 ccache/Gradle 缓存。构建时间约 50 → 20 分钟，
  APK 52.7 → 39.9 MB。需要 `vanilla`（RF 同包名）时可用 `CI_BUILD_VANILLA=1` 再出。
- **Release 工作流**：允许只发布 `rfplus` 一个 flavor（缺少 vanilla 不再报错）。

## 相比 v0.01-rc2 的改动

- **删除 `.code`「压缩标志容错」代码**：这个兜底的前提是错的。实测 MH4U 的 `.code` 是标准 LZSS
  压缩（解压后约 16 MB），MH4G 解密版的 LZSS 尾部信息全为 0（标准流程等于原样拷贝），两者在
  未修改的代码路径下都能正常加载。保留一个基于错误判断的分支只会误导后续开发，因此移除，
  相关文档与回归测试同步修正。
- Linux CI 全绿：113/113 测试通过（含加密 NCCH 端到端回归测试）。

## 相比 v0.01-rc 的改动

- 字库改为**按游戏生效**：长按游戏弹出的面板里的「字体/字库」写入该游戏自己的配置
  （`config/custom/<游戏ID>.ini` 的 `[Core] font_profile`），只在这个游戏启动时覆盖，
  其他游戏仍用全局设置或系统字库；设置里的 General → Font profile 仍是**全局默认**。
- 新增两项选择：「使用全局设置」（删除本游戏的覆盖）、「使用系统字体」（`@system`，
  优先级高于全局字库）。
- 日志新增 `The title asked for the shared system font`，用来判断某个游戏是否真的用系统字库
  （自带字体的游戏不会出现这一行，换字库也不会有变化）。
- 构建侧：Gradle 堆内存 1.5 GB → 6 GB，两个 flavor 分开构建（修 R8 内存溢出）。

## 本 fork 新增

### 加密游戏直接运行

- 加密的 NCCH 系镜像（`.cxi` / `.cci` / `.3ds` / `.zcci` / 容器里的 NCCH）**无需事先解密**：
  exheader、ExeFS、RomFS 在读取时按 AES-CTR 逐节解密（KeyY 取自 NCCH 签名区，normal key 由
  KeyX + KeyY 推导；`secondary_key_slot` 0/1/10/11 全部支持，CTR 版本 0/1/2 均已实现）。
- **seed crypto** 标题可用，种子内置（1861 条），不需要 dump `seeddb.bin`。
- **加密 CIA** 可用 `File → Install CIA...` 安装（ticket 带 title key 即可），内容在安装时用
  AES-CBC 解密并缓存到 `dec/`；压缩 CIA 走 z3ds 路径。

- 密钥使用内置 keyblob（`ENABLE_BUILTIN_KEYBLOB`），不需要 `aes_keys.txt`。

### 自定义字库（Font profile）

- 字库包放在用户目录的 `fonts/` 下（启动时自动创建该目录并写入 `README.txt` 说明布局），支持：

  ```
  <包名>/sysdata/shared_font.bin   0x80 头 + CFNT/CFNU（3DS dump 的原始格式）
  <包名>/shared_font.bin           同上，少一层 sysdata
  <包名>/font.bin                  裸 BCFNT，或 LZ11 压缩数据
  <包名>/*.bcfnt                   裸 BCFNT
  <包名>/*.bcfnt.lz                LZ11 压缩的 BCFNT
  ```

- `CFNT` / `CFNU` 两种魔数都识别，LZ11 会自动解压并补出 APT 需要的头。
- 字库包数量不限，**新增文件夹不需要重新编译**，打开列表时会重新扫描。
- 入口：
  - **设置 → General → Font profile**：**全局默认**字体（记在 `fonts/current.txt`）
  - **长按游戏弹出的面板 →「字体/字库」**：**只对这一个游戏生效**的覆盖设置，写入该游戏的
    `config/custom/<TID>.ini` 的 `[Core] font_profile`，并额外提供「使用全局设置」和「使用系统字体」两项
- 选择记忆在 `fonts/current.txt`，重启游戏生效；加载失败会自动回退到系统字体并在日志里说明原因。
- 直接放在用户目录根部的旧字库包仍然能被找到（为了兼容整合包那种布局）。

### 其他

- 新增 `rfplus` 变体：包名 `io.github.dokionjouji.azaharplus`（显示名 **Azahar RF+**），可与
  `Azahar RF`、官方 Azahar 同时安装。
- CI 使用固定密钥签名，之后版本可**覆盖安装**（不用卸载）。
- 新增加密 NCCH 的端到端回归测试：构造一个合成加密镜像（version 2、Secure2），
  验证 exheader / ExeFS / `.code` / RomFS 都能正确解出，CI 每次都会跑。

## 原 RF 的更新（RF `9399f2793` → RF `b36570a5a` / `b36570a5a-rc`，37 个提交）

| 类别 | 内容 |
| --- | --- |
| 内置 Mods | （RF `b36570a5a`）新增/扩充：DQ8（EUR/USA/JPN 60/120）、Metroid: Samus Returns、Kirby: Planet Robobot KOR、A Link Between Worlds EUR、NSMB2（JP/US/KR 120）、Mario Kart 7 多区、Super Mario 3D Land 多区、Fire Emblem: Awakening（USA/JPN 60/120/16:9）、Kid Icarus: Uprising（USA Rev 1）、Xenoblade JPN 高精度模型、Majora's Mask 多区、Ocarina of Time USA/KOR、16:9 设置与内置 mod 同步 |
| Mod 系统 | （RF `b36570a5a`）外部 mod 管理器 + 冲突检测 + Majora's Mask PR 支持；游戏卡片显示 60/120 FPS 徽章；统一内置 mod 描述 |
| 修复 | （RF `b36570a5a`）NSMB2 120fps 天空/相机闪烁、Kirby 120fps 地形/相机闪烁、ARM64 PICA shader JIT 的 CALL/RET/END 栈处理、per-screen scale 显示传输按目标范围匹配、savestate `build_version` 写入 |
| 稳定性 | （RF `b36570a5a`）save/load 错误检查 + ZSTD 校验 + 原子存档；AM `DeleteContents` / `IsDataTitleInUse`；异常时停止 CPU；Vulkan 快速全 TEV stand-in、direct SPIR-V VS/GS emitter；存档加载加速；加固（checked build、策略隔离） |

## 安装

| 文件 | 应用 | 包名 |
| --- | --- | --- |
| `azahar-rf-rfplus-*.apk` | **Azahar RF+**（推荐） | `io.github.dokionjouji.azaharplus` |
| `azahar-rf-vanilla-*.apk` | **Azahar RF** | `io.github.rfandango.azahar` |

两者都是正式签名，可以直接覆盖安装旧版本（同包名）。`rfplus` 与 `vanilla` 包名不同，可同时安装。

## 校验

每个 APK 的 sha256 见附件 `SHA256SUMS`，也记录在 `apk-android` 分支各 flavor 的 `info.txt` 里。

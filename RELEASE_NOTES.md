# Azahar RF+ v0.01-rc — 加密镜像支持与自定义字库

基于 [rfandango/azahar-rf](https://github.com/rfandango/azahar-rf) 的 `experimental` 分支
`b36570a5a`（对应 RF 发布标签 **`b36570a5a-rc`**，2026-12-09），在其之上加入加密镜像支持、
自定义字库与 `rfplus` 变体。

| | 版本 |
| --- | --- |
| 本 fork | **v0.01-rc**（首个测试版） |
| 对应 RF 上游 | **`b36570a5a`**（RF `b36570a5a-rc`） |
| 上一次整合包基于 | `9399f2793`（RF `9399f2793`） |

## 本 fork 新增

### 加密游戏直接运行

- 加密的 NCCH 系镜像（`.cxi` / `.cci` / `.3ds` / `.zcci` / 容器里的 NCCH）**无需事先解密**：
  exheader、ExeFS、RomFS 在读取时按 AES-CTR 逐节解密（KeyY 取自 NCCH 签名区，normal key 由
  KeyX + KeyY 推导；`secondary_key_slot` 0/1/10/11 全部支持，CTR 版本 0/1/2 均已实现）。
- **seed crypto** 标题可用，种子内置（1861 条），不需要 dump `seeddb.bin`。
- **加密 CIA** 可用 `File → Install CIA...` 安装（ticket 带 title key 即可），内容在安装时用
  AES-CBC 解密并缓存到 `dec/`；压缩 CIA 走 z3ds 路径。
- **`.code`「谎报压缩」兜底**：不少重新打包的镜像 exheader 声称 `.code` 是 LZSS 压缩，实际存的是
  未压缩的裸 ARM 代码（例如 MH4G / MH4U 这类镜像：exheader 说 13.4 MB，实际只有 9 MB 数据）。
  这类镜像以前直接报 `Invalid application format`，现在会识别出无效的 LZSS 头并直接使用原始数据。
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
- 新增加密 NCCH 的端到端回归测试：构造一个合成加密镜像（version 2、Secure2、exheader 谎报压缩），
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

# Azahar RF+ 中文说明

[Azahar RF](https://github.com/rfandango/azahar-rf) 的个人衍生版（fork）。RF 本身是
[Azahar](https://github.com/azahar-emu/azahar)（Nintendo 3DS 模拟器）的实验性分支，只针对
**高通 Adreno GPU 的 Android 设备**做了优化。

本 fork 在 RF 的基础上增加了：

- **直接运行加密游戏**（`.cxi` / `.cci` / `.3ds` / `.zcci` / 容器内的 NCCH），不需要先解密
- **自定义字库（Font profile）**，可按游戏单独指定
- **`rfplus` 变体**：独立的包名，可与 Azahar RF、官方 Azahar 同时安装

> 英文说明见 [README.md](README.md)。

## 版本对照

| | 版本 |
| --- | --- |
| 本 fork | **v0.01-rc2**（第二个测试版） |
| 对应 RF 上游 | **`b36570a5a`**（RF `b36570a5a-rc`，2026-12-09） |
| RF 上一版（部分整合包基于） | `9399f2793` |
| 当前内置 Mods | 沿用 RF `b36570a5a` 的列表，见 [README.md](README.md#built-in-mods) |

## 一、加密游戏直接运行

加密的 NCCH 系镜像**无需事先解密**，读取时按 AES-CTR 逐节解密：

- **解密范围**：extended header（exheader）、ExeFS 头与各节、RomFS（含 0x1000 字节 IVFC 头之后的加密区）
- **密钥推导**：KeyY 取 NCCH 签名区前 16 字节，normal key = `ROL87(((KeyX ROL2) XOR KeyY) + generatorConstant)`
- **secondary key slot**：0 / 1 / 10 / 11 全支持（对应 Secure1 / Secure2 / Secure3 / Secure4）
- **CTR 版本**：0/2（`reverse(partition_id)` + tag 字节 8）与 1（偏移写在 12..15 字节）都实现
- **seed crypto**：内置 1861 条种子，不需要 `seeddb.bin`
- **加密 CIA**：`File → Install CIA...`，ticket 里带 title key 即可安装；内容用 AES-CBC 解密并缓存到
  `dec/`，压缩的 CIA 走 z3ds 路径
- **密钥来源**：内置 keyblob（`ENABLE_BUILTIN_KEYBLOB`），不需要 `aes_keys.txt`

### `.code` 压缩标志的容错处理

零售镜像的 `.code` 通常是 LZSS 压缩的，`exheader` 的 `codeset_info.flags.flag` bit0 置位表示
“压缩”。有些工具处理过的镜像（解密、重打包、裁剪）会把压缩标志保留下来，但数据其实已经是
未压缩的代码，或者 LZSS 尾部信息被清零。

加载器在这里做了一个容错：读取 `.code` 后先按 LZSS 的尾部信息推算解压后大小，如果这个值
**不合理**（小于等于节大小，或大于 512 MB）就认为不是有效的 LZSS 流，直接把这一节当作代码使用，
而不是报 `Invalid application format`；只有数值合理时才真正去解压。

正常镜像不受影响（仍走标准 LZSS 解压），这个容错只在标志与数据不一致的镜像上起作用。

> 说明：早期版本的说明里曾把 MH4G / MH4U 的镜像当成“压缩标志与数据不一致”的例子，那是错误的
> ——MH4U 的 `.code` 确实是标准 LZSS 压缩（解压后约 16 MB），MH4G 解密版的尾部信息全为 0，
> 标准流程对它是空操作，同样能正常加载。

## 二、自定义字库（Font profile）

3DS 的**系统共享字体**可以被替换。字库包放在用户目录的 `fonts/` 下（首次启动会自动创建该目录，
并写入一份 `README.txt` 说明规则）：

```
<用户目录>/fonts/我的字库/sysdata/shared_font.bin   0x80 头 + CFNT/CFNU（3DS dump 的原始格式）
<用户目录>/fonts/我的字库/shared_font.bin           同上，少一层 sysdata
<用户目录>/fonts/我的字库/font.bin                  裸 BCFNT，或 LZ11 压缩数据
<用户目录>/fonts/我的字库/*.bcfnt                   裸 BCFNT
<用户目录>/fonts/我的字库/*.bcfnt.lz                LZ11 压缩的 BCFNT
```

- 支持 `CFNT` / `CFNU` 两种魔数（内存 dump 出来的是 `CFNU`），LZ11 会自动解压
- 文件名含 `font`、或后缀是 `.bcfnt` / `.bcfnt.lz` / `.cfnt` / `.lz` 且大于 16 KB 也会被识别
- 字库数量不限，**新加文件夹不需要重新编译**，打开列表时会重新扫描
- 直接放在用户目录根部的旧字库包仍然能被找到（兼容既有整合包的布局）

### 两个入口，作用范围不同

| 入口 | 作用范围 | 存储位置 |
| --- | --- | --- |
| **设置 → General → Font profile** | **全局默认** | `fonts/current.txt` |
| **长按游戏 →「字体/字库」** | **只对该游戏生效**（覆盖全局） | `config/custom/<游戏ID>.ini` 的 `[Core] font_profile` |

长按菜单里的三项：

- `Use the global setting (当前全局字库)` —— 删除该游戏的覆盖，跟随全局
- `Use the system font` —— 写入 `font_profile=@system`，**优先级高于全局字库**
- 具体字库名 —— 这个游戏使用指定字库

生效顺序：`游戏自己的配置` → `全局设置` → `系统内置字体`。改动后**重启游戏**生效。

### 哪些游戏会受影响

只有**使用系统共享字体**的标题才会变化：汉化/中文补丁游戏（很多汉化补丁会调用系统字库）、
系统界面/小程序、少数依赖系统字库的游戏。**大多数 retail 游戏自带 BCFNT 字体，换字库不会有变化。**

判断方法：进游戏后看日志 `citra-emu/log/azahar_log.txt`，出现

```
The title asked for the shared system font
```

说明这个游戏确实用了系统字库；没有这行就说明它自带字体。

### 字库格式提醒

字库文件必须是 **3DS 的 BCFNT 共享字体**（`shared_font.bin` / `.bcfnt`），**不是** Windows 的
`.ttf/.otf`。想用 PC 字体需要先转换成 BCFNT。

## 三、安装与升级

| 文件 | 应用名 | 包名 |
| --- | --- | --- |
| `azahar-rf-rfplus-*.apk` | **Azahar RF+**（推荐） | `io.github.dokionjouji.azaharplus` |
| `azahar-rf-vanilla-*.apk` | **Azahar RF** | `io.github.rfandango.azahar` |

- 两者都是**正式签名**，同一包名的新版本可以**直接覆盖安装**（存档、设置不会丢）
- `rfplus` 与 `vanilla` 包名不同，可以同时安装；`vanilla` 与 RF 原版同包名，会互相覆盖
- 从其他作者/整合包的 APK 切换到本 fork 的 `vanilla` 时，签名不同需要先卸载

### 游戏文件放哪

- 用 `adb push`、MTP 或系统文件管理器复制到 `/sdcard/` 下任意目录，再在模拟器里添加该目录即可
- ⚠️ **不要用 QQ 直接传到 `/sdcard/roms/` 之类的位置**：QQ 写出的文件属主是 QQ 自己（uid 不同）、
  权限 `0600`，模拟器读不到，表现就是弹出 `Invalid application format`（这个弹窗同时表示
  “加载器拿不到文件”和“格式不对”）
- 如果已经这样传过，用 MTP / `adb push` 重新复制一份覆盖即可

## 四、构建

本仓库用 GitHub Actions 构建，不使用 marketplace action，只需要仓库自身的 `GITHUB_TOKEN`：

| 工作流 | 作用 |
| --- | --- |
| `android-apk` | 用 NDK + Gradle 构建 `vanilla`、`rfplus` 两个 flavor，APK 分片发布到 `apk-android` 分支 |
| `ci-build-logs` | Linux 上编译 + 跑单元测试，日志发布到 `ci-logs` 分支 |
| `release` | 推送 `v*` 标签时，把该提交的 APK + `SHA256SUMS` + 发布说明发成 Release |

正式签名需要三个仓库 Secret：

```
ANDROID_KEYSTORE_B64    keystore 的 base64（JKS 或 PKCS#12 均可）
ANDROID_KEY_ALIAS       keystore 里的别名
ANDROID_KEYSTORE_PASS   keystore 密码（store 与 key 共用）
```

没有这些 Secret 时构建会退回 debug 签名（每个 APK 签名都不同，无法覆盖升级）。

## 五、常见问题

| 现象 | 原因 / 处理 |
| --- | --- |
| 弹 `Invalid application format` | 多数情况是**文件读不到**（权限/属主），其次是镜像本身格式问题；先确认文件能用文件管理器复制出正常副本 |
| 换了字库字体没变化 | 该游戏自带字体。看日志有没有 `The title asked for the shared system font` |
| 字库列表是空的 | 检查字库是否放在 `fonts/<名字>/` 下、文件是否在 `sysdata/` 里、文件名/后缀是否符合上面的规则；日志里会有 `Font profile '...'` 与 `Found N font profile(s)` |
| 部分字显示方块 | 字库缺字（字形覆盖不全），换一个字库包；字号异常属于字库包本身的问题 |
| 改了字库要重启游戏 | 字体在启动时加载一次，运行中改不生效 |

## 来源与致谢

- [Azahar](https://github.com/azahar-emu/azahar) / [AzaharPlus](https://github.com/AzaharPlus/AzaharPlus)：模拟器本体
- [rfandango/azahar-rf](https://github.com/rfandango/azahar-rf)：本 fork 的上游（Adreno 优化、内置 Mods、Turnip 驱动）
- 字库包作者与汉化组；自定义字库可参考 [rcyggdra/Shared-Font](https://github.com/rcyggdra/Shared-Font)

本 fork 遵循上游的 GPL 授权（核心 GPLv2 或更新版本，Android 前端 GPLv3 或更新版本）。
与 Nintendo、Azahar 项目、RF 作者均无隶属关系。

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
| 本 fork | **v0.07-rc1** |
| 对应 RF 上游 | **`097eb754f`**（RF `experimental`，2026-12-23） |
| RF 上一版（部分整合包基于） | `9399f2793` |
| 当前内置 Mods | 沿用 RF `097eb754f` 的列表，见 [README.md](README.md#built-in-mods) |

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

## 三、绘制兼容（移植自 [Azahar-RF-GP](https://github.com/BaruaBee/Azahar-RF-GP)）

RF 为了性能会跳过一些重复绘制，个别游戏依赖这些绘制：角色会闪烁/拖影，模型或贴图会短暂消失。
**设置 → 图形 → 渲染器** 里有两个开关（默认关闭，**重启游戏生效**，也可以长按游戏单独设置）：

| 选项 | 作用 | 适用情况 | 代价 |
| --- | --- | --- | --- |
| **保留双遍绘制** | 不跳过「双遍相似绘制」的合并优化 | 人物闪烁、动作后残影（如《大逆转裁判》） | 绘制量增加，帧率可能下降 |
| **关闭绘制跳过优化** | 关闭全部重复绘制跳过优化（含上一项） | 模型或贴图仍会短暂消失 | 可能明显降低性能 |

画面正常时保持默认（都不开）。日志里会打印 `[RF-Draw] title=... keep_twin=... keep_all=...`。

## 四、HD 字体增强（移植自 [Azahar-RF-GP](https://github.com/BaruaBee/Azahar-RF-GP)）

放大分辨率后文字边缘发糊时，可用它重建字形边缘。

**设置 → 图形 → 渲染器 → HD 字体增强**（默认关闭，**重启游戏生效**，可长按游戏单独设置）：

| 档位 | 作用 |
| --- | --- |
| 关闭（默认） | 不启用 |
| 锐化增强 | 1.5 倍起增强文字和部分图标（Beta 5 采样） |
| 笔画重建 | 1.5 倍起重建 50% 覆盖轮廓（contour） |
| 智慧重绘（推荐） | 2 倍及以上用系统字体重绘已识别字库中的汉字、假名、字母数字和常用标点；拉丁字母与数字用随包的 Noto Sans Medium（OFL 许可）；仅部分游戏支持 |

建议关闭纹理滤镜、采样选游戏控制或线性；可能增加内存和 GPU 占用。日志里会打印 `[UIHD] First matching texture ...`。此档位现在也并入「纹理采样 → GP 智能增强」的「文字增强」（旧 `ui_hd_level` 会自动迁移）。

## 五、混合倍率与纹理采样 / GP 智能增强（移植自 [Azahar-RF-GP](https://github.com/BaruaBee/Azahar-RF-GP) 1.1.2 / 1.1.3）

- **混合倍率显示修复**：上下屏倍率不同时，下屏闪黑和菜单背景短暂消失的问题已修复（如《真女神转生 IV》上屏 5 倍、下屏 4 倍）；仍有异常可先让下屏跟随上屏
- **纹理采样**（设置 → 图形 → 渲染器）可选：由游戏控制 / 最近邻 / 线性 / 智能采样 / 锐利线性 / **GP 智能增强**
  - **智能采样**：Vulkan 下硬件着色器开启时出现二维图块接缝可试
  - **锐利线性**：想让 2D 图像边缘更清楚可试
  - **GP 智能增强**（1.1.3，仅 Vulkan，重启生效）：可分别调整基础采样、文字增强（关闭/边缘锐化/智能重绘）、二维画面重建（关闭/自动/边缘重建/Scale2x/RAVU）、AI 超分辨率（关闭/自动/ACNet F8B4/CuNNy NVL）和图集边界隔离。会占用额外 CPU/显存，支持范围因游戏与字库而异；启用时纹理放大滤镜暂停生效
  - 不确定时保持「由游戏控制」

## 六、内置 Mod 与汉化版

内置 Mod（60/120 FPS 等）默认只在与它制作版本一致的游戏中生效；汉化版修改了游戏代码，启动时会被判定为另一个版本而不启用（日志 `Built-in mod ... left out: made for another version ...`）。

长按游戏 → 游戏设置 → **Mods** 页面最下方可打开 **「使用为其他版本制作的内置 Mod」**（每游戏，默认关闭，重启游戏生效）：

- 打开后，勾选的内置 Mod 按它声明的主补丁生效（`exheader` / `code_hash` 优先，否则第一个 `variant`），日志记录 `Built-in mod ... used ... although this is another version`
- 内置的 60/120 FPS 刷新率一并生效
- 补丁未必适配被修改过的代码：如果汉化移动了代码，可能异常或无法启动

## 七、安装与升级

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

## 八、构建

本仓库用 GitHub Actions 构建，不使用 marketplace action，只需要仓库自身的 `GITHUB_TOKEN`：

| 工作流 | 作用 |
| --- | --- |
| `android-apk` | 用 NDK + Gradle 构建 `vanilla`、`rfplus` 两个 flavor，APK 分片发布到 `apk-android` 分支 |
| `ci-build-logs` | Linux 上编译 + 跑单元测试，日志发布到 `ci-logs` 分支 |
| `release` | 推送 `v*` 标签时，把该提交的 APK + `SHA256SUMS` + 发布说明发成 Release |

上游 RF 的更新由维护者手动合并（`git fetch origin && git merge origin/experimental`）；仓库没有定时合并工作流（fork 仓库的 schedule 默认不生效）。

正式签名需要三个仓库 Secret：

```
ANDROID_KEYSTORE_B64    keystore 的 base64（JKS 或 PKCS#12 均可）
ANDROID_KEY_ALIAS       keystore 里的别名
ANDROID_KEYSTORE_PASS   keystore 密码（store 与 key 共用）
```

没有这些 Secret 时构建会退回 debug 签名（每个 APK 签名都不同，无法覆盖升级）。

## 九、常见问题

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

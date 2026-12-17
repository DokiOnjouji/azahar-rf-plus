# Azahar RF+ v0.05-rc1

## 上游更新（RF `b4888ba34`，2026-12-17）

- **video_core: separate Depth/Stencil liveness, track depth columns, and allow Depth/D24S8 late readbacks**
  分离 Depth 与 Stencil 的 liveness、跟踪 depth 列，允许 Depth / D24S8 延迟回读
- **video_core/pica: gate WideScreenPolicy overlay depth-write check on depth_test_enable**
  WideScreenPolicy 的 overlay 深度写入检查只在 depth_test 开启时生效
- **video_core: GPU-accelerate split tiled TextureCopy and fix FrameLiveness mip-size / RepeatedEyeRule coordination**
  GPU 加速分裂 tiled 纹理拷贝；修复 FrameLiveness mip 尺寸与 RepeatedEyeRule 的配合
- **android: use direct raw FS for settings, mods, and drivers on vanilla builds**
  vanilla 构建的设置、Mod、驱动改用直接 raw 文件系统
- **Majora's Mask 3D: gate AudioOcarina_Update to logic frames in 60/120 FPS mods**
  假面 3D 的 60/120 FPS Mod 里 AudioOcarina_Update 改按逻辑帧触发（修 Mod 下音频问题）
- **android: harden SAF settings/driver lookups and deduplicate multi-folder ROMs by title ID**
  加固 SAF 设置/驱动查找；多文件夹 ROM 按 Title ID 去重
- **video_core/vulkan: skip redundant MSAA resolves and drop resolve-target tile loads**
  跳过冗余的 MSAA resolve，不再加载 resolve 目标的图块
- **core/file_sys: make RomFS LRU cache thread-safe and offload cold <=8 KiB misses async**
  RomFS LRU 缓存线程安全；≤8 KiB 的冷读异步处理
- **video_core/vulkan: add GPU reinterpreters for RG8->D16, RGBA8->D24S8, and RGBA4->RGB5A1**
  新增 RG8→D16、RGBA8→D24S8、RGBA4→RGB5A1 的 GPU 重解释路径
- **core: run busy cores before idle cores and cut per-round RunLoop overhead**
  繁忙核心先于空闲核心运行，降低每轮 RunLoop 开销
- 以及 16:9 与假面 3D 的几处小修复（`d2f473f4e`、`1d769dad8`、`b9df37977`）和 `c3f4f51c1` 的 Zstd 边界写入加固

## 移植 Azahar-RF-GP 1.1.2（`cdd58459a`）

- **混合倍率显示修复**：上下屏倍率不同时，下屏闪黑、菜单背景短暂消失的问题（《真女神转生 IV》上屏 5 倍、下屏 4 倍可复测；仍有异常可先让下屏跟随上屏）
- **新增纹理采样模式**（设置 → 图形 → 渲染器 → 纹理采样）：
  - **智能采样**：Vulkan 下硬件着色器开启时出现二维图块接缝可试
  - **锐利线性**：想让 2D 图像边缘更清楚可试
  - 不确定时保持「由游戏控制」
- **HD 字体增强**文案与档位更新为：关闭（默认）/ **锐化增强** / **笔画重建** / **智慧重绘（推荐）**
  - **智慧重绘**：2 倍及以上分辨率时用系统字体重绘已识别字库中的汉字、日文假名、英文字母、数字和常用标点（拉丁字母与数字用随包的 Noto Sans Medium，OFL 许可）；未识别时保留原字形、符合条件时使用笔画增强；**目前仅支持部分游戏**
  - 仅 Vulkan；建议关闭纹理滤镜、采样选「由游戏控制」或「线性」；重启游戏生效

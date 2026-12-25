# Azahar RF+ v0.06-rc1

本版同步了上游 [rfandango/azahar-rf](https://github.com/rfandango/azahar-rf) 的更新。

## 上游更新（RF `097eb754f`，2026-12-23）

### Run-Ahead（1–2 帧）

- 实现 1–2 帧 Run-Ahead：delta RAM 回滚 + 延迟快捷设置（`591c55ea2` 等）
- 扁平 Run-Ahead 序列化，移除 Boost checkpoint 分支（`8fc35b082`）
- 回滚 RAM delta 热集拷贝优化、回滚 GPU WaitIdle 重叠（`718f64c32`）
- 连续 2f 爆发时延迟 Slot-1 中间 checkpoint（`d736a201a`）
- 抑制帧命令列表轻量交接（`fc899920a`）
- `RunAheadGpuSkipPolicy`：被抑制的重放帧跳过仅显示的 GPU 工作（`2aff99c17`）
- 回滚 IO、GPU checkpoint 重叠与音频稳定性优化（`c6b930643`）；修复回滚崩溃、卡死和句柄/VMA 泄漏（`596e3257f`）
- 音频与呈现/VBlank 时基 1:1 锁定（`bc1193d1b`），修复回滚及实时切换时的音频失真（`b465a4534`）
- 2f 降级防抖动 + ADPF 工作下限（`60a78d7ca`）；Run-Ahead 关闭时零影响的加固（`accf7b73b`）
- 解除 Run-Ahead 的节奏漂移修复、推测期间同步小 FS 读取（`359e5f0cf`）
- 抽出 RunAheadController / RunAheadCheckpointContext（`2a10216fc`）

### 低延迟与直出

- Direct Front-Buffer Scanout + CRTC 节奏，双屏直出扫描（`1cc36114b`、`cab01043c`）
- Low-Latency Pacing 与 Auto Frame Delay（`0707c5def`），统一 Latency Mode 设置

### 渲染精度与修复

- 修复对照 N3DS golden 验证的 PICA200 硬件精度问题（`a825e1d0c`）
- 匹配 PICA200 主色、雾与 11-bit 定点光照精度（`d7335bdb9`）；光照 LUT 小数增量量化到 4 bit（`eed32f8c2`）
- ETC1 mod-32 精确回退、DisplayTransfer 抗锯齿截断（`908ac5b6d`）
- 非索引 DrawArrays 按属性字节步长进行流式处理（`b3056394c`）
- 修复 ListRepeat 目标切换与 DrawSite light zero-mask（`7eab8eb99`）
- 过滤未被引用的 PICA 纹理单元、检测大网格 viewport 覆盖（`1fcb439ca`）
- 16:9：PQ2 模糊对齐、FEA bloom 过滤、挤压 16:9 flat-2D 顶点对齐主机像素边界（`cb1d27025`、`f1dd159fc`）

### 内存、存档与稳定性

- Vulkan 显存按 RAM 分级（`VulkanMemoryBudgetPolicy`），防止 4–6GB 设备启动 OOM（`77d07827e`）
- save-state 兼容性加固并整合 PR #37 & #38（`097eb754f`）
- Z3DS 压缩在 SubIOFile 的存档加载中重算（`6fd1b3eb8`）；着色器缓存进度 NPE 与错误后重排断言修复（`6b7eca57c`）
- Core AM：加密 CIA 报 ErrorEncrypted、跳过缺失 DLC 内容（`8a3f76dc4`）

### 内置 Mod 与其他

- 修复 FEA 60/120fps 场景 UAF 崩溃（`a6465e479`）
- 修复 DQ8 60/120 FPS 过场屏幕交叉淡化软锁（`e7a300607`）
- Ocarina of Time 3D 60/120 FPS 下 Ocarina 时序修复（`9fa3232b1`）
- Super Mario 3D Land：存档加载后跨 FPS Mod 开关对齐 VBlank 间隔（`79b7c74ee`）
- 新内置 Mod：Theatrhythm Final Fantasy: Curtain Call「High detail models (nolod)」（`f1086acaf`）
- Android：自定义 GPU 驱动选择/删除的 file:// URI 修复（`c6b535df8`）；ROM 元数据二进制缓存与库扫描增量更新（`3e45900be`）
- externals/dynarmic 更新（修复带检查的索引访问回绕，`8f01fd486`）

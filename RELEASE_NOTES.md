# Azahar RF+ v0.03-rc2

本版同步了上游 [rfandango/azahar-rf](https://github.com/rfandango/azahar-rf) 的更新。

## 上游更新（RF `333d9c782`，2026-12-10）

- **Keep multi-draw blur targets at native 1x with averaged input sampling**
  多帧模糊的目标保持原生 1x 分辨率，输入用平均采样（放大分辨率下模糊效果更稳定）。
- **Cull flat 2D sub-pixel triangles missing 1x pixel centers when upscaled**
  放大时剔除缺少 1x 像素中心的平面 2D 亚像素三角形（避免放大后的噪点/亮点）。
- **Use positional pread in Z3DSReadIOFile and fstat in read-only GetSize**
  Z3DS 分块读取改用定位 `pread`，只读的 `GetSize` 改用 `fstat`（多线程读取时更稳）。
- **16:9: leave full-screen perspective overlays unsqueezed**
  16:9 模式下，全屏透视叠加层不再被拉伸。

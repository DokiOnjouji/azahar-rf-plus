# Azahar RF+ v0.04-rc2

## 内置 Mod：可按游戏忽略版本校验（用于汉化版等）

内置 Mod（60/120 FPS 等）默认只在与它制作版本完全一致的游戏中生效。汉化版修改了游戏代码，
启动时会被判定为「另一个版本」而不启用（日志 `Built-in mod ... left out: made for another
version ...`）。

现在可以在该游戏的 **Mods** 页面（长按游戏 → 游戏设置 → Mods）最下方，打开
**「使用为其他版本制作的内置 Mod」**（每个游戏单独设置，默认关闭，重启游戏生效）：

- 打开后，勾选的内置 Mod 会按它声明的主补丁生效（`exheader` / `code_hash` 优先，否则取第一个
  `variant`），并在日志中记录 `Built-in mod ... used ... although this is another version`
- 内置的 60/120 FPS 刷新率也会一并生效
- 补丁未必适配被修改过的代码：如果汉化移动了代码，可能异常或无法启动

## 整理：HD 字体增强按仓库的启发式策略标准

`ui_hd` 的判定逻辑移到 `src/video_core/heuristics/ui_hd_policy.h`（纯 C++、带 `Thresholds`
与来源注释、无 Vulkan 依赖），并补了 Catch2 单元测试（`UiHdPolicy` 档位解析、资格判定、
变体选择）；行为与 v0.04-rc1 相同。

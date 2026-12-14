# Azahar RF+ v0.02

本版同步了上游 [rfandango/azahar-rf](https://github.com/rfandango/azahar-rf) 的更新。

## 上游更新（RF `32ffb276`，2026-12-10）

- **Bundled mods: match decompressed .code hash across dump formats**
  内置 Mod 的匹配方式改进：除了按 exheader 的 SHA-256 匹配，现在还可以按**解压后 `.code` 的
  SHA-256** 匹配（`mod.ini` 新增 `code_hash` 键，`BundledMods::Begin()` 多了一个 `code`
  参数）。这样即使是不同方式 dump 或重新打包的同款游戏（压缩/解压、不同打包工具），也能正确
  套用 60/120 FPS 等内置 Mod。

---

本 fork 自己的功能（加密镜像直接运行、按游戏的自定义字库、`rfplus` 包名等）见
[README.zh-CN.md](README.zh-CN.md)。

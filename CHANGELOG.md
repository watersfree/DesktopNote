# Changelog

## 2.0.1

- 修复 Windows 11（含 26H2）中文输入法（zh-CN）环境下启动约 1 秒后闪退的问题：
  - 移除 Win32 Windowless RichEdit 不应启用的 UWP 专用 `TXTBIT_ADVANCEDINPUT` 属性位，避免 `Msftedit.dll` 误入不兼容输入路径。
  - 将 `ITextHost` / `ITextHost2` 回调中的同步 `SendMessageW(WM_PAINT)` 改为异步合并渲染，并增加渲染重入保护，消除 `TxDrawD2D` / Direct2D 嵌套重入崩溃。
  - 将默认字符格式升级为 `CHARFORMAT2W` 并按 `cbSize` 安全拷贝，修复中文 LCID 更新时的越界读取风险。
  - 修复 `WM_IME_*`、`WM_INPUTLANGCHANGE` 等消息在 `Msftedit` 返回 `S_FALSE` 时未回退 `DefWindowProcW` 的问题，并按定时器 ID 精确分发 `TxSetTimer` 定时器。
  - 新增 `SetUnhandledExceptionFilter` 崩溃兜底日志，将未捕获异常码与模块偏移写入 `%APPDATA%\DesktopNote\debug.log`。
- 修复拖动便签时的明显延迟与脱移感：引入 VSync 帧节拍拖动与轻量仅移动更新，避免拖动期间高频重建工具栏布局及同步重绘。
- 改进 Windows 11 24H2+ 桌面嵌入（`ProgmanDirect` 策略）与桌面模式防最小化/防隐藏稳定性。
- 强化自动保存与多级备份恢复链路（`.bak` -> `.bak2` -> `backups/` 历史备份），并新增系统休眠/关机前落盘与最长 5 秒强制刷盘。
- 新增基于 Clang + LLD 的单文件本地构建预设 `clang-release`，并补充 IME、定时器与窗口拖动对齐回归测试。

## 2.0.0

- 使用 C++20、原生 Win32、Direct2D 和 Windowless RichEdit 完整重写。
- 发布改为单个静态 CRT `DesktopNote.exe`，不再需要 .NET 8 Runtime。
- 引入统一 `ApplicationController`，消除多窗口分别保存导致的覆盖风险。
- 新增 schema v2 数据格式、v1 `data.dat` 自动迁移、原子保存和备份恢复。
- 支持 Per-Monitor V2 DPI、Explorer 重启恢复、单实例和桌面嵌入失败回退。
- 工具栏改为紧凑半透明双行布局，背景、字色和边框均可从色板直接选择。
- CI 增加状态与 Windowless RichEdit/Direct2D 原生测试、单 EXE 包装、5 MiB 体积门槛和 `v2.*` Release 发布。

## 1.x

历史版本基于 WPF/.NET 8；旧 GitHub Release 资产保留供回退使用。

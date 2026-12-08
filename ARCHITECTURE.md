# DesktopNote 架构规范 (v2.1 演进版)

DesktopNote 是面向 Windows 10/11 的单进程、单实例原生 Win32 应用。界面渲染、桌面层级合成、交互路由与持久化均在本地由系统底层 API 高效完成；运行时仅依赖 Windows 原生系统组件（User32、GDI、Direct2D、DirectWrite、Windowless RichEdit 与 Shell）。

> 💡 **可视交互架构图**：本项目提供了基于出版级设计系统构建的独立可视化架构图文件，可直接在浏览器中打开：[docs/architecture-diagram.html](docs/architecture-diagram.html)。

---

## 1. 核心分层架构全景图

```mermaid
flowchart TB
    subgraph OS_Layer["Windows 操作系统与 Explorer 宿主"]
        OS_Events["系统广播与消息循环<br/>(TaskbarCreated / WM_DISPLAYCHANGE / WM_SETTINGCHANGE / WM_QUERYENDSESSION)"]
        Shell_Host["Explorer Progman / WorkerW<br/>(壁纸层与图标层 SHELLDLL_DefView)"]
        Tray_System["Windows 任务栏通知区<br/>(Shell_NotifyIconW)"]
    end

    subgraph Entry_Layer["启动守护与单实例隔离"]
        WinMain["wWinMain<br/>(Per-Monitor V2 DPI / COM STA / InitCommonControlsEx)"]
        Mutex_Guard["单实例命名互斥体<br/>(Local\\DesktopNote-* 会话隔离 + AllowSetForegroundWindow)"]
    end

    subgraph App_Core["应用中央控制器 (Application)"]
        Controller_Wnd["隐藏控制消息窗口<br/>(DesktopNote.Controller.v2)"]
        Tray_Manager["系统托盘管理与右键菜单<br/>(显示/隐藏/模式切换)"]
        Save_Scheduler["防抖合并保存调度器<br/>(500 ms 尾沿防抖 + 5 s 最长必落盘上限)"]
        Rescue_Matrix["应急救援矩阵<br/>(找回所有便签 / 解除全部穿透 / 解除全部锁定)"]
        Window_Manager["NoteWindow 集合容器<br/>(std::vector&lt;unique_ptr&lt;NoteWindow&gt;&gt;)"]
    end

    subgraph Note_Window["便签窗口控制器 (NoteWindow)"]
        Window_Host["顶层无父级 WS_POPUP 窗口<br/>(非侵入式挂载 / 获焦不改 Z 序)"]
        Hit_Tester["精准命中与穿透路由<br/>(穿透态 WS_EX_TRANSPARENT / 正常态 WM_NCHITTEST 边框缩放)"]
        Focus_Gate["焦点门锁与光标守护<br/>(未激活 IDC_ARROW 无光标 / 激活 IDC_IBEAM 闪烁 Caret)"]
        Edge_Dock["贴边自动收缩展开控制器<br/>(150 ms 边缘吸附防抖定时器)"]
    end

    subgraph Subsystems["专用子系统与硬件加速渲染"]
        Desktop_Embed["DesktopEmbedder<br/>多策略探测: 双 WorkerW / Win11 24H2 Progman 策略"]
        Toolbar_Host["NoteToolbar<br/>固定态绝对最高优先级 / 浮动态 250 ms 防抖隐藏"]
        RichEdit_Host["RichEditHost (ITextHost2)<br/>Windowless 宿主 / RTF 编解码 / 9101 Caret 定时器"]
        Renderer_Core["NoteRenderer (Direct2D / DWrite)<br/>TxDrawD2D 硬件光栅化 / 32bpp 预乘 Alpha / 纯矢量徽标"]
    end

    subgraph Persistence_Core["数据存储与防御式容灾 (DataStore)"]
        State_Model["AppState / Note (带 schema_version 模式版本)"]
        Atomic_Writer["原子持久化管道<br/>(写入临时文件 ➔ FlushFileBuffers ➔ ReplaceFileW)"]
        Backup_Rotator["双重轮转与备份链<br/>(.bak ➔ .bak2 ➔ 历史版本 backups/)"]
        Disk_Target["%APPDATA%\\DesktopNote\\data.json"]
    end

    %% 连接调用关系
    OS_Events --> WinMain
    WinMain --> Mutex_Guard
    Mutex_Guard -->|第一实例| Controller_Wnd
    Mutex_Guard -.->|第二实例: 唤醒并防重入写| Controller_Wnd

    OS_Events --> Controller_Wnd
    Tray_System <--> Tray_Manager
    Controller_Wnd --> Window_Manager
    Window_Manager --> Window_Host

    Controller_Wnd <-->|500ms/5s 聚合落盘 / 状态加载| Persistence_Core
    Window_Host -->|修改触发 dirty| Controller_Wnd

    Window_Host --> Hit_Tester
    Window_Host --> Focus_Gate
    Window_Host --> Edge_Dock

    Window_Host --> Desktop_Embed
    Window_Host --> Toolbar_Host
    Window_Host --> RichEdit_Host
    Window_Host --> Renderer_Core

    Desktop_Embed -->|Z-Order 夹心插入| Shell_Host
    RichEdit_Host -->|ITextServices2::TxDrawD2D| Renderer_Core

    State_Model --> Atomic_Writer
    Atomic_Writer --> Backup_Rotator
    Backup_Rotator --> Disk_Target
```

---

## 2. 核心架构不变量与关键技术机制

### 2.1 桌面嵌入多策略探测、Z 序不弹跳与 Win+D 拦截

“桌面嵌入”坚决**不将便签窗口设为 `WorkerW` 的子窗口**，而是维持无 owner 的顶层 `WS_POPUP` 窗口。

#### 2.1.1 多策略桌面宿主探测算法 (Multi-Strategy Desktop Host Probe)
由于 Windows 11 24H2（构建 26100+）调整了 Explorer 内部窗口树，向 `Progman` 发送 `0x052C` 可能不再分离出独立的壁纸 `WorkerW`，而是将 `SHELLDLL_DefView` 直接驻留在 `Progman` 之内。因此 `DesktopEmbedder` 实现多策略动态探测：

```cpp
// DesktopEmbedder 多策略宿主探测伪代码
struct DesktopHostTargets {
    enum class Strategy { ClassicDualWorkerW, Win11ProgmanDirect, FallbackBottom };
    Strategy strategy;
    HWND icons_window;    // 图标宿主窗口 (需在其之下)
    HWND wallpaper_host;  // 壁纸宿主窗口 (需在其之上，可为空)
};

DesktopHostTargets ProbeDesktopHosts() {
    HWND progman = FindWindowW(L"Progman", L"Program Manager");
    if (!progman) progman = FindWindowW(L"Progman", nullptr);
    if (!progman) return { DesktopHostTargets::Strategy::FallbackBottom, nullptr, nullptr };

    // 触发 Explorer 生成 WorkerW 壁纸分层 (适用于 Win10 / Win11 23H2 之前)
    DWORD_PTR ignored = 0;
    SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, &ignored);

    // 策略 A: 遍历顶层 WorkerW，寻找包含 SHELLDLL_DefView 的图标层以及紧邻的壁纸层
    HWND icons_worker = nullptr;
    HWND wallpaper_worker = nullptr;
    EnumWindows([](HWND top, LPARAM lp) -> BOOL {
        HWND icon_view = FindWindowExW(top, nullptr, L"SHELLDLL_DefView", nullptr);
        if (icon_view && IsWindowVisible(icon_view)) {
            *reinterpret_cast<HWND*>(lp) = top;
            return FALSE;
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&icons_worker));

    if (icons_worker) {
        wallpaper_worker = FindWindowExW(nullptr, icons_worker, L"WorkerW", nullptr);
        if (wallpaper_worker && IsWindowVisible(wallpaper_worker)) {
            return { DesktopHostTargets::Strategy::ClassicDualWorkerW, icons_worker, wallpaper_worker };
        }
    }

    // 策略 B: Windows 11 24H2+ 探测。SHELLDLL_DefView 留在 Progman 内部
    HWND def_view_in_progman = FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (def_view_in_progman && IsWindowVisible(def_view_in_progman)) {
        return { DesktopHostTargets::Strategy::Win11ProgmanDirect, progman, nullptr };
    }

    // 策略 C: 兜底策略，插入到 HWND_BOTTOM
    return { DesktopHostTargets::Strategy::FallbackBottom, nullptr, nullptr };
}
```

```text
【层级拓扑关系】
┌────────────────────────────────────────────────────────────┐
│ 前景活动窗口 (Active Applications: Browser, IDE, Office)   │
├────────────────────────────────────────────────────────────┤
│ 置顶便签窗口 (DesktopNote: TopMost Mode, HWND_TOPMOST)     │
├────────────────────────────────────────────────────────────┤
│ 普通便签窗口 (DesktopNote: Normal Mode, HWND_NOTOPMOST)    │
├────────────────────────────────────────────────────────────┤
│ Explorer 桌面图标层 (SHELLDLL_DefView)                     │
├────────────────────────────────────────────────────────────┤
│ ★ 嵌入式桌面便签 (DesktopNote: Desktop Mode, WS_POPUP)    │ ◄── 插入层（三明治夹层）
├────────────────────────────────────────────────────────────┤
│ Explorer 壁纸层 (WorkerW Wallpaper 或 Progman 底部)        │
└────────────────────────────────────────────────────────────┘
```

#### 2.1.2 关键交互不变量：获焦不改变 Z 序 (Focus Without Z-Order Bounce)
当便签处于桌面嵌入模式时，用户左键点击正文激活打字，Windows 默认机制会试图将该顶层窗口提到同级 Z-Order 顶端，从而**盖住桌面图标**。
为此设立强约束：
- 桌面模式窗口样式包含 `WS_EX_NOACTIVATE`；
- 拦截 `WM_MOUSEACTIVATE` 返回 `MA_NOACTIVATE`（避免系统自动把便签提升为 Foreground）；
- 通过内部 `SetFocus(hwnd)` 显式将键盘焦点定向给 RichEdit，在 `WM_WINDOWPOSCHANGING` 拦截并强制加上 `SWP_NOZORDER`，确保便签无论如何获焦打字，永远严格位于桌面图标之下。

#### 2.1.3 Win+D 拦截与实测兼容矩阵
当用户按下 `Win + D`（显示桌面）时，系统向顶层窗口发送最小化指令：
1. **`WM_SYSCOMMAND` 拦截**：在桌面嵌入模式下，若 `(wParam & 0xFFF0) == SC_MINIMIZE`，直接返回 0，吞掉系统最小化调用；
2. **`WM_WINDOWPOSCHANGING` 拦截**：清除 `WINDOWPOS::flags` 中的 `SWP_HIDEWINDOW`，强制添加 `SWP_SHOWWINDOW` 与 `SWP_NOZORDER`；
3. **系统兼容矩阵**：
   - **Windows 10 (21H2 / 22H2)**：策略 A（经典双 WorkerW），完美驻留，抵御 Win+D；
   - **Windows 11 (22H2 / 23H2)**：策略 A（经典双 WorkerW），支持多显示器跨屏移动；
   - **Windows 11 (24H2 Build 26100+)**：策略 B（Progman 容器拓扑），采用 `HWND_BOTTOM` 与 Z 序锁维持在图标之下。

---

### 2.2 Win32 跨进程穿透机制与状态还原架构

#### 2.2.1 Win32 消息路由事实与 `WS_EX_TRANSPARENT`
在 Windows User32 规范中，**`WM_NCHITTEST` 返回 `HTTRANSPARENT` 仅在同一线程所属的重叠窗口间传递鼠标命中**。
若下方为 Explorer 进程的 `SHELLDLL_DefView` 或其他第三方应用，单凭 `HTTRANSPARENT` 无法实现真正的跨进程穿透，系统会将该点击当做命中便签自身处理（导致光标停滞、点击被吞）。

**真正的系统级跨进程穿透实现**：
- 在 `NoteWindow::SetClickThrough(true)` 时，必须为顶层窗口赋予扩展样式：
  `WS_EX_TRANSPARENT | WS_EX_LAYERED | WS_EX_NOACTIVATE`；
- 赋予 `WS_EX_TRANSPARENT` 后，Windows 底层合成器会将所有鼠标事件（Down/Up/Move/Wheel）无条件穿透并命中下方的真实进程窗口。

#### 2.2.2 穿透下的“一键解除”与防死锁设计
由于赋予整窗 `WS_EX_TRANSPARENT` 后，当前窗口自身将完全失去感知鼠标移入的能力：
1. **当前基线保障（托盘救援）**：
   系统托盘内置全局救援通道：`🖱️ 解除全部鼠标穿透` 与便签右键菜单，确保任何情况下均有 100% 可达的解锁路径；
2. **未来架构规划（独立徽标宿主）**：
   若需支持“在穿透状态下点击右上角徽标一键退出”，最佳解耦方案为：徽标群采用一个微型非透明无边框 `WS_POPUP` 工具窗口（将便签设为其 Owner 以保持相同 Z-Order），该徽标窗口不带 `WS_EX_TRANSPARENT`，响应点击并调用主窗口的 `SetClickThrough(false)`。

---

### 2.3 Direct2D 原生管线与 Windowless RichEdit 桥接

为规避 GDI 文字输出在 32bpp 预乘 Alpha 内存 DIB 上因“Alpha 通道置 0”而造成的**文字发黑或被镂空**（Punched-Out）现象，系统完全摒弃传统 GDI `TxDraw`：

```text
┌──────────────────────────────────────────────────────────┐
│ NoteWindow::Render                                       │
│  ├─ 32bpp DIB Section (Memory DC)                        │
│  ├─ Direct2D DC Render Target (B8G8R8A8 Premultiplied)   │
│  │   ├─ Render Background & Rim Highlight                │
│  │   ├─ Render Vector Badge Icons (Lock/Pin/Desktop/etc) │
│  │   └─ ITextServices2::TxDrawD2D (msftedit.dll) ────────┼──► Direct2D 原生文字渲染
│  │       (TXTBIT_D2DDWRITE | TXTBIT_D2DPIXELSNAPPED)    │    (无锯齿、正确 Alpha 融合)
│  └─ UpdateLayeredWindow (ULW_ALPHA) ─────────────────────┼──► 提交桌面窗口管理器 (DWM)
└──────────────────────────────────────────────────────────┘
```

1. **`ITextServices2::TxDrawD2D` 原生光栅化**：
   初始化时传递 `TXTBIT_D2DDWRITE | TXTBIT_D2DPIXELSNAPPED`，直接将 Direct2D `ID2D1RenderTarget` 注入富文本服务，所有文字排版与 ClearType 渲染由 DirectWrite 原生硬件加速完成；
2. **Alpha 通道完整性**：
   `TxDrawD2D` 保留正确的预乘 Alpha（Premultiplied Alpha），配合 `UpdateLayeredWindow` 提交，彻底杜绝半透明背景下的文字边缘发黑与显示异常。

---

## 3. 数据流、双限防抖与会话保护

```mermaid
sequenceDiagram
    autonumber
    participant User as 用户键入
    participant Note as NoteWindow
    participant RichEdit as RichEditHost
    participant App as Application 控制器
    participant Store as DataStore 引擎
    participant Disk as 磁盘文件 (%APPDATA%)

    Note->>RichEdit: 高频键入文本 / 格式改变
    RichEdit-->>Note: OnTxPropertyChange
    Note->>Note: MarkDirty()
    Note->>App: dirty 回调
    App->>App: 启动 500 ms 尾沿定时器，记录 first_dirty_tick

    alt 连续高速打字 (首次修改超过 5 秒)
        App->>Store: 触发领先沿强制落盘 (Max Latency Deadline = 5s)
    else 输入暂停 500 ms 尾沿触发
        App->>Store: SaveNow()
    else 接收到系统关机/注销 (WM_QUERYENDSESSION / WM_ENDSESSION)
        App->>Store: 立即同步阻塞落盘 SaveNow()
    end

    critical 原子落盘与备份保护
        Store->>Store: 序列化 AppState 为 JSON (记录 schema_version)
        Store->>Disk: 写入临时文件 data.json.tmp
        Store->>Disk: FlushFileBuffers (强制硬件刷盘)
        Store->>Disk: 轮转生成 data.json.bak 与 .bak2
        Store->>Disk: ReplaceFileW 原子替换 data.json
    end
    Store-->>App: 落盘完成
```

### 3.1 双限聚合防抖机制 (Debounce with Max Latency Cap)
- **500 ms 尾沿防抖**：键盘键入间歇自动触发保存，防止无意义的高频 I/O；
- **5 s 领先沿落盘上限**：当用户进行长段连续打字时，防抖定时器会被持续延后。为防止遭遇突发断电丢失大量内容，系统检测若距初次 dirty 已超过 5 秒，强制执行一次同步保存。

### 3.2 操作系统级会话终结防护
中央控制窗口捕获系统关机、注销及休眠广播：
- `WM_QUERYENDSESSION` / `WM_ENDSESSION`：无论是否有未完成的 500ms 定时器，立刻阻塞执行 `SaveNow()`；
- `WM_POWERBROADCAST (PBT_APMSUSPEND)`：系统即将进入低功耗睡眠时，强制刷新脏数据至磁盘。

---

## 4. 防御式容灾与降级恢复链

### 4.1 会话隔离的命名互斥体
互斥体采用会话局部命名空间：`Local\DesktopNote-{UserHash}`，防止 Windows 快速用户切换或多用户 RDP 远程桌面会话互相锁死。第二实例启动时通过 `AllowSetForegroundWindow` 唤醒既有实例并传递激活消息，杜绝多进程并发写冲突。

### 4.2 数据完整性与降级恢复链
`AppState` 写入模式版本号 `schema_version`。若读取主数据文件发生 JSON 损坏或反序列化失败，按严谨的三重备份链路执行降级救援：

```
data.json (损坏) ──► 自动尝试 data.json.bak
                       └──► 若损坏，尝试 data.json.bak2
                              └──► 若均不可用，扫描 backups/ 最新有效时间戳副本
```

---

## 5. 构建体系与自动化测试边界

- **`desktopnote_core`**：核心模型、JSON 序列化、旧版数据迁移器与 DPI 工具；
- **`DesktopNote`**：主应用程序二进制，集成全部控制器、渲染管线与 Win32 子系统；
- **测试边界规范**：
  * **无交互单元测试**（适用于 CI Session 0）：`DesktopNoteTests` 与 `DesktopNoteRichEditTests` 无需桌面交互，100% 覆盖状态、持久化与 RTF 编解码；
  * **交互式集成测试**：`DesktopNoteWindowTests` 涉及真实 Explorer 桌面层级与穿透状态机，在 CI 中需指定交互式会话代理运行，无交互环境明确跳过该项集成测试。

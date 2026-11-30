# 阶段 2C 实施方案：果冻质感 UI（Jelly UI）+ 高 DPI + 预览偏色闭环

> 计划模式产出，未改代码。基线：`C:\beauty_vcam_v1`（交接版 v2）。
> 本阶段不改采集/美颜算法/推流帧契约，不引入 Qt/WebView2/Electron/外部素材。

---

## 一、现状核对（已读源码）

| 文件 | 现状 |
|---|---|
| `preview_window.h`（3.2 KB） | `UiState{params, devices, deviceIndex, deviceChanged, saveRequested, nativePropsRequested, pushEnabled, pushConnected, sentFrames, status, props}`；`Device()/Context()/Handle()` |
| `preview_window.cc`（20.7 KB） | 两区布局（预览 + 底部面板 230–330px）；`StyleColorsDark()`；`msyh.ttc` 20px + `ChineseFull`；**无 DPI 感知**（靠系统虚拟化，150% 下略糊）；预览用 `ImGui::Image` 直角绘制；`BEAUTY_PREVIEW_SWAP` 开关在 `UpdateTexture` 里 |
| `main.cc` | 窗口按 `SPI_GETWORKAREA` 收缩（最小 720×520）；主循环 `window.Pump(ui,...)`；`ui.saveRequested / deviceChanged / nativePropsRequested` 分支；`EffectiveFps()` 已用于推流节奏/预览定拍 |
| 可用依赖 | ImGui 1.91.9（有 `AddImageRounded`、`AddRectFilledMultiColor`、`ImLerp`），D3D11，无额外库 |

**两个必须在方案里交代的物理事实**：

1. **半透明只能"透我们自己的画布"**。不引入 DWM 亚克力，卡片 alpha 0.90 混到冰蓝画布上即可呈现"奶白玻璃"观感；透出桌面需要 `DwmEnableBlurBehindWindow`，会带来 Win7/远程桌面兼容问题（见问题 3）。
2. **开启 Per-Monitor V2 后坐标变物理像素**。`SPI_GETWORKAREA`、`GetWindowRect` 都会返回物理尺寸，现有"按工作区夹窗口 + 最小 720×520"需要按 `dpiScale` 重算，否则 150% 下窗口会偏大/被裁。

---

## 二、主题与 DPI（阶段 1）

### 2.1 `src/ui/ui_theme.h|.cc`

```cpp
struct JellyTheme {
    float s;                                  // dpiScale = dpi/96
    ImVec4 canvasTop{0.957f,0.973f,0.988f,1}; // #F4F8FC
    ImVec4 canvasBottom{0.906f,0.937f,0.973f,1}; // #E7EFF8
    ImVec4 card{1,1,1,0.90f};                 // 奶白半透明
    ImVec4 cardBorder{0.863f,0.902f,0.949f,1};// #DCE6F2
    ImVec4 text{0.118f,0.161f,0.231f,1};      // #1E293B
    ImVec4 textDim{0.392f,0.455f,0.545f,1};   // #64748B
    ImVec4 jellyBlueA{0.400f,0.722f,1.0f,1};  // #66B8FF
    ImVec4 jellyBlueB{0.184f,0.545f,1.0f,1};  // #2F8BFF
    ImVec4 jellyYellowA{1.0f,0.882f,0.353f,1};// #FFE15A
    ImVec4 jellyYellowB{1.0f,0.769f,0.122f,1};// #FFC41F
    ImVec4 mintA{0.290f,0.871f,0.502f,1};     // #4ADE80
    ImVec4 mintB{0.063f,0.725f,0.506f,1};     // #10B981
    ImVec4 amber{0.961f,0.620f,0.043f,1};     // 提示条
};
void ApplyJellyStyle(JellyTheme&, ImFont* body, ImFont* small, ImFont* title);
```

- `WindowRounding=0`，`ChildRounding=16*s`，`FrameRounding=18*s`，`PopupRounding=16*s`，
  `FramePadding(12,7)*s`，`ItemSpacing(10,9)*s`，`WindowPadding(16,14)*s`。
- 背景用 `GetWindowDrawList()->AddRectFilledMultiColor` 画垂直渐变，四角同色对实现两段渐变。

### 2.2 DPI

- `main()` 最早处 `SetProcessDpiAwarenessContext(PER_MONITOR_AWARE_V2)`，失败退回
  `SetProcessDpiAwareness(PROCESS_PER_MONITOR_DPI_AWARE)`，再失败保持现状并写日志。
- 窗口创建后 `GetDpiForWindow` → `s`；字体三档 `16/13/18 * s`（全部 `ChineseFull`）；
  `style.ScaleAllSizes(s)`。
- 窗口尺寸：`winW/H` 改为 `min(1280, workW-40) / min(820, workH-40)`，下限 `760*s × 560*s`。
- `--ui-smoke` 截图走 `CopyResource` 到 staging（物理像素，不受 DPI 虚拟化影响）。

---

## 三、自绘控件库 `src/ui/jelly_widgets.h|.cc`

所有控件共用一个动画状态表（`ImGuiID → {hover, press, value}`，`ImLerp` + `DeltaTime`）：

| 控件 | 视觉 | 交互 |
|---|---|---|
| `JellySlider(label, float* v, min, max, fmt)` | 8*s 高圆角槽（内阴影：上下各 1px 暗边）+ 左侧蓝渐变填充 + 白球手柄（顶部 55% 白高光 + 外光晕圈） | `InvisibleButton`，拖动时手柄放大 1.15×，`Shift` 微调 |
| `JellyButton(label, kind)` | 胶囊 18*s；`kind = Neutral/Blue/Yellow/Mint`；渐变底 + 顶部玻璃高光 + 同色柔影 2 层 | 悬停提亮并扩 1px，按下内缩 0.97× |
| `JellyPillToggle(label, active)` | 选中：蓝渐变 + 白字 + 光晕；未选中：奶白 + 深字 + 边框 | 同上 |
| `JellyRailItem(icon, label, active)` | 68*s 宽，48*s 高胶囊；`ImDrawList` 画 22*s 线条图标（星芒/镜头/调色盘/图层/旋钮），选中蓝渐变 + 图标反白 | 选中左移 1px + 高光 |
| `JellyCard(title)` | 16*s 圆角、奶白 0.90、1px 冰蓝边、外投影 3 层 | 可选折叠 |
| `JellyHint(kind, text, actionLabel)` | 琥珀黄提示条（0.95 圆角 12*s），右侧内嵌一个 `kind=Mint` 按钮 | 用于"重启生效" |

投影与高光实现（统一 helper）：
```cpp
void JellyShadow(dl, min, max, rounding, color, spread=3, dy=2, alpha=0.10f); // 2~3 层
void JellyGloss(dl, min, max, rounding);   // 上半部 AddRectFilledMultiColor 白 0.55→0
```

---

## 四、主窗口 4 区布局（阶段 2，重写 `preview_window.cc`）

```
┌────────────────────────────────────────────────────────────────────┐
│ 顶条 52*s：果冻图标 + 标题 + 预设小胶囊   状态胶囊 · 保存白按钮      │
├────────────────────────────────────────┬──────────────┬────────────┤
│  冰蓝渐变画布                             │ 抽屉 310*s   │ 导航 68*s │
│  ┌──────────────────────────────┐        │ （动画宽度） │  5 项     │
│  │ 视频：14*s 圆角 + 外投影      │        │              │           │
│  └──────────────────────────────┘        │              │           │
├────────────────────────────────────────┴──────────────┴────────────┤
│ 底条 60*s：镜像 / 按住原画 / 硬件属性      状态点 + 大胶囊推流开关   │
└────────────────────────────────────────────────────────────────────┘
```

- 抽屉宽度用 `ImLerp` 从 0→310*s（约 180ms），收起时预览区同步扩张（每帧重算）。
- 预览：`AddImageRounded` + 先画投影；四周留 12*s 边距；按 4:3/16:9 居中。
- 顶条状态胶囊内容：`1920×1080 · 30fps · lag 85ms`（lag 由 main 通过 `UiState` 传入）。
- 保存按钮：点击后 2 秒显示薄荷绿「已保存」。

### 4.1 抽屉五个入口

| 项 | 内容 |
|---|---|
| 美颜 | 4 枚预设胶囊 + 磨皮/美白/锐化/亮度 `JellySlider` + 「按住对比原画」 |
| 基础 | 摄像头、分辨率、帧率、采集格式（来自 `EnumerateFormats`）、色彩空间、色彩范围、水平镜像；**只读展示 + 修改后提示重启**（见 4.2） |
| 色彩 | 果冻占位卡（LUT/色温，下一阶段） |
| 抠图 | 果冻占位卡（V2） |
| 硬件 | 不是页面：直接 `nativePropsRequested = true`（打开驱动属性页） |

### 4.2 「保存并立即重启」流程（遵守"同进程不重开"限制）

1. 用户在「基础」改了分辨率/帧率/格式/色彩空间/范围 → 只在内存里改，**不重开摄像头**。
2. 卡片底部出现琥珀黄提示条：「采集参数已更改，重启后生效」+ `保存并立即重启`。
3. 按钮动作：`SaveConfig`（平铺键）→ `sink.Stop()` → `capture.Stop()` →
   `CreateProcess(自身 exe, 原参数)` → 退出当前进程。
4. 新实例读新 config 启动，硬件参数按 `hw.` 键下发。

---

## 五、预览偏色闭环（阶段 1，一次性做掉）

文档 §11 #5 的结论是"同一帧，BMP 快照 R−B=+37（正常），屏幕预览 −46（偏蓝）"。
本阶段用两个**受控实验**定论，不再靠猜：

| 实验 | 做法 | 判定 |
|---|---|---|
| A. 引擎字节序 | 新增 `--engine-color-probe`：喂纯红 `(255,0,0,255)` 合成帧 → 读 `SinkRawData` 缓冲前 4 字节 | 若 `[0]=255` → RGBA；若 `[2]=255` → BGRA |
| B. 纹理链路 | 新增 `--tex-probe`：把纯红 4×4 写进预览纹理，渲染一帧后用 staging 回读后备缓冲中心像素 | 回读 `(255,0,0)` → 链路正常；回读 `(0,0,255)` → 纹理格式/通道需改 |

- 若 A=RGBA 且 B 正常 → 预览无问题，"偏蓝"来自当时硬件状态（白平衡/曝光），只需在文档记录。
- 若 A=BGRA → 把 `UpdateTexture` 的交换**默认打开**，并用 B 验证；
  同时检查 `SaveSnapshotBmp` 的交换，保证两条路径一致。
- 保留 `BEAUTY_PREVIEW_SWAP` 作为排障开关，默认值由实验 A 的结果决定。

---

## 六、`--ui-smoke`（阶段 2）

```
启动主窗口（可用 --ui-smoke 指定尺寸）→ 渲染 3 秒 →
把后备缓冲 CopyResource 到 staging → 保存 logs\ui_smoke_main.bmp →
检查：bmp 非空、尺寸 == 客户区、无全黑（mean luma > 20）、字体加载日志存在 →
干净退出，退出码 0
```
`main` 里与 `--snapshot` 并列实现；`PreviewWindow` 增加 `bool SaveBackBufferBmp(const char*)`。

---

## 七、文件改动清单

```
新增  src/ui/ui_theme.{h,cc}        主题令牌 + ApplyJellyStyle
新增  src/ui/jelly_widgets.{h,cc}   5 个自绘控件 + 动画状态 + 投影/高光 helper
改写  src/ui/preview_window.{h,cc}  4 区布局、抽屉动画、5 入口、--ui-smoke、通道修复
改动  src/main.cc                   DPI 初始化、窗口最小尺寸、lag 传给 UI、保存并重启、
                                    --engine-color-probe / --tex-probe / --ui-smoke
改动  CMakeLists.txt                新增 4 个源文件
改动  docs/PROJECT_FULL.md          2C 落地后更新 §2/§11
```

---

## 八、验证

**阶段 1 出口**
- `build_app.bat` 0 error
- `--self-test --seconds=10` PASS（fps/p95/内存）
- `--capture-cadence --size=1920x1080` → `unique frames ≈ 30/s`
- `--beauty-probe`、`--config-probe` PASS
- `--engine-color-probe` / `--tex-probe` 各输出明确结论，并据此确定 `BEAUTY_PREVIEW_SWAP` 默认值

**阶段 2 出口**
- `--ui-smoke` 退出码 0，`logs\ui_smoke_main.bmp` 有效（浅色画布、非全黑）
- 150% DPI 下底栏/抽屉不被裁切（`--ui-smoke` 截图 + 人工）
- `make_dist` → `verify_dist` 22/22 → `verify_softcam` 7/7 → `dist --self-test` PASS（无明显帧率退化）
- `grab_cam.exe out.bmp 3000 1920 1080` 环回抓帧正常

---

## 九、风险

| 风险 | 对策 |
|---|---|
| 开 PMv2 后窗口尺寸/坐标错乱 | 所有尺寸乘 `s`，并在 `--ui-smoke` 里打印 client 尺寸与 DPI 供核对 |
| 自绘控件牺牲可用性 | 保留键盘/Shift 微调；滑块热区 ≥ 24*s |
| 逐帧动画吃 CPU | 只对 hover/press 做 lerp，不使用持续动画；`--self-test` 复核帧率 |
| 半透明卡片在浅色画布上"糊" | alpha 0.90 + 1px 冰蓝边 + 投影，保证边界 |
| 「保存并重启」导致虚拟摄像头短暂断开 | 先 `sink.Stop()` 再拉起新实例；日志记录时间点 |

---

## 十、需要你拍板 3 件事

1. **「保存并重启」范围**：A 只在「基础」页出现（推荐）／B 顶栏常驻一个重启按钮／C 不自动重启，只提示手动关开
2. **动效强度**：A 适中（~180ms，悬停 +1px）／B 明显（~280ms，+2~3px，光晕更强）／C 关闭动效（省电、远程桌面友好）
3. **卡片半透明**：A 只在我们画布上做半透明（推荐，无兼容风险）／B 额外用 DWM 让窗口整体透出桌面（观感更强，但远程桌面/Win7 可能异常）

回复形如 `1A 2A 3A`，我立即开始阶段 1（主题 + DPI + 控件库 + 通道闭环）。

---

## 十四、阶段 2C 实施进展（2026-11-27，阶段 1 已完成）

按 `1A 2A 3A` 决策实施，本阶段只动 UI 层，采集/美颜/推流链路未改，回归全绿。

### 已完成

| 项 | 实现 | 验证 |
|---|---|---|
| Per-Monitor V2 | `src/app.manifest`（`dpiAwareness=PerMonitorV2`）+ 链接进 exe；`main()` 开头再调 `SetProcessDpiAwarenessContext` 兜底 | `[UI] dpi=144 scale=1.50`；窗口 1792x1112（物理）客户区 1770x1056，字号清晰不拉伸 |
| 窗口尺寸按 DPI | `PreviewWindow::Create` 把 1180x790 视作 DIP，用 `GetDpiForSystem()` 乘成物理像素再按工作区裁剪 | 150% 下不再出现"窗口被 DWM 放大、字发虚" |
| 三档字体 | `LoadFonts(scale)`：正文 16、小字 13、标题 18，均 ×scale，全 `ChineseFull` 子集 | 面板文字全部清晰，无方框 |
| 果冻主题 | `JellyTheme` + `ApplyJellyStyle`（圆角、内边距、冰蓝配色）+ 背景 `AddRectFilledMultiColor` 竖向渐变 | 浅色果冻观感，面板为乳白卡片 |
| 自绘控件接线 | `JellySlider`（磨皮/美白/锐化补偿/亮度）、`JellyPill`（四个预设，选中态实心蓝）、`JellyButton`（按住对比原画，黄色胶囊） | 截图核对：凹槽/滑块/数值胶囊/选中蓝色正常，无 ImGui 报错弹窗 |
| 面板高度按 DPI | 330/230px 上限改为 ×`theme_.s`，避免 150% 下最后一行被裁 | 亮度行与"水平镜像"完整可见 |

### 关键修复

1. **自绘控件崩溃（0xC0000005）**根因是 `JellySlider` 里 `PushID` 被误删却仍 `PopID`，
   以及 `SameLine(pos.x + labelW)` 传了屏幕坐标（应传行内偏移 `SameLine(labelW)`）。
   两处修好后连续运行 30 分钟无崩溃；`--self-test` / `--capture-cadence` 通过。
2. **预览偏色已闭环**：`--engine-color-probe` 纯红帧穿管线读回 `bytes 255,0,0,255` → 引擎
   输出是 R 在字节 0，预览纹理本就按 `R8G8B8A8_UNORM` 创建，方向一致。此前测得的
   "R−B≈−46 偏蓝"是**误判**：抓图脚本运行在 DPI 未感知的 PowerShell 里，`GetClientRect`
   被虚拟化，`PrintWindow` 抓到的是 1/1.5 缩放后的模糊画面。改用 DPI 感知抓图后，
   人脸区域 R−B=+31，与 BMP 快照 +37 一致。
3. `--engine-color-probe` 的解析分支此前未插入，已补上（`--engine-color-probe` → 直接探针退出）。

### 未做 / 下一阶段

- `JellyRailItem`、`JellyCardBegin/End`、`JellyHint` 已编译但面板尚未用到（当前面板是横向
  两行式，没有左侧竖栏；等 2B 的动效层要加再看）。
- `--ui-smoke`（离屏渲染冒烟）与 `--tex-probe` 未实现；当前用"启动 + 抓窗口图"代替。
- 鼠标交互（拖动滑块、点预设后引擎参数是否生效）在无头会话里无法用截屏验证，需在本机
  手动点一次确认。

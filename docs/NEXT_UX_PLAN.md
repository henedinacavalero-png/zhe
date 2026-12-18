# 清颜相机（C:\beauty_vcam_v1）四项体验优化完整需求与技术方案

请基于当前 `master` 分支（C++17 / OpenGL GLSL 1.20 / DX11 + ImGui / Win32）依次实现以下 4 项功能与修复。

## 项目红线
- 严禁修改 `third_party/gpupixel`；
- GLSL 严格遵守 1.20（禁用 `precision` / `highp` 及变量名 `active`）；
- 所有修改须保持旧版 `config.json` 与 `presets\*.json` 兼容（删掉的旧字段保留解析兼容即可）；
- 改完需通过 Release 编译、`--config-probe`、`--beauty-probe`，同步到桌面目录（保留用户 `config.json` 与 `presets\`）并通过 `verify_dist.ps1` 49/49 校验；
- 提交时不要 `git add` `third_party/softcam`、`.intent/`、`.seedx/` 或 `release/`。

---

## 任务 1：移除 9:16 竖屏切换，新增 YY 同款「画面自由裁剪 + 画布拖拽缩放摆位」

### 目标体验（对标 YY 开播画布交互）
1. **彻底移除 9:16 竖屏切换入口与逻辑**：
   - 删除底部控制栏的「横屏 16:9 / 竖屏 9:16」切换按钮、「画面」抽屉里的「9:16 竖屏直播 / 原生竖屏推流」选项及原 `V` 快捷键；
   - `src/beauty/beauty_engine.cc` 中移除/停用 `portrait916 && portraitNative` 的 CPU 裁切拉伸路径（L796–864），输出分辨率始终保持稳定的 16:9（不再因切竖屏触发虚拟摄像头重启）。
   - `src/config.h` / `src/config.cc` 中旧字段 `portrait_916` / `portrait_native` 保留静默兼容读取，避免旧配置或 `--config-probe` 报错。

2. **新增自由裁剪 + 画布自由缩放与摆位**：
   - **数据结构**（加入 `BeautyParams`、`TransformParams` 并持久化到场景与 `config.json`）：
     - 源画面裁剪边距（归一化 `[0.0, 0.45]`，满足 `cropL + cropR <= 0.85`、`cropT + cropB <= 0.85`）：`cropL`, `cropR`, `cropT`, `cropB`（默认全 `0.0`，表示不裁剪）。
     - 画布摆放参数（在 16:9 输出画布上的归一化位置与缩放）：
       - `canvasScale`（默认 `1.0`，范围 `0.15 .. 2.0`，相对原始满画幅比例缩放）；
       - `canvasOffX`, `canvasOffY`（默认 `0.0, 0.0`，画面中心相对画布中心的归一化偏移，允许拖到画布任意位置，如左下角、右侧等；带轻微中心/边缘吸附）。
   - **GPU 渲染与 468 点人脸联动（关键架构约束）**：
     - 在 `src/beauty/transform_filter.cc` 单 Pass 完成全部几何映射：
       - 计算源有效区域 `srcW = 1 - cropL - cropR`, `srcH = 1 - cropT - cropB`；
       - 计算输出画布上裁剪后画面的目标矩形 `dstRect = [dstX0, dstY0, dstX1, dstY1]`，中心 `(0.5 + canvasOffX, 0.5 + canvasOffY)`，尺寸 `(srcW * canvasScale, srcH * canvasScale)`（严格保持裁剪后的真实纵横比，绝不拉伸变形）；
       - 片元着色器判断 `outUv`：若落在 `dstRect` 之外，输出纯黑 `vec4(0.0, 0.0, 0.0, 1.0)`；若在 `dstRect` 内，先映射回 `[cropL..1-cropR] × [cropT..1-cropB]`，再按原顺序执行镜像/翻转/旋转采样。
     - **必须同步更新 `TransformFilter::MapPointForward`（`src/beauty/transform_filter.cc:163–194`）**：
       - 把原图归一化坐标精确正向映射到 `dstRect` 内，确保裁剪、缩小、拖到画布任意角落后，**468 点五官整形、FaceGate 肤色遮罩、美妆（口红/腮红/卧蚕）和面部贴纸全部 100% 像素级精准贴合，绝不偏位**！
   - **画布交互体验（对标 YY 蓝色选框 + 四角控制点）**：
     - **预览画布直接操控**（所有选框和控制柄仅画在 ImGui 预览层，绝不进入 Softcam 推流画面）：
       - 鼠标移入画面区域或点击选中画面时，在 `dstRect` 四周显示清晰的 **蓝色边框 + 四角实心方块控制点**（与 YY 视觉一致）；
       - **拖动框内**：自由移动画面在画布上的位置（更新 `canvasOffX / canvasOffY`），靠近画布中线或四边（阈值约 8px）时轻吸附；
       - **拖动四角控制点**：锁定裁剪后纵横比自由放大/缩小（更新 `canvasScale`，并固定对角顶点不漂移）；
       - **裁剪模式**：在「画面」抽屉和底部栏（原横竖屏按钮位置可替换为「裁剪」按钮）提供 **「自由裁剪」** 开关，进入裁剪模式后，蓝色边框变为**四条边可拖动的裁剪柄**（拖左/右/上/下边实时更新 `cropL / cropR / cropT / cropB`，并把被裁掉区域半透明压暗预览）；提供常用裁剪比例快捷按钮（自由 / 3:4 / 1:1 / 4:3）以及 **「完成裁剪」「重置画面（恢复满屏）」** 按钮。
       - （可选加分项）：普通态按住 `Alt` 拖动边缘也能直接快速裁剪（与 OBS/YY 一致）。

---

## 任务 2：修复悬浮窗（PopupPreviewWindow）闪烁与黑边 Bug

### 当前根因（`src/ui/popup_preview.cc`）
1. **闪烁**：`Paint(HDC hdc)`（L114–176）无双缓冲，直接在屏幕 `hdc` 上分三次绘制（`FillRect` → `StretchDIBits` → `Rectangle`），20Hz 刷新时频繁被 DWM 采到中间态造成闪烁。
2. **顶栏白条 + 左右黑边**：窗口用了 `WS_POPUP | WS_THICKFRAME`（L48）但未处理 `WM_NCCALCSIZE`，Windows 10/11 强行画出 ~6px 白色非客户区顶栏；且 `Create(384, 216)` 未扣除边框宽度，客户区宽高比偏离 `16:9`，导致 `Paint()` 画出左右黑边（L140–152）；拖拽缩放时也未锁比例。

### 修复方案
1. **GDI 内存双缓冲去闪烁**：
   - 在 `PopupPreviewWindow` 中缓存离屏 `HDC memDc_` 和 `HBITMAP memBmp_`（仅窗口客户区尺寸变化时重建，`Destroy()` 时释放）。
   - `Paint()` 将视频帧和 1px 精致边框全部绘制到 `memDc_`，最后一次性 `BitBlt` 到屏幕 `hdc`；去掉类样式 `CS_HREDRAW | CS_VREDRAW` 引起的整窗抖动，保持 `WM_ERASEBKGND` 返回 `1`。
2. **去顶栏白条 + 锁比例去黑边**：
   - 处理 `WM_NCCALCSIZE`（`wParam == TRUE` 时直接返回 `0`），彻底消除顶部白色系统边框，同时保留 `WM_NCHITTEST` 的 8 方向缩放与窗口内拖拽；在 Win11 上调用 `DwmSetWindowAttribute(hwnd_, DWMWA_WINDOW_CORNER_PREFERENCE, DWMWCP_ROUND)` 做原生圆角。
   - 处理 `WM_SIZING` 严格锁定当前视频源宽高比（16:9），拖大拖小绝不出黑边；`Paint()` 直接铺满整个客户区（`StretchDIBits(memDc_, 0, 0, cw, ch, ...)`）并在内缘画 1px 细边框。

---

## 任务 3：空格键改为「单击全部隐藏 / 全部恢复」当前美颜效果（取消长按空格）

### 需求与状态机设计
- **取消长按空格对比**：移除 `src/ui/preview_window.cc`（L3556）的 `spaceHold = IsKeyDown(ImGuiKey_Space)` 长按逻辑，空格改为**单击触发 Toggle**。
- **与左侧图层树眼睛图标完全联动的状态机**：
  - 在 `UiState` 中维护：
    - `bool allEffectsHidden = false;`
    - `struct SavedMuteSnapshot { bool skin, warp, makeup, filter, chroma, expr; } savedMute;`
  - **第 1 次按空格（全部隐藏）**：
    - 仅当当前至少有一个“已启用且未静音”的效果层时触发；
    - 先将当前 6 个模块的 `mute*` 状态（`muteSkin`, `muteWarp`, `muteMakeup`, `muteFilter`, `muteChroma`, `muteExpr`）保存到 `savedMute`（**关键**：若用户原本就手动点关了某个眼睛图标，快照必须记住它原本是关闭的，恢复时不能强行打开）；
    - 将所有已启用模块的 `mute*` 统一置为 `true`，左侧图层树的眼睛图标**同步变为关闭态**，画面切为原画且滑块参数 100% 保留；底部提示「已隐藏全部效果（再按 `<当前快捷键>` 恢复）」。
  - **第 2 次按空格（全部恢复）**：
    - 按 `savedMute` 精确还原各模块的 `mute*` 状态，置 `allEffectsHidden = false`，左侧图层树眼睛图标**同步恢复**，提示「已恢复全部效果」。
  - **防呆边界处理**：
    - 处于 `allEffectsHidden == true` 时，如果用户手动点击了任意图层眼睛图标恢复某效果，或切换场景/重置，立刻将 `allEffectsHidden` 复位为 `false`（避免过期快照覆盖用户手动操作）。
    - **自动保存与退出保存保护**：若写盘时正处于 `allEffectsHidden == true`（临时隐藏态），写盘应按 `savedMute` 保存真实启停状态，避免下次打开软件时所有效果默认全被关掉。

---

## 任务 4：设置页新增自定义快捷键（全界面同步显示）+ 任意输入法可用

### 4.1 解决中文输入法（IME）下快捷键失效
- **根因**：中文输入法开启时，按下字母/空格键 `WM_KEYDOWN` 的 `wParam` 为 `VK_PROCESSKEY (0xE5)`，按键被输入法候选框拦截，ImGui 收不到对应键值。
- **根治方案（双保险）**：
  1. **非输入态自动停用 IME，聚焦输入框自动恢复（链接 `imm32.lib`）**：
     - 在 `PreviewWindow::Pump` 中监听 `bool needIme = ImGui::GetIO().WantTextInput && !recordingHotkey;` 的状态变化：
     - `needIme == false` 时调用 `ImmAssociateContextEx(hwnd_, nullptr, 0)` 临时解绑 IME；
     - `needIme == true`（如重命名场景输入框聚焦）时调用 `ImmAssociateContextEx(hwnd_, nullptr, IACE_DEFAULT)` 恢复默认输入法。
     - 效果：微软拼音 / 搜狗 / 微信输入法等任意中文输入法下，主界面按所有快捷键 **100% 立即触发、绝不弹中文选字框**；点进文本框打中文名字完全正常。
  2. **物理虚拟键码边沿捕获兜底**：
     - 在 `WndProc` 处理 `WM_KEYDOWN / WM_SYSKEYDOWN`（忽略 `lParam & (1 << 30)` 重复按键），若遇 `wParam == VK_PROCESSKEY`，通过 `MapVirtualKeyW((lParam >> 16) & 0xFF, MAPVK_VSC_TO_VK_EX)` 还原真实物理 VK 码；所有自定义快捷键匹配均基于物理 VK + `Ctrl / Alt / Shift` 修饰状态，不依赖 `WM_CHAR`。

### 4.2 设置页自定义按键录制 + 全界面单一数据源同步显示
1. **配置数据结构与持久化（`src/config.h` / `src/config.cc`）**：
   - 新增 `HotkeyBinding { uint32_t vk = 0; bool ctrl = false; bool alt = false; bool shift = false; }` 与 `HotkeyConfig`，持久化到 `config.json`（如 `"hk.toggle_hide": "Space"`, `"hk.split": "B"`, `"hk.mirror": "M"`, `"hk.grid": "G"`, `"hk.snapshot": "P"`, `"hk.crop": "C"`, `"hk.save": "Ctrl+S"`；旧文件缺失时回退默认，保证 `--config-probe` 往返通过）。
   - 提供统一函数 `FormatHotkey(const HotkeyBinding&)`（如 `"Space"`, `"M"`, `"Ctrl+S"`, `"F2"`, `"未设置"`）与 `ParseHotkey(const std::string&)`。
2. **设置页（`drawer == 8`）交互式按键录制**：
   - 将原静态只读的 `常用快捷键` 改为可点击录制列表：`功能名称` + `[当前按键按钮]`。
   - 点击按钮进入录制态（显示「请按新按键… Esc 取消 / Backspace 清除」），录制期间暂停触发其他快捷键；
   - 捕获下一个有效按键组合（拒绝单按 Ctrl/Alt/Shift 或系统键 Esc），自动检测键位冲突（若被其他动作占用，清空旧动作绑定并 toast 提示「原 XXX 快捷键已解绑」），录制完立即更新并触发保存；
   - 底部提供 **「恢复默认快捷键」** 按钮。
3. **全界面同步显示（严禁硬编码键名）**：
   - **设置页列表**、**底部「快捷键」弹窗（`ui.showHotkeysModal`）**、**所有按钮 Tooltip**（隐藏/恢复效果、分屏、镜像、裁剪、拍照、保存等）全部统一调用 `FormatHotkey(ui.hotkeys.xxx)`，改完按键后全界面显示与触发 100% 实时同步。

---

## 验收标准
1. 9:16 竖屏入口已移除；画布支持自由裁剪 + 蓝色边框四角等比缩放 + 拖拽自由摆位（背景纯黑），且裁剪缩放移动后美肤/整形/美妆/贴纸依然严丝合缝贴合人脸、无偏位。
2. 悬浮窗运行与拖拽缩放全程**零闪烁、零顶部白条、零黑边**。
3. 单击空格（或自定义后的对应键）可一键静音/恢复全部当前效果，左侧图层树眼睛图标同步联动、保留原手动隐藏状态，且不把临时隐藏态误存盘。
4. 在**微软拼音 / 搜狗等中文输入法**开启状态下，主界面所有快捷键 100% 直接生效不弹选字框；场景重命名输入框中文输入正常。
5. 设置页支持自定义全部快捷键、冲突处理、恢复默认与重启持久化，且弹窗和 Tooltip 按键文字全部实时同步。
6. Release 编译 0 错误，`--config-probe` 与 `--beauty-probe` 均退出 `0`，桌面包 `verify_dist.ps1` **49/49 PASS**。

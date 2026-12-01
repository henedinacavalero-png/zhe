# AI 交接说明（清颜相机 / beauty_vcam）

> 给接手这个仓库的 AI 或工程师看的第一份文件。读完这份再动代码。
> 最后更新：2026-12-01（全 6 阶段完成：专业调色/3D LUT、GPU 构图/PNG 遮罩、30Hz 零拖尾自然淡妆、护镜框/白板局部塑形、GPU YCbCr 绿幕抠图、场景方案与分屏对比）

---

## 1. 这是什么

Windows 桌面「美颜虚拟摄像头」：把本机摄像头画面做美颜处理后，**以虚拟摄像头形式**输出给钉钉 / 微信 / 腾讯会议等任何支持摄像头的软件。

```
物理摄像头(MF/DShow) → 人脸关键点(ONNX) → GPU 美颜(GPUPixel/OpenGL)
        → 预览窗口(ImGui+DX11) + 虚拟摄像头(DirectShow Softcam)
```

技术栈：C++17 / CMake / DirectShow BaseClasses（softcam 侧）/ Media Foundation（采集）/
OpenGL（GPUPixel 内核，跑在自己的隐藏上下文）/ DirectX11 + ImGui（UI）/ ONNX Runtime（人脸）。

---

## 2. 目录速查

| 路径 | 作用 |
|---|---|
| `src/main.cc` | 入口、CLI、主循环（采集→推理→渲染→推送）、各种 `--xxx-probe` 自检 |
| `src/beauty/beauty_engine.{h,cc}` | **核心**：GPUPixel 滤镜链、参数映射、468 点喂入 |
| `src/beauty/gpu111_table.h` | `kGpu111To468[111]`：GPUPixel 美妆网格 → MediaPipe 468 的映射（**生成物，勿手改**） |
| `src/beauty/reshape_points.h` | `ReshapePoint468()`：**瘦脸/大眼专用**的独立映射（见 §5） |
| `src/beauty/gpu111_from_468.json` | 上面那张表的 JSON 源，配 `scripts/build_111_table.py` |
| `src/beauty/color_effect_filter.{h,cc}` | 色彩/光影 pass：阴影补光、柔光、色温、4 套风格调色（**亮度也并在这里**，省一趟全屏） |
| `src/precise_sleep.h` | 高精度定时器等待，替换所有 `Sleep()`（见 §9b） |
| `src/face/face_tracker.{h,cc}` | YuNet 检测 + FaceMesh 468 点 + One-Euro 滤波 + 单槽推理线程 |
| `src/ui/preview_window.{h,cc}` | 五区极简 UI（顶栏/左栏/画布/右栏+抽屉/底栏），全部用 ImDrawList 手绘 |
| `src/ui/ui_theme.{h,cc}` | 颜色与尺寸 token，`s = dpi/96` |
| `src/capture/mf_capture.cc` | Media Foundation 采集，媒体类型协商（MJPEG/NV12 → RGB32） |
| `src/capture/camera_props.cc` | 18 项硬件属性（IAMVideoProcAmp / IAMCameraControl / KSPROPERTY） |
| `src/sender/softcam_sink.cc` | 往 DirectShow Softcam 推帧（x86 驱动，见 §6） |
| `third_party/gpupixel` | **独立 git 仓库**，pin 在 `third_party/PINS.txt`，不要在里面积累补丁 |
| `docs/STAGE3B_LOG.md` | 踩坑流水账，遇到怪问题先搜这里 |
| `docs/HANDOVER.md` | 更早的详细交接（部分结论仍有效） |

`third_party/` 里的 GPUPixel 源码**没有**打进这个包，用 PINS.txt 里的 commit 自己拉。

---

## 3. 渲染链（现状）

```
SourceImage(输入 RGBA)
  → TransformFilter     (GPU 缩放 / 平移 / 镜像 / 翻转 / 旋转 / 4:3 画幅)
  → ChromaKeyFilter     (2-input GPU YCbCr 绿/蓝幕抠图 + 去溢色 + 背景图/纯色替换)
  → FaceWarpFilter      (局部安全 C2 塑形：镜框下方瘦脸 / 眼眶内大眼 / 瘦鼻 / 下巴)
  → BeautyFaceFilter    (磨皮 / 美白 / 锐化)
  → NaturalMakeupFilter (单 Pass 精确唇形 6 色口红 / 3 风格肤色门控腮红 / 亮眼 / 美牙)
  → ColorEffectFilter   (2-input 专业调色 / 10 套人像风格 / .cube 3D LUT / 亮度 / 红润)
  → OverlayFilter       (2-input 透明 PNG 边框 / 滤色光晕 / 四角 Logo)
  → SinkRawData         (回读 RGBA)
```

全链均采用 GPUPixel 工厂函数 `Filter::CreateWithFragmentShaderString` 在 `GPUPixelContext::SyncRunWithContext` 内创建（不修改 `third_party/gpupixel`、不在 exe 中派生 `gpupixel::Filter`）。
GLSL 1.20 铁律：**禁止写 `precision` 声明，禁止使用保留字 `active` 作为 uniform/变量名**；2-input 滤镜需通过 `InitWithFragmentShaderString(frag, 2)` 绑定 slot 1（uniform 名为 `inputImageTexture1` / `textureCoordinate1`），每帧在 `src->Render()` 前触发各副输入 `Render()`。
所有美颜/淡妆/微调/调色/遮罩/抠图在 `bypass=true`（长按对比原画）时均归零直通，保证 `--beauty-probe` 原画误差 `0.0000`。

**人脸追踪与防畸变保证**：
- `FaceTracker` 默认按需后台异步加载 ONNX（全部人脸滑块为 0 时不加载），修复了官方 YuNet `sqrt(cls*obj)` 解码与正方形像素 ROI 裁剪；启用前帧 ROI 连续追踪 + 满 30Hz 提交 + 14ms 有界同步 `WaitLatest()`，实机 1080p 均值 **~5 ms**，消除移动拖尾。
- `FaceWarpFilter` 瘦脸仅取镜框下方 8 个下颌轮廓点并内移核中心，实测拉满时戴眼镜边框与白板黑边像素变化 `0.00`。
- `PreviewWindow` 支持仅预览区的**左右拖动分屏对比**与**九宫格参考线**，绝不污染 `SoftcamSink` 推流帧；左侧提供 `src/presets.{h,cc}` 自定义场景方案管理（支持中文路径 UTF-16 读写及 JSON 导入导出）。

硬约束（踩过坑，别改）：

- **只能在 `SourceImage::Render()` 里驱动 GL**，自己 new 的滤镜必须包在
  `GPUPixelContext::SyncRunWithContext{}` 里，否则 `Filter::CreateXXX` 不进上下文。
- **链尾必须 `brightness_->AddSink(sink_)`**，漏掉会崩在
  `GPUPixelFramebuffer::Activate`（gpupixel.dll+0x151c6）。
- 不要在 exe 里派生 `gpupixel::Filter` 子类，用 `CreateWithFragmentShaderString` 工厂。
- `SinkRawData::GetRgbaBuffer()` 返回 **RGBA**（byte0 = R）。UI 纹理 `R8G8B8A8_UNORM`，
  直接 `memcpy`，**不要做通道交换**。`--engine-color-probe` 会打印三处实测字节来验证。

---

## 4. 人脸 → 网格的映射（最容易踩的地方）

MediaPipe FaceMesh 给 468 点，GPUPixel 的滤镜要的是 **111 点**的美妆网格。

`src/beauty/gpu111_table.h` 是 468→111 的表（由 `scripts/build_111_table.py` 生成，
锚点已校验：0→10 左太阳穴、16→152 下巴、84→61 上唇、96→78 内唇…）。
**口红和腮红只认这张表，不要动它。**

坐标约定：

- 表里的值是 **0..1 归一化，y 向下**。
- `FaceMakeupFilter::SetFaceLandmarks` 内部会做 `2*x-1` 转 clip space，
  而 clip space 的 +1 是画面**顶部**，所以喂之前必须 `y → 1-y`（代码里叫 `lmGl`）。
- `FaceReshapeFilter` **不做** `2*x-1`，但它的 shader 拿 `textureCoordinate` 直接比，
  同样需要 y 翻转 —— 现在两者都喂翻转后的数组。
- 镜像模式下所有 x 都要 `1-x`，否则效果落在错误的一侧。

---

## 5. FaceReshapeFilter 的 17 个点（已标定，但当前默认关闭）

它的 shader 只读 17 个槽位（见 `third_party/gpupixel/src/filter/face_reshape_filter.cc`）：

```
thinFace: (3,44) (29,44) (7,45) (25,45) (10,46) (22,46) (14,49) (18,49) (16,49)
bigEye:   (74,72) (77,75)   radius = |P72-P74| * 5
```

**直接用美妆那张表会毁容**，原因是表中 44..49 指向鼻梁，而 46 和 49 甚至撞到同一个
468 点 → `curveWarp()` 半径 0 → 除零 → 整脸撕裂；74/77 指向太阳穴 → 大眼光圈盖住半张脸。

所以 reshape 有**独立映射** `ReshapePoint468()`：

- 44 = 168（鼻根）、45 = 4（鼻尖）、46 = 0（人中）、49 = 175（下巴中心）
- 74/77 = 眼睛环 4 点均值（468 没有虹膜中心）
- 72/75 = **合成点** `中心 + 0.45 × (内眼角 - 中心)`，半径约 45px；
  用真眼角是 95px（整脸鼓包），用眼睑点是 20px（看不出效果）

强度：`thinFaceDelta = MapFace(slim) * 0.15`，`bigEyeDelta = MapFace(eye) * 0.18`。
0.15 是 shader 注释里的推荐上限；大眼系数是实测调的。

---

## 6. 采集 / 推流 / 硬件

- **分辨率默认 1920×1080**（`src/config.h`）。这台 HP UVC 只有 720p / 1080p；
  请求 1440×1080 会被驱动当 1080p 返回，所以 UI 里没有 4:3 选项。
- 传输是 **MJPEG**（USB 带宽限制），先按原生类型选，再让 reader 转 RGB32。
- **同一进程内关摄像头再开会黑屏**（只来 16 帧）。所以改采集参数只能「保存 + 重启」，
  不要试图热切换。
- `ApplyFrameRateSafeDefaults()` 会**关掉低亮度补偿**：它会让曝光变成 ~3fps 且过曝。
- 硬件属性走 `tools/show_cam_props.exe` 拉起驱动原生属性页；配置里
  `hw.<设备名>.<属性>` = `"<值>,<a|m>"`，`a` 是自动。
- Softcam 必须 **x86 + x64 双注册**；主程序只有 x64；`scSendFrame` 要
  packed / top-down / BGR24 / `3*w*h`。
- **`softcam.dll` 必须用静态 CRT（/MT）编译**。它被授课软件 / 浏览器 / 会议软件
  *加载进它们自己的进程*，那些进程只在自己目录和 System32/SysWOW64 找依赖，
  看不到我们包里的 `msvcp140.dll`。用 /MD 的话，没装 VC++ 运行库的干净机器上
  摄像头会凭空消失。`scripts/build_softcam.bat` 会自动写
  `third_party/softcam/Directory.Build.targets` 强制 /MT 并去掉工程里硬编码的
  `msvcrt.lib`，然后全量 Rebuild（增量构建会留下旧的 /MD 目标文件）。
  验收：`dumpbin /dependents softcam.dll` 只剩 `kernel32 / ole32 / winmm / advapi32`。
- 滤镜一旦注册，**任何枚举摄像头的程序都会加载它**（Chrome、Edge、会议软件…），
  所以这个 DLL 经常处于被占用状态，替换它之前要先关掉那些程序或重启。
- 判断流畅度**不要用驱动上报的 fps**，用 `--capture-cadence`（unique frames）。

---

## 7. 自检命令（改完必须跑）

```bat
scripts\build_app.bat                      :: 0 error
build\app\Release\beauty_vcam.exe --self-test --seconds=10
beauty_vcam.exe --config-probe             :: 配置往返
beauty_vcam.exe --engine-color-probe       :: 颜色字节序（三处）
beauty_vcam.exe --capture-cadence --seconds=10   :: unique fps
beauty_vcam.exe --face-probe --image=testdata\lena.bmp   :: 检出率 + 效果 + 镜像对称
beauty_vcam.exe --dump-cam-props           :: 18 项硬件属性当前值
```

`--face-probe --image` 会额外写 `logs\probe_{off,slim,eye,all}.bmp`，可直接看效果。

环境变量诊断：`BEAUTY_PREVIEW_PROBE=1`（预览纹理字节）、`BEAUTY_PREVIEW_SWAP=1`、
`UI_DEBUG_LAYOUT=1`（布局尺寸）、`DUMP_ROI=1` / `MESH_PROBE=1` 等。

崩溃栈写在 `logs\crash.txt`（dbghelp 符号化，不需要 WinDbg）。

---

## 8. UI 结构（2026-11-30 重构）

五个区，尺寸都乘 `s`（150% DPI 时 1.5）：

| 区域 | 尺寸 | 内容 |
|---|---|---|
| 顶栏 | 48 | 粗体「清颜相机」+「课堂模式」标签；右侧状态胶囊 `1920x1080 · 30 fps` |
| 左栏 | 220 | 摄像头卡片（绿点=采集中）、2×2 预设卡片、底部「保存默认配置」 |
| 画布 | 剩余 | `#E5E7EB`，视频等比居中，12px 内边距 |
| 右栏 | 56 竖条 + 280 抽屉 | 美颜/色彩/硬件/基础；点当前项收合抽屉 |
| 底栏 | 54 | 水平镜像、按住对比原画；右侧推流胶囊 |

- 全部用 `ImDrawList` 手绘 + `InvisibleButton` 判定，**没有用 ImGui 标准控件**。
- 尺寸取 `ImGui::GetIO().DisplaySize`，**不要用 `clientWidth_`**（只在 WM_SIZE 更新，会滞后）。
- 「色彩」页现在是真实功能：4 枚风格胶囊（原色 / 清透冷白 / 暖光粉嫩 / 高级质感）+
  5 个滑块（滤镜强度 / 阴影补光 / 柔光美肤 / 色温 / 亮度），全部直达 `ColorEffectFilter`。
- 「基础」页里 1080p/720p 选择会**立即写 config.json**，提示重启生效。
- 底栏推流胶囊是**真启停**：调 `sink.Start()` / `sink.Stop()`，停止后设备从系统里消失，
  不再是「定格重发最后一帧」。
- 参数：`BeautyParams` 里的 `shadowLift / softGlow / warmth / toneStyle / toneStrength`，
  config 键名 `shadow_lift / soft_glow / warmth / tone_style / tone_strength`。
  `bypass`（按住对比原画）时这些必须全部归零，`--beauty-probe` 会断言逐像素一致。

---

## 9. 已知问题 / 下一步

1. **脸部几何效果全部关闭**：瘦脸 / 大眼 / 下巴 / 瘦鼻 需要先把 reshape 的外轮廓 9 个点
   （3,7,10,14,16,18,22,25,29）从「额头」改到真正的「左耳 → 下巴 → 右耳」下颌线，
   才允许重新打开（见 §5）。口红 / 腮红同理，需要遮挡时不画到背景的跳变拒绝。
2. **采集帧率略低于相机**：相机给 31 fps，主循环按 30 fps 取帧，`STAT` 显示 25–27 fps。
   观感流畅，但如果要补回来，把 `nextPresentMs` 的间隔改成实测帧率即可。
3. 推理 34–42 ms（已降到 4 线程 + 关闭自旋，仍远高于 10 ms 目标）。
4. 消费端（钉钉 / 微信 / 腾讯会议）只验证过「能打开、能出画面」，没有长时间实测。
5. 软摄像头只有一种尺寸（当前 1920×1080），强行要 640×480 的软件会打不开。
6. `third_party\softcam` 是有本地改动的子模块，提交时注意别带进去。
7. **色彩滤镜的着色器不能写 `precision` 声明**：GPUPixel 在 Windows 走 GLSL 1.20，
   `precision highp float;` 是语法错误，而工厂函数**忽略编译失败**——整段 pass 被静默丢弃，
   表现成「滑块能拖但画面没变化」，很难查。改完一定要用 `--beauty-probe` 看数值。

## 9b. 性能：三个已经踩过并修掉的坑

这三个问题都会表现成「预览和推流一起卡」，排查时先看这里，别再从渲染链找：

1. **采集回调阻塞采集线程**（最狠的一个）
   `frameCallback` 里曾 `cvUiSlotFree.wait_for(150ms)` 等 UI 取走上一帧。
   采集线程一堵，摄像头读循环停住 → 驱动里堆帧 → 预览和推流**同步**卡，端到端延迟 90 ms。
   现在回调只做 `latest = std::move(f)`，最新帧覆盖旧的，永不等待。延迟降到 36 ms。

2. **Windows 定时器量化**
   `Sleep(8)` 实际睡 15.6 ms，`sleep_until(33ms)` 会变 46 ms —— UI 只有 39 fps，
   推送间隔抖动到 46 ms，消费端看来就是掉帧。用 `src/precise_sleep.h`
   （`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`）替代所有 Sleep。

3. **ONNX 自旋线程抢 CPU**
   `SetIntraOpNumThreads(8)` + 默认自旋，开美颜后 `BeautyEngine::Process` 从 7 ms 涨到 25 ms。
   改成 4 线程并 `session.intra_op.allow_spinning=0`，同时把提交给跟踪器的帧
   **先降到 640 宽再拷贝**（原来每 2 帧 memcpy 8 MB 全尺寸图）。

另外：预览纹理改成**只在有新帧时上传**（UI 60 Hz × 8 MB 的重复上传是纯浪费）。

诊断开关：`LOOP_TRACE=1` 打印每阶段耗时、`SOFTCAM_TRACE=1` 打印推送节奏与 repeats。

## 10. 别做的事

- 不要改 `kGpu111To468`（口红/腮红会回退）。
- 不要给 reshape 复用美妆表（§5，会毁容）。
- 不要在同一进程里重开摄像头（黑屏）。
- 不要在 `UpdateTexture` 里做 RGB/BGR 交换（现在是正确的）。
- 不要用驱动 fps 判断流畅度。
- 不要把 `onxxruntime.dll` / `models\` 从 POST_BUILD 拷贝里删掉。
- 不要把 `softcam` 工程改回 /MD（§6，干净机器上会丢摄像头）。
- 不要在 GPUPixel 的着色器里写 `precision` 声明（§9 第 7 条）。
- 不要在 `config.json` 里留 `*.bak` 之类的东西：`scripts/verify_dist.ps1` 会拦。
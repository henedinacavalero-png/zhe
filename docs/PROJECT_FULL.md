# 美颜虚拟摄像头（beauty_vcam）· 项目全量说明（交接版 v2）

> 面向接手者（人或 AI）。读完这一份即可掌握项目当前真实状态。
> 代码根目录：`C:\beauty_vcam_v1`　文档编码：UTF-8　更新：2026-11-27（阶段 2B 收尾后）

---

## 0. 一页速览

**它是什么**：Windows 桌面工具。打开本机（或外接 USB）摄像头，实时做美颜/画质处理，
再作为一台名为 `DirectShow Softcam` 的虚拟摄像头输出。任何使用 DirectShow 的客户端
（自研授课软件、OBS、Windows 相机）都能直接选中，无需改造客户端。纯本地、无联网、无账号。

**当前状态**：可日常使用。默认输出 **1920×1080 @30fps**（采集原尺寸），预览 + 推流均 30fps，
端到端延迟约 **85–95 ms**；默认画质为"原画"（不做美颜），点预设一键开启。

**技术栈**：C++17 / MSVC x64 / CMake / Media Foundation（默认采集）/ DirectShow（虚拟摄像头，
另有实验性采集后端）/ GPUPixel（GPU 美颜，本地源码编译）/ ImGui + D3D11（界面）。

**最快的自检**：

```bat
cd C:\beauty_vcam_v1
scripts\build_app.bat                       :: 0 error
dist\beauty_vcam.exe --self-test --seconds=10
dist\beauty_vcam.exe --list-formats         :: 摄像头原生能力
powershell -File scripts\verify_dist.ps1    :: 22/22
powershell -File scripts\verify_softcam.ps1 :: 7/7
```

---

## 1. 不可违反的硬约束

| # | 约束 | 原因 |
|---|---|---|
| 1 | 虚拟摄像头必须是 **DirectShow**，不能换 Media Foundation | 授课软件只枚举 DShow 设备 |
| 2 | 必须同时注册 **x86 + x64** 两版 `softcam.dll` | 两个注册表视图独立，只注册一版会有客户端看不到 |
| 3 | 主程序只能 **x64** | `gpupixel.dll` 与资源只有 x64；x86 仅用于虚拟摄像头 DLL |
| 4 | 送 softcam 的帧必须是 **packed / top-down / BGR / 3 字节每像素**，长度恰为 `3*w*h` | `scSendFrame` 的实现约定；DShow 侧自行翻成 bottom-up |
| 5 | 所有 GPUPixel GL 调用必须经它自己的上下文（调用 `SourceImage::Render()`），不能直接 `DoRender()` | 直接调用会在 `gpupixel.dll+0x12DA0` 空指针崩溃 |
| 6 | `CameraProps` 必须在 `IMFMediaSource` 释放**之前** Detach | 否则引用计数不归零，摄像头被锁死 |
| 7 | 虚拟摄像头同一时间只允许一个发送端 | `scCreateCamera` 第二次返回空 |
| 8 | 设备用**名字**记录，不要用索引 | DShow 与 MF 的枚举顺序不同（本机 DShow 的 0 号是 SplitCam） |
| 9 | 不要把"30fps"当成质量指标 | 本机摄像头会在低亮度补偿开启时**重复帧**凑 30fps，真实只有 ~3fps（见 §8） |

---

## 2. 架构

### 2.1 数据流

```
USB 摄像头
  │ Media Foundation SourceReader（默认）或 DirectShow SampleGrabber（实验）
  ▼
MfCapture / DShowCapture（采集线程）
  │ Frame{ BGRA, top-down, stride=w*4 }
  ├─ IFramePreprocessor（V2 抠图钩子，默认 passthrough；尚未接线）
  ▼
BeautyEngine（主线程）
  │ BGRA→RGBA（单趟，含镜像；裁切/翻转的 OutputTransform 结构已定义但**未接线**）
  │ SourceImage::CreateFromBuffer → BeautyFaceFilter → BrightnessFilter → SinkRawData
  │ 读回 RGBA（top-down）
  ├─ 预览：DX11 纹理 → ImGui::Image
  ▼
SoftcamSink（发送线程，定时 30fps 发最新帧）
  ▼
softcam.dll（共享内存）→ DirectShow 客户端
```

### 2.2 线程

| 线程 | 职责 | 要点 |
|---|---|---|
| 采集线程 | 读样本 → 拷进 `Frame` → 回调 | MF 用 MTA；DShow 回调在流线程；回调里有**反压**（等消费，不丢帧） |
| 主/UI 线程 | 取帧、跑美颜、推流、渲染 ImGui | 按 `1000/实际帧率` 定拍呈现（避免"来一批刷一批"） |
| 发送线程 | 每 `1000/fps` 毫秒发一次最新帧 | 无新帧就重发同一帧，客户端不会冻结 |
| GPUPixel 上下文线程 | 执行 `SyncRunWithContext` 队列 | 由库管理，外部不要 hold GL |

### 2.3 模块

```
src/main.cc                    入口、全部 CLI 模式、UI 主循环、自测/诊断、硬件策略
src/config.{h,cc}              config.json 读写（平铺键 + 原子写）
src/log.{h,cc}                 运行日志（共享读）
src/frame.h                    Frame + OutputTransform
src/frame_pipeline.h           IFramePreprocessor（V2 钩子）
src/capture/icapture_source.h  采集抽象 + CaptureConfig / NativeFormat / AppliedCapture
src/capture/mf_capture.{h,cc}  Media Foundation 后端（默认）+ 格式枚举 + 色彩属性
src/capture/dshow_capture.{h,cc} DirectShow 后端（实验，本机仅 2fps）+ DShowRawProbe
src/capture/capture_config.cc  枚举↔字符串、RecommendCaptureConfig
src/capture/camera_props.{h,cc} 18 项硬件属性（ProcAmp/CameraControl/KS）
src/capture/native_props.{h,cc} "请求打开驱动属性页"的共享标志
src/beauty/beauty_engine.{h,cc} GPUPixel 管线封装 + 参数映射
src/sender/softcam_sink.{h,cc}  DirectShow Softcam 发送端
src/ui/preview_window.{h,cc}    主窗口：D3D11 + ImGui（预览 + 控制面板 + 托盘）
src/tools/*.cpp                 enum_cam、reg_softcam、grab_cam、show_cam_props、set_cam_prop 等
```

---

## 3. 关键接口与数据契约

### 3.1 Frame / OutputTransform

```cpp
struct Frame { std::vector<uint8_t> data; int width, height, stride; PixelFormat format;
               int64_t timestampNs, captureTickMs; bool Valid(); };

struct OutputTransform { int cropX, cropY, cropW, cropH; bool mirror, flipV; int rotate; };
```

`OutputTransform` 已定义并挂在 `BeautyParams::xf`，**但 `BeautyEngine::Process` 还没使用**
（4:3 裁切/翻转尚未生效，见 §11）。

### 3.2 采集抽象

```cpp
enum class CaptureFormat { Auto, Mjpeg, Nv12, Yuy2, Rgb32 };
enum class ColorSpace { Auto, BT601, BT709 };
enum class ColorRange { Default, Limited, Full };

struct CaptureConfig { int width=960, height=720, fps=30;
                       CaptureFormat format=Auto; ColorSpace colorSpace=Auto;
                       ColorRange colorRange=Default; };

struct NativeFormat { int width, height; vector<int> fps; vector<CaptureFormat> formats; };
struct AppliedCapture { int width, height, fpsNum, fpsDen; CaptureFormat format;
                        bool fellBack; std::string note; };
```

`ICaptureSource`：`Start(idx, CaptureConfig, cb)` / `WaitReady` / `Stop` / `Width/Height` /
`DeviceName` / `LastError` / `Props()` / `Applied()`。
工厂在 `main.cc`：`CreateCaptureSource()` 按 `--capture-backend` 选择，**默认 MF**。

### 3.3 美颜参数与映射

```cpp
struct BeautyParams {
    float smooth = 0;    // 磨皮 0..10（默认 0 = 原画）
    float white = 0;     // 美白 0..10
    float brightness = 0;// -1..1
    bool  mirror = false;
    float sharpen = 0;   // 锐化补偿 0..10，仅 smooth>0 时生效
    bool  bypass = false;// "按住对比原画"
    OutputTransform xf;  // 预留
};
```

映射（`BeautyEngine` 静态函数，UI 与自测共用）：`smooth→(v/10)^1.5`、`white→v/20`、
`sharpen→v/10`。锐化在合成图上实测 **+42.8%（2 档）/ +121%（6 档）**，bypass 与原画
**逐像素一致（delta 0.0000）**。

预设（smooth/white/brightness/sharpen）：自然课堂 4/3/0/2、提气色 4.5/5/0.05/2.5、
逆光补光 3.5/3/0.15/3.0、原画 0/0/0/0。

### 3.4 推流

```cpp
bool SoftcamSink::Start(w, h, targetFps, err);   // w,h 必须是 4 的倍数
void SoftcamSink::Push(rgba, w, h);              // 非阻塞，RGBA→BGR 就地写槽
bool IsConnected(); const SoftcamStats& Stats(); // pushed/sent/dropped
```

- `scCreateCamera(w,h,0.0f)`：第三参 0 = 库内部不节流，由我们控制。
- 发送线程**定时**发送最新帧（没有新帧就重发），客户端不会冻结。
- 尺寸变化时必须 `Stop()` 后用新尺寸 `Start()`。

### 3.5 硬件属性（18 项）

优先级 `IAMVideoProcAmp → IAMCameraControl → IKsControl`；

| 分组 | 项 |
|---|---|
| ProcAmp（9） | 亮度、对比度、色调、饱和度、清晰度、伽马、白平衡(可自动)、逆光对比、增益 |
| KS ProcAmp（1） | 防闪烁（0=关/1=50Hz/2=60Hz） |
| CameraControl（7） | 曝光(可自动)、缩放、焦点、光圈、全景、倾斜、滚动 |
| KS CameraControl（1） | 低亮度补偿 |

- 写操作 50ms 节流、值未变跳过、**每次 Set 后读回**。
- `Attach(IUnknown* primary, IUnknown* secondary)`：MF 传 `IMFMediaSource*`，DShow 传
  采集 Filter + 采集引脚（不同驱动挂在不同对象上）。
- `ResetToDefault` / `ResetAll` 可用；主界面**不再自绘硬件面板**，改为打开驱动原生属性页。

### 3.6 config.json（平铺键）

```jsonc
{
  "device": "HP FHD Camera",     // 空 = 自动挑第一台"非虚拟"摄像头
  "width": 960, "height": 720, "fps": 30,   // 目前 width/height 即采集尺寸（4:3 裁切未接）
  "smooth": 0.0, "white": 0.0, "brightness": 0.0, "sharpen": 0.0,
  "mirror": false, "preset": "original",
  "push": true, "minimized": false,
  "hw.HP FHD Camera.gain": "0,m"             // 平铺键：值,a=自动/m=手动
}
```

规则：只有存在 `hw.` 键时才在启动/切摄像头后下发硬件参数；无 `hw.` 键完全不动硬件。
保存用临时文件 + `MoveFileEx(WRITE_THROUGH)`。`width<160||height<120→960×720`，`fps` 越界→30。

---

## 4. 构建

| 组件 | 版本 |
|---|---|
| CMake | 4.4.4 |
| Visual Studio | 2022 Build Tools（MSVC 14.44 / MSBuild 17.14） |
| Windows SDK | 10.0.26100 |

`scripts\build_app.bat`：必要时先编 GPUPixel（`-DGPUPIXEL_ENABLE_FACE_DETECTOR=OFF
-DCMAKE_POLICY_VERSION_MINIMUM=3.5`），再编主程序，POST_BUILD 自动拷 `gpupixel.dll`、
`softcam.dll`、`res\`。

链接要点：`/utf-8 /MAP`，并 **`/DELAYLOAD:gpupixel.dll /DELAYLOAD:softcam.dll
/DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll /DELAYLOAD:mf.dll`**。
原因：这些 DLL 静态加载会把同进程 DirectShow 采集从 30fps 压到 2fps（实测）。

---

## 5. 命令行全表

| 参数 | 作用 | 退出码 |
|---|---|---|
| `--list-devices` | 列出采集设备 | 0 |
| `--list-formats` | 列出原生分辨率/帧率/格式，并给推荐 | 0 |
| `--dump-cam-props [--verify-effects]` | 打印 18 项硬件属性；后者做帧差探测 | 0 |
| `--test-cam-props` | 读→写→读回→恢复→再读回 | 0/2/3 |
| `--self-test [--seconds=N]` | 无窗口：采集+美颜+推流 N 秒，判定 fps/p95/内存 | 0/3/1/2 |
| `--capture-cadence [--size=WxH]` | 打印到达间隔 + **unique fps**（真实变化帧率） | 0 |
| `--capture-check --seconds=N` | 单会话稳态帧率，≥24 判 PASS | 0/3/2 |
| `--test-capture-modes` | 三种模式各起**子进程**验证（本机不支持同进程重开） | 0/3 |
| `--color-probe` | 比较 default/limited/full 的黑白位 | 0/2 |
| `--beauty-probe` | 合成图跑真实管线，量化磨皮/锐化/bypass | 0/3 |
| `--config-probe` | config 存读往返（含怪异设备名） | 0/1 |
| `--snapshot=<bmp>` | 处理 20 帧后存 BMP 退出 | 0 |
| `--size=WxH` `--device=N` `--cap-format=` `--color-space=` `--color-range=` | 覆盖采集设置 | — |
| `--smooth= --white= --bright= --sharpen= --mirror --preset=` | 覆盖美颜 | — |
| `--no-push` `--minimized` | 不推流 / 托盘启动 | — |
| `--capture-backend=mf\|dshow` | 采集后端（默认 mf） | — |
| `--hw-panel` / `--native-props` | 启动即打开**驱动的原生属性页** | — |
| `--dshow-raw` | 诊断：进程内最小 DShow 图（当前会挂起，保留排查） | — |

环境变量（诊断）：`BEAUTY_VCAM_NO_PROPS`、`BEAUTY_VCAM_NO_NATIVE_TYPE`、
`BEAUTY_VCAM_CAPTURE_ONLY`、`BEAUTY_DSHOW_SETFORMAT`、`BEAUTY_DSHOW_NO_COPY`、
`BEAUTY_PREVIEW_SWAP`（预览 R/B 交换，默认关）。

---

## 6. 硬件设置：用驱动的原生属性页

主窗口 **「画面调整…」** → 启动 `tools\show_cam_props.exe`（独立进程）打开
`ISpecifyPropertyPages` + `OleCreatePropertyFrame`，即系统里那个 `HP FHD Camera 属性`。

- 为什么用独立进程：在本进程内调用时，摄像头被 MF 占着，对话框一闪而过。
- 关闭后回到我们界面会**重新读取**硬件值（打开面板时刷新一次）。
- 自绘硬件窗口已删除（`src/ui/hardware_window.*` 不在仓库中）。
- `焦点`/`光圈` 在驱动里就没有（`GetRange` 返回 `0x80070490`），原生页上也是灰的。
- `缩放/全景/倾斜/滚动` 驱动声明支持、可写，但本机像素对比**未见画面变化**，界面标注 `?`。

---

## 7. 采集后端现状

| 后端 | 本机结果 | 说明 |
|---|---|---|
| Media Foundation | **30fps**，但每 ~500ms 交付一批 15 帧 | 默认；UI 按 1/30s 定拍呈现，因此观感流畅 |
| DirectShow（`--capture-backend=dshow`） | **2fps** | 代码完整（枚举/取帧/属性），本机不可用 |
| SplitCam 虚拟摄像头 | 均匀 30fps | 软件重发，不是实体设备（曾误判为 DShow 很快） |

`EffectiveFps()`：推流节奏、预览定拍、状态行都用**协商到的实际帧率**，
所以换一台 60fps 摄像头会自动按 60 跑（本机硬件最高 30，枚举结果只有 15/30）。

---

## 8. 关键坑与已解决证据（务必先读）

| # | 现象 | 根因 | 处理 |
|---|---|---|---|
| 1 | 画面一帧一帧、且惨白 | **低亮度补偿开启** → 曝光 0.3s → 真实 3fps（60 帧里只有 6 帧不同），亮度 248 | 启动/切摄像头自动关闭低亮度补偿并写日志（`ApplyFrameRateSafeDefaults`） |
| 2 | 关掉后仍偏暗/偏色 | 测试残留：`gain=4`、手动曝光、**config 里写了手动白平衡 4000K** | 恢复出厂 + 清理 config 的 hw 键；白平衡/曝光改回自动 |
| 3 | 采集 2fps | `gpupixel.dll` / `softcam.dll` 静态加载 | 全部改 `/DELAYLOAD`，恢复 30fps |
| 4 | 同进程关摄像头再开黑屏 | 本机 UVC 不允许多次 open/close：重开只收到一批 16 帧 | 已知限制；UI 上的分辨率/帧率改动**不做实时重开**（2C 方案里待定） |
| 5 | 虚拟摄像头在批间冻结 | 发送线程只在有新帧时发送 | 改为**定时**发送最新帧 |
| 6 | 抓帧丢一半 | 只保留最新帧 | 回调加**反压**，等待消费而不是覆盖 |
| 7 | `SourceRawData` 崩溃 `0xC0000005 @ gpupixel.dll+0x12DA0` | 上游 `Filter::DoRender` 空 program | 改用每帧 `SourceImage::CreateFromBuffer` |
| 8 | 快照上下颠倒 | GPUPixel 读回是 top-down（不是 GL bottom-up） | BMP 写反行序；推流**不翻转** |
| 9 | 启动即崩（早期） | 发送线程 swap 把生产槽换成空 vector | 两个满尺寸缓冲交换 |
| 10 | 注册后客户端看不到 | 只注册了一个注册表视图 | 双架构注册（x64+x86） |
| 11 | 交互式桌面上找不到窗口 | `Start-Process` 子进程不在交互桌面 | 用 WMI `Win32_Process.Create` 启动 |
| 12 | `verify_softcam` 从 dist 安装后误报 | 脚本写死 build 路径 | 改为校验"路径存在 + 架构正确" |

**测帧率的正确方法**：看 `--capture-cadence` 的 **unique frames**，不要看驱动上报的 fps。

---

## 9. 性能基线（本机 HP FHD Camera + AMD 核显）

| 指标 | 值 |
|---|---|
| 输出 | 1920×1080（采集原尺寸）@30 |
| 帧率 | 29.8–30.3 fps（unique 60/60） |
| 单帧处理 | p50 ≈10–12 ms，p95 ≈13 ms（1080p） |
| 端到端 lag | **84–95 ms**（`[STAT] lag=`，不含设备自身延迟） |
| 内存 | 稳定后 380–400 MB（1080p 缓冲较大），steady 增量 ≈0 |
| CPU | ≈1% 单核 |
| 送帧 | pushed≈sent，dropped=0 |

---

## 10. 验证矩阵

| 目的 | 命令 | 期望 |
|---|---|---|
| 编译 | `scripts\build_app.bat` | 退出码 0 |
| 打包 | `scripts\make_dist.bat` | 退出码 0 |
| 包完整性 | `powershell -File scripts\verify_dist.ps1` | `22/22` |
| 驱动注册 | `powershell -File scripts\verify_softcam.ps1` | `7/7` |
| 端到端 | `dist\beauty_vcam.exe --self-test --seconds=10` | `RESULT: PASS` |
| 真实帧率 | `--capture-cadence --size=1920x1080` | `unique frames` ≈ 30/s |
| 画质链路 | `--beauty-probe` | `sharpen recovery` 正值 |
| 配置 | `--config-probe` | `PASS (0 mismatch)` |
| 硬件读写 | `--test-cam-props` | 每项 PASS + auto/manual PASS |
| 环回 | 先启动主程序，再 `build\app\Release\grab_cam.exe out.bmp 3000 1920 1080` | 帧字节数 = 1920*1080*3 |

---

## 11. 已知限制与未完成项

1. **4:3 高清裁切未实现**：`OutputTransform` 结构已定义、`BeautyParams::xf` 已挂，但
   `BeautyEngine::Process` 没用它；现在按采集原尺寸（16:9）输出。
2. **浅色现代 UI（阶段 2C）未开始**：仍是暗色 ImGui + 底部面板；`STAGE2C_PLAN.md` 有完整方案。
3. **分辨率/帧率/采集格式不能实时改**：同进程重开会黑屏（限制 4），需"保存后重启"。
4. **这台摄像头最高 30fps**（枚举只有 15/30）；代码已按设备实际帧率运行，换 60fps 设备即可。
5. **预览偏色未闭环**：同一帧的 BMP 快照人脸 `R-B=+37`（正常，Windows 相机 +21），
   屏幕预览测得 `R-B≈-46`（偏蓝）。两条路径一个 raw 拷贝、一个写 BMP 时交换，结论矛盾，
   需要受控纯色测试才能定论。**当前代码保持 raw 拷贝**（`BEAUTY_PREVIEW_SWAP` 可 A/B）。
6. **瘦脸/大眼/AI 抠图**：V2。Windows 上无可用人脸库（见 §12）。
7. **DShow 采集后端**：本机 2fps，代码保留但默认不用。
8. **多实例**：虚拟摄像头单实例，第二个实例 `softcam init failed`。

---

## 12. 为什么瘦脸/大眼做不了（V2 才可能）

- `mars-face-kit` 没有任何 Windows 二进制（v1.3.1/v1.3.0/v1.2.4 全 404）。
- 官方预编译 `gpupixel.dll` 的 910 个导出里**没有** `FaceDetector::Create/Detect`。
- 唯一带人脸检测的 v1.2.x.8 是 **MinGW ABI**（`_ZN8gpupixel…` + `libgpupixel.dll.a`），MSVC 无法链接。

---

## 13. 排障速查

```
客户端看不到 DirectShow Softcam
 ├─ verify_softcam.ps1 7/7？
 ├─ 客户端重启过吗（只在启动时枚举）
 └─ 重启系统（DShow 列表有缓存）
画面一帧一帧 / 惨白
 ├─ --capture-cadence 看 unique frames：≈3 说明低亮度补偿开着
 └─ --dump-cam-props 看 gain/exposure/white_balance 是否被改
画面偏暗
 ├─ exposure 是否被设成 -8（范围 -8..0，越负越暗）
 └─ gain 是否为 0 且环境很暗
改了分辨率后黑屏
 └─ 已知限制：本机不支持同进程重开，重启程序
打包失败 softcam.dll 被占用
 └─ 已处理：make_dist 对相同内容跳过、被占用仅告警
```

---

## 14. 部署（机房）

`dist\`（22 项校验）：`beauty_vcam.exe`、`gpupixel.dll`、`softcam.dll`、VC 运行时三件套、
`res\`、`config.json`、`install.bat`、`uninstall.bat`、`README.txt`、
`softcam\x64| x86\softcam.dll`、`tools\reg_softcam_x64|x86.exe`、`tools\show_cam_props.exe`。

1. 整个 `dist\` 拷到目标机；**移动位置后必须重跑 `install.bat`**（注册表是绝对路径）。
2. 管理员运行 `install.bat`：注册双架构驱动 + 可选开机自启（带 `--minimized`）。
3. 双击 `beauty_vcam.exe`，客户端选 `DirectShow Softcam`。

---

## 15. 给接手 AI 的操作须知

**先读**：本文件 → `src/main.cc`（流程与模式）→ `src/beauty/beauty_engine.cc`（画质链）→
`src/sender/softcam_sink.cc`（帧契约）→ `src/ui/preview_window.cc`（界面）。

**改动禁区**：
- 不要换掉 DirectShow 虚拟摄像头；不要动 `scSendFrame` 的帧格式/方向。
- 不要绕过 `CameraProps` 的 attach/detach 顺序。
- 不要在 GPUPixel 上下文之外调 GL。
- 不要恢复 `/DELAYLOAD` 之前的链接方式（会让采集掉到 2fps）。
- **不要用驱动上报的 fps 判断流畅度**，用 `--capture-cadence` 的 unique frames。
- 硬件属性测试后必须还原（亮度0/对比度32/色调0/饱和度64/清晰度0/伽马100/白平衡自动/
  逆光0/增益0/防闪烁60Hz/低亮度补偿0/曝光自动），否则会被误判成代码 bug。

**改完必须跑**：`build_app.bat` → `--self-test` → `--capture-cadence`（unique fps）→
`verify_dist`（若动 dist）→ 环回抓帧看画面。

**编码**：源码与本文档 UTF-8；`scripts\dist_readme.txt` 为 GBK（cmd `type` 用）。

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

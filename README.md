# beauty_vcam（清颜相机）

Windows 平台本地实时美颜虚拟摄像头（C++17 / OpenGL / DirectX 11 / ONNX Runtime / DirectShow）。

采集物理 USB 摄像头视频流，经本地 AI 人脸追踪与人像分割、多 Pass OpenGL GPU 着色器管线处理后，以标准 DirectShow 虚拟摄像头设备（`DirectShow Softcam`）输出给第三方会议、直播或录屏软件。纯本地离线运行，无联网依赖、无账号登录。

---

## 技术架构与渲染管线

渲染与界面严格隔离：美颜管线运行于独立隐藏 OpenGL 上下文（GPUPixel），主界面与预览窗口使用 DirectX 11 + Dear ImGui，避免 GL/DX 上下文竞争。

```text
USB Camera (MF 6-tier fallback / DirectShow fallback)
   │  BGRA 1080p@30fps
   ▼
[Async AI Workers — ONNX Runtime (Delay-Loaded)]
   ├─ FaceTracker: YuNet + MediaPipe 468-pt FaceMesh (Bilinear ROI, One-Euro stabilized, warped sync)
   └─ PersonSegmenter: MediaPipe Selfie 256p (~3-4ms) / RVM MobileNetV3 448p (~15-20ms)
   │
   ▼
[OpenGL GPU Filter Chain (GLSL 1.20)]
   1. TransformFilter        — BGRA->RGBA GPU swizzle, zoom/pan/mirror/flip/rotate, 4:3 / 9:16
   2. ChromaKeyFilter        — AI portrait matting (JBU upsample) / YCbCr chroma key / bokeh blur
   3. FaceWarpFilter         — 256x144 16-bit dense displacement map, 7-zone sculpt + glasses guard
   4. FreqSkinFilter         — single-pass frequency-separation smooth + high-freq texture retention
   5. NaturalMakeupFilter    — 468-pt aligned lip/eyeshadow/aegyo-sal/contacts/blush/contour/brow/teeth
   6. ColorEffectFilter      — portrait light, tone styles, trilinear .cube 3D LUT, optional auto-WB/WDR
   7. AnimatedFxFilter       — 468-pt face-anchored transparent PNG stickers
   │
   ▼
SinkRawData (RGBA readback) + SSSE3 RGBA->BGR24
   ├─▶ DirectShow Softcam (x64 + x86 COM filter, 16:9 or native 1080x1920 9:16)
   └─▶ DX11 Preview Window + Always-on-top Mini Popup (ImGui)
```

---

## 核心特性

- **视频采集与设备兼容**
  - 支持 `1920×1080@30fps` 与 `1280×720@30fps`，内置 6 档 Media Foundation 格式协商回退与 DirectShow 兜底，支持 USB 热插拔与 2 秒自动重连。
  - 原厂硬件参数通过独立 UTF-16 静态 CRT 辅助进程（`tools\show_cam_props.exe`）唤起系统原生驱动属性页，避免软件直接写 UVC 寄存器与外接摄像头驱动冲突。
  - `gpupixel.dll`、`softcam.dll`、`onnxruntime.dll`、`mf*.dll` 均采用 `/DELAYLOAD` 延迟加载，降低进程启动与摄像头初始化干扰。
- **GPU 人像美颜与五官精修**
  - **高低频分离美肤**：单 Pass 实现低频肤色均匀化与高频皮肤质感保留，辅以美白、锐化、红润、祛黑眼圈与淡化法令纹。
  - **稠密位移场五官整形**：基于 `256×144` 16-bit 位移场贴图实现 `O(1)` 亚像素采样形变，结合双线性 FaceMesh ROI 采样与 One-Euro 抗抖滤波，涵盖比例、脸型、眼睛、鼻子、嘴巴、眉毛及其他 7 大类（含单侧微调与眼镜防畸变保护），四边严格锁定零背景拉扯，并将形变后 468 点坐标同步至下游美妆与贴纸管线。
- **468 点对齐美妆与面部贴纸**
  - 美妆支持 6 套一键主题搭配及单项微调（8 色号 × 3 质感口红、6 色系双层眼影、卧蚕、4 色虹膜美瞳、亮眼、4 风格腮红、立体修容与鼻梁高光、4 色雾眉、美牙）。
  - 面部贴纸内置 12 款透明 PNG，按头顶/眼部/脸颊自动锚定并跟随头部旋转，支持自定义导入并持久化至 `stickers\`。
- **调色、3D LUT 与智能抠图**
  - 内置 10 套人像风格调色与专业光影/色彩参数，支持实时解析并渲染标准 `.cube` 3D LUT；提供按需开启的纯 GPU 自动白平衡与背光 WDR 校准。
  - 抠图支持无绿幕 AI 前景分割（流畅 256p / RVM 时序 448p 双引擎）与绿/蓝幕色度键（吸管取色、溢色抑制），背景支持纯色、前景感知背景虚化及自定义图片（导入自动持久化至 `backgrounds\`）。
- **虚拟摄像头输出与工程化细节**
  - 支持 `16:9` 横屏、`4:3` 裁切及 `9:16` 竖屏（支持原生 `1080×1920` 竖屏流与 `16:9` 兼容黑边模式）。
  - 首次启动自动免管理员完成 `HKCU` 32/64 位 Softcam COM 注册（另提供 `install.bat /S` 静默系统级注册脚本）；支持默认「场景1」自动拉起首个物理摄像头与轻美颜预设、参数防抖自动保存、界面内免管理员开机自启开关、多场景 JSON 管理、图层树独立开关、托盘后台常驻及单实例唤醒。

---

## 快速使用（预编译绿色包）

> 仓库仅包含源码与构建脚本，可执行文件发布在 [Releases](../../releases)。

1. 前往 [Releases](../../releases) 下载最新的 `beauty_vcam_runtime_win64.zip`（约 22.5 MB，内含 MSVC 运行库与全部 ONNX 模型）。
2. 解压至任意目录（支持中文路径），直接运行 `清颜相机\beauty_vcam.exe`。
3. 在目标视频软件（OBS、会议软件、直播工具等）的摄像头列表中选择 **`DirectShow Softcam`**。

**运行环境**：Windows 10 (1809+) / Windows 11 x64，支持 OpenGL 2.1+ 的显卡驱动，无需管理员权限与额外运行库。  
*注：若目标视频软件以“管理员身份”运行，需以管理员身份执行一次包内 `install.bat` 完成 `HKLM` 注册；可通过 `uninstall.bat` 卸载。*

---

## 从源码构建

需要 **Visual Studio 2022 (MSVC x64/x86 工具链)** 与 **CMake >= 3.16**，完整说明见 [docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md)。

```powershell
git clone https://github.com/henedinacavalero-png/zhe.git beauty_vcam
cd beauty_vcam

# 1. 拉取 ONNX Runtime 与 AI 模型权重
powershell -ExecutionPolicy Bypass -File scripts\fetch_models.ps1

# 2. 按 third_party\PINS.txt 准备 gpupixel 与 softcam 源码后依次编译
scripts\build_softcam.bat    # 编译 x64 + x86 静态 CRT 虚拟摄像头驱动
scripts\build_app.bat        # 编译 gpupixel、beauty_vcam.exe 与 show_cam_props.exe
scripts\make_dist.bat        # 组装便携发布目录 dist\

# 3. 完整性与 PE 依赖校验
powershell -ExecutionPolicy Bypass -File scripts\verify_dist.ps1
```

### 内置 CLI 诊断与回归测试

`beauty_vcam.exe` 虽为 `/SUBSYSTEM:WINDOWS`（无黑框），仍支持命令行回归探针：

```powershell
beauty_vcam.exe --config-probe             # 校验 config.json 与场景预设全字段读写一致性
beauty_vcam.exe --beauty-probe             # 离线合成测试图校验全部 GPU 着色器、3D LUT、AI 抠图与形变管线
beauty_vcam.exe --self-test --seconds=10   # 真实摄像头 10 秒端到端采集 + 渲染 + 推流压测
```

---

## 目录结构

| 目录 | 说明 |
|---|---|
| `src/capture/` | Media Foundation / DirectShow 采集、设备枚举、UTF-16 原厂属性页调用 |
| `src/face/` | ONNX Runtime 异步推理线程（YuNet 人脸检测、468 点关键点、Selfie / RVM 人像分割） |
| `src/beauty/` | OpenGL 多 Pass 滤镜链（变换、抠图、16-bit 位移场、高低频磨皮、美妆、调色/LUT、贴纸） |
| `src/sender/` | DirectShow Softcam 虚拟摄像头推流封装与 SSSE3 像素格式转换 |
| `src/ui/` | DirectX 11 + Dear ImGui 四区工作台、悬浮预览窗与主题控件 |
| `src/tools/` | `show_cam_props.cpp`（静态 CRT 独立驱动属性页工具） |
| `models/` | ONNX 模型权重（YuNet / FaceMesh 468 / Selfie Segmentation / RVM MobileNetV3） |
| `luts/` `backgrounds/` `stickers/` | 内置及用户导入的 `.cube` LUT、虚拟背景与面部贴纸资源 |
| `scripts/` | 依赖获取、构建、COM 注册、打包与发布校验脚本 |
| `docs/` | 构建指南、架构交接文档与阶段开发记录 |

---

## 已知限制

- 虚拟摄像头单次运行仅暴露当前采集/竖屏输出一种分辨率格式，极少数强制要求 `640×480` 的旧软件可能无法协商连接。
- 切换采集分辨率（1080p / 720p）需重启进程生效（规避部分 UVC 驱动同进程重开黑屏问题）。
- 单实例互斥运行，重复启动会自动唤醒已有窗口。

更多实现细节见 [docs/AI_BRIEF.md](docs/AI_BRIEF.md) 与 [docs/HANDOVER.md](docs/HANDOVER.md)。

---

## 许可与致谢

本项目自研代码许可见 [NOTICE.md](NOTICE.md)。项目使用了以下开源组件：
- [GPUPixel](https://github.com/pixpark/gpupixel) (MIT)
- [DirectShow Softcam](https://github.com/tshino/softcam) (MIT)
- [ONNX Runtime](https://github.com/microsoft/onnxruntime) (MIT)
- [Dear ImGui](https://github.com/ocornut/imgui) (MIT)
- YuNet (MIT) / MediaPipe FaceMesh & Selfie Segmentation (Apache-2.0) / Robust Video Matting (GPL/research weights, see model notice)

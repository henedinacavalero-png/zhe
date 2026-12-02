# 清颜相机 · beauty_vcam

Windows 上的**美颜虚拟摄像头**：采集本机 USB 摄像头 → GPU 美颜（磨皮 / 美白 / 红润 / 阴影补光 / 柔光 / 色温 / 风格调色）→ 以 **DirectShow 虚拟摄像头** 形式输出，供自研授课软件等第三方程序直接选择使用。

> **仓库里只有源码，没有可执行文件。** 只想用的话，请走下面的「方式一」。

---

## 方式一：只想用（绿色免装 · 打开即推流）

1. 到 [Releases](../../releases) 下载 **`beauty_vcam_runtime_win64.zip`**（约 22 MB，内置 RVM 发丝级高清人像抠图模型）
2. 解压到任意目录（**支持中文路径与 U 盘**，例如 `桌面\清颜相机`）
3. **直接双击 `beauty_vcam.exe`** 即可开启美颜并推流！（首次启动会自动免管理员完成 32/64 位虚拟摄像头用户级注册，无需弹窗、无需运行 `install.bat`）
4. 在授课软件 / YY / OBS / 腾讯会议的摄像头列表里选 **`DirectShow Softcam`** 即可

> 仅当目标直播软件本身被人为右键「以管理员身份运行」时，才需右键 `install.bat` → 以管理员身份运行一次；随时可用 `uninstall.bat` 彻底卸载驱动注册。

### 运行环境要求

| 需要 | 说明 |
|---|---|
| Windows 10 1809+ / Windows 11 | UCRT 是系统组件，64 位系统 |
| 显卡驱动正常 | 美颜走 OpenGL，全新装机只有「Microsoft 基本显示适配器」时可能起不来 |
| 管理员权限 | **不需要**（双击自动完成用户级 32/64 位 COM 注册） |

**不需要**：.NET、VC++ 可再发行包、Python、Node、任何联网下载。
MSVC 运行库（`msvcp140*.dll`、`vcruntime140*.dll`）和 4 个 ONNX 模型（YuNet + FaceMesh 468 + MediaPipe Selfie Segmentation + RVM MobileNetV3 发丝级时序抠图）都已在包内。

---

## 方式二：要改代码

需要 **VS 2022 C++ 工具链 + CMake**，详细步骤见 **[docs/BUILD_FROM_SOURCE.md](docs/BUILD_FROM_SOURCE.md)**。

```powershell
# 概览（完整说明见文档）
git clone https://github.com/henedinacavalero-png/zhe.git beauty_vcam
cd beauty_vcam
powershell -ExecutionPolicy Bypass -File scripts\fetch_models.ps1   # 下载 ONNX Runtime + 模型
# 按 PINS.txt 克隆 gpupixel / softcam 到 third_party\
scripts\build_softcam.bat    # x64 + x86 虚拟摄像头
scripts\build_app.bat        # 主程序
scripts\make_dist.bat        # 打绿色包
```

---

## 仓库结构

| 目录 | 内容 |
|---|---|
| `src/` | 全部源码：采集（MF）、人脸（ONNX 468 点）、美颜（GPUPixel + 自研滤镜）、推流（Softcam）、UI（ImGui/D3D11） |
| `models/` | YuNet 人脸检测 + MediaPipe 468 点关键点 + MediaPipe 人像分割（ONNX，随仓库提供） |
| `scripts/` | 构建、依赖获取、注册、打包、验收脚本 |
| `docs/` | 交接文档、踩坑记录、本项目的已知限制 |
| `third_party/` | 第三方依赖的 commit 记录（源码不入库，见 `PINS.txt`） |

---

## 当前能力（v4.1）

- **1920×1080 @ 30fps** 稳定输出（首段 GPU `.bgra` 零拷贝通道翻转 + 单 Pass 高低频磨皮 + SSSE3 SIMD 推流转换，显著降低 CPU 与核显占用）
- **四区演播工作台 & 精细视觉打磨**：启动默认进入 `场景1` 且不自动调用摄像头，点击添加弹出**现代居中卡片式摄像头选择器**（物理摄像头优先分组 + `物理`/`虚拟` 标签 + 一键刷新，USB 断线每 2 秒自动重连）；全站统一精确字形居中排版与全符号字库（①②③/↔ 等零乱码）、矢量折叠箭头与操作图标、纤细现代滚动条；场景支持**新建空白默认 / 复制当前 / 重命名 / 导入导出 / `Alt+1~5` 秒切**；左侧实时效果图层树支持点击跳转、眼睛临时静音、`×` 一键归零；支持 `Ctrl+滚轮` 滑块微调、双击恢复真实默认值、顶部非打扰式画面光线/帧率健康提醒
- **GPU 高低频分离磨皮 & 独立美妆**：自研单 Pass 高低频分离美肤引擎（低频匀色去瑕 + **质感保留**完整保留自然微纹理、睫毛与镜框白板字迹，彻底告别塑料假面与锐化黑边）；独立 `美妆` 抽屉含 5 套一键妆容预设、4 色号上眼睑眼影、6 色号精准口红、3 风格腮红、画眉、亮眼、美牙；克制型五官微调保护圆金属眼镜框与白板直线不弯
- **双引擎无绿幕 AI 抠图**：独立 `抠图` 抽屉提供 **流畅模式（MediaPipe 256p，~3–4ms）** 与 **发丝高清模式（RVM MobileNetV3 时序循环 448p，~17–23ms，碎发/细镜框/肩领丝滑稳定）** 双引擎自由切换，外加绿/蓝幕模式、5 种纯色演播背景、虚拟图片及前景感知单反级背景虚化
- **表情触发、12 款高清贴纸与 GPU 氛围动画**：468 点微表情实时触发（微笑/张嘴/眨眼/挑眉）+ **12 款高清透明 PNG 面部贴纸**（2 列实景缩略图网格预览 + 头顶/眼部/脸颊智能多部位锚点自动贴合 + 自定义导入）+ 6 套纯 GPU 实时全屏氛围动效
- **真 9:16 原生竖屏推流与绿色免装**：支持 **`1080×1920` 真竖屏原生虚拟摄像头输出**（无黑边满像素直推抖音直播伴侣 / 视频号 / OBS）及 `16:9` 兼容黑边模式；免管理员自动注册 32/64 位虚拟摄像头（解压双击即推流）、悬浮置顶小窗、一键 1080p PNG 拍照、分屏对比与单实例唤醒

## 已知限制

- 虚拟摄像头只有输出分辨率一种格式，个别只接受 640×480 的程序可能连不上
- 同一时间只能运行一个实例（再次双击自动唤醒已打开窗口）
- 分辨率 / 帧率改动需重启程序（同进程重开摄像头会黑屏，这是 UVC 设备特性）

细节见 [docs/AI_BRIEF.md](docs/AI_BRIEF.md) 与 [docs/HANDOVER.md](docs/HANDOVER.md)。

---

## 许可

本项目代码见仓库 `NOTICE.md`。第三方组件：GPUPixel（MIT）、ONNX Runtime（MIT）、YuNet（MIT）、MediaPipe Face Mesh & Selfie Segmentation 权重（Apache-2.0）、ImGui（MIT）。

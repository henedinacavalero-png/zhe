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

## 当前能力（v5.0）

- **1920×1080 @ 30fps** 稳定输出（首段 GPU `.bgra` 零拷贝通道翻转 + 单 Pass 高低频磨皮 + SSSE3 SIMD 推流转换，显著降低 CPU 与核显占用）；内置 **6 档 Media Foundation 兼容阶梯 + DirectShow 自动回退**，跨电脑外接罗技 C930c 等摄像头即插即用
- **原厂硬件属性页直达（零驱动冲突）**：右侧 `硬件` 按钮采用原生 UTF-16 `CreateProcessW`/`wmain` 直接唤起当前摄像头的 Windows 系统原厂驱动属性页（全面兼容中文名罗技 C930c 等外接设备，软件不再干预外接摄像头底层 UVC 寄存器，彻底杜绝参数冲突）；并在 `滤镜 → 专业调色` 内置纯 GPU「智能画面校准」按需一键提亮校色
- **全新 GPU 16-bit 稠密位移场五官整形引擎（对标 YY 7 大类）**：彻底取代旧 6 圆推拉公式，升级为 `160×90` 16-bit 位移场贴图 + `O(1)` 实时 GPU 采样，支持 **比例（头包脸/高颅顶/宽颅顶/三庭）· 脸型（颧骨/下颌骨/V脸/窄脸等）· 眼睛（大眼/眼高宽距位/眼倾斜/内外眼角/眼睑下至）· 鼻子 · 嘴巴（含上下丰唇/微笑唇）· 眉毛 · 其他** 共 **40 项主滑块 + 22 项左右单边/上下唇独立微调**，自带 **眼镜防畸变保护**、四边背景严格零拉扯，且自动向美妆与贴纸同步变形后 468 点坐标防止错位
- **四区演播工作台 & 高清直播边框水印**：启动默认进入 `场景1` 且不自动调用摄像头，点击添加弹出**现代居中卡片式摄像头选择器**（物理摄像头优先分组 + `物理`/`虚拟` 标签 + 一键刷新，USB 断线每 2 秒自动重连）；`画面 → 边框水印` 全新内置 **6 款 1920×1080 透明高清直播装饰边框**（录影机 REC / 金边演播室 / 课堂铭牌 / 拍立得白框 / 梦幻星光 / 科技霓虹切角）+ 2 列 16:9 实景缩略图网格与四角 Logo 水印
- **GPU 高低频分离磨皮 & 独立美妆**：自研单 Pass 高低频分离美肤引擎（低频匀色去瑕 + **质感保留**完整保留自然微纹理、睫毛与镜框白板字迹，彻底告别塑料假面与锐化黑边）；独立 `美妆` 抽屉含 5 套一键妆容预设、4 色号上眼睑眼影、6 色号精准口红、3 风格腮红、画眉、亮眼、美牙
- **双引擎无绿幕 AI 抠图**：独立 `抠图` 抽屉提供 **流畅模式（MediaPipe 256p，~3–4ms）** 与 **发丝高清模式（RVM MobileNetV3 时序循环 448p，~17–23ms，碎发/细镜框/肩领丝滑稳定）** 双引擎自由切换，外加绿/蓝幕模式、5 种纯色演播背景、虚拟图片及前景感知单反级背景虚化
- **12 款高清透明面部贴纸与 GPU 氛围动画**：独立 `贴纸` 抽屉内置 **12 款高清透明 PNG 面部/头饰贴纸**（2 列实景缩略图网格预览 + 468 点头顶/眼部/脸颊智能多部位锚点自动贴合 + 自定义导入）+ 6 套纯 GPU 实时全屏氛围动效
- **真 9:16 原生竖屏推流与绿色免装**：支持 **`1080×1920` 真竖屏原生虚拟摄像头输出**（无黑边满像素直推抖音直播伴侣 / 视频号 / OBS）及 `16:9` 兼容黑边模式；免管理员自动注册 32/64 位虚拟摄像头（解压双击即推流）、悬浮置顶小窗、一键 1080p PNG 拍照、分屏对比与单实例唤醒

## 已知限制

- 虚拟摄像头只有输出分辨率一种格式，个别只接受 640×480 的程序可能连不上
- 同一时间只能运行一个实例（再次双击自动唤醒已打开窗口）
- 分辨率 / 帧率改动需重启程序（同进程重开摄像头会黑屏，这是 UVC 设备特性）

细节见 [docs/AI_BRIEF.md](docs/AI_BRIEF.md) 与 [docs/HANDOVER.md](docs/HANDOVER.md)。

---

## 许可

本项目代码见仓库 `NOTICE.md`。第三方组件：GPUPixel（MIT）、ONNX Runtime（MIT）、YuNet（MIT）、MediaPipe Face Mesh & Selfie Segmentation 权重（Apache-2.0）、ImGui（MIT）。

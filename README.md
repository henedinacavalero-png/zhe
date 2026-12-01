# 清颜相机 · beauty_vcam

Windows 上的**美颜虚拟摄像头**：采集本机 USB 摄像头 → GPU 美颜（磨皮 / 美白 / 红润 / 阴影补光 / 柔光 / 色温 / 风格调色）→ 以 **DirectShow 虚拟摄像头** 形式输出，供自研授课软件等第三方程序直接选择使用。

> **仓库里只有源码，没有可执行文件。** 只想用的话，请走下面的「方式一」。

---

## 方式一：只想用（绿色免装 · 打开即推流）

1. 到 [Releases](../../releases) 下载 **`beauty_vcam_runtime_win64.zip`**（约 8.8 MB）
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
MSVC 运行库（`msvcp140*.dll`、`vcruntime140*.dll`）和 3 个 ONNX 模型（YuNet + FaceMesh 468 + Selfie Segmentation）都已在包内。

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

## 当前能力

- **1920×1080 @ 30fps** 稳定输出（含全链路 GPU 美颜/美妆/调色/智能抠图/动态特效，端到端帧耗时 p50 ~11ms）
- **四区演播工作台 & 实时图层树**：左侧「场景方案 + 摄像头根源 + 已启用效果图层树」（点击直达对应抽屉，眼睛临时静音不丢滑块，`×` 一键归零）；右侧「7 创作 + 2 系统」图标栏与三级手风琴抽屉；底部快捷控制栏支持 **弹出置顶悬浮预览窗**、**快捷键弹窗**、**横竖屏一键切换**、**分屏/镜像/一键 1080p PNG 拍照/按住对比**
- **美颜与独立美妆**：内置 4 套皮肤快捷预设（归位至 `美颜 → 美肤`）+ 磨皮/美白/锐化/红润/祛黑眼圈/法令纹；独立 `美妆` 一级抽屉含 5 套一键妆容预设、**4 色号上眼睑眼影**、6 色号精准唇形口红、3 风格腮红、自然画眉、亮眼、美牙；克制型五官微调默认归零并保护眼镜框与白板直线不弯
- **表情触发、面部贴纸与 GPU 氛围动画**：基于已有 468 点人脸网格实现 4 种微表情实时触发（微笑樱花 / 张嘴彩虹 / 眨眼星光 / 挑眉光晕）与 3 套内置透明 PNG 头饰贴纸（支持自定义导入）；`动画` 抽屉内置 6 套纯 GPU 全屏实时氛围动效（星光/樱花/爱心/飘雪/气泡/舞台追光），**零新增 AI 模型**
- **专业滤镜、智能抠图与画面构图**：10 套内置人像风格 + 任意 `.cube` 3D LUT + 光影/色彩校准；独立 `抠图` 抽屉支持 **AI 前景抠图（无绿幕，2.5ms CPU 分割 + GPU 联合双边边缘精细化 + 发丝去白边）** 与 **绿/蓝幕抠图**、5 种演播纯色、虚拟背景图与单反级背景虚化；纯 GPU 无损变焦/移位/旋转/**4:3 与 9:16 竖屏直播**、透明 PNG 边框/光晕/角标
- **绿色免装体验**：免管理员自动注册 32/64 位虚拟摄像头（解压双击即推流）、UTF-8 中文路径与自定义场景方案导入导出、单实例唤醒、推流时关闭隐藏托盘、`install.bat /S` 静默批量部署

## 已知限制

- 虚拟摄像头只有输出分辨率一种格式，个别只接受 640×480 的程序可能连不上
- 同一时间只能运行一个实例（再次双击自动唤醒已打开窗口）
- 分辨率 / 帧率改动需重启程序（同进程重开摄像头会黑屏，这是 UVC 设备特性）

细节见 [docs/AI_BRIEF.md](docs/AI_BRIEF.md) 与 [docs/HANDOVER.md](docs/HANDOVER.md)。

---

## 许可

本项目代码见仓库 `NOTICE.md`。第三方组件：GPUPixel（MIT）、ONNX Runtime（MIT）、YuNet（MIT）、MediaPipe Face Mesh & Selfie Segmentation 权重（Apache-2.0）、ImGui（MIT）。

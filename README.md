# 清颜相机 · beauty_vcam

Windows 上的**美颜虚拟摄像头**：采集本机 USB 摄像头 → GPU 美颜（磨皮 / 美白 / 红润 / 阴影补光 / 柔光 / 色温 / 风格调色）→ 以 **DirectShow 虚拟摄像头** 形式输出，供自研授课软件等第三方程序直接选择使用。

> **仓库里只有源码，没有可执行文件。** 只想用的话，请走下面的「方式一」。

---

## 方式一：只想用（不需要装任何环境）

1. 到 [Releases](../../releases) 下载 **`beauty_vcam_runtime_win64.zip`**
2. 解压到任意**纯英文路径**（例如 `D:\beauty_vcam`）
3. 右键 `install.bat` → **以管理员身份运行**（注册虚拟摄像头，只需一次，可随时用 `uninstall.bat` 卸载）
4. 双击 `beauty_vcam.exe`，在授课软件的摄像头列表里选 **`DirectShow Softcam`**

### 运行环境要求

| 需要 | 说明 |
|---|---|
| Windows 10 1809+ / Windows 11 | UCRT 是系统组件 |
| 显卡驱动正常 | 美颜走 OpenGL，全新装机只有「Microsoft 基本显示适配器」时可能起不来 |
| 管理员权限（仅首次） | 虚拟摄像头是 COM 组件，注册必须提权 |

**不需要**：.NET、VC++ 可再发行包、Python、Node、任何联网下载。
MSVC 运行库（`msvcp140*.dll`、`vcruntime140*.dll`）和两个 ONNX 模型（4.6 MB）都已在包内。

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
| `models/` | YuNet 人脸检测 + MediaPipe 468 点关键点（ONNX，随仓库提供） |
| `scripts/` | 构建、依赖获取、注册、打包、验收脚本 |
| `docs/` | 交接文档、踩坑记录、本项目的已知限制 |
| `third_party/` | 第三方依赖的 commit 记录（源码不入库，见 `PINS.txt`） |

---

## 当前能力

- **1920×1080 @ 30fps** 稳定输出（含全链路 GPU 美颜/调色/抠图，端到端帧耗时 p50 ~10ms）
- **美肤与淡妆**：磨皮 / 美白 / 锐化补偿 / 红润；6 色号精确唇形口红、3 风格肤色门控腮红、自然亮眼、露齿美牙（全帧 30Hz 同步追踪，后台按需加载 ONNX）
- **克制型五官微调**（默认全部归零）：自然瘦脸 / 自然大眼 / 精致瘦鼻 / 双向微调下巴，采用镜框下方局部 $C^2$ 紧致限幅，保护圆金属眼镜框与身后白板直线不弯
- **专业调色与滤镜**：10 套内置人像风格 + 任意 `.cube` 3D LUT 导入（内置 4 套 LUT）+ 阴影补光 / 高光抑制（压白板反光）/ 虚拟补光灯 / 柔光 / 对比度 / 自然饱和度 / 色温 / 色调
- **画面构图、贴图遮罩与绿幕抠图**：纯 GPU 无损缩放/移位/镜像/翻转/旋转/4:3 直播画幅、预览九宫格、透明 PNG 边框/光晕/角标 Logo（内置 3 套）；纯 GPU YCbCr 绿幕/蓝幕抠图（画布吸管取色、自动角采样、去绿边溢色抑制、低饱和度幕布亮度辅助、4 纯色背景 + 3 套 1080p 内置虚拟背景及自定义图片导入）
- **直播间效率工具**：4 套内置快捷预设 + 自定义场景方案（新建/切换/删除/JSON 导入导出）、画布左右拖动分屏前后对比（仅预览，不进推流）、课堂快捷键（`Space`/`B`/`M`/`G`/`Ctrl+S`）、单实例唤醒、推流时点关闭隐藏到托盘、还原卡重启驱动自检与 `install.bat /S` 静默批量部署

## 已知限制

- 虚拟摄像头只有输出分辨率一种格式，个别只接受 640×480 的程序可能连不上
- 同一时间只能运行一个实例（再次双击自动唤醒已打开窗口）
- 分辨率 / 帧率改动需重启程序（同进程重开摄像头会黑屏，这是 UVC 设备特性）

细节见 [docs/AI_BRIEF.md](docs/AI_BRIEF.md) 与 [docs/HANDOVER.md](docs/HANDOVER.md)。

---

## 许可

本项目代码见仓库 `NOTICE.md`。第三方组件：GPUPixel（MIT）、ONNX Runtime（MIT）、YuNet（MIT）、MediaPipe Face Mesh 权重（Apache-2.0）、ImGui（MIT）。

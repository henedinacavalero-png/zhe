# 从源码构建（开发用）

> 只是想让程序跑起来，**不需要看这份文档** —— 去 Releases 下载 `beauty_vcam_runtime_win64.zip` 即可，零依赖。

本文记录从零编译这套程序需要什么、按什么顺序做。以下版本号是本项目实测通过的组合。

---

## 一、需要安装的工具

| 工具 | 版本（实测） | 用途 | 获取 |
|---|---|---|---|
| Visual Studio 2022 **Build Tools** | 17.14 | MSVC 编译器 + Windows SDK | 勾选「使用 C++ 的桌面开发」 |
| CMake | 3.20+（实测 4.4.4） | 构建 gpupixel 与主程序 | `winget install --id Kitware.CMake -e` |
| Git | 2.55 | 克隆依赖 | — |
| Python 3.11 | 可选 | 只在重新转换模型 / 重新生成 468→111 映射表时需要 | — |

必须安装的 VS 组件：**MSVC v143 生成工具** + **Windows 11 SDK**（本项目用到 Media Foundation、DirectShow、D3D11、dbghelp）。

> 只有 Build Tools 也可以，不需要完整 VS IDE。

---

## 二、克隆仓库与两个第三方依赖

```powershell
git clone https://github.com/henedinacavalero-png/zhe.git beauty_vcam
cd beauty_vcam
```

主仓库**不含**这两个第三方源码（体积大，且各自有独立版本历史）。按 `third_party/PINS.txt` 里记录的 commit 克隆：

```powershell
# GPUPixel（美颜渲染引擎，MIT）
git clone https://github.com/pixpark/gpupixel.git third_party/gpupixel
git -C third_party/gpupixel checkout ef552bf8ce2d0d41fa9b979bfb5c7cf79374ca88

# Softcam（DirectShow 虚拟摄像头，MIT）
git clone https://github.com/tshino/softcam.git third_party/softcam
git -C third_party/softcam checkout fa38d892bd931b761588f9b7641ba49f006953f0
```

**不要升级这两个 commit。** GPUPixel 的滤镜链、Softcam 的帧契约都已在当前版本上验证过，换版本要重跑全部验收。

---

## 三、拉取 ONNX Runtime 与模型

```powershell
powershell -ExecutionPolicy Bypass -File scripts\fetch_models.ps1
```

它会做两件事（幂等，可重复运行）：

| 产出 | 来源 |
|---|---|
| `third_party\onnxruntime\{include,lib,bin}` | NuGet `Microsoft.ML.OnnxRuntime` 1.20.1（MIT） |
| `models\face_detection_yunet_2023mar.onnx` | OpenCV Zoo（MIT），232 KB |
| `models\face_landmark_468.onnx` | MediaPipe `face_landmark.tflite` 经 tf2onnx 转换（Apache-2.0），2.3 MB |

网络不通 `files.pythonhosted.org` 时，`fetch_models.ps1` 走的是 NuGet 与 GitHub raw，不走 PyPI。

---

## 四、编译

必须按这个顺序，主程序的 CMake 需要先有 gpupixel 的产物与 onnxruntime 的 lib。

```powershell
scripts\build_softcam.bat   # 1. 虚拟摄像头：x64 + Win32 两版 dll，并生成注册器
scripts\build_app.bat       # 2. gpupixel 源码编译 + 主程序编译
scripts\make_dist.bat       # 3. 组装 dist\ 绿色包
powershell -File scripts\verify_dist.ps1   # 4. 验收（27 项）
```

产物：

- `build\softcam\{x64,Win32}\softcam.dll` + `reg_softcam.exe`
- `build\app\Release\beauty_vcam.exe`
- `dist\` 可直接分发

首次运行前需注册虚拟摄像头（管理员）：

```
dist\install.bat
```

---

## 五、构建时的五个坑（都踩过）

1. **CMake 4.x 移除了对 `cmake_minimum_required(<3.5)` 的兼容**，gpupixel 的子模块（glfw / libyuv）可能触发。
   `build_app.bat` 已带 `-DCMAKE_POLICY_VERSION_MINIMUM=3.5`，手工配置时别忘了。
2. **必须保留 `/DELAYLOAD`**（gpupixel / softcam / mfplat / mfreadwrite / mf / onnxruntime）。
   实测：静态加载 `gpupixel.dll` 会把同进程的 DirectShow 采集从 30fps 压到 2fps。
3. **`softcam.dll` 必须用静态 CRT（/MT）**。理由不是省事，是**加载方不是我们**：
   这个 DLL 被授课软件、浏览器、会议软件加载，那些进程只在自己的目录和 System32/SysWOW64
   找依赖，永远看不到我们包里的 `msvcp140.dll`。用 /MD 的话，没装 VC++ 运行库的干净机器上
   摄像头会“凭空消失”。
   `build_softcam.bat` 会生成 `third_party/softcam/Directory.Build.targets` 强制 /MT 并去掉工程里
   硬编码的 `msvcrt.lib`，然后**全量 Rebuild**（增量构建会留下旧的 /MD 目标文件，依赖又会回来）。
   验收方法：`dumpbin /dependents softcam.dll` 应该只剩 `kernel32 / ole32 / winmm / advapi32`。
4. **不要去掉 `scSendFrame` 的帧格式约束**：packed、top-down、BGR、3 字节/像素，长度 `3*w*h`。宽高必须是 4 的倍数。
5. **不要在 exe 里派生 `gpupixel::Filter`**：跨模块继承会崩。自定义滤镜一律用
   `Filter::CreateWithFragmentShaderString()`，并且整个创建/传参过程必须包在 `GPUPixelContext::SyncRunWithContext{}` 内。

> 另一个部署期的坑：滤镜一旦注册，**任何枚举摄像头的程序都会把它加载进自己的进程**（Chrome、Edge、
> 会议软件……），此时 `softcam.dll` 被占用、无法覆盖。更新这个 DLL 前需要先关掉这些程序，或者重启。

更多集成细节见 [AI_BRIEF.md](AI_BRIEF.md)。

---

## 六、改完代码的验收清单

```powershell
scripts\build_app.bat
build\app\Release\beauty_vcam.exe --self-test --seconds=10   # 帧率 / p95 / 内存
build\app\Release\beauty_vcam.exe --capture-cadence          # 看 unique fps，别看驱动上报值
build\app\Release\beauty_vcam.exe --beauty-probe             # 滤镜是否真的生效、bypass 是否为 0
build\app\Release\beauty_vcam.exe --config-probe             # 配置读写往返
scripts\make_dist.bat ; powershell -File scripts\verify_dist.ps1
```

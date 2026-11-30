# 美颜虚拟摄像�?V1 �?项目文档

> 版本：V1.0（阶�?0�? 全部完成并验证）
> 更新�?026-11-27
> 项目根：`C:\beauty_vcam_v1`
> 本文档描�?*现状**；分阶段的过程记录见 `PLAN.md`�?
---

## 一、项目概�?
一句话�?*读摄像头 �?实时美颜 �?以一�?DirectShow 虚拟摄像头输�?*，供自研授课软件选用�?
| �?| 内容 |
|---|---|
| 目标环境 | Windows 11 x64，AMD 核显，机房（开机还原） |
| 运行形�?| 绿色免安装；`dist\` 拷贝即用，注册表只写虚拟摄像头注册与可选自�?|
| 网络 | **全程离线**，无账号、无鉴权、无广告、无遥测 |
| 输出设备�?| `DirectShow Softcam`（同时注�?x64 / x86 两套�?2/64 位客户端都能选到�?|
| 默认输出 | 960×720 @30fps�?:3，BGR24 |
| 实测性能 | 28.5 fps，单�?p50 4.0ms / p95 5.2ms，CPU �?.8% 单核，内存稳�?152MB |

---

## 二、已实现功能清单

### 2.1 视频链路

| 功能 | 状�?| 实现位置 |
|---|---|---|
| Media Foundation 采集（UVC 摄像�?/ 采集卡） | �?已验�?| `src/capture/mf_capture.cc` |
| 请求 RGB32（BGRA）并自适应 stride 正负（上下方向） | �?| `MfCapture::OpenInternal` |
| 不支持目标分辨率时回退到原生格式再�?RGB32 | �?| 同上 |
| 设备枚举（按名称列出所有摄像头�?| �?| `MfCapture::EnumerateDevices` |
| GPUPixel 美颜管线（磨�?/ 美白 / 亮度�?| �?已验�?| `src/beauty/beauty_engine.cc` |
| 水平镜像（美颜前处理�?| �?| `BeautyEngine::Process` |
| 推流�?DirectShow Softcam（独立线�?+ 深度1帧槽�?| �?已验�?| `src/sender/softcam_sink.cc` |
| 30fps 节流 + 满帧自然丢帧 | �?| `SoftcamSink::ThreadMain` |
| V2 预留帧处理钩子（采集后、美颜前�?| �?空实现就�?| `src/frame_pipeline.h` |

### 2.2 界面与配�?
| 功能 | 状�?| 说明 |
|---|---|---|
| ImGui 中文面板（DirectX11 后端�?| �?| `src/ui/preview_window.cc` |
| 摄像头下拉选择（运行中切换�?| �?| 切换时重建采集与发送端 |
| 磨皮 / 美白 / 亮度滑块 | �?已验�?| 实时生效 |
| 水平镜像开�?| �?| |
| 「保存为默认配置」按�?| �?| 写入同目�?`config.json` |
| 状态行（分辨率 / fps / 摄像头名�?| �?| |
| 推流状态（等待连接 / 已连�?+ 已发送帧数） | �?| |
| `config.json` 持久化（首启自动生成�?| �?已验�?| `src/config.cc` |
| `--minimized` 静默启动 + 托盘图标/菜单 | �?已验�?| 托盘点左键显示，右键退�?|
| 运行日志 `logs\beauty_vcam.log`（可运行中查看） | �?| `src/log.cc` |

### 2.3 发布与运�?
| 功能 | 状�?| 位置 |
|---|---|---|
| 一键打绿色�?| �?| `scripts/make_dist.bat` |
| 发布包完整性校验（22 项） | �?22/22 | `scripts/verify_dist.ps1` |
| `install.bat`（注册双架构 + 可选自启） | �?已实�?| `scripts/dist_install.bat` |
| `uninstall.bat`（反注册 + 清自启） | �?| `scripts/dist_uninstall.bat` |
| 中文使用说明 | �?| `scripts/dist_readme.txt` �?`dist\README.txt` |
| 无弹窗注册器 `reg_softcam.exe`（x64/x86�?| �?| `src/tools/reg_softcam.cpp` |
| 自测模式 `--self-test`（无界面�?N 秒出指标�?| �?PASS | `main.cc: RunSelfTest` |
| 环回抓帧工具 `grab_cam.exe`（验证客户端视角�?| �?| `src/tools/grab_cam.cpp` |

### 2.4 明确**�?*实现（见第九章）

- 瘦脸 / 大眼（需人脸关键点，Windows �?GPUPixel 无可用人脸库�?- AI 抠图（V2�?- 录制 / 截图 / 水印 / 快捷�?/ �?DPI 适配 / 掉线自动重连

---

## 三、目录结�?
```
C:\beauty_vcam_v1\
├─ CMakeLists.txt              主工程构建（链接 gpupixel.lib + softcam.lib，拷贝运行资源）
├─ src\                        全部自研源码（约 2,000 行）
�? ├─ main.cc                  入口：参数解析、配置加载、管线编排、自测、主循环
�? ├─ config.h|.cc             config.json 读写（扁�?schema + 临时文件替换�?�? ├─ log.h|.cc                文件日志（logs\beauty_vcam.log，共享读�?�? ├─ frame.h                  Frame 结构（BGRA/RGBA、stride、时间戳�?�? ├─ frame_pipeline.h         ★V2 钩子 IFramePreprocessor（当前直通）
�? ├─ capture\
�? �? ├─ icapture_source.h     采集抽象（便于换后端�?�? �? └─ mf_capture.h|.cc      Media Foundation SourceReader 实现
�? ├─ beauty\
�? �? └─ beauty_engine.h|.cc   GPUPixel 管线封装（BGRA→RGBA→美颜→读回�?�? ├─ sender\
�? �? └─ softcam_sink.h|.cc    虚拟摄像头发送端（独立线�?+ 双缓�?+ 节流�?�? ├─ ui\
�? �? └─ preview_window.h|.cc  ImGui+D3D11 面板、预览、托�?�? └─ tools\                   开�?运维工具（不参与主程序）
�?    ├─ enum_cam.cpp          DShow 设备枚举（x64/x86 各一份，验证用）
�?    ├─ reg_softcam.cpp       无弹窗注册器（调 DllRegisterServer�?�?    ├─ grab_cam.cpp          DShow 抓帧器（环回验证虚拟摄像头输出）
�?    └─ gpupixel_selftest.cc  引擎冒烟测试（定位上游崩溃时用）
├─ scripts\
�? ├─ build_app.bat            ★一键编译：gpupixel 源码 + 主程�?�? ├─ build_softcam.bat        ★一键编译：softcam x64/x86 + installer + sender + 工具
�? ├─ register_cam.bat         开发期注册（自提权�?�? ├─ unregister_cam.bat       开发期反注�?�? ├─ make_dist.bat            ★一键打 dist 发布�?�? ├─ verify_dist.ps1          发布包完整�?22 项校�?�? ├─ verify_softcam.ps1       虚拟摄像头三重校验（退出码/注册�?设备列表�?�? ├─ install_toolchain.ps1    �?winget �?CMake + VS BuildTools（需管理员）
�? ├─ dist_install.bat         �?dist\install.bat
�? ├─ dist_uninstall.bat       �?dist\uninstall.bat
�? └─ dist_readme.txt          �?dist\README.txt
├─ env\
�? ├─ check_env.ps1            环境预检（git/CMake/MSVC/MSBuild/SDK�?�? └─ env_report.txt
├─ third_party\
�? ├─ softcam\                 DirectShow 虚拟摄像头源码（MIT�?�? ├─ gpupixel\                GPUPixel 源码（Apache-2.0，人脸检测关闭）
�? └─ gpupixel_assets\res\     lookup 贴图（磨�?美白必需，取自官方发布包�?├─ build\
�? ├─ softcam\                 编译产物暂存（bin/lib/tools/include�?�? ├─ gpupixel\                gpupixel 源码构建树（out\bin\gpupixel.dll�?�? └─ app\                     主程序构建树（Release\beauty_vcam.exe�?├─ dist\                       ★绿色发布包
├─ logs\                       构建与测试日�?└─ tools\                      诊断脚本（inspect_bars / row_profile / list_windows / test_minimized�?```

---

## 四、架�?
### 4.1 数据�?
```
USB/内置摄像�?   �?Media Foundation SourceReader（请�?RGB32 960×720@30�?   �?Frame{BGRA, top-down}                       �?采集线程（MF 回调�?   �?可�?IFramePreprocessor（V2 钩子，当前直通）
   �?BGRA �?RGBA�? 次通道交换�?   �?GPUPixel：SourceImage::CreateFromBuffer �?BeautyFace �?Brightness �?SinkRawData
   �?内部自有 GL 上下文，所�?GL 调用�?SyncRunWithContext 串行�?   �?RGBA, top-down（读回）
   ├──────────────�?ImGui 预览（D3D11 纹理，仅显示�?   �?RGBA �?BGR（通道交换，不翻转）→ 深度1帧槽
   �?发送线程：30fps 节流 �?scSendFrame
   �?softcam.dll（共享内存）�?DirectShow 客户端（授课软件�?```

### 4.2 线程模型

| 线程 | 职责 | 关键�?|
|---|---|---|
| 主线�?| 窗口消息、ImGui 渲染、调 `engine.Process`、把帧丢进发送槽 | **不做任何阻塞等待**，发送慢不影响它 |
| MF 采集线程 | `ReadSample` 循环，回调里把帧放进 `latest`（覆盖式�?| 帧晚到就丢，不排�?|
| GPUPixel 内部线程 | �?`SyncRunWithContext` 调度所�?GL 工作 | 我们不能在其他线程直接调 GL |
| 发送线�?| 取槽内最新帧 �?节流 �?`scSendFrame` | 双缓冲指针交换，零拷�?|

### 4.3 帧契约（�?softcam 的硬约定�?
| �?| �?| 依据 |
|---|---|---|
| 像素 | 3 字节/像素�?*BGR** 顺序 | `MEDIASUBTYPE_RGB24` |
| 排布 | **packed**，行无填充，恰好 `3*w*h` | `FrameBuffer::write` 只拷 `3*w*h` |
| 方向 | **top-down**�?*不做翻转** | `transferToDIB` 内部自行翻成 bottom-up DIB |
| 宽高 | 必须�?4 的倍数 | softcam 内部约束 |
| 单例 | 全系统只能有一个发送端实例 | `scCreateCamera` 失败即已有实�?|

> GPUPixel �?`SinkRawData::GetRgbaBuffer()` 返回的就�?**top-down RGBA**，因此推流只做通道交换。这一点是实测纠正出来的（最初按 OpenGL 习惯翻转，抓帧发现画面倒立）�?
---

## 五、构�?
### 5.1 环境（已装好，换机器需重装�?
| 组件 | 版本 |
|---|---|
| Visual Studio Build Tools | 2022（工作负�?VCTools�?|
| MSVC | 19.44.35230.0（x64 + x86 目标�?|
| Windows SDK | 10.0.26100.0（含 10.0.22621.0�?|
| CMake | 4.4.4 |
| git | 2.55.0 |

一条命令安装（管理员）：`powershell -ExecutionPolicy Bypass -File scripts\install_toolchain.ps1`
预检：`powershell -ExecutionPolicy Bypass -File env\check_env.ps1`（退出码 0 才算就绪�?
### 5.2 编译（两条脚本，按顺序）

```bat
scripts\build_softcam.bat    :: 第一次需要：编译 softcam x64/x86 + 注册�?+ 抓帧�?scripts\build_app.bat        :: 编译 GPUPixel 源码 + 主程�?```

产物：`build\app\Release\beauty_vcam.exe`（连�?gpupixel.dll / softcam.dll / res 自动拷到同目录）�?
### 5.3 关键构建参数

```
gpupixel: -DGPUPIXEL_ENABLE_FACE_DETECTOR=OFF -DGPUPIXEL_BUILD_DESKTOP_DEMO=OFF
          -DCMAKE_BUILD_TYPE=Release -DCMAKE_POLICY_VERSION_MINIMUM=3.5
```

`FACE_DETECTOR=OFF` �?*刻意**的（�?6.1）；`CMAKE_POLICY_VERSION_MINIMUM=3.5` 是因�?CMake 4 不再兼容 glfw/libyuv �?`cmake_minimum_required(<3.5)` 的旧写法�?
---

## 六、关键设计决策与踩坑记录

### 6.1 为什么没有瘦�?/ 大眼

`FaceReshapeFilter` 需要人脸关键点，�?Windows 上拿不到�?
1. `third_party/mars-face-kit` 只有 android/ios/macos 库，`libs/windows/msvc-x64` �?v1.3.1 / v1.3.0 / v1.2.4 三个 tag �?*全部 404**�?2. 官方 v1.3.1 预编�?`gpupixel.dll` �?910 个导出，`FaceDetector` 只有构�?析构�?*没有 `Create`/`Detect`**（官�?Windows 版就是关掉人脸检测编的）�?3. 唯一带人脸检测的 v1.2.x.8 包是 **MinGW ABI**（Itanium 修饰 + `libgpupixel.dll.a`），MSVC 无法链接�?
�?V1 交付磨皮 / 美白 / 亮度 / 镜像；瘦脸、大眼与抠图一起放 V2（换 MinGW + v1.2.x.8）�?
### 6.2 为什么每帧重�?SourceImage

`SourceRawData` 在本版本 Windows �?*必崩**：`Filter::DoRender` �?`filter_program_` 为空，`SetActiveGlProgram` 无空指针保护 �?`0xC0000005`（`gpupixel.dll+0x12DA0`）�?官方 demo 只走 `SourceImage`，所以从未暴露�?�?改为每帧 `SourceImage::CreateFromBuffer(w,h,4,rgba)` + `Render()`。framebuffer 工厂按尺寸池化复用，**不泄漏显�?*�?0 秒自�?steady �?5MB）�?
### 6.3 为什么虚拟摄像头要注册两�?
`InprocServer32` �?64 位视图与 `WOW6432Node` 两个独立注册表位置，32 位客户端只读后者�?本机实测：`WebcastMate VirtualCamera` 只出现在 x64 列表、x86 列表没有 —�?证明两个视图确实独立。只注册一版必然出现「某些软件看不到摄像头」�?
### 6.4 为什么不�?`regsvr32`

softcam 官方安装方式�?`softcam_installer.exe <dll>`（内部调 `DllRegisterServer`），硬走 `regsvr32` 会失败�?而官�?installer �?`MessageBoxA` 弹窗，无法无人值守 �?自写 `reg_softcam.exe`，调�?*同一�?DLL 导出**，无弹窗、返回真实退出码�?
### 6.5 为什么默�?4:3�?60×720�?
授课软件的预览框按摄像头报告的宽高比铺画面。内置摄像头�?4:3，我们最初�?16:9，结�?*画面被横向压�?+ 两侧黑边**（实测视频区 380×286 = 1.329）�?改为 4:3 后与内置摄像头一致，画面比例正确�?需�?16:9 时可�?`--size=1280x720`�?
### 6.6 其他

| 问题 | 处理 |
|---|---|
| 发送端 `slot_` �?`swap` 成空向量 �?`Push` �?nullptr 崩溃 | 两个满尺寸缓冲区交换（零拷贝�?|
| `std::min` �?windows.h 宏冲突（C2589�?| 定义 `NOMINMAX` |
| ImGui 中文变方�?| 显式加载 `msyh.ttc` + `GetGlyphRangesChineseSimplifiedCommon()`，失败依次回退 msyhbd/simhei/simsun |
| 控制�?GBK 导致日志乱码 | 日志文件统一 UTF-8；脚本输出保�?ASCII |
| 构建时报 `LNK1104 无法打开 exe` | 程序还在运行，先退出再编译 |
| �?`Start-Process` 启动后窗口「看不见�?| 子进程不在交互桌面，测试请用 `Win32_Process.Create` 或直接双�?|

---

## 七、运行与命令行参�?
```bat
beauty_vcam.exe                       正常启动（窗�?+ 推流�?beauty_vcam.exe --minimized           静默启动，仅托盘图标（机房自启用�?beauty_vcam.exe --no-push             只预览，不推�?beauty_vcam.exe --list-devices        列出所有摄像头（含序号），然后退�?beauty_vcam.exe --device=1            指定摄像头序�?beauty_vcam.exe --size=1280x720       指定输出分辨率（默认 960x720�?beauty_vcam.exe --snapshot=C:\a.bmp   处理 20 帧后存图并退出（排障用）
beauty_vcam.exe --self-test --seconds=10   无界面自测，打印指标，退出码 0=通过

:: 硬件属性排障（2A 新增�?beauty_vcam.exe --dump-cam-props      打印 18 项硬件属性（�?--verify-effects 做画面探针）
beauty_vcam.exe --test-cam-props      读→写→读回→恢�?往返测�?
:: 画质自检�?A 阶段 2 新增，不需要摄像头�?beauty_vcam.exe --beauty-probe        合成图过真实美颜链，输出 detail/luma 对比�?beauty_vcam.exe --config-probe        config.json 存→读往返自检（含怪字符设备名�?```

美颜初值也可命令行覆盖：`--smooth=4 --white=3 --sharpen=2 --bright=0 --mirror`（命令行优先�?config.json）�?场景预设：`--preset=natural|fresh|backlight|original`（分别对�?自然课堂 / 提气�?/ 逆光补光 / 原画）�?
---

## 八、config.json

�?exe 同目录，首启自动生成；缺键回退默认，未知键忽略；写入用「临时文�?+ `MoveFileEx`」防半截文件�?
| 字段 | 范围 | 默认 | 说明 |
|---|---|---|---|
| `device` | 字符�?| `""` | 摄像�?*名称**，空=第一台；按名匹配，找不到回退�?0 �?|
| `width` / `height` | �?60/�?20 | 960 / 720 | 输出分辨率，建议 4 的倍数 |
| `fps` | 5�?0 | 30 | 采集与推流目标帧�?|
| `smooth` | 0�?0 | 4.0 | 磨皮（非线性曲线，见下�?|
| `white` | 0�?0 | 3.0 | 美白 |
| `brightness` | �?�? | 0 | 亮度（叠加式�?|
| `sharpen` | 0�?0 | 2.0 | 锐化补偿�?*仅在磨皮 > 0 时生�?*（上�?shader 如此�?|
| `mirror` | bool | false | 水平镜像 |
| `preset` | 字符�?| `natural` | 仅记录最后用的预设名，实际值以各滑块为�?|
| `push` | bool | true | 是否推流到虚拟摄像头 |
| `minimized` | bool | false | 是否静默启动（等�?`--minimized`�?|
| `hw.<设备�?.<属�?` | `"�?a\|m"` | �?| 硬件参数覆盖，见�?|

**磨皮曲线**：滑轨�?�?`blurAlpha = (v/10)^1.5`。老的线性映射在 4 档就�?0.4，皮肤直接变塑料；曲线后 4 档只�?0.253�?0 档仍然到 1.0�?
**硬件参数�?*�?A 阶段 1/2）：每个摄像头一套，键名形如

```json
"hw.HP FHD Camera.brightness": "20,m",
"hw.HP FHD Camera.white_balance": "4300,a",
"hw.WebcastMate (Virtual) [x86].zoom": "150,m"
```

- 前缀固定 `hw.`，随后是**完整设备�?*，最后是 `CameraProps::Key`（`brightness` / `contrast` / `hue` / `saturation` / `sharpness_hw` / `gamma` / `white_balance` / `backlight_comp` / `gain` / `powerline_freq` / `exposure` / `zoom` / `focus` / `iris` / `pan` / `tilt` / `roll` / `lowlight_comp`�?- 值格�?`"<数�?,<a|m>"`，`a`=自动，`m`=手动
- **只对同名设备生效**；文件里没有 `hw.` 键（例如 V1 老配置）时启动不动硬件，保持驱动原状
- 之所以用平铺键而不是嵌�?JSON：设备名里带空格、点号、括号都常见，嵌套解析容易写�?bug

> 存设备名而不是序号，是为了换机器、换 USB 口不会错位�?
---

## 九、发布与部署

### 9.1 打包

```bat
scripts\make_dist.bat              :: 生成 dist\
powershell -File scripts\verify_dist.ps1    :: 22 项完整性校�?```

`dist\` 内容�?
```
beauty_vcam.exe                    主程�?gpupixel.dll                       美颜引擎
softcam.dll                        虚拟摄像头（x64，与 exe 同目录）
vcruntime140.dll / vcruntime140_1.dll / msvcp140.dll   免装 VC 运行�?res\                               7 �?lookup 贴图
config.json                        默认预设
softcam\x64\softcam.dll            注册用（64 位客户端�?softcam\x86\softcam.dll            注册用（32 位客户端�?tools\reg_softcam_x64.exe / _x86.exe
install.bat / uninstall.bat / README.txt
```

### 9.2 部署步骤

1. 整个 `dist\` 拷到目标机（建议固定路径，如 `D:\beauty_vcam`�?2. 右键 `install.bat` �?以管理员身份运行
   - `install.bat`：交互问是否开机自�?   - `install.bat /autostart`：静默设置自启（`HKLM\...\Run` + `--minimized`�?   - `install.bat /noautostart`：静默不设置（批量部署用�?3. 双击 `beauty_vcam.exe`，授课软件�?`DirectShow Softcam`
4. 卸载：`uninstall.bat`（管理员），之后文件夹可直接�?
### 9.3 运维注意

- **注册表存的是绝对路径**：移�?`dist\` 后必须重�?`install.bat`
- 同一时间只允许一个发送端实例，重复启动会提示 `softcam init failed`
- 机房母盘�?*先运�?`install.bat` 再封�?*，否则还原后注册信息丢失
- 日志�?`logs\beauty_vcam.log`，运行中可查�?
---

## 十、验证方�?
### 10.1 三层验证

| �?| 命令 | 判据 |
|---|---|---|
| 环境 | `env\check_env.ps1` | 退出码 0 |
| 虚拟摄像�?| `scripts\verify_softcam.ps1` | 7/7：注册退出码 + 注册表双视图 + 设备列表双架�?|
| 程序自测 | `beauty_vcam.exe --self-test --seconds=10` | fps�?5、p95�?3ms、steady内存�?20MB、退出码 0 |
| 发布�?| `scripts\verify_dist.ps1` | 22/22 |
| 端到�?| `grab_cam.exe out.bmp 2000 960 720`（程序运行时�?| 返回 2,073,600 字节；BMP 画面正立、肤色正�?|

### 10.2 V1 实测基线（供回归对比�?
| �?| 数�?|
|---|---|
| 帧率 | 28.5 fps @960×720�?8.3 fps @1280×720�?|
| 单帧耗时 | p50 4.0ms / p95 5.2ms（@1280×720：p50 5.6 / p95 6.9�?|
| CPU | �?.8% 单核 |
| 内存 | 预热�?185MB �?稳定 152MB，steady 负增�?|
| 美颜有效�?| 参数 4/3 �?平均亮度 159.4�?/0 �?145.3 |

---

## 十一、已知限�?
| 限制 | 原因 | 影响 |
|---|---|---|
| 无瘦�?/ 大眼 | �?6.1 | 面板未提供该滑块，底部有说明 |
| �?AI 抠图 | 同上，V2 | �?|
| 仅支�?MF 可枚举设�?| 采集�?Media Foundation | UVC 摄像�?采集�?OK；纯 DShow 虚拟摄像头（�?OBS Virtual Camera）可能不出现在列�?|
| 不支�?RTSP/ONVIF 网络摄像�?| 非设备概�?| 需另做采集后端（`ICaptureSource` 已预留） |
| 4:3 默认 | 授课软件按摄像头比例布局 | 需�?16:9 �?`--size=` |
| 无高 DPI 适配 | ImGui 未做缩放 | 4K 屏界面偏�?|
| 摄像头掉线不自动重连 | 未实�?| 需重启程序（下一批计划） |

---

## 十二、后续路线（建议顺序�?
**第一�?· 画质**
1. 磨皮后锐化补偿（GPUPixel 自带 `SetSharpen` / `SetHighPassDelta`，当前未开�?2. 肤色/白平衡校正（教室偏黄、逆光场景�?3. 磨皮曲线由线性改为前段更�?4. 场景预设：课�?/ 面试 / 关闭

**第二�?· 稳定�?*
5. 摄像头掉线自动重�?+ 界面提示
6. �?DPI 适配
7. 单实例互�?8. 热插拔后刷新摄像头列�?
**第三�?· 功能**
9. 界面内开关开机自�?10. 截图 / 录制
11. 快捷键、水印文�?12. 分辨率与比例下拉

**V2（独立工程）**
13. �?MinGW-w64 + GPUPixel v1.2.x.8 �?瘦脸 / 大眼 / 背景分割（AI 抠图�?
---

## 十三、排障速查

| 现象 | 排查顺序 |
|---|---|
| 授课软件看不到摄像头 | 1) `verify_softcam.ps1` 2) 完全退出授课软件重开 3) 重启 |
| 画面两侧黑边 / 人脸被压�?| 核对输出比例是否 4:3（`--size=960x720`�?|
| 画面倒立 | GPUPixel 输出方向约定被破坏，检查是否误加翻�?|
| 颜色发蓝/发红 | 通道序被破坏：推流必须是 BGR，预览必须是 RGBA |
| `softcam init failed` | 已有实例在跑，或没注册（�?`install.bat`�?|
| 帧率掉到个位�?| 摄像头插�?USB2 口或被其他软件占用；�?`--list-devices` 换设备试 |
| 编译�?`LNK1104` | 程序仍在运行，退出后重编 |
| 黑屏但进程在�?| �?`logs\beauty_vcam.log`；用 `--snapshot` 抓帧确认引擎是否出图 |

---

## ��¼ A �� �׶� 2A ����������2026-11-27��

����¼Ϊ����˵�������������½ڣ�V1 ��·�����������������ϣ���Ȼ��Ч��

### A.1 ����

- ����������ͷѡ�� / ����ΪĬ������ / ���������
- Ԥ��һ�У���Ȼ���� / ����ɫ / ��ⲹ�� / ԭ������ǰ��Ч�����������ֵ����ó���
- ��ס�Ա�ԭ������ס�ڼ��ĥƤ/����/��/���ȹ��㣬����ͬһ�����ߣ��ɿ����ָ���
  ʵ�������δ����ԭ��������һ�£�delta 0.0000��
- �����뻭���۵�����ĥƤ / ���� / �񻯲��� / ���� / ˮƽ����
- �����������������ͷӲ��������Ƶ Proc Amp��9 �� + ����˸�����������������
  ���ع� + �����Ȳ��������ײ����ָ� Proc Amp Ĭ�ϡ����ָ�����Ĭ�ϡ�

### A.2 Ӳ������ģ�飨src/capture/camera_props.{h,cc}��

- �����ӿڣ�IAMVideoProcAmp / IAMCameraControl / IKsControl
- �������ڣ�IMFMediaSource ����� Attach���ͷ� source ֮ǰ Detach����������ͷ������
- д���� 50ms ������ֵδ����������ÿ�� Set ����أ��Զ���ֵˢ�� UI������ UVC �������д auto ��־��
- ����˸�� KS ���ԣ�0=�� / 1=50Hz / 2=60Hz����������Ĭ�� 60Hz���й����ҽ��� 50Hz��
- ��е��ؼ�������/����/��Ȧ/ȫ��/��б/�������� mechanical ��ǣ�δͨ��������֤ǰ����ʾ��
  �������ĸ���"д��ɹ�������һ�¡����治��"�Ŀ�ʵ��
- �Զ�/�ֶ����⣺��ѡ�Զ��·� Auto ��־�������ֶ�����

### A.3 ����

- ĥƤ���߸�Ϊ (��λ/10)^1.5��4 �� alpha 0.253��ԭ���� 0.400����ǰ�θ����
- �񻯲���Ĭ�� 2 �����ϳ�ͼϸ���� +42.8%��6 �� +121%��
- ���� 0..10 �� 0..0.5������ LUT �ڸ�ֵ�������ͣ�

### A.4 ���ã�config.json��

- ���� `sharpen`��`preset`
- Ӳ��������ƽ�̼���`"hw.<�豸��>.<����>": "<ֵ>,<a|m>"`
- ֻ�д��� `hw.` ��ʱ��������/�л�����ͷ���·���û������ȫ����Ӳ����V1 ���ݣ�
- ������ʱ�ļ� + MoveFileEx(WRITE_THROUGH) ԭ��д��
- `make_dist.bat` ����ÿ����дĬ�� config����֤������һ�������ֶ�

### A.5 �����������

| ���� | ��; |
|---|---|
| `--dump-cam-props [--verify-effects]` | ��ӡ 18 ��Ӳ�����ԣ�������֡��̽��ٿؼ� |
| `--test-cam-props` | ����д�����ء��ָ����ٶ��أ�У���д��· |
| `--beauty-probe` | �ϳ�ͼ����ʵ GPUPixel ��������ĥƤ/��/bypass |
| `--config-probe` | config.json ��������������ո����š������ŵ��豸���� |
| `--hw-panel` | �������򿪡�������������� |
| `--preset=<natural\|fresh\|backlight\|original>` | ����������Ԥ�� |
| `--sharpen=<0..10>` | �����и����񻯲��� |

### A.6 �׶� 2A ʵ����ߣ��ع�Ա��ã�

- self-test 10 �룺28.1�C28.7 fps��p50 4.0�C4.1ms��p95 5.3�C5.6ms����̬�ڴ� ?19 ~ ?22MB
- HP FHD Camera ��д 16 �focus / iris �������� 0x80070490��Ӳ��û�У�
- ֡����֤��Ч�����ȡ��Աȶȣ��ع����ƽ����Զ�?�ֶ��������л�
- ֡����֤��Ч���ٿؼ��������š�ȫ������б������
- ������ 1280��800/150% �����²��������Ļ�����ڰ����������������߶���ͻ������ţ�
  ����λ���������ӿ��ڣ�����д imgui.ini�������λ�ðѸ���������Ļ�⣩

### A.7 ���������Ϊ�������ڣ�׷�ӣ�

ImGui 1.91 master ��֧�ֶ��ӿڣ�multi-viewport����ImGui �����޷��뿪������ HWND��
���ԡ�����������ĳ��������Ķ��㴰�� `src/ui/hardware_window.{h,cc}`��

- ���������ڵ� `ID3D11Device` / `ID3D11DeviceContext`��ֻ��һ�� GPU �豸����
  �Խ� DXGI ����������� ImGui ������
- ÿֻ֡��һ���������� NewFrame/Render���л�ʱ `SetCurrentContext`��
  Ӳ��������������֮����Ⱦ��ͬһ�� immediate context�����ܽ�����
- �������� `Present(0,0)` ���ȴ�ֱͬ���������������ڵ� vsync ���Ӱ�֡�ʿ���
- �������ر�ֻ���ش��ڣ��ٵ㡸���������������ͬһ���ں������ģ����ؽ���
- ��ʾ��ǰ 3 ֡�������룺������ǡ�õ�������·������"������"��
  ʵ���������ȸĳ� ?20���Աȶȸĳ� 36���ѻ�ԭ���޸���
- ������ `ChineseFull`������ 2500 ���Ӽ�ȱ��Ƶ�������á���Ƶ Proc Amp��
  ��ʾ�ɡ���? Proc Amp��
- ����λ���ڱ��������ڱ��֣�������ص���Ļ����

��֤��ʵ�⣩��

- �������� 562��696�����ƶ��������ڷ�Χ֮�⣨�����ƶ��� x=1320���������ұ߽� 1354��
- ȫ�� 12 �пؼ����������鰴ť��Ⱦ��ȷ����ȱ�֡��޲���
- �ƶ�/��ʾ������Ӳ��ֵ���ֲ��䣨���� 0 / �Աȶ� 32 / ���Ͷ� 64 / ٤�� 100��
- �ع飺`--self-test` 28.7 fps��p95 4.8ms����̬ ?23.5MB���˳��� 0��
  `verify_dist` 22/22��`verify_softcam` 7/7������ץ֡ 960��720 ������ƫɫ

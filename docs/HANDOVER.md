# beauty_vcam 项目交接说明（写给下一个接手的人 / AI）

> 生成时间：2026-11-30　代码位置：`C:\beauty_vcam_v1`　代码规模：约 6 千行 C++
> 本文只写**已验证的事实**；推测会标注"推测"。

---

## 一、这是什么

Windows 桌面「美颜虚拟摄像头」：从物理摄像头取帧 → GPU 美颜 → 以 DirectShow 虚拟摄像头输出，供钉钉/微信/腾讯会议等软件选用。带一个自制 UI 面板（ImGui + Direct3D 11），支持托盘、配置持久化、硬件属性页。

产品目标对齐 YY 开播：美肤（磨皮/美白/红润/锐化/亮度）、美型（瘦脸/大眼/下巴/瘦鼻）、淡妆（口红/腮红/亮眼）。

## 二、技术栈（不可随意替换）

| 层 | 选型 | 说明 |
|---|---|---|
| 语言/工具链 | **MSVC 2022 x64 + CMake** | 禁止换 MinGW（softcam 与 GPUPixel 都按 MSVC 编译） |
| 采集 | Media Foundation（默认），DirectShow（实验） | MF 在本机稳定 30fps；同进程 DShow 只有 2fps |
| 美颜渲染 | **GPUPixel 1.3.x（自源码编译）** | OpenGL，自带磨皮/美白/亮度与 LUT 资源 |
| 人脸 | **YuNet 检测 + MediaPipe FaceMesh 468 点**，ONNX Runtime 1.20.1 CPU | 见第四节 |
| 输出 | **DirectShow Softcam**（x86 + x64 都要注册） | 唯一可行的虚拟摄像头方案 |
| UI | ImGui 1.91 + D3D11 | 与 GPUPixel 的 GL 上下文完全隔离 |

## 三、硬约束（踩过的坑，改动前必读）

1. **`/DELAYLOAD` 五个 DLL 必须保留**：`gpupixel.dll softcam.dll mfplat.dll mfreadwrite.dll mf.dll onnxruntime.dll`。静态加载会把同进程 DirectShow 采集压到 2fps。
2. **`scSendFrame` 帧契约**：`packed / top-down / BGR24 / 3*w*h` 字节，行距必须等于 `3*w`，不能带 padding。
3. **主程序只 x64**；softcam 必须 x86 与 x64 双注册，否则 32 位软件看不到摄像头。
4. **`CameraProps` 必须在释放 `IMFMediaSource` 之前 Detach**，否则偶发崩溃。
5. **虚拟摄像头单实例**；设备按**名字**记录（DShow 与 MF 枚举顺序不同，DShow 0 号可能是 SplitCam）。
6. **不要用驱动上报的 fps 判断流畅度**，要用 `--capture-cadence` 的 unique frames。
7. **同进程关摄像头再开会黑屏**（本机 UVC 特性：重开只给 16 帧）。分辨率/帧率/格式改动一律"保存并重启"，不做热重开。
8. **低亮度补偿开启会导致 3fps + 过曝**，`ApplyFrameRateSafeDefaults()` 会在启动/切摄像头时自动关掉。
9. 本机摄像头原生只有 15/30fps，**没有 60fps**，60fps 路径无法在本机验证。

## 四、人脸管线（阶段 1，已打通）

### 4.1 模型与获取

| 模型 | 来源 | 许可 | 文件 |
|---|---|---|---|
| YuNet 人脸检测 | opencv_zoo `face_detection_yunet_2023mar.onnx` | MIT | 232 KB |
| FaceMesh 468 点 | **官方 `face_landmark.tflite` 自行转 ONNX**（tf2onnx） | Apache-2.0 | 2.3 MB |
| ONNX Runtime 1.20.1 | NuGet `Microsoft.ML.OnnxRuntime` | MIT | 11.5 MB |

**关键经验：`files.pythonhosted.org` 直连只有 ~18KB/s，装 TensorFlow 会超时；换阿里云 PyPI 镜像后几十秒完成。**

```
pip install -i https://mirrors.aliyun.com/pypi/simple tensorflow-cpu tf2onnx
python -m tf2onnx.convert --tflite face_landmark.tflite --output face_landmark_468.onnx --opset 13
```

`scripts\fetch_models.ps1` 负责下载 ORT / YuNet / 社区权重（幂等、带大小校验）。

### 4.2 两个模型的"未文档化约定"（全靠实测反推）

**YuNet**
- 输入 `[1,3,640,640]` float32，**BGR、0..255**（喂 0..1 时 `obj` 从 0.998 崩到 0.004，会全部漏检）
- 12 个输出：`cls/obj/bbox/kps` × stride `8/16/32`，网格 80/40/20
- **`bbox` 是归一化的 `(cx, cy, w, h)`**，不是 OpenCV 源码里的 `cx=(col+dx)*stride / w=exp(dw)*stride`
- `obj` 头在这份权重里恒为 ~0，**score 取 `cls` 即可**，不要 `sqrt(cls*obj)`
- 自带的 5 个关键点（`kps_*`）坐标系与 bbox 不同（眼底解出 y=-0.38），**不要用来建 ROI**

**FaceMesh（官方 tflite 转出来的）**
- 输入 `[1,192,192,3]` float32，**RGB 0..1**
- 输出 `conv2d_21 [1,1,1,1404]`（468×3）+ `conv2d_31`（置信 logit，可不用）
- 关键点是**裁剪图像的像素坐标**，除以 192 即为归一化
- 有效性判据用**几何法**：468 点里 ≥400 个落在裁剪框 [-0.15,1.15] 内（比置信度靠谱）
- **裁剪要"紧脸 + 眼睛在上三分之一"**：`side = 0.95*max(boxW, 0.62*boxH)`，中心在框高 62% 处。用整帧或头肩框会得到散点云

### 4.3 运行方式

- 独立 worker 线程，单槽提交（旧帧丢弃，永不排队），检测**每 2 帧一次**
- 每坐标一个 **One-Euro 滤波器**（`minCutoff=0.6, beta=0.004`），静止抖动 −21%
- 未检测到人脸：`weight` 以 120ms 时间常数淡出到 0，**不闪烁**
- 所有美颜/美妆参数为 0 时**不提交推理**（原画零开销）

实测（1280×720，本机）：检出率 **100%**，坐标越界 **0**，单次推理 **34 ms**（det 22 + mesh 12）。

## 五、渲染链（阶段 2，已接入但画质待提升）

```
SourceImage → FaceWarpFilter → BeautyFaceFilter → MakeupFilter → BrightnessFilter → SinkRawData
```

所有滤镜都在 GPUPixel 的 GL 上下文里串行执行，读回 RGBA 后交给 softcam。

### 5.1 集成方式（血泪教训）

- **不要**在 exe 里 `class X : public gpupixel::Filter` 派生 —— 会在 dll 内崩
- **要**用 `Filter::CreateWithFragmentShaderString(frag)` 拿库实例
- 该工厂函数**不会自己进 GL 上下文**，必须包在 `GPUPixelContext::SyncRunWithContext{...}` 里
- uniform 在 `SyncRunAfterContext` 里通过 `filter_->GetGlProgram()->SetUniformValue(name, v)` 上传
- **链尾必须 `brightness_->AddSink(sink_)`**，漏掉会让 `SinkRawData::RenderToOutput` 激活空 framebuffer，崩在 `GPUPixelFramebuffer::Activate+0x6`（这个 bug 排查了很久）

### 5.2 各滤镜现状

| 滤镜 | 参数 | 实现 | 观感 |
|---|---|---|---|
| BeautyFace（GPUPixel 自带） | 磨皮/美白/锐化 | 双边 + LUT | ✅ 可用 |
| Ruddy（CPU，在 BGRA→RGBA 拷贝里做） | 红润 0..10 | `r' = r+(255-r)*w/1600`，按 `r-b`（0..40）加权 | ✅ 可用，背景不泛粉 |
| FaceWarp（自研 GLSL） | 瘦脸/大眼/下巴/瘦鼻 | 径向衰减位移，限制在人脸半径内 | ⚠️ 能跟脸走、背景不弯（角区差异 0.00），但**形变偏"拽"** |
| Makeup（自研 GLSL） | 口红/腮红/亮眼 | 口红是**倾斜椭圆蒙版**、腮红两个径向渐变 | ❌ **明显假**（没用唇形多边形） |

## 六、UI

- 果冻质感浅色主题（`ui/ui_theme`、`ui/jelly_widgets`）
- Per-Monitor V2 DPI（`src/app.manifest`），150% 下窗口 1792×1112、字号原生渲染
- 面板：状态行 / 摄像头行 / 预设行 / 美颜与画质（磨皮/美白/锐化/亮度/红润）/ 美型（瘦脸/大眼/下巴/瘦鼻）/ 淡妆（口红+4 色号/腮红/亮眼）
- **UI 主循环必须限速 60fps**：`Present()` 在这台机器不等垂直同步，不限速会跑 4000fps 吃掉整核
- 中文字体全字集用 **1× 超采样单图集**（2× 会撑到 8192²≈270MB 显存，整个桌面卡）

## 七、验证工具（都在 `--xxx` 参数里）

| 命令 | 作用 |
|---|---|
| `--self-test` | 采集 + 引擎 + softcam 自检 |
| `--capture-cadence` | 采集帧率与 unique frames |
| `--face-probe [--seconds=N]` | 实时：检出率 / 越界点 / 推理耗时 / 抖动 |
| `--face-probe --image=x.bmp` | 静态图：输出 `face_probe_overlay.bmp`（人脸框 + 468 点 + 唇/眼轮廓），并打印**人脸区与四角的像素差** |
| `--model-check` | 打印两个 ONNX 的输入输出签名 |
| `--beauty-probe` | 合成图：磨皮/锐化/红润/bypass 的量化对比 |
| `--config-probe` | config.json 往返一致性 |
| `FACE_DEBUG=1` / `DUMP_ROI=1` / `DUMP_DET=1` / `YUNET_PROBE=1` / `MESH_PROBE=1` | 逐层调试开关 |

崩溃时 `logs\crash.txt` 会写出**符号化调用栈**（`src/crash_handler.cc`，dbghelp）。没有装调试器也能定位。

当前验收数字：
- `--self-test` **PASS**
- 采集 **30 fps**，lag 89–102 ms，内存 **~500 MB**
- 静态图效果强度：人脸区平均差 **21.02**，四角最大差 **0.00**
- 单次推理 **34 ms**（未达 ≤10 ms 目标）

## 八、已知问题清单（按严重度）

| # | 问题 | 影响 | 难度 |
|---|---|---|---|
| 1 | **口红/腮红"贴纸感"**：用椭圆蒙版而非唇形多边形 | 一眼假，用户直接说"效果太烂" | 低（改用 468 点的唇内外圈索引即可） |
| 2 | **瘦脸是径向位移**，不是三角网格变形 | 脸动起来会"拽"、边缘发糊 | 中（要建三角剖分 + 每面仿射） |
| 3 | **没有皮肤/唇部 mask** | 妆容浮在头发、牙齿上 | 中（MediaPipe Image Segmenter Apache-2.0） |
| 4 | **推理 34 ms > 10 ms 目标** | 靠 1/2 抽帧撑着，转头有轻微延迟 | 中（DirectML 或 1/3 抽帧） |
| 5 | **消费端兼容性未验证** | 钉钉/微信/腾讯会议取流方式不同，没实测 | 高（需要真机逐个试） |
| 6 | **dist 打包过期** | 拿不出可双击的成品 | 低 |
| 7 | **长跑稳定性未验证** | 直播 2 小时会不会掉设备/涨内存 | 中 |
| 8 | 摄像头重开黑屏 | 改设置必须重启程序 | 高（设备固件特性） |
| 9 | 内存 500 MB 偏高 | 低配机器风险 | 中（字体图集 + 5 个滤镜的 framebuffer 池） |

## 九、商业 SDK 评估结论（供决策参考）

| 方案 | 免费？ | Windows | 结论 |
|---|---|---|---|
| **PixelFree**（uu-code007/PixelFreeEffects） | 仓库 MIT，**内核要 `pixelfreeAuth.lic`**（绑定包名 + 有效期 + RSA 签名） | ✅ lib 85MB | 效果最好，但**正式发布必须向厂商申请绑定自己应用的 lic** |
| FaceBeauty / 相芯 / 商汤 | ❌ 付费 | ✅ | 商用要买 |
| XJGARSDK | 免费但**要申请 key**，项目很老 | ✅ | 可试，效果未知 |
| 美狐开源版 | 代码开源但**依赖 Face++ 联网** | ❌ | 离线不可用 |
| **自研（当前路线）** | ✅ 全免费 | ✅ | 效果差一档，但完全可控、无授权风险 |

## 十、代码地图

```
src/
  main.cc                 入口、全部 CLI、采集→引擎→推流主循环、DPI 初始化
  crash_handler.cc        dbghelp 崩溃栈（logs\crash.txt）
  config.cc/.h            平铺 JSON 读写（一行一个键！多键同行会让解析器漏读后面的键）
  frame.h                 Frame / OutputTransform
  capture/                mf_capture / dshow_capture / camera_props / native_props
  face/face_tracker.cc/.h YuNet + FaceMesh + One-Euro + 单槽 worker
  beauty/
    beauty_engine.cc/.h   渲染链、参数映射、ruddy
    face_warp_filter.cc   瘦脸/大眼/下巴/瘦鼻（工厂实例 + SyncRunWithContext）
    makeup_filter.cc      口红/腮红/亮眼
  sender/softcam_sink.cc  DShow 输出
  ui/                     preview_window（主窗口）、ui_theme、jelly_widgets
scripts/
  build_app.bat           构建 gpupixel + 主程序
  fetch_models.ps1        下载 ORT / 模型
  make_dist.bat / verify_dist.ps1 / verify_softcam.ps1
docs/
  PROJECT_FULL.md         最早的交接文档 v2
  STAGE3B_LOG.md          本阶段的踩坑全过程（强烈建议先读第十三节）
```

## 十一、构建与运行

```
scripts\build_app.bat            # 编译（约 3-6 分钟）
scripts\build_app.bat -clean     # 全量重建（gpupixel 也重建）
build\app\Release\beauty_vcam.exe
```

版本控制：`git log` 应看到
```
83dad51 feat(beauty): face warp + makeup filters via gpupixel factory; fix sink tail
5d7d76d chore: initial import - 468pt face tracking, ruddy, jelly UI
```

## 十二、建议的下一步（给接手者的路线）

**M1 效果可用（1–2 天）**
1. 口红改用 **468 点唇内外圈多边形**（外圈 61,146,91,181,84,17,314,405,321,375,291…；内圈 78,95,88,178,87,14,317,402,318,324,308），多边形内羽化 + 唇纹保留
2. 瘦脸/大眼改成**三角网格变形**（468 点抽样成 ~80 点的 Delaunay 或固定网格）
3. 可选：接 MediaPipe Image Segmenter 出皮肤 mask，收敛腮红/粉底

**M2 能发（1 天）**
4. 推理降到 ≤12ms（1/3 抽帧或 DirectML）
5. `make_dist.bat` 带上 `onnxruntime.dll` + `models\`，补 `NOTICE`（MediaPipe Apache-2.0）
6. `verify_dist.ps1` 全绿

**M3 能长期跑（1–2 天）**
7. 钉钉 / 微信 / 腾讯会议 三个消费端实测
8. 连续 8 小时 + 休眠唤醒

## 十三、给 AI 的几条提醒

1. **改动前先 `git status` / `git commit`**。这个仓库之前没有版本控制，一次大改把可用状态弄丢过。
2. **不要用 `Select-String -Context` 之类的手段批量替换 C++ 源码**，行号会漂移，已多次造成误删。用 `edit` 工具做精确替换。
3. **改完立刻跑 `--self-test`**，再跑 `--face-probe --image=testdata\lena.bmp`（它会同时验证效果强度和背景不变式）。
4. 遇到崩溃先看 `logs\crash.txt`，不要盲猜（我们有符号化栈）。
5. `third_party/gpupixel` 是独立 git 仓库（pin 在 `third_party/PINS.txt`），**不要在里面留下本地补丁**，否则下次 clone 不一致。
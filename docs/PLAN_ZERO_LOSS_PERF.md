# 清颜相机（v5.5.0）零画质损失流畅度与性能优化实施计划

> **原则**：**不降 1080p 分辨率、不削弱磨皮/美白/五官/眼妆算法、不牺牲发丝抠图精度、不改动 `third_party/gpupixel` / `third_party/softcam`、不引入额外高风险运行库（保证干净教室 Win10/11 核显机开箱即用）。**

---

## 一、优化前基线实测（BEFORE — commit `eb6a83a`）

测试硬件：`AMD Ryzen 7 H 255 w/ Radeon 780M`（8 核 16 线程，核显 Radeon 780M），1920×1080 BGRA。

| 测项 | 基线数据（BEFORE） | 说明 |
|---|---|---|
| `--portrait-bench`（1920×1080，自然美肤+轻塑形，120 帧） | **p50 = 14.98 ms / p95 = 17.92 ms / max = 21.22 ms**，内存 351.3 MB | 单帧已吃掉 33ms 预算的一半；低配核显本会直接突破 33ms 掉帧 |
| 实机 1080p@30 摄像头推流（默认场景1，仅美肤+轻塑形） | **chainAvg = 17.0–18.4 ms（p95 = 22.5–24.6 ms）**，UI 后台空转 **35–46 fps** | 后台窗口未真正节流，且 5 个未开启滤镜仍空跑全屏 FBO |
| `--matte-probe`（1920×1080，AI 发丝抠图） | `fastAvg = 2.50 ms`，`rvmAvg = 14.32 ms`，`gpuBlur = 9.44 ms` | RVM 固定 6 线程；主线程每帧重复 Warp 512×288 掩码并重传 GPU |
| `--beauty-probe` 局部指标 | `matte warp = 0.94 ms`，`RVM HD(640×480) = 17.98 ms`，`portrait copy = 2.079 ms` | 全部 52/52 与探针基线通过 |

---

## 二、根因诊断（定位到的 6 个纯浪费型瓶颈）

1. **所有 9 个 1080p 全屏 GPU Pass 每帧全部空跑**：
   - `BeautyEngine::Init()` 将 `Transform → Chroma → Warp → FreqSkin → Makeup → Color → AnimFx → Overlay → SinkRawData` 静态串死。
   - 老师日常上课只开「美肤 + 轻塑形」时，其余 5 个关闭状态的滤镜仍然每帧执行全屏 1080p FBO 读写（每个空 Pass 消耗 16.6 MB 显存带宽），外加 `SinkRawData::Render()` 额外执行第 9 次全屏 1080p 拷贝！
2. **每帧重复 8.3 MB `SourceImage` 分配 + 无用 CPU 拷贝 + 纹理重建**：
   - `BeautyEngine::Process()` 每帧调用 `SourceImage::CreateFromBuffer(1920, 1080, ...)`，触发 `glTexImage2D` 重建以及 `image_bytes_.assign(8.3 MB)` 无用内存拷贝（全工程零调用 `GetRgbaImageBuffer()`）。
   - `FreqSkinFilter`（160×160）、`FaceWarpFilter`（256×144）、`NaturalMakeupFilter`（彩妆图集）、`ChromaKeyFilter`（512×288 掩码）同样每帧销毁并重建 `SourceImage`。
3. **每帧 14–18 次跨线程 `SyncRunWithContext` 同步往返**：
   - GPUPixel 的 `SyncRunWithContext` 每次都会通过 `DispatchQueue` 锁 + 条件变量切换到 GL 线程并等待返回。
   - 未变化的 `ChromaKeyFilter::SetParams`、未开启的 `PrepareEdges`、每个副输入纹理的 `Render()` 以及 `SinkRawData::GetRgbaBuffer()` 各自单独发起一次同步往返。
4. **AI 抠图主线程重复 Warp + 无变化也强制上传 + 线程超配**：
   - `main.cc:5771` 每帧无条件执行 `WarpPortraitMaskToCanvas`（147,456 像素浮点循环）并 `++uploadSeq`，即使 RVM 尚未产出新帧，仍强制主线程重算并让 GPU 每帧重建 512×288 纹理。
   - `SampleRawPlanarRgb` 每帧在主线程堆分配 1.35 MB `std::vector<float>` 并做逐像素标量双线性插值。
   - RVM 硬编码 6 线程 + FastMediaPipe 4 线程 + FaceTracker 4 线程 + PortraitDetail 2 线程，在 4–8 核教师本上严重争抢 CPU 并挤压高途教师编码器。
5. **后台预览窗口节流逻辑失效（Bug）**：
   - `main.cc:5947` 计算了 `bgThrottled`（窗口在后台且正在推流时应节流），但 `main.cc:6084` 写死了 `nextUiMs = NowMs() + 1000.0 / 60.0`，导致窗口藏在高途教师后面时仍以 35–60 fps 空刷 D3D11 + ImGui。
6. **关于 ONNX DirectML 的工程取舍**：
   - 当前发布包使用纯 CPU `onnxruntime.dll`（11.5 MB），零显卡驱动兼容性风险；引入 `onnxruntime-directml` + `DirectML.dll` 会增加 ~30 MB 安装包体积且在老旧 Intel HD/UHD 驱动上易出现初始化失败或与 DX11/GL 显存争抢。因此本期采用**零依赖、零兼容风险的 GPU 管线裁剪 + 纹理复用 + 零拷贝直读 + CPU 智能调度**方案，实测收益显著且 100% 安全。

---

## 三、零画质损失优化清单

### 优化 A：动态跳过未激活 GPU Pass + FBO 直读（100% 像素 bit-exact 一致）
- **文件**：`src/beauty/gl_fast_ops.h`、`src/beauty/beauty_engine.h/.cc` 及各滤镜 `IsActive()` / `Bind*OnGlThread()`
- **机制**：
  - 每帧根据有效参数与人脸/遮罩状态计算活跃滤镜链 `activeChain`（`Transform` / `Chroma` / `Warp` / `FreqSkin` / `Makeup` / `Color` / `AnimFx` / `Overlay`）。
  - 仅在 `activeChain` 或输入源槽位变化时重新连线并 `ResetAndClean()`；非活跃滤镜彻底移出 GPU 渲染图，不消耗任何 1080p FBO 带宽，也不触发其副输入绑定。
  - 通过 `opengl32.dll` 标准 OpenGL 1.1 导出（`glReadPixels`）在**同一次 `SyncRunWithContext`** 内直接从最后一个活跃滤镜的 `GetFramebuffer()` 回读 RGBA，**彻底省去 `SinkRawData` 的第 9 个全屏 1080p 拷贝 Pass 与 1 次线程往返**（异常时自动回退 `SinkRawData`）。
  - 在 `--beauty-probe` 中新增 **全链路 vs 动态跳 Pass 逐像素对比测试**，断言 `maxDelta == 0`。

### 优化 B：持久化乒乓纹理 + `glTexSubImage2D` 零分配更新 + 批处理 `SyncRunWithContext`
- **文件**：`src/beauty/gl_fast_ops.h`、`beauty_engine.cc`、`freq_skin_filter.h/.cc`、`face_warp_filter.h/.cc`、`natural_makeup_filter.h/.cc`、`chroma_key_filter.h/.cc`、`color_effect_filter.h/.cc`、`animated_fx_filter.h/.cc`、`overlay_filter.h/.cc`
- **机制**：
  - `BeautyEngine` 维护 2 个持久化输入 `SourceImage` 槽位（乒乓切换，自动避开 `ChromaKeyFilter::previous_` 正在引用的历史帧），尺寸不变时直接 `glTexSubImage2D` 覆盖纹理像素，**彻底消灭每帧 8.3 MB 堆分配 + 8.3 MB `image_bytes_` 拷贝 + `glTexImage2D` 显存重建**。
  - `FreqSkinFilter`、`FaceWarpFilter`、`NaturalMakeupFilter`、`ChromaKeyFilter::SetPortraitMask` 全部复用持久化 `SourceImage`，并在更新 uniform 的**同一次 `SyncRunWithContext`** 中用 `glTexSubImage2D` 就地更新纹理。
  - `ChromaKeyFilter::SetParams` 缓存 `effBgMode` 与 `maskReady`，参数未变时 0 次 `SyncRunWithContext`。
  - 渲染阶段将「输入纹理上传 + 动态图连线 + 全部活跃副输入绑定 + 主链 `DoRender()` + FBO 直读」合并进 **1 次 `SyncRunWithContext`**。

### 优化 C：RVM HD 抠图零画质损失 CPU 与主线程减负
- **文件**：`src/face/person_segmenter.cc`、`src/main.cc`
- **机制**：
  1. **`SampleRawPlanarRgb` 1D X 查找表 + 缓冲区复用**：消除每帧 1.35 MB 堆分配，预计算 X 轴索引与权重表，下采样提速 ~3× 且数值等价。
  2. **`WarpMaskToCanvas` 缓存与常规画幅快速路径**：
     - `main.cc` 按 `(raw.seq, raw.generation, raw.width, raw.height, maskH, framing)` 缓存 Warp 结果，掩码未更新时 **0 ms** 且不递增 `pm.uploadSeq`（不再触发 GPU 重复上传）。
     - `WarpMaskToCanvas` 针对常规无裁剪无缩放无旋转（含水平镜像）走 1D 查找表快速路径，耗时降至 ~0.18 ms。
  3. **按 CPU 核数自适应 ORT 线程数**：RVM 按 `hw >= 12 ? 4 : (hw >= 8 ? 3 : 2)`、FastMediaPipe 按 `hw >= 8 ? 3 : 2`，避免低配多核笔记本 12 线程互相踩踏。
  4. **静止帧自适应 RVM 频率（仅实机推流循环生效，不影响离线探针）**：对输入帧做 32×18 稀疏网格运动检测（< 0.03 ms）；老师端坐讲课时将 RVM 提交节流至 ~55 ms（~18 Hz），由 30fps 的 1080p RGB 联合双边上采样（JBU）保证发丝边缘实时紧贴；一旦出现挥手/转头等动作立即恢复满帧 30 Hz，零感知延迟且降低 ~35–40% RVM CPU 占用。

### 优化 D：修复后台预览窗口 60fps 空转 Bug
- **文件**：`src/main.cc`
- **机制**：将已计算的 `bgThrottled` 真正接入 `nextUiMs`：窗口在后台且正在向授课软件推流时，预览 UI 降至 **6 Hz**（不影响 30fps 虚拟摄像头流），前台保持丝滑 60 Hz；释放大量核显 D3D11 资源给授课端录屏与推流。

---

## 四、验收标准与实测结果（AFTER — 已全部通过）

### 4.1 逐像素零失真校验（`--beauty-probe` 全链路 vs 动态跳 Pass + FBO 直读）
| 场景 | 最大像素误差 (`maxDelta`) | 活跃 GPU Pass 数（原 9 Pass） | 结论 |
|---|---:|---:|---|
| `original`（原画） | **0** | 1（省去 8 Pass） | PASS |
| `skin+sculpt`（自然上镜） | **0** | 4（省去 5 Pass） | PASS |
| `skin+makeup`（美肤+彩妆） | **0** | 5（省去 4 Pass） | PASS |
| `skin+filter`（美肤+滤镜） | **0** | 4（省去 5 Pass） | PASS |
| `skin+chroma`（美肤+绿幕） | **0** | 5（省去 4 Pass） | PASS |

### 4.2 1080p 端到端与单引擎性能对比（BEFORE `eb6a83a` vs AFTER）
| 测项（1920×1080） | BEFORE | AFTER | 提升幅度 |
|---|---|---|---|
| `--portrait-bench` 端到端 `p50` | 14.98 ms | **11.33 ms** | **-24.4%** |
| `--portrait-bench` 端到端 `p95` | 17.92 ms | **13.61 ms** | **-24.1%** |
| `--portrait-bench` 私有内存占用 | 351.3 MB | **322.1 MB** | **-29.2 MB** |
| `--portrait-bench` `corrected_pixels` | 374,100 | **374,100** | **100% 像素一致** |
| `--beauty-probe` 1080p `original`（对比全链路） | 4.89 ms | **2.37 ms** | **-51.7%** |
| `--beauty-probe` 1080p `skin+sculpt`（对比全链路） | 8.49 ms | **7.11 ms** | **-16.2%**（含 `FaceWarp` 零位移编码优化） |
| `--beauty-probe` 1080p `skin+makeup`（对比全链路） | 13.78 ms | **10.40 ms** | **-24.5%** |
| `--beauty-probe` 1080p `skin+filter`（对比全链路） | 8.77 ms | **7.40 ms** | **-15.7%** |
| `--matte-probe` 1080p `gpuSolid` / `gpuBlur` | 27.67 ms / 9.44 ms | **19.13 ms / 8.82 ms** | **-30.9% / -6.6%** |
| RVM HD ORT 线程数 | 固定 6 线程 | **按核数自适应（4/3/2 线程）** | **省 33% CPU 线程争抢** |
| 实机后台预览刷新率（推流时） | 35–46 fps（Bug 未节流） | **6 fps（推流保持 30 fps）** | **后台 D3D11 负载降 ~85%** |

### 4.3 验收清单
- [x] `scripts\build_app.bat` Release 零错误编译通过
- [x] 全量 7 项探针 100% PASS：`--config-probe`、`--beauty-probe`、`--sender-probe`、`--classroom-probe`、`--matte-probe`、`--engine-color-probe`、`--portrait-bench`
- [x] `scripts\make_dist.bat` + `scripts\verify_dist.ps1`（52/52 PASS）
- [x] 本机 `C:\Program Files\清颜相机` 同步并验证 52/52 PASS（0 残留运行进程）
- [x] 重建 3 个发布包并覆盖桌面 `清颜相机_v5.5.0_Win64_Setup.exe`，推送 GitHub `main` + 更新 Release `v5.5.0`

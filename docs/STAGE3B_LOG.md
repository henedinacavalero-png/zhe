# 阶段 3B 实施记录（美颜与淡妆 · 阶段 1）

> 代码：`C:\beauty_vcam_v1`　分支状态：阶段 1 未完成（人脸检测已通，关键点未收敛）
> 本文只记录**实测出来的事实**，避免下次重复试错。

---

## 一、依赖（已落地）

| 文件 | 来源 | 大小 | 状态 |
|---|---|---|---|
| `third_party\onnxruntime\bin\onnxruntime.dll` | NuGet `Microsoft.ML.OnnxRuntime` 1.20.1（MIT） | 11.5 MB | 可用，已加 `/DELAYLOAD` |
| `third_party\onnxruntime\lib\onnxruntime.lib` | 同上 `runtimes/win-x64/native` | 2 KB | 导入库 |
| `third_party\onnxruntime\include\*` | 同上 `build/native/include` | — | onnxruntime_cxx_api.h 等 |
| `models\face_detection_yunet_2023mar.onnx` | opencv_zoo（MIT） | 232 KB | **可用** |
| `models\face_landmark_468.onnx` | HF `astaileyyoung/FaceMeshONNX/mesh.onnx` | 5.1 MB | **不可用**（见第四节） |
| `models\face_landmark_468.hf.bak` | 上者的备份 | 5.1 MB | 保留 |
| `testdata\face_landmark.tflite` | MediaPipe 官方 `face_landmark.tflite`（Apache-2.0） | 1.2 MB | 已下载，待转换 |

获取脚本：`scripts\fetch_models.ps1`（幂等，带大小校验）。

---

## 二、YuNet（已跑通，结论确定）

- 输入：`input [1,3,640,640] float32`，**BGR、0..255**（0..1 会让 `obj` 从 0.998 掉到 0.004）
- 输出 12 个：`cls/obj/bbox/kps` × stride `8/16/32`，网格 80/40/20
- **`bbox` 是归一化的 `(cx, cy, w, h)`（0..1）**，不是 OpenCV `face_detect.cpp` 里的
  `cx=(col+dx)*stride / w=exp(dw)*stride`。用 OpenCV 那套解出来是 14×20 px 的角落小框
- 分数：`score = sqrt(clamp(cls) * clamp(obj))`，阈值 0.6
- **`kps`（5 点）与 bbox 不在同一坐标系**：实测眼底点解出 `y = -0.38`（画面外），
  三种常见解释都对不上，暂时不使用
- 实测：`lena.bmp` score 0.937/0.998；实时 8 秒 129/129 帧 100% 检出

## 三、FaceMesh 裁剪（已改善）

- MediaPipe 期望"紧致人脸裁剪"，喂整帧会得到散点云
- 现在从检测框推 ROI（不依赖 kps）：
  `side = 0.95 × max(boxW, 0.62 × boxH)`，中心 `(box.x + 0.5*boxW, box.y + 0.62*boxH)`
- 用 `DUMP_ROI=1` 导出 `roi_256.bmp` 目视核对：眼睛落在上三分之一、脸未被切
- 调试图：`outputs\roi_256.png`

## 四、HF `mesh.onnx` 的三处未文档化偏差（结论：放弃）

| 现象 | 实测 |
|---|---|
| 输入规范 | `[1,256,256,3] float32`，但 0..1 与 0..255 都给不出合理输出 |
| 置信输出 `Identity_1` | 恒为负 logit（-14 ~ -16），网格正确时也不翻正，不能当有效性判据 |
| 关键点输出 `Identity [1,1,1,1434]` | 1434 = 478×3；数值空间既不是 [0,1] 也不是 ×256（实测 -1149..447），`(y,x)` 交换测试也不成立 |

判定有效性的替代做法（已实现）：468 点里 ≥400 个落在裁剪框 [-0.15, 1.15] 内。
这样能稳定 PASS，但**点位不贴合五官**（见 `outputs\overlay_contours.png`、
`overlay_swap.png`：唇环画成大矩形、眼环漂到额头）。

## 五、转换链路受阻

- `pip install tflite2onnx` 成功（0.4.1），但转换该 tflite 时 `layout.py:16`
  抛 `IndexError: list index out of range`（动态维度 bug）
- `pip install tensorflow-cpu` 两次超时（`files.pythonhosted.org` 读超时），`tf2onnx` 无法使用
- HF API 间歇不可达

## 六、建议的下一步（按性价比排序）

1. **换一份有明确 I/O 文档的 468 点 ONNX**（192×192 RGB 0..1 → 468×3 归一化）。
   拿到后只需改 `kMeshSize` 与 `invW/invH`，其余管线不动。
2. 或在网络好的时段重试 `tensorflow-cpu` + `tf2onnx --tflite` 自行转换官方 tflite。
3. 兜底：阶段 2 先用 YuNet 的框 + 5 点做"粗略美型/红润"，口红等需要唇形轮廓的功能延后。

## 七、当前可用的调试开关

| 开关 | 作用 |
|---|---|
| `--model-check` | 打印两个模型的输入/输出签名 |
| `--face-probe --seconds=N` | 实时检测率 / 耗时 / 抖动统计 |
| `--face-probe --image=x.bmp` | 静态图跑通并输出 `face_probe_overlay.bmp` |
| `FACE_DEBUG=1` | 打印 box / mesh / ROI 细节 |
| `DUMP_ROI=1` | 导出 `roi_256.bmp`（喂给网格模型的裁剪图） |
| `DUMP_DET=1` | 导出 `det_input.bmp`（喂给检测模型的 640×640 张量） |
| `YUNET_PROBE=1` / `MESH_PROBE=1` | 枚举输入规范组合，打印分数/坐标范围 |
| `FACE_SWAP_XY=1` | 关键点 (x,y) 交换，验证输出轴向 |

## 八、性能现状

- 单次推理（检测+网格）：39–44 ms（det≈22 / mesh≈16）
- `Submit()` 已按 1/2 抽帧，摊到每个采集帧 ≈ 19.5 ms
- 采集/推流不受影响：30 fps、lag 80–100 ms
- 目标 10 ms 需接 DirectML EP 或改为 1/3 抽帧
---

## 九、2026-11-30 进展：转换受阻 + 红润落地

### 转换链路（已放弃，证据在此）

| 尝试 | 结果 |
|---|---|
| `storage.googleapis.com/mediapipe-assets/face_landmark.tflite`（官方 1.2MB） | 下载成功 |
| `tflite2onnx` 0.4.1 | 转换抛 `IndexError`（layout/tensor 两处） |
| 给 `tflite2onnx` 打两处 rank 守卫补丁 | 转换"成功"，但产出 ONNX 报 `ShapeInferenceError: Incompatible dimensions`，不可用 |
| `pip install tensorflow-cpu` | 两次超时；改用 curl 直链，30 分钟只下到 33MB/335MB（≈18KB/s） |
| `face_landmarker.task` 内置 `face_landmarks_detector.tflite`（2.5MB，float16） | 同样触发 tflite2onnx 的 bug |

结论：本机网络无法拉取 335MB 的 TF 轮子，库本身对该图有 bug。**转换为 ONNX 这条路在当前离线环境下不可行。**

### 已落地：红润（Ruddy）端到端

不依赖关键点，先做掉"美肤"里缺的一环：

| 层 | 改动 |
|---|---|
| `BeautyParams` | 新增 `float ruddy`（0..10），`bypass` 时一并清零 |
| `BeautyEngine` | `MapRuddy()`（0..10 → 0..1，`pow 0.75`）；在 BGRA→RGBA 拷贝的同一次循环里按肤色权重加暖：`r' = r + (255-r)*w/1600`、`b' = b - b*w/2400`，`w` 由 `r-b`（0..40）加权，灰白背景基本不动 |
| `config` | 平铺键 `"ruddy"`，加载/落盘/夹取/`MatchPreset` 全部覆盖 |
| 预设 | 自然课堂 0.5、提气色 2.0、逆光补光 0.8、原画 0 |
| UI | 「美颜与画质」第二行加 `红润` JellySlider，带 tooltip |

实测（`--beauty-probe`，合成图皮肤块区域）：

| 用例 | patch R | patch B | R−B |
|---|---|---|---|
| original | 220.8 | 149.1 | 71.8 |
| ruddy6 | 223.7 | 139.5 | **84.2**（+12.4） |
| bypass | 220.8 | 149.1 | 71.8（与 original 完全一致） |

回归：`--self-test` PASS、`--config-probe` PASS（0 mismatch）、`--capture-cadence` 30.1 fps。

### 仍阻断

468 点关键点模型未就位 → 瘦脸/大眼/下巴/瘦鼻/口红/腮红/亮眼全部无法实现。
需要一份 I/O 明确的 ONNX（192×192 或 256×256 输入、468×3 归一化输出）放进 `models\`。

---

## 十、2026-11-30 突破：官方权重转换成功，468 点已可用

### 转换成功路径（关键：换 PyPI 镜像）

```
pip install -i https://mirrors.aliyun.com/pypi/simple tensorflow-cpu   # 2.21.0，几十秒装完
pip install -i https://mirrors.aliyun.com/pypi/simple tf2onnx          # 1.17.0
python -m tf2onnx.convert --tflite testdata\face_landmark.tflite \
       --output testdata\flm_official.onnx --opset 13
```

官方直连 `files.pythonhosted.org` 只有 ~18 KB/s，换阿里云镜像后瞬间完成。
这一步是整条链路卡了两轮的唯一原因。

### 产出模型

| 项 | 值 |
|---|---|
| 文件 | `models\face_landmark_468.onnx`（2.3 MB，来自官方 `face_landmark.tflite`，Apache-2.0） |
| 输入 | `input_1 [1,192,192,3]` float32，RGB 0..1 |
| 输出 | `conv2d_21 [1,1,1,1404]`（468×3）、`conv2d_31 [1,1,1,1]`（人脸置信 logit） |

### 代码适配

- `meshW/meshH` 改为从 ONNX 签名读取（不再硬编码 256）
- 关键点缩放自适应：实测坐标落在 192 像素空间，`lmScaleX` 自动判定为 `1/192`
- 有效性判据沿用几何法（468 点里 ≥400 个在裁剪框内）

### 验证（`lena.bmp`，数值判据，不靠肉眼）

| 轮廓 | 包围盒 | 尺寸 | 判定 |
|---|---|---|---|
| 嘴唇（20 点环） | 0.492,0.522 → 0.626,0.585 | 0.134 × 0.063 | 正常嘴形 |
| 左眼（16 点环） | 0.440,0.397 → 0.516,0.415 | 0.076 × 0.018 | 正常眼形 |
| 右眼（16 点环） | 0.606,0.383 → 0.668,0.403 | 0.062 × 0.020 | 正常眼形 |

实时（6 秒，1280×720）：检出 **92/92 = 100%**，越界点 **0**，抖动 raw 0.0425 → filtered 0.0328（−23%）。

### 结论

**468 点关键点管线已打通**，阶段 2 的美型/淡妆具备实现条件。
唯一未达标的仍是耗时：单次推理 33.6 ms（摊到采集帧 ≈16.8 ms），目标 10 ms。

---

## 十一、阶段 2 首轮：滤镜崩溃，已回退保住可用性

### 写了什么

- `src/beauty/face_warp_filter.{h,cc}`：FaceWarpParams（人脸框/双眼/双颊/下巴/鼻翼 + 4 个强度），GLSL 做瘦脸、大眼、下巴、瘦鼻，全部带半径衰减，人脸外不动
- `src/beauty/makeup_filter.{h,cc}`：MakeupParams（唇中心/唇轴/半高/倾角、双颊、双眼半径），GLSL 做口红（带 0.8 上限保留唇纹）、腮红、亮眼
- `beauty_engine`：链改成 `SourceImage → FaceWarp → BeautyFace → Makeup → Brightness`，从 468 点推所有 uniform
- `BeautyParams` + `config.json` + UI 滑块 + 预设（自然课堂/提气色带克制参数）

### 卡在哪

接入后进程直接崩溃：`0xC0000005`，故障模块 **gpupixel.dll + 0x151c6**。

排查过的组合（全部复现同一崩溃）：

| 组合 | 结果 |
|---|---|
| 完整链 warp→beauty→makeup→brightness | 崩溃 |
| 只留 makeup 在链里 | 崩溃 |
| 只留 warp 在链里 | 崩溃 |
| 两个都不进链，但仍 `Create()` | 崩溃 |
| 两个都不创建 | 仍崩溃（此时是别的问题叠加） |
| GLSL 换成 gpupixel 自带的默认 shader | 崩溃 |
| DoRender 里完全不设 uniform | 崩溃 |

结论：**不是 GLSL、不是 uniform、也不是链序**，而是"在 exe 里派生 `gpupixel::Filter`"这条路径本身和 gpupixel.dll 内部的假设冲突（很可能与其 `Filter` 的注册/生命周期有关）。

### 当前状态（可用）

已把引擎回退到"美肤 + 红润"稳定版本，删除两个滤镜的编译单元，UI 上美型/淡妆改成一行提示：

```
美型与淡妆：关键点已就位，渲染滤镜待修复后开放
```

验证：`--self-test` PASS，程序正常运行（30fps，内存 ~449MB）。
**阶段 1 的 468 点管线完好**，`--face-probe` 仍可 100% 检出。

### 下一步建议（二选一）

1. **改集成方式**（推荐）：不派生 `Filter`，改用 GPUPixel 自带的
   `Filter::CreateWithFragmentShaderString(frag)` 造匿名滤镜实例，参数走
   `RegisterProperty`／`SetUniformValue`。这是库的官方路径，不涉及跨模块继承，
   最可能直接绕过崩溃。
2. 继续调崩溃：写一个只含 `DoRender(){return Filter::DoRender(true);}` 的
   passthrough 子类做最小复现，再逐个加成员/虚函数定位。

两种都在半小时~一小时的量级，但必须先解决才能继续美型/淡妆。

---

## 十二、改用工厂方式后仍然崩溃（当前状态：不可用，需回滚）

### 做了什么

按计划把 `FaceWarpFilter` / `MakeupFilter` 改成**不继承** `gpupixel::Filter`，改用
`Filter::CreateWithFragmentShaderString(frag)` 拿库实例，uniform 通过
`GPUPixelContext::SyncRunWithContext` + `GetGlProgram()->SetUniformValue(...)` 上传。

### 结果：仍然 0xC0000005，故障模块 gpupixel.dll +0x151c6

| 试验 | 结果 |
|---|---|
| 工厂方式 + 我们自己的 GLSL | 崩 |
| 工厂方式 + 换成 identity 着色器 | 崩 |
| 工厂方式 + 不设任何 uniform | 崩 |
| 两个滤镜完全不创建、链回到 beauty→brightness | **仍崩** |
| `build_app.bat -clean` 全量重建 gpupixel | 仍崩 |
| `git status` 确认 third_party/gpupixel 已回到 HEAD 原样 | — |
| `--capture-cadence` / `--config-probe`（不经引擎） | ✅ PASS |

也就是说：崩溃已经不在"滤镜"上，只要 `BeautyEngine::Process` 走到 `src->Render()`
这条链上就会崩，而同样的链在本轮改动之前是好的。

### 结论与教训

1. 这轮改动把可用状态弄丢了，且**仓库没有版本控制**（主工程不是 git），无法安全回滚。
   **首要动作：`git init` + 首次提交**，之后每个小改动一提交。
2. 继续盲试已无意义。`0x151c6` 是 gpupixel.dll 内的固定偏移，需要：
   - 用 VS/WinDbg 附加，看到真实调用栈；或
   - 用 `/MAP` 生成 gpupixel 的 map 文件，把偏移解析成函数名。
3. 在拿到栈之前，不要再往链上加减滤镜。

### 代码现状（都在，只是没启用）

- `src/beauty/face_warp_filter.{h,cc}`、`makeup_filter.{h,cc}`：工厂方式已写好
- `beauty_engine` 已回退到 `beauty→brightness`，`warp_/makeup_` 置空
- `third_party/gpupixel` 与 HEAD 一致（未留补丁）

---

## 十三、根因找到并修复：`brightness_->AddSink(sink_)` 被漏掉

### 抓栈方式（无需 WinDbg）

机器上没有调试器，改为在程序内装 `SetUnhandledExceptionFilter` + dbghelp 走栈
（`src/crash_handler.cc`，输出到 `logs\crash.txt` 并同步打印）。第一个 try 就抓到：

```
exception 0xC0000005 at gpupixel.dll+0x151c6
  #00 gpupixel::GPUPixelFramebuffer::Activate+0x6
  #01 gpupixel::SinkRawData::RenderToOutput+0x196
  #02..04 (Render 链路)
```

### 根因

我把 `beauty_engine.cc` 重写时漏了 `brightness_->AddSink(sink_);`。
链尾没有接上 sink，`SinkRawData::RenderToOutput` 就去 `framebuffer_->Activate()`
——空指针，崩在库里的 `+0x151c6`。

**跟继承 Filter、跟 GLSL、跟工厂方式都无关。** 之前"删掉滤镜也崩"正是因为它本来就崩。

### 修复

链恢复为：`SourceImage → FaceWarp → BeautyFace → Makeup → Brightness → SinkRawData`，
并在 Init 里显式保证 sink 一定被接上（注释写明原因，避免再犯）。

### 验证结果

| 项 | 结果 |
|---|---|
| `--self-test` | **PASS** |
| `--face-probe --image=lena.bmp` 效果强度 | 人脸区平均差 **21.02**，四角最大差 **0.00**（背景零变化，符合"不拉扯背景"的硬要求） |
| `--face-probe --seconds=6` 实时 | 检出 **92/92 = 100%**，越界点 **0**，抖动 −21% |
| 单次推理耗时 | avg 34.3 ms / p95 47 ms（**未达 ≤10 ms 目标**，唯一未过关项） |
| 应用运行 | 30 fps，lag 89–102 ms，内存 500 MB |

### 版本控制

`C:\beauty_vcam_v1` 已 `git init` 并提交两次：

```
83dad51 feat(beauty): face warp + makeup filters via gpupixel factory; fix sink tail
5d7d76d chore: initial import - 468pt face tracking, ruddy, jelly UI
```

### 剩余工作

1. 性能：34 ms → 10 ms（抽帧 1/3 或 DirectML）
2. 打包：`make_dist.bat` / `verify_dist.ps1` 加 `onnxruntime.dll` 与 `models\`
3. 人工验收：瘦脸/大眼/口红/腮红的实际观感

### Reshape calibration (native FaceReshapeFilter enabled)

FaceReshapeFilter reads only 17 slots of the landmark array:
thinFace (3,44) (29,44) (7,45) (25,45) (10,46) (22,46) (14,49) (18,49) (16,49)
bigEye (74,72) (77,75) with radius = |corner - centre| * 5.

Feeding it kGpu111To468 melted the face because that table was derived for the
makeup mesh: 44..49 resolve to nose points and 46/49 even collided on the same
468 vertex, so curveWarp() divided by a zero radius; 74/77 resolved to the
temples, so the eye discs covered the whole mid-face.

src/beauty/reshape_points.h now owns a *separate* mapping (lipstick/blusher keep
kGpu111To468 untouched):
  44 = 168 nose root, 45 = 4 nose tip, 46 = 0 philtrum, 49 = 175 chin centre
  74 / 77 = geometric centre of each eye ring (mean of 4 ring vertices)
  72 / 75 = synthesised: centre + 0.45 * (inner corner - centre)
            -> ~45 px radius; a real corner gave 95 px (bulge), a lid point 20 px
            (no visible effect).

Levels: thin 0..0.15 (shader's documented range), eye 0..0.18 (kEyeZoomScale).
Verified with --face-probe --image=testdata\lena.bmp at slider 10: face diff
14.2, worst corner 0.00, flip(mirror on) vs unmirrored 0.00.
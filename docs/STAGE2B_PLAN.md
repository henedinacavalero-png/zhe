# 阶段 2B 实施方案：高清采集与「基础设置」升级

> 计划模式产出，未改动任何代码。前置阅读：`PROJECT_FULL.md`（9 条硬约束全部适用）。
> 证据时间：2026-11-27

---

## 一、先摆事实：本机摄像头原生能力（实测枚举）

用只读探针（`IMFSourceReader::GetNativeMediaType`）枚举 `HP FHD Camera`，结果：

| 分辨率 | 子类型 | 帧率 |
|---|---|---|
| 640×480 | NV12 / MJPG | 30 / 15 |
| 640×360 | NV12 / MJPG | 30 / 15 |
| 1280×720 | NV12 / MJPG | 30 / 15 |
| **1920×1080** | **NV12 / MJPG** | **30 / 15** |
| 640×480 | YUY2 | 30 / 15 |
| 640×360 | YUY2 | 30 / 15 |

结论（直接影响方案）：

1. **1920×1080@30 的 MJPG 与 NV12 都存在**，计划书的 1080p 主线成立。
2. **YUY2 只有 640×480 / 640×360**，这台设备不存在"YUY2 上 1080p 掉到 5fps"的问题；
   但仍然要在 UI 里提供格式选择，因为换一台摄像头情况可能不同。
3. 1080p30 NV12 的原始码流约 **93 MB/s**（1920×1080×1.5×30），超过 USB 2.0 的 60 MB/s 上限；
   能跑说明该口是 USB 3.x。**MJPG 压缩后约 10–25 MB/s**，对 USB 2.0 更安全 ——
   所以默认仍走 MJPG，NV12 作为可选项（画质略好、带宽高）。

### 探针顺带踩到的两个 MF 坑（写进方案，避免实现时返工）

| 现象 | 原因 | 正确写法 |
|---|---|---|
| `SetNativeMediaType` 返回 `0x80004003 (E_POINTER)` | 第三个参数 `DWORD* streamFlags` 不能传 `nullptr` | 传 `DWORD flags = 0;` 的地址 |
| `MFCreateSourceReaderFromMediaSource` 返回 `0x80070057` | 同时设置 `MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING` 与 `ENABLE_ADVANCED_VIDEO_PROCESSING` 冲突 | 只设 `ENABLE_ADVANCED_VIDEO_PROCESSING` + `MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS`（现有代码就是这样，别动） |

### 待补测（当前被占用）

**YY开播**（`YYAnchor` / `yyobs` / `VCamSplitCamRename`）正持有摄像头，`--self-test` 现为 0 帧。
因此「1080p MJPG 实际帧率、单帧耗时、CPU 占用」必须在关闭 YY 后补测，作为阶段 2 的验收数据。
方案里的性能预期只是估算，不作为承诺值。

---

## 二、架构改动

### 2.1 采集配置结构（新增，向后兼容）

```cpp
// src/capture/icapture_source.h
enum class CaptureFormat { Auto, Mjpeg, Nv12, Yuy2, Rgb32 };

struct CaptureConfig {
    int width = 960, height = 720, fps = 30;
    CaptureFormat format = CaptureFormat::Auto;
    ColorSpace colorSpace = ColorSpace::Auto;   // Auto / BT601 / BT709
    ColorRange colorRange = ColorRange::Default; // Default / Limited / Full
};
```

`ICaptureSource::Start` 增加一个带 `CaptureConfig` 的重载；旧签名保留（内部转成默认配置），
避免一次性改爆调用点。

### 2.2 能力枚举

```cpp
struct NativeFormat {
    int width, height;
    std::vector<int> fps;                    // 去重升序
    std::vector<CaptureFormat> subtypes;     // 该分辨率下可用的采集格式
};

static int MfCapture::EnumerateFormats(int deviceIndex, std::vector<NativeFormat>& out);
static CaptureConfig MfCapture::Recommend(const std::vector<NativeFormat>&);  // 1080p30 MJPG 优先
```

去重规则：同一 `(w,h)` 合并，fps 与 subtype 去重排序；`Auto` 不进列表。

**推荐算法**（`Recommend`）：
1. 有 `1920×1080 @≥30` → 选 MJPG@30；
2. 否则取"分辨率最高且 fps≥30"的组合，格式优先 MJPG → NV12 → YUY2 → RGB32；
3. 都没有 30fps 就取分辨率最高 + 该分辨率最高 fps。

### 2.3 打开流程（`OpenInternal`）

```
枚举 native types
  → 按 CaptureConfig 匹配（精确 → 同分辨率换格式 → 降分辨率保 fps → 设备默认）
  → 复制该 native type，写入色彩属性（见 2.4）
  → IMFSourceReaderEx::SetNativeMediaType(stream, type, &flags)
  → SetCurrentMediaType(RGB32 @ native w/h, fps)
  → 校验 GetCurrentMediaType 实际协商结果（可能与请求不同，以实际为准）
  → 记下 curStride_ / 实际 w,h / 实际 fps
```

失败一律回落到"当前 V1 行为"（直接请求 RGB32 指定尺寸），不允许打开失败。

### 2.4 色彩空间 / 色彩范围

两段式，先 MF 后软件兜底：

1. **MF 尝试**：在 native type 上设 `MF_MT_YUV_MATRIX`（BT601/BT709）、
   `MF_MT_VIDEO_NOMINAL_RANGE`（0-255 / 16-235）。注意这两项对 **RGB32 输出类型**基本无效，
   必须设在**输入（native）类型**上，且驱动可能直接忽略。
2. **判定是否生效**：新增 `--color-probe`：分别在 Default/Limited/Full 下抓帧，比较黑位与
   白位（P1/P99 分位亮度）与整帧均值，差值超阈值才算生效。
3. **软件兜底**：范围校正用 256 项 LUT（每通道一条），在 BGRA→RGBA 拷贝时顺带做：
   - Limited→Full：`y' = clamp((y-16)*255/219)`
   - Full→Limited：`y' = clamp(y*219/255+16)`
   代价是一次查表，1080p 约 0.3–0.6 ms，可接受。
4. **601/709**：如果 MF 不认，**不做软件近似**（RGB 已经过转换，反转矩阵会失真），
   在 UI 里置灰并标注"当前设备/驱动不支持"，只保留「自动」。

### 2.5 输出变换（裁切 / 镜像 / 翻转 / 旋转）

新增：

```cpp
struct OutputTransform {
    int cropX = 0, cropY = 0, cropW = 0, cropH = 0;  // 0 = 全帧
    bool mirror = false, flipV = false;
    int rotate = 0;                                   // 0/90/180/270
};
```

- 在 `BeautyEngine::Process` 的 BGRA→RGBA 单趟拷贝里完成，**不额外整帧拷贝**：
  - 裁切：按行 `memcpy`（源偏移 = cropX*4，长度 = cropW*4）
  - 水平镜像：行内反向逐像素（现有逻辑）
  - 垂直翻转：行序反向
  - 180°：行序反向 + 行内反向（等价 flipV+mirror 组合）
  - 90°/270°：逐像素转置（最慢的一条，见待拍板问题 4）
- **尺寸对齐**：`cropW/cropH` 与旋转后的 `outW/outH` 一律向下对齐 4；不对齐时裁剪 1–3 像素。
- **4:3 裁切**：`cropH = capH`，`cropW = align4(capH * 4 / 3)`；若 `cropW > capW` 则改为按宽度裁高度
  （竖屏/方图设备）。1920×1080 → 1440×1080；1280×720 → 960×720。

### 2.6 尺寸变化时的安全重建

主循环已有"输出尺寸 vs sink 尺寸"的天然检查点，补一条：

```cpp
if (sink.Running() && (engine.OutputWidth() != sink.Width() || ...)) {
    sink.Stop();                       // 先停（会 join 发送线程）
    sink.Start(newW, newH, fps, err);   // 再按新尺寸建
}
```

切采集配置的顺序固定为：`capture.Stop()` → `sink.Stop()` → 改配置 → `capture.Start()`
→ `sink.Start()`。预览纹理由 `EnsureTexture(w,h)` 自动重建，无需额外处理。

### 2.7 UI：左侧分栏

```
┌──────────────┬──────────────────────────────────────────────┐
│ 基础设置      │  摄像头 [HP FHD Camera ▼]        [调整画质…] │
│ 美颜设置      │  分辨率 [1920×1080 ▼]  帧率 [30 ▼]           │
│ 色彩设置(敬请)│  采集模式 [MJPEG ▼]    输出比例 [4:3 高清 ▼] │
│ 绿幕抠图(敬请)│  色彩空间 [自动 ▼]     色彩范围 [默认 ▼]     │
│              │  镜头方向 □水平 □垂直  旋转 [0° ▼]           │
├──────────────┴──────────────────────────────────────────────┤
│ 预览区（上半）                                               │
├─────────────────────────────────────────────────────────────┤
│ 状态行：输出 1440x1080 | 采集 1920x1080 MJPG@30 | 28.7 fps    │
└─────────────────────────────────────────────────────────────┘
```

- 「基础设置」下拉联动：选分辨率后，帧率/采集模式列表按该分辨率的原生能力刷新。
- 选中项若不在能力列表（例如换摄像头），回落到 `Recommend()` 结果并在状态行提示。
- 「美颜设置」= 现有预设 + 磨皮/美白/锐化/亮度/镜像。
- 「色彩设置」「绿幕抠图」= 占位页，写一句"将在后续版本提供"，不做假控件。
- 左侧栏宽约 150 px；窗口仍按工作区自适应；字体保持 `ChineseFull`；硬件窗口仍走独立 HWND。

### 2.8 config.json（平铺键，向下兼容）

新增键：

```
cap_width / cap_height / cap_fps     采集分辨率与帧率（与 width/height 分开）
cap_format     auto|mjpg|nv12|yuy2|rgb32
output_aspect  crop43|native         4:3 居中裁切 / 原始比例
color_space    auto|601|709
color_range    default|limited|full
flip_v         true|false
rotate         0|90|180|270
```

- 旧键 `width/height/fps` 保留语义：**输出**尺寸的历史配置在读取时映射为
  `cap_width/height`（若新键缺失），保证旧 config 不炸。
- 保存仍是临时文件 + `MoveFileEx(WRITE_THROUGH)`。

---

## 三、分阶段任务与验证

### 阶段 1：能力枚举 + 高清 MJPEG 采集 + 色彩控制

改动：`icapture_source.h`、`mf_capture.h|.cc`、`main.cc`

实现：
- `EnumerateFormats` / `Recommend` / `Start(CaptureConfig)`
- native type 选择 + `SetNativeMediaType`（记得 `&streamFlags`）
- 色彩属性写入 + `--color-probe` 判定
- CLI：`--list-formats [--device=N]`、`--test-capture-modes`、`--color-probe`

自动验证（全绿才进阶段 2）：
1. `--list-formats` → 打印上表 20 条原生格式，退出码 0
2. `--test-capture-modes` → 1080p MJPEG 抓 30 帧 → 720p → 回 1080p，连续 3 轮；
   每轮校验：拿到帧、实际尺寸正确、fps≥24、`CameraProps` 每轮 Attach/Detach 无异常，退出码 0
3. `--color-probe` → 输出 Default/Limited/Full 的黑位/白位/均值，明确"MF 生效"或"需软件兜底"
4. 回归 `--self-test --seconds=10`（960×720）不退化

> 前置：**必须先关闭 YY开播**，否则摄像头被独占（本次就是这个原因导致测不出帧）。

### 阶段 2：4:3 裁切 + 镜头方向 + 1080p 性能

改动：`frame.h`、`beauty_engine.h|.cc`、`softcam_sink.h|.cc`、`main.cc`

实现：单趟变换（2.5）、尺寸对齐、sink 重建、色彩范围 LUT 兜底、CPU 占用采集

自动验证：
1. `--orient-probe`：合成非对称图（左上角红块 + 右上绿 + 左下蓝），对 8 种组合
   （裁切 / 镜像 / 翻转 / 90 / 180 / 270）校验像素坐标与输出尺寸，且宽高 %4==0，退出码 0
2. `--self-test --seconds=10` 分别测 `1920×1080→1440×1080` 与 `1920×1080(16:9)`：
   打印 fps / p50 / p95 / CPU / steady 内存；要求 fps≥24 且无泄漏
3. 推流 1440×1080 + `grab_cam.exe out.bmp 3000 1440 1080` → 字节数恰为 **4,665,600**，
   画面正立、无偏色；再跑一次 1080×1440（旋转 90°）确认宽高交换

### 阶段 3：左侧分栏 UI + config + 打包回归

改动：`config.h|.cc`、`preview_window.h|.cc`、`verify_dist.ps1`、`PROJECT_FULL.md`

自动验证：
1. `--config-probe` 覆盖全部新键 + 旧版 V1/2A config 兼容，退出码 0
2. `build_app.bat`(0 error) → `make_dist.bat` → `verify_dist.ps1`(全 PASS)
   → `verify_softcam.ps1`(7/7) → `dist --self-test`(PASS) → `--beauty-probe`(PASS)
3. `--orient-probe`、`--list-formats` 在打包版上各跑一次

人工验收：切 960×720 ↔ 1920×1080(MJPG)→1440×1080(4:3) 看清晰度与流畅度；逐项试色彩空间/
范围/翻转/旋转/「调整画质」；保存配置重启验证恢复；授课软件确认铺满无黑边。

---

## 四、风险与对策

| 风险 | 影响 | 对策 |
|---|---|---|
| 1080p 单帧 CPU 变换超 33 ms | 掉到 <24 fps | 裁切走 memcpy、镜像走行内反向；90/270 单独优化或先禁用（问题 4） |
| MJPEG 解码 MFT 缺失 | 打开失败 | 回落 NV12 → YUY2 → 设备默认，绝不打开失败 |
| 驱动忽略色彩属性 | 切换无视觉变化 | `--color-probe` 判定 + 软件 LUT 兜底；601/709 置灰 |
| 换摄像头后配置里的模式不存在 | 打不开 | 一律回落到 `Recommend()`，状态行提示实际生效值 |
| 尺寸变化未重建 sink | 越界/花屏 | 统一"先停后建"顺序；sink 内部校验 w/h%4==0 |
| 授课软件只认 4:3 | 黑边/压扁 | 默认 `crop43`，1440×1080 与 960×720 同为 4:3 |

---

## 五、需要你拍板的 4 件事

**1) 1080p 帧率不达标时怎么办？**
- A（推荐）首次切 1080p 实测 <24 fps → 自动降到 720p 并在状态行红字提示"已自动降档"
- B 保持用户选择，只提示"当前帧率偏低，可切 720p"
- C 不提示，照旧

**2) 色彩范围/空间的兜底策略？**
- A（推荐）MF 优先；范围用软件 LUT 兜底保证生效；601/709 若被忽略则置灰标注"驱动不支持"
- B 只用 MF，不生效就把三项都置灰
- C 全部软件近似（含 601/709 用色相近似，可能偏色）

**3) 4:3 取景方式？**
- A（推荐）居中裁切（1920×1080 → 1440×1080），现在不做偏移
- B 同时提供水平偏移滑块（-100%..100%），可以让人脸偏左/偏右
- C 不裁切，直接按原始比例输出

**4) 90°/270° 旋转要不要做？**
- A 做（逐像素转置，1080p 预计 +3–6 ms，可能掉到 24 fps 附近，界面标注代价）
- B（推荐先做 0/180 + 翻转，90/270 下拉里先置灰"暂不支持"，等 1080p 实测后再补）
- C 做，且允许降到 720p 来换帧率

回复形如 `1A 2A 3A 4B`。确认后我立即开工阶段 1（会先提示你关掉 YY开播，否则摄像头被独占）。

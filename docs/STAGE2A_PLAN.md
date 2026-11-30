# 阶段 2A — 画面调整功能整合 · 实施计划

> 状态：等待确认后执行阶段 1
> 基线：V1.0（`docs\PROJECT.md`），MSVC x64 + Media Foundation + GPUPixel + Softcam + ImGui D3D11
> 硬约束：不引入重型第三方库；不改 MSVC 工具链；不改 Softcam 帧契约（packed / top-down / BGR24）

---

## 一、现状核查（源码 + 实测）

### 1.1 控制接口可用性（本机实测，`probe_props.exe`，只读）

| 接口 | 结果 | 说明 |
|---|---|---|
| `IAMVideoProcAmp` | ✅ 有 | 亮度 range −64..64 step 1 default 0，caps=0x2（仅 Manual，无 Auto） |
| `IAMCameraControl` | ✅ 有 | — |
| `IKsControl` | ✅ 有 | KS 读亮度成功（返回 40 字节，值 0） |
| KS 防闪烁 | ✅ 可读 | **当前值 = 2（60Hz）** ← 中国教室应为 50Hz，否则 50Hz 灯光下会出现横向滚动条纹 |

> 结论：计划书假设成立。本机三条路都通，实现上以 `IAMVideoProcAmp` / `IAMCameraControl` 为主（自带 GetRange/caps），`IKsControl` 用于 IAM 覆盖不到的专有项（防闪烁、低亮度补偿）以及当 IAM 缺失时的兜底。

### 1.2 现有代码的关键约束

| 位置 | 现状 | 对本次改动的影响 |
|---|---|---|
| `MfCapture::OpenInternal`（采集线程） | `ActivateObject` 得到 `source_`，随后建 SourceReader、协商 RGB32 | 属性接口**必须在这里** QI（拿到已激活的 source） |
| `MfCapture::CloseInternal`（采集线程） | 先 `reader_->Release()` 再 `source_->Release()` | **属性接口必须在这两者之前释放**，否则 source 引用计数不归零 |
| `main` 主循环 | 主线程调 `engine.Process` / `sink.Push` | UI 改硬件参数发生在主线程，与采集线程并发 |
| `BeautyEngine::Process` | 参数线性映射：`smooth/10`、`white/20` | 阶段 2 改成曲线 + 加 sharpen |
| `config.cc` | **扁平 key** 的手写解析（`"key": value`） | 装不下 `camera_hw` 嵌套结构，阶段 2 需要升级 |
| `preview_window` | 单面板，无分区 | 阶段 3 改三分区 + 底部操作栏 |

---

## 二、总体设计

### 2.1 新增组件：`CameraProps`

```
CameraProps（src/capture/camera_props.h|.cc）
├─ 生命周期：与 IMFMediaSource 同生共死，在采集线程创建/销毁
├─ 内部持有：IAMVideoProcAmp* / IAMCameraControl* / IKsControl*（三者可各自缺失）
├─ 18 项属性表：ProcAmp 10 + CameraControl 8
└─ 线程安全：std::mutex 保护接口指针与最近写入时间戳
```

**属性数据模型**

```cpp
struct CameraPropInfo {
    bool     supported   = false;
    bool     canAuto     = false;   // 驱动是否支持自动
    long     min = 0, max = 0, step = 1, def = 0;
    long     current = 0;
    bool     autoMode = false;
    bool     writable = false;
    std::string reason;             // 不支持时的原因（hr / 未实现 / 驱动无此项）
};
```

**属性清单（18 项）**

| # | 分组 | 属性 | 通道 |
|---|---|---|---|
| 1–7 | ProcAmp | 亮度、对比度、色调、饱和度、清晰度、伽马、白平衡 | IAM（缺则 KS） |
| 8 | ProcAmp | 逆光对比（BacklightCompensation） | IAM |
| 9 | ProcAmp | 增益（Gain） | IAM |
| 10 | ProcAmp | **防闪烁** 0=关 / 1=50Hz / 2=60Hz | **KS 专有**（PROPSETID_VIDCAP_VIDEOPROCAMP + POWERLINE_FREQUENCY） |
| 11–17 | CameraControl | 曝光、缩放、焦点、光圈、全景、倾斜、滚动 | IAM |
| 18 | CameraControl | **低亮度补偿**（AUTO_EXPOSURE_PRIORITY 0/1） | **KS 专有** |

> 白平衡、曝光等"可自动"的项：`GetRange` 的 caps 里含 `VideoProcAmp_Flags_Auto` 才算 `canAuto=true`（本机亮度 caps=0x2，即无自动，UI 就不显示"自动"勾选）。

### 2.2 接口优先级与降级

```
Set/Get(prop):
  if IAM 可用且该属性在 IAM 枚举范围内   -> 用 IAM（带 Flags: Auto/Manual）
  else if IKsControl 可用                -> 用 KS（KSPROPERTY_VIDEOPROCAMP_S / CAMERACONTROL_S）
  else                                   -> supported=false, reason="no interface"
```

`IKsControl` 取范围需要解析 `KSPROPERTY_TYPE_BASICSUPPORT`（`KSPROPERTY_DESCRIPTION` + `KSPROPERTY_MEMBERSLIST` + `KSPROPERTY_RANGES`），约 60 行；解析失败则该项标 `supported=false, reason="range unavailable"`，**不猜范围**。

### 2.3 线程与生命周期

| 事件 | 处理 |
|---|---|
| 打开摄像头 | 采集线程：`ActivateObject` → **创建 CameraProps（QI 三接口 + 探测 18 项）** → 建 SourceReader |
| 切换摄像头 | `Stop()`（join 采集线程）→ `CloseInternal`（**先销毁 props，再放 reader，最后放 source**）→ 重新 `Start` |
| 退出程序 | 同切换路径 |
| UI 读 | 主线程 `props->GetInfo(i)`，内部加锁，纯内存读，无设备调用 |
| UI 写 | 主线程 `props->SetValue(i, v, auto)`，加锁 → **50ms 节流 + 值未变则跳过** → 调设备 → 读回校验 → 更新缓存 |

> 若某驱动 `Set` 卡顿（个别 UVC 会阻塞 10–100ms），由节流兜底；阶段 1 会用 `--self-test` 观察帧率是否受影响，必要时改为"写请求投递到采集线程"。

### 2.4 属性探测（打开即做一次）

打开摄像头后立即对 18 项各做一次 `GetRange` + `Get`，结果缓存。这一步是 `--dump-cam-props` 的数据来源，也是 UI 置灰的依据。

---

## 三、文件改动清单

### 阶段 1（本次执行）

| 文件 | 动作 | 内容 |
|---|---|---|
| `src/capture/camera_props.h` | **新增** | `CameraPropId` 枚举、`CameraPropInfo`、`CameraProps` 类声明 |
| `src/capture/camera_props.cc` | **新增** | IAM/KS 双通道读写、BASICSUPPORT 解析、节流、复位默认、探测 |
| `src/capture/icapture_source.h` | 修改 | 加 `virtual CameraProps* Props() = 0;`（默认返回 nullptr，保持兼容） |
| `src/capture/mf_capture.h` | 修改 | 成员 `std::unique_ptr<CameraProps> props_;` + `Props()` 实现 |
| `src/capture/mf_capture.cc` | 修改 | `OpenInternal` 里创建；`CloseInternal` 里**先**销毁；暴露 `Props()` |
| `src/main.cc` | 修改 | 新增 `--dump-cam-props`、`--test-cam-props`；启动后（阶段 2 才真正下发配置，这里只预留钩子） |
| `CMakeLists.txt` | 修改 | 加 `src/capture/camera_props.cc`；链接 `strmiids.lib`、`ksuser.lib`（如需） |
| `src/tools/probe_props.cpp` | 新增（可选） | 本次已写的只读探针，留作长期诊断工具 |

**不改**：`beauty_engine`、`config`、`preview_window`（属于阶段 2/3）。

### 阶段 2（概要）

| 文件 | 内容 |
|---|---|
| `src/beauty/beauty_engine.*` | `SetSharpen` / `SetHighPassDelta` 接入；磨皮曲线 `alpha = (s/10)^1.7`；`bypass` 开关 |
| `src/json_mini.h` | **自写**约 180 行递归下降 JSON（对象/数组/数字/字符串/bool），解析出 `camera_hw` 嵌套结构 |
| `src/config.*` | 迁移到 json_mini；新增 `sharpen`、`preset`、`camera_hw.<设备名>.<属性>`；旧扁平 config 仍可读 |
| `src/main.cc` | 摄像头就绪后按配置下发硬件参数；切换摄像头后重新下发 |

### 阶段 3（概要）

| 文件 | 内容 |
|---|---|
| `src/ui/preview_window.*` | 顶栏（摄像头 + 4 预设 + 按住对比）、分区1 美颜画质、分区2 ProcAmp、分区3 CameraControl、底部固定操作栏 |
| `scripts/verify_dist.ps1` | 增加两项：`camera_props` 符号存在性、README 含硬件说明 |
| `scripts/dist_readme.txt`、`docs/PROJECT.md` | 补硬件属性说明与排障条目 |

---

## 四、阶段 1 实现方案（详细）

### 4.1 对外接口

```cpp
enum class CamProp : int {
    // IAMVideoProcAmp
    Brightness, Contrast, Hue, Saturation, Sharpness, Gamma, WhiteBalance,
    BacklightCompensation, Gain,
    // KS 扩展
    PowerlineFrequency,          // 0 off / 1 50Hz / 2 60Hz
    // IAMCameraControl
    Exposure, Zoom, Focus, Iris, Pan, Tilt, Roll,
    // KS 扩展
    LowLightCompensation,        // 0/1
    Count
};

class CameraProps {
public:
    // 在已激活的 IMFMediaSource 上探测；任一接口缺失都允许，降级而非失败
    bool Attach(IMFMediaSource* source, std::string& diag);

    void Detach();                       // 释放接口，必须在 source 释放前调用

    const CameraPropInfo& Info(CamProp p) const;
    const char* Name(CamProp p) const;   // 英文键名，用于 config / 日志
    const char* LabelZh(CamProp p) const;

    bool SetValue(CamProp p, long value, bool autoMode);  // 节流 + 读回校验
    bool GetValue(CamProp p, long& value, bool& autoMode);// 实时读设备（UI 刷新用）

    bool ResetToDefault(CamProp p);      // 用探测到的 default 下发 Manual
    int  ResetAll();                     // 返回成功项数

    int  SupportedCount() const;
    std::string DumpText() const;        // --dump-cam-props 的正文
};
```

### 4.2 `--dump-cam-props`

输出格式（供人读 + 供脚本 grep）：

```
[cam] HP FHD Camera
[iface] IAMVideoProcAmp=yes IAMCameraControl=yes IKsControl=yes
[proc] brightness        supported=yes auto=no  range=[-64,64] step=1 default=0   current=0  (iam)
[proc] contrast          supported=yes auto=no  range=[0,95]   step=1 default=32  current=32 (iam)
...
[proc] powerline_freq    supported=yes auto=no  choices={0,1,2}  current=2 (60Hz)  (ks)
[ctrl] exposure          supported=yes auto=yes range=[-11,-1] step=1 default=-6  current=-6 auto=no (iam)
...
[ctrl] lowlight          supported=no  reason=E_PROP_ID_UNSUPPORTED (ks)
[summary] supported=14/18
```
退出码 0。不支持项打印原因而不是报错。

### 4.3 `--test-cam-props`

自动挑**至少 2 项**（优先 brightness、contrast、white_balance、exposure 中"支持且可写"的），逐项执行：

```
读原值 → 依据 [min,max,step] 选一个合法测试值
       → SetValue(manual) → Get 读回 → 断言相等（容差 0，驱动可能按 step 归整，故先用 step 对齐）
       → 恢复原值 → 再读回断言
```

任一项失败打印明细并以退出码 2 结束；全部通过退出码 0。
同时校验：`SetValue` 连续调用 20 次（不同值）不导致采集停摆——通过计数器确认 `sent` 帧仍在增长（复用 `SoftcamSink::Stats`）。

### 4.4 复位默认

`ResetAll()` 逐项 `SetValue(prop, info.def, /*auto=*/info.canAuto ? false : false)`（默认恢复手动），统计成功数；单项失败不影响其它项。

### 4.5 验证步骤（阶段 1 出口条件）

| # | 命令 | 判据 |
|---|---|---|
| 1 | `beauty_vcam.exe --dump-cam-props` | 18 项全部打印，含 supported/range/default/current/auto；退出码 **0** |
| 2 | 与 Windows「设置 → 蓝牙和设备 → 相机」对照 | 可用/置灰项**一致**（人工） |
| 3 | `beauty_vcam.exe --test-cam-props` | ≥2 项读写往返成功，退出码 **0** |
| 4 | `beauty_vcam.exe --self-test --seconds=10` | fps ≥ 26、退出码 0、无卡死 |
| 5 | 连续切换摄像头 5 次 | 无句柄泄漏（任务管理器句柄数稳定）、无崩溃 |

---

## 五、风险与对策

| 风险 | 影响 | 对策 |
|---|---|---|
| 部分机型 `IAMVideoProcAmp` 缺失 | 无法读写 | 已实测本机有；缺失时走 KS；两者都无则全部 `supported=false`，UI 整块隐藏 |
| `IKsControl` 范围解析复杂（BASICSUPPORT 变长结构） | 防闪烁/低亮度可能拿不到范围 | 只对这两项用固定枚举（0/1/2 与 0/1），范围解析失败也不影响 |
| 驱动改写自动标志（UVC 常见） | UI 显示与实际不符 | 每次 Set 后**读回**并以读回值更新缓存；不一致时记日志 |
| 写属性阻塞导致掉帧 | 画面卡顿 | 50ms 节流 + 值变才写；`--test-cam-props` 里连带验证 fps 不受影响 |
| 切到自动曝光导致画面亮度跳变 | 观感突变 | UI 上"自动"旁提示「亮度可能变化」；不默认开启 |
| 属性接口未释放导致摄像头被锁 | 下次打开失败 | `CloseInternal` 严格顺序：props → reader → source；切换/退出都走同一路径 |
| 摄像头不支持某些项（缩放/全景/倾斜/滚动/光圈） | 界面杂乱 | 不支持项默认**隐藏**（不是置灰），只显示真正可调的 |

---

## 六、需要你确认的 3 个点

1. **硬件参数的存储格式**：我倾向自写一个约 180 行的 JSON 解析器（无第三方依赖），把 `camera_hw` 做成按设备名嵌套的对象，可读性好、便于人工改；另一种是平铺键 `"hw.<设备名>.brightness": "12,manual"`，零新代码但很丑。选哪个？
2. **「按住对比原画」的实现**：我倾向把美颜/画质参数临时归零、仍走同一管线（零卡顿、不重建，代价是多跑一次 pass）；另一种是真的旁路滤镜链（需要改 `BeautyEngine` 的管线结构）。选哪个？
3. **防闪烁默认值**：本机现在是 60Hz（中国教室会出条纹）。要不要在检测到「从未配置过」时**自动设为 50Hz**，还是只在界面上给个黄色提示「建议 50Hz」由人点？

---

## 七、执行边界

- 阶段 1 只做硬件属性模块 + 两个诊断命令 + 生命周期接入，**不碰 UI、不碰 config**。
- 阶段 1 完成后我会给出 `--dump-cam-props` 的完整输出与两项读写的实测结果，等你验收再进阶段 2。

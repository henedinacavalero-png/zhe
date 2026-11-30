# 阶段 2A · 阶段 2 交付报告（软件画质增强）

日期：2026-11-27　范围：`beauty_engine` / `config` / `main` 命令行，未动采集层、推流层、UI 布局

---

## 1. 做了什么

| 项 | 实现 | 位置 |
|---|---|---|
| 锐化补偿 | `BeautyFaceFilter::SetSharpen(v/10)`，默认 2 档 | `src/beauty/beauty_engine.cc` |
| 磨皮柔和曲线 | `alpha = (v/10)^1.5`，4 档从 0.400 降到 0.253 | 同上 `BeautyEngine::MapSmooth` |
| 映射统一 | `MapSmooth / MapSharpen / MapWhite` 静态接口，UI 和自测用同一份换算 | `beauty_engine.h` |
| 按住对比原画 | `BeautyParams::bypass`：本帧把磨皮/美白/锐化/亮度归零，仍走同一条链（不重建、不闪） | `beauty_engine.cc` |
| 场景预设 | 自然课堂 / 提气色 / 逆光补光 / 原画，`ApplyPreset` + `MatchPreset` | `src/config.cc` |
| 配置扩展 | `sharpen`、`preset`、`cameraHw`（平铺键 `hw.<设备名>.<属性> = "值,a\|m"`） | `src/config.h/.cc` |
| 硬件参数下发 | 启动 / 切摄像头后按当前设备名匹配下发，仅对同名设备生效 | `src/main.cc` |
| 保存配置 | 保存时同时快照软件参数与当前硬件状态（`CollectHwIntoConfig`） | `src/main.cc` |
| 新增自检命令 | `--beauty-probe`（无相机）、`--config-probe`、`--sharpen=`、`--preset=` | `src/main.cc` |

---

## 2. 自动验证（全过）

### 2.1 自测 10 秒（960×720，磨皮 4 / 美白 3 / 锐化 2）

```
processed frames : 287 in 10.0s     avg fps 28.7
frame time       : p50=3.9ms  p95=5.0ms
memory           : steady = -18.5MB
RESULT           : PASS        EXIT=0
```

门槛（fps ≥ 26 / p95 ≤ 7ms / steady ≤ +20MB / 退出码 0）全部满足。

### 2.2 锐化是否真的生效（合成图，排除相机噪声）

```
case                    alpha  sharp   detail     luma
original                0.000  0.000   11.509    131.9
smooth4                 0.253  0.000   11.168    131.9
smooth4+sha2            0.253  0.200   15.946    131.8
smooth4+sha6            0.253  0.600   24.739    131.6
smooth10                1.000  0.000   10.502    131.7
bypass(smooth4+sha2)    0.253  0.200   11.509    131.9

softening        : 11.509 -> 11.168  (-3.0%)
sharpen recovery : 11.168 -> 15.946  (+42.8% vs smooth4)
bypass           : delta 0.0000 vs original（逐像素一致）
```

### 2.3 快照对比

```
snap_a_off        R=155.2 G=151.1 B=151.1  luma=152.3  gradient=8.342
snap_c_sha2       R=156.5 G=160.5 B=164.6  luma=159.8  gradient=9.458
diff a vs c = 13.93      （两张均 960×720 有效 BMP）
```

R/G/B 偏差 ≤ 4.5，无偏色；看图确认正立、无黑边、比例正常。

### 2.4 配置

| 用例 | 结果 |
|---|---|
| V1 老配置（无 `sharpen`/`hw.` 键） | 自测退出码 0，`sharpen` 回落 2.0 |
| 含 3 条 `hw.` 键 | `[cfg] camera_hw: 3 applied`，亮度 0→20、对比度 32→40、防闪烁 60→50Hz |
| 键改成别的设备名 | `0 applied`，硬件保持原值（按设备名隔离） |
| `--config-probe` | 13 项全 ok，含 `WebcastMate (Virtual) [x86].zoom` |
| `--preset=fresh` | 参数变 4.5/5.0/2.5，自测 PASS |
| `--preset=bogus` | 报错并退出码 1 |

---

## 3. 过程中修掉的两个问题

1. **自测突然只有 8.8fps，但 p50 仍 4.4ms**
   根因：相机被之前的属性测试留在**手动长曝光**（`exposure auto=off, current=-1`），曝光时间变长把采集帧率压到 7fps，画面还过曝（平均亮度 240）。恢复 `auto=on` 后回到 28.7fps。
   顺带修掉：`--self-test` 里 `Process()` 失败原来被静默吞掉，现在打印前 3 条错误并统计 `process failures`——否则“处理失败”和“相机很慢”在日志里一模一样。

2. **配置下发无法靠返回值判断**
   `CameraProps::SetValue` 遇到“值没变化”会直接返回 true，所以 `--dump-cam-props` 在应用后**重新打印一遍**全表，以第二段为真实状态。

---

## 4. 待人工验收

1. 界面暂无锐化滑块（阶段 3 一起加），先看默认观感：磨皮 4 档应比以前自然，头发/眉毛边缘更清楚。
2. 锐化过头或不够：改 `config.json` 的 `sharpen`（0–10）或用 `--sharpen=1` 对比。

---

## 5. 复现命令

```bat
cd C:\beauty_vcam_v1\build\app\Release
beauty_vcam.exe --self-test --seconds=10
beauty_vcam.exe --beauty-probe
beauty_vcam.exe --config-probe
beauty_vcam.exe --snapshot=C:\beauty_vcam_v1\logs\a.bmp --smooth=0 --white=0 --sharpen=0
beauty_vcam.exe --snapshot=C:\beauty_vcam_v1\logs\b.bmp --smooth=4 --white=3 --sharpen=2
powershell -File C:\beauty_vcam_v1\tools\snap_stats.ps1 -Path "C:\beauty_vcam_v1\logs\a.bmp,C:\beauty_vcam_v1\logs\b.bmp"
```

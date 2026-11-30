# 阶段 2A · 阶段 3 交付报告（界面整合 + 打包回归）

日期：2026-11-27
范围：`src/ui/preview_window.{h,cc}`、`src/main.cc`、`src/capture/camera_props.cc`、
`scripts/{make_dist.bat,verify_softcam.ps1,dist_readme.txt}`、`docs/PROJECT.md`

---

## 一、界面改动

| 位置 | 内容 |
|---|---|
| 顶部固定栏 | 摄像头下拉（中文设备名）、保存为默认配置、画面调整… |
| 预设行 | 自然课堂 / 提气色 / 逆光补光 / 原画，当前生效项蓝底高亮（由参数反查，拖滑块自动回到"无高亮"） |
| 按住对比原画 | 按住时参数归零、仍走同一管线；松开恢复。实测与原画逐像素一致 |
| 美颜与画质（默认展开） | 磨皮 / 美白 / **锐化补偿** / 亮度 / 水平镜像，右侧显示推流状态与已发送帧数 |
| 画面调整浮窗 | 「恢复 Proc Amp 默认」「恢复控制默认」两个分组按钮 + 可写项计数；视频 Proc Amp 10 行（含防闪烁下拉与 50Hz 提示）；照相机控制含曝光（自动/手动）与低亮度补偿；机械类控件经画面验证后才显示 |
| 底部状态行 | 分辨率 / fps / 摄像头名 |

保存按钮已在主程序侧联动：同时写入软件参数与**当前硬件状态**（`CollectHwIntoConfig`），
硬件参数按设备名存为平铺键。

## 二、这一阶段修掉的 5 个真实问题

1. **窗口在小屏上溢出**
   1280×800 / 150% 缩放的桌面上，1180×790 客户区必然被任务栏切掉，底栏看不见。
   改为按 `SPI_GETWORKAREA` 收缩窗口，并在创建后用 `GetWindowRect` 与工作区再夹一次；
   面板高度由固定 330px 改为随客户区缩放（0.45，夹在 230–330）。

2. **硬件浮窗"打不开"**
   根因不在代码：`imgui.ini` 记住了上一版布局下浮窗位置 (773,771)，已落到当前窗口外。
   处理：不再写 `imgui.ini`（两个停靠窗口本来就每帧定位），浮窗位置/尺寸夹在视口内。

3. **曝光被误当成"机械类"隐藏**
   `camera_props.cc` 原先把 `IAMCameraControl` 下所有项都标成 mechanical + 未验证，
   界面按规则把它们全部隐藏，连曝光也没了。现在只有
   缩放/焦点/光圈/全景/倾斜/滚动 才算机械类，曝光立即受信。

4. **中文可能出豆腐块**
   字集从 `GetGlyphRangesChineseSimplifiedCommon`（约 2500 字）换成 `ChineseFull`，
   避免"帧""擎"以及驱动上报的生僻设备名显示成问号。

5. **两个校验脚本会误报**
   - `verify_softcam.ps1` 写死比对 build 路径，从 `dist\install.bat` 注册后必然报 FAIL；
     改为校验"注册路径存在 + 所在目录架构正确"。
   - `make_dist.bat` 原先只在 config 不存在时才写，导致旧包缺 `sharpen`/`preset`；
     改为每次重写默认 config，发布包可复现。

## 三、自动验证结果

| 项 | 结果 |
|---|---|
| `build_app.bat` | 退出码 0，0 error / 0 LNK |
| `make_dist.bat` | 退出码 0 |
| `verify_dist.ps1` | **22/22 PASS**（含 config 新字段 `sharpen` / `preset`） |
| `verify_softcam.ps1` | **7/7 PASS**（x64/x86 注册与设备枚举） |
| `--self-test --seconds=10`（dist 内运行） | **28.2 fps**，p50 4.0ms / **p95 5.3ms**，稳态内存 **−19.4MB**，退出码 0 |
| 环回抓帧（dist 运行 + `grab_cam.exe`） | 960×720 RGB24，画面正立、无偏色、铺满无黑边、观感自然 |
| 界面渲染 | 底栏 4 行 + 折叠区 + 浮窗全部显示；中文无问号/豆腐块；浮窗两个分组按钮与 16 项可写计数正确 |

抓帧与界面截图：`stage3_loopback.png`、`ui_s3h.png`（整窗）、`ui_hw_crop2.png`（浮窗放大）。

## 四、待人工验收

1. 双击 `dist\beauty_vcam.exe`，确认界面：预设行 4 个按钮、点击后高亮切换；
   拖磨皮/美白/锐化补偿/亮度，画面实时变化。
2. 点「画面调整…」，逐项拖动亮度、对比度、饱和度、白平衡（先取消自动）、
   防闪烁改 50Hz、曝光（取消自动后拖）、低亮度补偿，确认实时生效且不卡；
   点两个"恢复默认"能回到出厂值。
3. 按住「按住对比原画」：画面瞬间回到未美颜状态，松开恢复，无闪屏。
4. 点「保存为默认配置」→ 完全退出 → 重新启动，确认美颜与硬件参数都自动恢复。
5. 打开自研授课软件选 `DirectShow Softcam`：比例正常、画质正常、状态行显示"客户端已连接"。

## 五、复现命令

```bat
cd C:\beauty_vcam_v1
scripts\build_app.bat
scripts\make_dist.bat
powershell -File scripts\verify_dist.ps1
powershell -File scripts\verify_softcam.ps1
dist\beauty_vcam.exe --self-test --seconds=10
dist\beauty_vcam.exe --hw-panel
```

## 六、追加：「画面调整」改为独立窗口

ImGui 1.91 master 没有多视口功能，ImGui 窗口不可能离开主窗口 HWND。因此新增
`src/ui/hardware_window.{h,cc}`：独立的顶层 Win32 窗口 + 自建 DXGI 交换链 +
独立 ImGui 上下文，共享主窗口的 D3D11 设备与 immediate context。

| 关键点 | 说明 |
|---|---|
| 单设备 | `ID3D11Device` / `ID3D11DeviceContext` 与主窗口共用，不新建 GPU 设备 |
| 渲染顺序 | 主窗口 Present 之后渲染硬件窗口，同一 immediate context 不能交错 |
| 交换链 | 自建 `DXGI_SWAP_CHAIN_DESC`，`Present(0, 0)` 不等垂直同步，避免帧率被砍半 |
| 上下文切换 | 每帧 `SetCurrentContext`，消息处理也切到本窗口上下文 |
| 关闭行为 | 标题栏关闭只隐藏；再点「画面调整…」复用同一窗口与上下文 |
| 幽灵点击 | 打开后前 3 帧禁用输入（实测窗口弹在鼠标下会把亮度改成 −20、对比度 36） |
| 字体 | 改用 `ChineseFull`：常用 2500 字缺「频」，会显示「视? Proc Amp」 |

验证：
- 独立窗口 562×696，实测移动到 x=1320（主窗口右边界 1354），可自由浮在主窗口之外
- 12 行控件 + 2 个分组按钮全部渲染，无缺字、无裁切
- 移动/显示过程中硬件值不变（亮度 0 / 对比度 32 / 饱和度 64 / 伽马 100）
- 回归：`--self-test` 28.7 fps / p95 4.8ms / 稳态 −23.5MB / 退出码 0；
  `verify_dist` 22/22；`verify_softcam` 7/7；环回抓帧 960×720 正立无偏色
# beauty_vcam（清颜相机）项目协作约定

> 生效日期：2026-12-25
> 适用范围：仅限 `C:\beauty_vcam_v1`（清颜相机）项目。

## 1. 发版与安装包规范（已确认长期沿用）

- **仅保留标准安装版一种分发产物**：后续每次构建发版、更新桌面包以及上传 GitHub Release 时，**只生成并保留标准安装版**（本地 `release\清颜相机_vX.Y.Z_Win64_Setup.exe` / GitHub Release `QingyanCamera_vX.Y.Z_Win64_Setup.exe`）。
- **不再默认打包或上传**：不要再生成或上传双击单文件版（`*_Win64.exe` / `build_sfx.bat`）与便携压缩包版（`*_Win64便携版.zip` / `*.zip`），除非用户当次明确点名要求。
- 本机调试/验收同步：`scripts\make_dist.bat` → `scripts\verify_dist.ps1`（52/52 PASS）→ 同步至 `C:\Program Files\清颜相机`（需确保 `0` 残留运行进程）→ 运行 `scripts\build_setup.bat` → 覆盖桌面 `清颜相机_vX.Y.Z_Win64_Setup.exe` → 上传 GitHub Release 仅这 1 个资产。

## 2. 仓库与边界规范

- 禁止改动 `third_party/gpupixel` 与 `third_party/softcam`。
- 禁止提交 `docs/yy_compare/`、`release/`、`dist/`、`build/`、`logs/`。

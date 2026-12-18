# 清颜相机专项优化实施计划：绿幕抠图 / 头饰等比佩戴 / 低延迟弱机护航

> **背景**：基于 2026-12-18 授课老师实机试用反馈整理与对齐（对界面、操作与 AI 前景抠图评价正面，核心暴露 3 个软件层可修复痛点）。
> **实施范围**：仅修改本仓库内核心代码，保持 100% 离线免费运行，不触碰 `third_party/gpupixel` 和 `third_party/softcam`。
> **交付阶段**：改完并通过全套探针与校验后，优先同步本机 `C:\Program Files\清颜相机`，暂不重打桌面包与推送 GitHub，待实机复测确认。

---

## 一、绿幕/蓝幕抠图彻底重做（纯 GPU 专业底座 + 可选 AI 人像防误抠护体）

### 1. 当前问题根因
- `src/beauty/chroma_key_filter.cc`（L300–L333）：
  1. 默认相似度 `4.0`（`0.40`）映射到 `simDist = 0.02 + 0.40 * 0.34 = 0.156`，叠加 `smWidth = 0.066` 后半径高达 `0.222`，而教室普通日光灯绿幕在 YCbCr 平面里的 `length(keyCC)` 仅 `0.14~0.18`——导致中性灰、黑、深蓝、冷白衣服直接落进抠图半径，**身体被大面积抠穿**。
  2. 没有校验像素是否具备**绿色/蓝色净优势**（`G > max(R, B)`），且当 `keySat > 0.16` 时 `lumaW` 归零，完全无法区分绿幕与低饱和暗色衣物。
- `src/main.cc`（L5082–L5120）：
  1. 「自动采样」只采 `(0.08, 0.14)` 与 `(0.92, 0.14)` 两个固定点，且仅挑饱和度更高的单点，无法兼顾绿幕受光不均（左亮右暗/暗部阴影）；
  2. 手动吸管点击没有误点防护（点到衣服/白墙无拦截提示），且使用算术平均容易受反光噪点影响。

### 2. 改造方案（融合方案 1 + 方案 2 优势）

#### (A) 纯 GPU 专业绿幕底座（永远生效，0 额外 CPU 开销）
修改 `src/beauty/chroma_key_filter.h`、`src/beauty/chroma_key_filter.cc`：
1. **绿色/蓝色净优势门限 + 色相扇区约束**：
   - 判断当前 `keyRgb` 属于绿幕（`keyG > max(keyR, keyB) + 0.04`）、蓝幕（`keyB > max(keyR, keyG) + 0.04`）还是非标准幕布：
     - **绿幕模式**：计算像素绿色净优势 `gDom = rgb.g - max(rgb.r, rgb.b)` 与归一化绿度 `gNorm = gDom / max(pixY, 0.08)`，再结合 **CbCr 色相夹角余弦** `cosAng = dot(normalize(pixCC), normalize(keyCC))`；
     - 凡是不具备明显偏绿优势（例如黑/灰/白/红/黄/深蓝衣服，`gDom <= 0.01` 或 `cosAng < 0.72`）的像素，**强制锁定 `alpha = 1.0`（绝对不抠穿身体和衣服）**；
     - **蓝幕模式**同理，对称使用 `bDom = rgb.b - max(rgb.r, rgb.g)` 与蓝幕色相扇区。
2. **收紧并重标定 `similarity` / `smoothness` 曲线，支持绿幕明暗阴影**：
   - 将有效抠图距离拆为「**色相角偏差（严）+ 饱和度偏差（中）+ 亮度偏差（宽）**」的椭球距离：允许暗绿阴影和亮绿受光面同属一个色相扇区一起被抠干净，而不会因为拉高相似度把不同色相的衣服吃进去；
   - 重新标定滑块 `0..10` 区间，使默认 `similarity = 4.0`、`smoothness = 2.5` 在常见教室绿幕下开箱即用，边缘干净、绝不漏抠或误抠。
3. **专业级去绿边（Despill）与暗边缘保护**：
   - 保持现有过量绿色压制，同时补偿被压掉的亮度（按 `0.587 * removedG` 微量回补到中性亮度，避免去绿边后人物轮廓发黑脏边）。

#### (B) 可选「AI 人像防误抠护体」（联动现成轻量 MediaPipe 掩码）
修改 `src/beauty/beauty_engine.h`、`src/beauty/beauty_engine.cc`、`src/beauty/chroma_key_filter.h/.cc`、`src/config.h/.cc`、`src/main.cc`、`src/ui/preview_window.cc`：
1. 新增参数 `bool chromaProtectPerson = true;`（持久化键名 `chroma_protect_person`，默认 `true`），并在 `ChromaKeyParams` 中传递 `bool protectPerson` 与 `uniform float protectPerson`。
2. **双模式自动切换（兼顾防误抠与老电脑性能）**：
   - 当处于绿幕模式（`keyMode == 1`）且 `chromaProtectPerson == true` 且 **未开启「流畅模式」（`!fluentMode`）** 时：
     - `main.cc` 的 `needSeg` 设为 `true`，且强制走**最轻量的 `MatteEngine::FastMediaPipe`（256×144）**（不拉起重的 RVM，CPU 开销极小）；
     - 将 AI 人像掩码传到 `chroma_` 的 slot 2；
     - 在 `chroma_key_filter.cc` 的绿幕分支里，对 AI 掩码做**安全内缩（只保护高置信度核心躯干 `mMin > 0.85`，即 `torsoGuard = smoothstep(0.78, 0.94, mMin)`）**：
       - 躯干内部强制 `alpha = max(alpha, torsoGuard)` —— 即使老师穿了偏绿/青色衣服、或者衣服反绿光严重，身体也绝不会被抠穿；
       - 边缘发丝与外轮廓（`mMin <= 0.78`）完全交由高精度纯 GPU 绿幕算法裁切，保留绿幕发丝锐利度。
   - 当用户开启 **「流畅模式」** 或手动关闭「AI 防误抠保护」时：
     - `needSeg` 自动为 `false`（0 AI 推理开销），无缝回落到 (A) 的纯 GPU 专业绿幕底座（依然具备绿色净优势保护，普通衣物照样不抠穿）。
3. UI 面板（`src/ui/preview_window.cc` 绿幕页）：
   - 在绿/蓝幕调节区新增开关 **「人像防误抠保护」**（若处于流畅模式则灰态提示「流畅模式下自动使用纯 GPU 绿幕」）。

#### (C) 智能多点自动取色 & 吸管中位数防误点
修改 `src/main.cc`（`SampleFramePatchRgb` 及 L5082–L5120）：
1. **将 `SampleFramePatchRgb` 升级为中位数采样**：对目标点周围 `7×7` 窗口的 R/G/B 分别取中位数，消除反光噪点和坏点干扰。
2. **「自动采样」改为四周多点智能筛选**：
   - 在画面四周避开中间人物区布置 8 个采样点：左上 `(0.06, 0.12)`、中上左 `(0.22, 0.08)`、中上右 `(0.78, 0.08)`、右上 `(0.94, 0.12)`、左中 `(0.05, 0.45)`、右中 `(0.95, 0.45)`、左下 `(0.06, 0.78)`、右下 `(0.94, 0.78)`；
   - 仅保留真正具备绿幕或蓝幕特征的样本（`g - max(r,b) > 0.06` 或 `b - max(r,g) > 0.06`），排除白墙、门框与肩膀；
   - 取有效样本的主色群中位数作为 `chromaKeyR/G/B`，若有效样本间亮度跨度大（灯光不均），自动把 `chromaSimilarity` 微调到合理建议区间（如 `4.2~5.0`），并弹出清晰 toast；若四周完全没有绿/蓝幕，提示用户“未检测到绿/蓝幕，建议使用 AI 前景抠图”。
3. **手动吸管防误点提示**：
   - 吸管点击采样后，若点击处为无色相低饱和区域（`(max - min) < 0.08` 且非绿非蓝），不直接把衣服/墙面设成抠像色，而是弹 toast 提示“请点击绿幕或蓝幕背景区域”。

---

## 二、头饰/贴纸特效重做（去透明白边 + 真头宽等比缩放 + 4 类精准佩戴）

### 1. 当前问题根因
- `src/beauty/animated_fx_filter.cc`（L755–L779）：
  1. **PNG 透明边距未裁剪**：12 张内置 PNG 贴纸画布四周有不同比例的透明留白，直接按整张 PNG 宽高渲染导致实际图案缩水、不同贴纸大小参差不齐；
  2. **宽度基数写死偏小**：用 `iod * 2.35f`（仅约真实头宽的 60%~70%），导致猫耳发箍、兔耳发箍、博士帽、麋鹿角无法横跨整头宽，像一块小贴纸盖在额头中间；
  3. **高度锚点压低**：以额头发际线 `pt(10)` 仅上移 `0.45 * iod`，远低于真实头顶发冠高度（约 `0.85~1.15 * iod`），头饰被按进刘海和额头里；
  4. **缺少按品类的佩戴配置**：发箍、帽子、侧边发卡、皇冠/光环全挤在同一个 `anchorMode == 0` 里。

### 2. 改造方案（修改 `src/beauty/animated_fx_filter.h`、`src/beauty/animated_fx_filter.cc`）

#### (A) 加载 PNG 时自动裁切多余透明留白（Tight Alpha Bounding Box）
- 在 `DecodeImageWicRgba`（或 `SetStickerFile` 解码后）扫描 `alpha > 8` 的最小包围盒 `[minX..maxX, minY..maxY]`，四周仅保留 2px 抗锯齿安全边距，裁剪出紧凑 RGBA 纹理并记录真实有效宽高 `stickerW_ / stickerH_`。
- 效果：每张贴纸（包括老师自己导入的自定义 PNG）的宽高严格对应**实际图案本体**，不再因为画布留白导致缩水或偏位。

#### (B) 改用「真实头宽（太阳穴外宽）+ 瞳距」联合等比缩放
- 在 `AnimatedFxFilter::Update` 中提取变换后的关键点：
  - 左右太阳穴/外颧宽：`pt(127)` 与 `pt(356)`（及 `pt(234)` 与 `pt(454)`），在等比例 aspect 空间算 `faceWidth = std::max(Len(p356 - p127), iod * 2.15f)`；
  - 脸高：`faceHeight = Len(pt(152) - pt(10))`（下巴到发际线，用于推算头顶高度）；
  - 结合 `faceWidth` 与 `iod` 做加权基准 `headSpan = std::max(faceWidth * 1.12f, iod * 2.55f)`，并做轻度指数平滑防微抖。
- 这样人靠近摄像头、坐远、切 `真 4:3 无黑边`、用 `自由裁剪` 放大缩小时，所有贴纸都严格按真实头部比例同步等比缩放、随歪头平滑旋转。

#### (C) 精细划分 5 类佩戴锚点与专属比例（覆盖全部 12 款内置贴纸）
根据文件名自动匹配佩戴类别（可扩展兼容自定义贴纸）：

| 类别 | 匹配贴纸 | 宽度基准（相对 `headSpan`） | 中心锚点与垂直偏移（沿头顶法线 `upDir`） | 视觉效果 |
| :--- | :--- | :--- | :--- | :--- |
| **0. 发箍/双耳/角类** | `软萌猫耳发箍`、`奶油兔耳发箍`、`圣诞麋鹿角`、`元气星光头饰` | `1.38 × headSpan`（约 `3.5× iod`） | 以额顶 `pt(10)` 沿 `upDir` 上移 `0.42 × faceHeight`（且底缘刚好卡在头顶两侧） | 横跨整头宽，真正“套”在脑袋上 |
| **1. 帽冠/悬浮顶饰类** | `学霸博士帽`、`金色小皇冠`、`天使光环` | 博士帽 `1.32×` / 皇冠 `0.78×` / 光环 `1.18× headSpan` | 博士帽/皇冠上移 `0.56 × faceHeight`；光环上移 `0.74 × faceHeight` | 稳稳坐落在发冠顶上方，不压额头 |
| **2. 侧边发饰类** | `樱花发卡`、`粉色蝴蝶结` | `0.52 × headSpan` | 锚在右额角发际线 `pt(332)/pt(284)`（或镜像后统一视觉右上角）外侧偏上 `0.18 × faceHeight` | 自然别在额角侧发处，大小精致 |
| **3. 眼部类** | `潮流黑框墨镜`、`星星眼角贴` | 墨镜 `1.18 × headSpan`（按双瞳外框严丝合缝）；眼角贴 `1.22 × headSpan` | 锚在双眼中点 `anchorX, anchorY`，微调下沉贴合鼻梁 | 墨镜精准架在鼻梁双眼上 |
| **4. 脸颊类** | `爱心腮红贴` | `1.05 × headSpan` | 锚在双颧骨中线（眼下 45% 到鼻尖 55%） | 贴合苹果肌不遮眼嘴 |

- 用户的 `stickerScale`（`0.4..2.2`，默认 `1.0`）和 `stickerOffsetY`（`-0.5..+0.5`，默认 `0.0`）全部叠加在这套精准基准之上，默认 `1.0 / 0.0` 即达到自然戴好效果，不同发型微调依然灵敏。

---

## 三、低延迟推流 + 弱机/旧笔记本自动降载护航

### 1. 当前延迟与弱机瓶颈根因
1. `src/sender/softcam_sink.cc`（L231–L260）：
   - `ThreadMain` 每次循环先 `precise::SleepUntil(next)` 硬睡到下一个 33ms 固定节拍才调用 `scSendFrame`。即使主线程刚渲染完新帧，也要额外干等 **15~33ms** 才送给高途教师。
2. `src/main.cc`（L5625–L5745）：
   - 弱机同时开「清颜相机 + 高途教师录课编码」时，`PortraitDetail`（`skin_retouch_160.onnx` 2 线程 CPU 推理）+ `FaceTracker`（4 线程）+ `PersonSegmenter` 抢占 CPU，导致单帧处理耗时飙升、帧率跌破 20fps、画面明显慢半拍；
   - 目前已有「流畅模式」（`ui.fluentMode`），但默认关闭且弱机掉帧时不会自动接管。

### 2. 改造方案

#### (A) `SoftcamSink` 改为事件驱动立即推送（全机型白省 15~33ms）
修改 `src/sender/softcam_sink.cc`：
1. 将固定睡眠等待改为 `cv_.wait_until(lock, nextRepeat, [&] { return !running_.load() || hasNew_; })`：
   - **新帧到达**：立刻唤醒线程，在 `< 2ms` 内完成 RGBA→BGR 转换并调用 `scSendFrame` 推送给高途教师，**零等待延迟**；同时将 `nextRepeat = now + intervalMs_` 顺延；
   - **采集源空闲/无新帧**：到 `nextRepeat` 时自动重发上一帧（保留对 HP 等突发帧率摄像头的防定格兜底，确保高途教师永远不掉流）。
2. 在 `SoftcamSink::Push` 后立即 `cv_.notify_one()`，并确认不会因帧率突增导致重复无意义发送（若距上次发送 `< 5ms` 不必额外限流，正常 30fps 摄像头每 ~33ms 触发一次，刚好 1:1 实时直出）。

#### (B) 主渲染循环微调降阻塞（`src/main.cc`）
1. 保持异步人脸追踪零积压，将主循环里 `faceTracker.WaitLatest(faceSeq, 14)` 在**开启流畅模式**时收紧为 `WaitLatest(faceSeq, 4)`（若上一帧平滑关键点仍新鲜 `< 80ms`，直接复用不卡渲染线程），进一步压低弱机端到端延迟。
2. 在 `main.cc` 保持现有 `fluentMode` 配置持久化，并把绿幕的 `AI 人像防误抠保护` 联动进 `fluentMode`（流畅模式下自动关掉绿幕 AI 护体，只跑纯 GPU 专业绿幕）。

#### (C) 弱机卡顿自动守护（Auto-Fluent Guard）
修改 `src/main.cc`：
1. 在推流运行中（`ui.cameraAdded && hasLiveFrame && !ui.fluentMode`）增加轻量性能监控窗口（每 1 秒统计一次真实输出 `fps` 与 `avgProcessMs`，忽略刚切摄像头的前 3 秒预热期）：
   - 若**连续 5 秒**满足 `fps < 22.0` 或单帧 `engine.Process` 耗时 `> 36 ms`（且本会话尚未自动降载过、且用户未手动关闭过自动降载）：
     - 自动切换 `ui.fluentMode = true`、`engine.SetFluentMode(true)`（关闭异步 160px AI 磨皮 + 绿幕切纯 GPU 底座，立即释放大量 CPU 给高途教师录课）；
     - 弹出友好 toast：**「检测到当前电脑负载较高，已自动开启流畅模式以降低延迟」**（不强制写入永久配置，或允许用户在设置页随时切回标准模式）。
2. 这样高配直播间电脑永远享受满血标准画质，而配置偏弱的老师笔记本开录课 5 秒内自动进入低延迟流畅状态，无需老师懂技术去翻设置。

---

## 四、涉及修改文件清单

| 模块 | 文件路径 | 核心变更 |
| :--- | :--- | :--- |
| 绿幕算法 & AI 护体 | `src/beauty/chroma_key_filter.h` / `.cc` | 绿色/蓝色净优势门限 + 色相扇区椭球距离 + 亮度补偿去绿边 + `protectPerson` 躯干内缩护体 |
| 配置与引擎联动 | `src/beauty/beauty_engine.h` / `.cc`、`src/config.h` / `.cc` | 新增 `chromaProtectPerson`（默认 `true`）及持久化；流畅模式自动切回纯 GPU 绿幕 |
| 智能多点取色 & 自动护航 | `src/main.cc` | 中位数 `SampleFramePatchRgb`、8 点绿幕自动采样、吸管防误点提示、弱机 5 秒自动开流畅模式、流畅模式收紧 `WaitLatest` |
| 绿幕 UI 开关 | `src/ui/preview_window.cc` | 绿幕区增加「人像防误抠保护」开关与流畅模式提示 |
| 头饰去白边与等比佩戴 | `src/beauty/animated_fx_filter.h` / `.cc` | PNG 透明边距自动裁切 + 太阳穴真头宽 `headSpan` 等比缩放 + 5 类头饰专属锚点与比例 |
| 低延迟推流 | `src/sender/softcam_sink.cc` | `cv_.wait_until` 事件驱动立即推帧（新帧零等待 + 空闲重发兜底） |
| 探针回归覆盖 | `src/main.cc`（probe 区） | 在 `--config-probe` 补 `chroma_protect_person` 往返校验；在 `--beauty-probe` 补绿幕防误抠灰衣测试与头饰缩放回归 |

---

## 五、验证与实测验收清单

### 1. 自动化构建与探针（必须全绿）
1. `scripts\build_app.bat` —— Release 编译 0 错误；
2. `beauty_vcam.exe --config-probe` —— PASS（0 mismatch），含 `chroma_protect_person` 与 `fluent_mode`；
3. `beauty_vcam.exe --beauty-probe` —— 全绿（验证绿幕不抠穿中性灰/深色衣物、去绿边正常、贴纸渲染无越界）；
4. `scripts\make_dist.bat` + `scripts\verify_dist.ps1 -Dist C:\beauty_vcam_v1\dist` —— **52/52 PASS**；
5. 同步 `C:\Program Files\清颜相机\beauty_vcam.exe` 并对安装目录跑 `verify_dist.ps1` —— **52/52 PASS**（确认 0 残留运行进程）。

### 2. 真机复测要点（对照老师反馈逐条打勾）
- [ ] **绿幕抠图（普通/不均匀灯光）**：穿深色/黑色/浅色衣服开绿幕，点「自动采样」与手动吸管，**身体和衣服零抠穿**，绿幕暗区也能干净抠除，头发边缘无明显绿边；
- [ ] **绿幕流畅模式回落**：打开「流畅模式」再看绿幕，纯 GPU 底座同样不抠穿黑/灰/深色衣服且 CPU 占用明显下降；
- [ ] **头饰等比佩戴**：分别试戴 `软萌猫耳发箍`、`学霸博士帽`、`金色小皇冠`、`樱花发卡`、`潮流黑框墨镜`：
  - 发箍真实横跨整个头顶套住脑袋；博士帽/皇冠稳坐头顶不压额头；发卡精准别在侧发；
  - 前后移动（靠近/坐远镜头）与切换 `4:3` 时，头饰严格随头部大小等比例放大缩小、歪头同步跟随；
- [ ] **低延迟与弱机验证**：高途教师直连「清颜相机」录课时对比口型与挥手延迟明显收窄；弱机高负载 5 秒内自动切入流畅模式并提示，帧率恢复顺滑。

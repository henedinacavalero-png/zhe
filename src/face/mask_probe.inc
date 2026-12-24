// Included by main.cc after LoadBmpBgra. No camera, GPU or network required.
// Both local ONNX engines are mandatory. BEAUTY_MASK_PROBE_BMP adds a known
// portrait fixture for foreground alignment and live tracker age/hold checks.
static bool RunMaskRegression(const std::string& root) {
    bool pass = true;
    auto check = [&](const char* name, bool ok) {
        printf("[mask] %-38s %s\n", name, ok ? "OK" : "FAIL");
        pass &= ok;
    };
    auto now = [] {
        return std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    auto pixel = [](const PortraitMask& mask, int x, int y) -> int {
        if (!mask.valid || x < 0 || y < 0 || x >= mask.width || y >= mask.height ||
            mask.rgba.size() != (size_t)mask.width * mask.height * 4) return -1;
        return mask.rgba[((size_t)y * mask.width + x) * 4];
    };

    // A known linear ramp in the active rectangle, zero in model padding.
    // Its expected value is independent of the implementation's UV formula.
    auto ramp = [](int w, int h) {
        PortraitMask m;
        m.valid = m.rawSpace = true;
        m.width = 256;
        m.height = 144;
        m.srcAspect = float(w) / h;
        const int left = (m.width - w) / 2, top = (m.height - h) / 2;
        m.fitX0 = float(left) / m.width;
        m.fitY0 = float(top) / m.height;
        m.fitW = float(w) / m.width;
        m.fitH = float(h) / m.height;
        m.rgba.assign((size_t)m.width * m.height * 4, 0);
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
            auto* p = m.rgba.data() + ((size_t)(y + top) * m.width + x + left) * 4;
            p[0] = p[1] = p[2] = (uint8_t)(32 + x / 2 + y / 2);
            p[3] = 255;
        }
        return m;
    };
    TransformParams xf;
    xf.crop43 = true;
    PortraitMask canvas;
    auto fullFrame = [&](int w, int h) {
        const auto raw = ramp(w, h);
        WarpPortraitMaskToCanvas(raw, xf, w, h, canvas);
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x)
            if (pixel(canvas, x, y) != 32 + x / 2 + y / 2) return false;
        return true;
    };
    check("native 4:3 incl. both edges", fullFrame(192, 144));
    check("wide post-crop incl. off-centre x0", fullFrame(256, 144));
    check("top/bottom letterbox", fullFrame(256, 108));
    const auto native = ramp(192, 144);
    xf.mirror = true;
    xf.cropL = 0.25f;
    xf.canvasScale = 0.75f;
    xf.canvasOffX = 0.125f;
    WarpPortraitMaskToCanvas(native, xf, 192, 144, canvas);
    // Destination [66,174) x [18,126); its first pixel maps near raw (143,0).
    check("crop, mirror, 75% scale, blank margin",
          pixel(canvas, 65, 18) == 0 && pixel(canvas, 174, 18) == 0 &&
          pixel(canvas, 66, 18) == 103 && pixel(canvas, 173, 125) == 103 &&
          pixel(canvas, 173, 18) == 32);
    xf = {};
    xf.rotation = 1;
    WarpPortraitMaskToCanvas(native, xf, 192, 144, canvas);
    check("rotation and outside picture", pixel(canvas, 12, 72) == 0 &&
          pixel(canvas, 95, 72) >= 115 && pixel(canvas, 95, 72) <= 117 &&
          pixel(canvas, 115, 72) < pixel(canvas, 75, 72));
    xf = {};

    // High-frequency asymmetric pattern: a resample, row reversal or byte-wise
    // mirror must not pass as an exact horizontal pixel flip.
    {
        PortraitMask raw;
        raw.valid = raw.rawSpace = true;
        raw.engine = MatteEngine::RvmHairHd;
        raw.width = 448;
        raw.height = 252;
        raw.srcAspect = 16.0f / 9.0f;
        raw.seq = 73;
        raw.generation = 5;
        raw.sourceMs = 123.5;
        raw.rgba.resize((size_t)raw.width * raw.height * 4);
        for (int y = 0; y < raw.height; ++y) for (int x = 0; x < raw.width; ++x) {
            auto* p = raw.rgba.data() + ((size_t)y * raw.width + x) * 4;
            p[0] = p[1] = p[2] = (uint8_t)(97 * x + 31 * y);
            p[3] = 255;
        }
        auto exactNative = [&](TransformParams t) {
            if (!CanUseNativePortraitMask(raw, t)) return false;
            auto snapshot = raw;
            const auto* storage = snapshot.rgba.data();
            PreparePortraitMaskForRender(std::move(snapshot), t, 288, canvas);
            if (!canvas.valid || canvas.rawSpace || canvas.width != raw.width ||
                canvas.height != raw.height || canvas.rgba.size() != raw.rgba.size() ||
                canvas.rgba.data() != storage || canvas.seq != raw.seq ||
                canvas.generation != raw.generation || canvas.sourceMs != raw.sourceMs ||
                canvas.engine != raw.engine || canvas.srcAspect != raw.srcAspect || canvas.uploadSeq != 0)
                return false;
            for (int y = 0; y < raw.height; ++y) for (int x = 0; x < raw.width; ++x) {
                const int sx = t.mirror ? raw.width - 1 - x : x;
                const size_t row = (size_t)y * raw.width;
                if (std::memcmp(canvas.rgba.data() + (row + x) * 4,
                                raw.rgba.data() + (row + sx) * 4, 4) != 0) return false;
            }
            return true;
        };
        check("native HD exact + moved storage", exactNative({}));
        TransformParams t;
        t.mirror = true;
        t.zoom = 1.001f;
        check("native HD exact mirror at zoom limit", exactNative(t));

        auto fallsBack = [&](const PortraitMask& m, const TransformParams& transform) {
            PortraitMask expected;
            WarpPortraitMaskToCanvas(m, transform, 512, 384, expected);
            PreparePortraitMaskForRender(m, transform, 384, canvas);
            return !CanUseNativePortraitMask(m, transform) && canvas.valid && !canvas.rawSpace &&
                   canvas.width == 512 && canvas.height == 384 && canvas.rgba == expected.rgba;
        };
        t.zoom = 1.002f;
        check("HD zoom warp", fallsBack(raw, t));
        t = {}; t.crop43 = true;
        check("HD 4:3 warp", fallsBack(raw, t));
        t = {}; t.cropL = 0.1f;
        check("HD crop warp", fallsBack(raw, t));
        t = {}; t.canvasScale = 0.8f;
        check("HD scale warp", fallsBack(raw, t));
        t = {}; t.canvasOffY = 0.1f;
        check("HD offset warp", fallsBack(raw, t));
        t = {}; t.flipV = true;
        check("HD vertical flip warp", fallsBack(raw, t));
        t = {}; t.rotation = 1;
        check("HD rotation warp", fallsBack(raw, t));
        raw.fitX0 = 0.125f; raw.fitW = 0.75f;
        check("HD pillarbox warp", fallsBack(raw, {}));
        raw.fitX0 = 0; raw.fitW = 1;
        raw.fitY0 = 0.125f; raw.fitH = 0.75f;
        check("HD letterbox warp", fallsBack(raw, {}));
        raw.fitY0 = 0; raw.fitH = 1;
        raw.engine = MatteEngine::FastMediaPipe;
        check("Fast always warps", fallsBack(raw, {}));
        raw.engine = MatteEngine::RvmBalanced;
        check("Balanced always warps", fallsBack(raw, {}));
        auto smallMask = ramp(256, 144);
        smallMask.engine = MatteEngine::RvmHairHd;
        check("non-native HD dimensions warp", fallsBack(smallMask, {}));
        raw.engine = MatteEngine::RvmHairHd;
        raw.valid = false;
        check("invalid HD rejected", !CanUseNativePortraitMask(raw, {}));
        raw.valid = true;
        raw.rawSpace = false;
        check("canvas cannot use native HD", !CanUseNativePortraitMask(raw, {}));
        raw.rawSpace = true;
        raw.rgba.pop_back();
        PreparePortraitMaskForRender(raw, {}, 288, canvas);
        check("truncated HD rejected", !CanUseNativePortraitMask(raw, {}) && !canvas.valid);
    }

    const char* fixture = std::getenv("BEAUTY_MASK_PROBE_BMP");
    bool portrait = fixture && *fixture;
    int w = 640, h = 480, stride = w * 4;
    std::vector<uint8_t> bgra;
    if (portrait) {
        if (!LoadBmpBgra(fixture, bgra, w, h, stride)) {
            check("requested portrait BMP", false);
            return false;
        }
        // Centre-crop to exact 4:3 without resampling (also removes side bars).
        const int unit = std::min(w / 4, h / 3);
        if (unit < 1) return false;
        const int left = (w - unit * 4) / 2, top = (h - unit * 3) / 2;
        w = unit * 4;
        h = unit * 3;
        const size_t pitch = (size_t)w * 4;
        for (int y = 0; y < h; ++y)
            std::memmove(bgra.data() + y * pitch,
                         bgra.data() + (size_t)(y + top) * stride + left * 4, pitch);
        stride = w * 4;
    } else {
        printf("[mask] synthetic BGRA input; set BEAUTY_MASK_PROBE_BMP for portrait/face checks\n");
        bgra.resize((size_t)stride * h);
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
            auto* p = bgra.data() + (size_t)y * stride + x * 4;
            p[0] = (uint8_t)(x * 255 / w);
            p[1] = (uint8_t)(y * 255 / h);
            p[2] = 96;
            p[3] = 255;
        }
    }
    const std::string modelDir = root + "\\models";
    std::string error;
    PersonSegmenter seg;
    if (!seg.Init(modelDir, error)) {
        printf("[mask] Fast init FAIL: %s\n", error.c_str());
        return false;
    }
    check("RVM model required", seg.HasRvmModel());
    seg.PreloadRvm();
    seg.WaitIdle();
    check("preload cannot publish a mask", !seg.Latest().valid && seg.TakeStats().frames == 0);
    seg.ReleaseHeavyResources();
    seg.WaitIdle();
    const auto fastTier = MatteEngine::FastMediaPipe;
    const auto hdTier = MatteEngine::RvmHairHd;
    check("Fast stays active during cold promotion", seg.LiveTarget(hdTier)==fastTier);
    seg.Submit(bgra.data(),w,h,stride,100,xf);
    seg.WaitIdle();
    check("Fast publishes during preload; HD ready", seg.Latest().valid &&
          seg.Latest().engine==fastTier && seg.LiveTarget(hdTier)==hdTier);
    seg.TakeStats();
    seg.ResetTemporal();
    auto submit = [&](uint64_t seq, double stamp) {
        seg.Submit(bgra.data(), w, h, stride, seq, xf, stamp);
    };
    auto infer = [&](MatteEngine model, uint64_t seq) {
        seg.SetEngine(model);
        const double stamp = now();
        submit(seq, stamp);
        seg.WaitIdle();
        const auto raw = seg.LatestFresh(30000);
        const auto stats = seg.TakeStats();
        PortraitMask warped;
        WarpPortraitMaskToCanvas(raw, xf, 384, 288, warped);
        const bool hd = model == MatteEngine::RvmHairHd;
        printf("[mask] %s %dx%d %.2f ms fg=%.3f\n", hd ? "RVM" : "Fast", raw.width,
               raw.height, stats.avgMs, stats.avgFgRatio);
        check(hd ? "RVM inference + provenance" : "Fast inference + provenance",
              stats.frames == 1 && raw.valid && raw.rawSpace && raw.engine == model &&
              raw.width == (hd ? 448 : 256) && raw.height == (hd ? 252 : 144) &&
              raw.fitX0 == 0.125f && raw.fitW == 0.75f && raw.fitY0 == 0 && raw.fitH == 1 &&
              raw.seq == seq && raw.generation && raw.sourceMs == stamp &&
              warped.valid && !warped.rawSpace && warped.generation == raw.generation &&
              warped.seq == seq && warped.sourceMs == stamp && warped.engine == model &&
              warped.uploadSeq == 0 && pixel(warped, 0, 0) >= 0);
        return warped;
    };
    const auto fast = infer(MatteEngine::FastMediaPipe, 101);
    seg.SetEngine(MatteEngine::RvmHairHd);
    check("engine switch clears Fast", !seg.Latest().valid);
    const auto hd = infer(MatteEngine::RvmHairHd, 102);
    check("model epochs differ", fast.generation != hd.generation);
    submit(103, now());
    // Give the worker a chance to start RVM before invalidating the epoch.
    // On timeout it must not relabel the previous frame as the new one.
    const auto brief = seg.WaitLatest(103, 1, 30000);
    check("bounded wait retains source identity", brief.valid &&
          ((brief.seq == 102 && brief.sourceMs == hd.sourceMs) || brief.seq == 103));
    seg.SetEngine(MatteEngine::FastMediaPipe);
    seg.WaitIdle();
    check("old RVM job cannot republish", !seg.Latest().valid);
    seg.TakeStats();
    const auto again = infer(MatteEngine::FastMediaPipe, 1);
    check("Fast restored, same frame same matte", again.generation != fast.generation &&
          !fast.rgba.empty() && again.rgba == fast.rgba);
    submit(2, now());
    seg.ResetTemporal(); // Same engine, same resolution, different source/mode.
    seg.WaitIdle();
    check("pending + published reset", !seg.Latest().valid && !seg.LatestFresh(120).valid);
    const double old = now() - 500;
    submit(1, old);
    seg.WaitIdle();
    const auto expired = seg.Latest();
    check("age from source, not completion", expired.valid && expired.sourceMs == old &&
          expired.generation != again.generation && !seg.LatestFresh(120).valid &&
          !seg.WaitLatest(1, 10, 180).valid);
    seg.Submit(bgra.data(), w - 1, h, stride, 2, xf);
    seg.WaitIdle();
    const auto resized = seg.Latest();
    check("renegotiated size resets history", resized.valid && resized.seq == 2 &&
          resized.generation != expired.generation);
    seg.Shutdown();

    if (portrait) {
        FaceTracker tracker;
        if (!tracker.Init(modelDir, error)) {
            printf("[mask] tracker init FAIL: %s\n", error.c_str());
            return false;
        }
        tracker.Submit(bgra.data(), w, h, stride, 1);
        tracker.WaitIdle(); // Warm the detector before the timed ROI attempt.
        const double stamp = now();
        tracker.Submit(bgra.data(), w, h, stride, 2, stamp);
        tracker.WaitIdle();
        const auto face = tracker.WaitLatestSmooth(2);
        check("fresh face and original timestamp", face.valid && !face.held &&
              face.seq == 2 && face.sourceMs == stamp);
        if (face.valid) {
            const int x = int(face.pts[2] * 384), y = int(face.pts[3] * 288);
            for (const auto* m : {&fast, &hd}) {
                int nose = 0, bg = 0;
                for (int j = -3; j <= 3; ++j) for (int i = -3; i <= 3; ++i)
                    nose += pixel(*m, x + i, y + j);
                for (size_t i = 0; i < m->rgba.size(); i += 4) bg += m->rgba[i] < 64;
                printf("[mask] nose=(%d,%d) mean=%d background=%d\n", x, y, nose / 49, bg);
                check(m == &fast ? "Fast foreground on tracked face" : "RVM foreground on tracked face",
                      nose > 49 * 160 && bg > 384 * 288 / 50);
            }
        }
        std::vector<uint8_t> empty((size_t)stride * h, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(90));
        check("stall cannot reuse 90 ms face", tracker.Latest().valid &&
              !tracker.WaitLatestSmooth(3, 0, 0).valid);
        tracker.Submit(empty.data(), w, h, stride, 3);
        tracker.WaitIdle();
        const auto hold = tracker.WaitLatestSmooth(3);
        check("only confirmed miss can fade", hold.valid && hold.held &&
              hold.seq == 2 && hold.sourceMs == stamp && !tracker.WaitLatestSmooth(4, 0, 0).valid);
        tracker.Submit(bgra.data(), w, h, stride, 4);
        tracker.ResetTemporal();
        tracker.WaitIdle();
        check("same-size source switch clears face", !tracker.Latest().valid);
    }
    return pass;
}

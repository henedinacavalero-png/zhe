// Included in main.cc after LoadBmpBgra. The output alpha byte is opaque;
// infer the actual matte by compositing the same input against two backdrops.
static bool RunChromaRegression(BeautyEngine& engine) {
    using chroma::Status;
    using Pixels = std::vector<uint8_t>;
    struct Rgb { uint8_t r, g, b; };
    constexpr Rgb green{86, 204, 155}, blue{52, 112, 212};
    const auto identity = [](float u, float v, float& x, float& y) { x = u; y = v; return true; };
    const auto paint = [](Frame& f, int x, int y, Rgb rgb) {
        auto* p = f.data.data() + size_t(y) * f.stride + x * 4;
        p[0] = rgb.b; p[1] = rgb.g; p[2] = rgb.r; p[3] = 255;
    };
    const auto keyParams = [](const chroma::Result& key) {
        BeautyParams p;
        p.chromaEnabled = true;
        p.chromaKeyMode = 1;
        p.chromaProtectPerson = false;
        p.chromaKeyR = key.r; p.chromaKeyG = key.g; p.chromaKeyB = key.b;
        p.chromaKeySimilarity = key.suggestedSimilarity > 0 ? key.suggestedSimilarity : 4.0f;
        p.chromaKeySmoothness = 2.5f;
        p.chromaKeySpill = 5.0f;
        p.chromaSolidIndex = 4;
        return p;
    };
    engine.SetPortraitOutput(false);
    engine.SetLandmarks({});
    engine.SetPortraitMask({});
    const auto render = [&](Frame& f, const BeautyParams& p, Pixels& dst) {
        if (!engine.Process(f, p) || !engine.Output() || engine.OutputWidth() != f.width ||
            engine.OutputHeight() != f.height) {
            printf("[chroma] render failed (%dx%d) %s\n", f.width, f.height, engine.LastError().c_str());
            return false;
        }
        dst.assign(engine.Output(), engine.Output() + size_t(f.width) * f.height * 4);
        return true;
    };
    Pixels dark, light;
    const auto pair = [&](Frame& f, BeautyParams p) {
        p.chromaSolidIndex = 4;
        if (!render(f, p, dark)) return false;
        p.chromaSolidIndex = 1;
        return render(f, p, light);
    };
    const auto compositeAlpha = [](const Pixels& lo, const Pixels& hi, size_t i) {
        const auto& a = GetSolidBgPreset(1);
        const auto& b = GetSolidBgPreset(4);
        const int delta = hi[i] - lo[i] + hi[i + 1] - lo[i + 1] + hi[i + 2] - lo[i + 2];
        return 1.0f - delta / (255.0f * (a.r + a.g + a.b - b.r - b.g - b.b));
    };
    const auto alpha = [&](size_t i) { return compositeAlpha(dark, light, i); };
    const auto check = [&](const Frame& f, int x0, int y0, int x1, int y1, bool fg, const char* name) {
        int bad = 0, longest = 0;
        for (int y = y0; y < y1; ++y) {
            int run = 0;
            for (int x = x0; x < x1; ++x) {
                const float a = alpha((size_t(y) * f.width + x) * 4);
                if (fg ? a < 0.95f : a > 0.05f) { ++bad; longest = (std::max)(longest, ++run); }
                else run = 0;
            }
        }
        const int n = (x1 - x0) * (y1 - y0);
        const bool ok = n > 0 && bad * 100 <= n * (fg ? 1 : 2) && longest < 8;
        if (!ok || bad || f.width == 1920)
            printf("[chroma] %s %s bad=%d/%d maxRun=%d %s\n", name, fg ? "fg" : "bg", bad, n,
                   longest, ok ? "OK" : "FAIL");
        return ok;
    };
    const auto matches = [](const Pixels& out, size_t i, Rgb c) {
        return std::abs(int(out[i]) - c.r) <= 2 && std::abs(int(out[i + 1]) - c.g) <= 2 &&
               std::abs(int(out[i + 2]) - c.b) <= 2;
    };
    constexpr int w = 320, h = 180;
    Frame chart;
    chart.Allocate(w, h, PixelFormat::BGRA);
    const auto automatic = [&]() { return chroma::AutoSample(chart, 0, 0, 1, 1, identity); };
    for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x)
        paint(chart, x, y, x < w / 2 ? green : blue);
    bool ok = automatic().status == Status::Conflict &&
              chroma::AutoSample(chart, 0, 0, 0.5f, 1, identity).status == Status::Ok &&
              chroma::AutoSample(chart, 0.5f, 0, 1, 1, identity).blue &&
              chroma::AutoSample(chart, 0, 0, 0, 0, identity).status == Status::NoFrame &&
              chroma::SamplePatch(chart, -0.01f, 0).status == Status::NoFrame;
    std::fill(chart.data.begin(), chart.data.end(), 212);
    ok &= automatic().status == Status::NoScreen;
    for (int y = 16; y < 28; ++y) for (int x = 14; x < 26; ++x) paint(chart, x, y, green);
    ok &= automatic().status != Status::Ok;  // one vivid patch is not a screen
    printf("[chroma] bounds / conflict / no screen / lone sample %s\n", ok ? "OK" : "FAIL");

#include "beauty/screen_temporal_probe.inc"

    const Rgb clothes[] = {{0,0,0}, {33,57,57}, {44,68,72}, {28,32,52}, {126,126,126},
                           {240,240,245}, {225,165,130}, {223,201,41}};
    for (bool isBlue : {false, true}) {
        const Rgb key = isBlue ? blue : green;
        const Rgb shadow = isBlue ? Rgb{19,39,79} : Rgb{14,42,32};
        const Rgb lit = isBlue ? Rgb{165,193,247} : Rgb{181,242,217};
        const Rgb shade = isBlue ? Rgb{27,56,106} : Rgb{36,86,65};
        const Rgb fringe = isBlue ? Rgb{93,110,134} : Rgb{70,130,120};
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
            Rgb c = x < 32 ? shade : x >= 288 ? lit : key;
            if (x < 32 && y >= 100) c = shadow;
            if (x >= 64 && x < 256 && y >= 60 && y < 120) c = clothes[(x - 64) / 24];
            if (x >= 64 && x < 256 && y >= 130 && y < 140) c = fringe;
            paint(chart, x, y, c);
        }
        for (int y = 19; y < 22; ++y) for (int x = 157; x < 164; ++x)
            paint(chart, x, y, {255,255,255});  // 21 outliers; mean would shift
        const auto manual = chroma::SamplePatch(chart, 0.5f, 20.5f / h);
        const auto multi = automatic();
        bool pass = manual.status == Status::Ok && manual.blue == isBlue &&
                    std::fabs(manual.r * 255 - key.r) < 0.1f && std::fabs(manual.g * 255 - key.g) < 0.1f &&
                    std::fabs(manual.b * 255 - key.b) < 0.1f && multi.status == Status::Ok &&
                    multi.blue == isBlue && multi.suggestedSimilarity >= 4.2f && multi.suggestedSimilarity <= 5;
        for (int x : {76,100,124,148,172,196,220,244})
            pass &= chroma::SamplePatch(chart, (x + 0.5f) / w, 0.5f).status == Status::NoScreen;
        for (const auto& sample : {manual, multi}) {
            if (!pair(chart, keyParams(sample))) return false;
            for (int i = 0; i < 8; ++i) {
                const int x = 64 + i * 24;
                pass &= check(chart, x + 2, 62, x + 22, 118, true, "clothing/skin/prop");
                pass &= matches(dark, (size_t(90) * w + x + 12) * 4, clothes[i]);
            }
            pass &= check(chart, 2, 104, 29, 175, false, "shadow");
            pass &= check(chart, 290, 4, 318, 175, false, "lit");
            pass &= check(chart, 60, 30, 260, 54, false, "screen");
        }
        BeautyParams p = keyParams(manual);
        Pixels before, after;
        // The despill strength is fixed; saved slider values must not matter.
        p.chromaKeySpill = 0;
        p.chromaKeySmoothness = 0;
        if (!render(chart, p, before)) return false;
        p.chromaKeySpill = 10;
        p.chromaKeySmoothness = 10;
        if (!render(chart, p, after)) return false;
        pass &= before == after;
        BeautyParams off = p;
        off.chromaEnabled = false;
        if (!render(chart, off, before) || !pair(chart, p)) return false;
        const size_t edge = (size_t(135) * w + 160) * 4;
        // Unkeyed source minus the keyed foreground: screen tint must drop, luma must hold.
        const float a = alpha(edge);
        const auto loss = [&](int i) {
            const float bg = 255.0f * (i == 0 ? GetSolidBgPreset(4).r : i == 1 ? GetSolidBgPreset(4).g : GetSolidBgPreset(4).b);
            return int(std::lround(before[edge + i] - (dark[edge + i] - (1 - a) * bg) / std::max(a, 0.05f)));
        };
        const float dy = 0.2126f * loss(0) + 0.7152f * loss(1) + 0.0722f * loss(2);
        pass &= alpha(edge) > 0.1f && alpha(edge) < 0.9f && loss(isBlue ? 2 : 1) - loss(0) >= 2 &&
                std::fabs(dy) <= 1.2f;
        printf("[chroma] %s manual + auto, shadows, clothing, fringe alpha=%.3f dY=%.2f %s\n",
               isBlue ? "blue" : "green", alpha(edge), dy, pass ? "OK" : "FAIL");
        ok &= pass;

        // Same screen color in the body and outside. A weak mask and a one-texel
        // high-confidence stripe must not resurrect the background.
        PortraitMask mask;
        mask.valid = true;
        mask.width = 256; mask.height = 144; mask.seq = 77; mask.uploadSeq = 81;
        mask.rgba.assign(size_t(mask.width) * mask.height * 4, 255);
        for (int y = 0; y < mask.height; ++y) for (int x = 0; x < mask.width; ++x) {
            auto* q = mask.rgba.data() + (size_t(y) * mask.width + x) * 4;
            q[0] = q[1] = q[2] = (x >= 96 && x < 160) || x == 64 ? 255 : (x < 64 ? 180 : 0);
        }
        engine.SetPortraitMask(mask);
        p.chromaProtectPerson = true;
        if (!pair(chart, p)) return false;
        pass = check(chart, 130, 31, 188, 53, true, "guard") &&
               check(chart, 40, 31, 112, 53, false, "weak/stripe") &&
               matches(dark, (size_t(42) * w + 160) * 4, key) && matches(dark, edge, fringe);
        mask.uploadSeq++;
        std::fill(mask.rgba.begin(), mask.rgba.end(), 0);
        engine.SetPortraitMask(mask);
        if (!pair(chart, p)) return false;
        pass &= check(chart, 130, 31, 188, 53, false, "same source, new upload");
        std::fill(mask.rgba.begin(), mask.rgba.end(), 255);
        mask.generation++;
        engine.SetPortraitMask(mask);
        if (!pair(chart, p)) return false;
        pass &= check(chart, 130, 31, 188, 53, true, "new generation");
        p.chromaProtectPerson = false;
        if (!pair(chart, p)) return false;
        pass &= check(chart, 130, 31, 188, 53, false, "guard off");
        p.chromaProtectPerson = true;
        engine.SetPortraitMask(mask);
        if (!render(chart, p, after)) return false;
        pass &= matches(after, (size_t(42) * w + 160) * 4, key);
        engine.SetPortraitMask({});  // same parameters, only the mask became invalid
        if (!render(chart, p, after)) return false;
        pass &= matches(after, (size_t(42) * w + 160) * 4, {46,46,48});
        BeautyParams ai = p;
        ai.chromaKeyMode = 0;
        ai.chromaSimilarity = 6.0f;
        ai.chromaSmoothness = 3.5f;
        ai.chromaSpill = 2.0f;
        if (!render(chart, ai, after)) return false;
        pass &= matches(after, (size_t(92) * w + 100) * 4, {46,46,48});
        std::fill(mask.rgba.begin(), mask.rgba.end(), 0);
        mask.uploadSeq++;
        engine.SetPortraitMask(mask);
        if (!render(chart, ai, before)) return false;
        pass &= matches(before, (size_t(92) * w + 100) * 4, {46,46,48});
        for (int repeat = 0; repeat < 3; ++repeat) {
            if (!render(chart, p, after)) return false;
            pass &= matches(after, (size_t(92) * w + 100) * 4, clothes[1]);
            if (!render(chart, ai, after)) return false;
            pass &= before == after;
        }
        engine.SetPortraitMask({});
        // Maximum tolerance must not key reflected light off a face. A moving
        // hard edge must immediately reveal the new background, not history.
        BeautyParams extreme = keyParams(manual);
        extreme.chromaKeySimilarity = 10;
        extreme.chromaKeySmoothness = 0;
        extreme.chromaKeySpill = 0;
        Frame motion = chart;
        const auto edgeFrame = [&](int split, int64_t tick) {
            motion.captureTickMs = tick;
            const Rgb skin = isBlue ? Rgb{142,145,164} : Rgb{142,164,145};
            for (int y=0; y<h; ++y) for (int x=0; x<w; ++x)
                paint(motion,x,y, x < split ? skin : key);
        };
        edgeFrame(190,1000);
        if (!pair(motion,extreme)) return false;
        pass &= check(motion,12,10,184,170,true,"tinted face");
        // Edge feathering is built in: the hard step must show a soft transition.
        // A 1px step must ease in over a few pixels without growing a halo.
        int soft = 0, halo = 0;
        for (int x = 184; x < 196; ++x) {
            const float a = alpha((size_t(80)*w+x)*4);
            soft += a > 0.02f && a < 0.98f;
            halo += a > 0.10f && x >= 192;
        }
        pass &= soft >= 2 && soft <= 6 && halo == 0;
        edgeFrame(110,1033);
        if (!pair(motion,extreme)) return false;
        pass &= check(motion,117,12,188,165,false,"moving edge");
        engine.ResetChromaHistory();
        ok &= temporalScreen(keyParams(manual), key, isBlue);
        printf("[chroma] %s protection on/off/revision/invalid + AI round trip %s\n",
               isBlue ? "blue" : "green", pass ? "OK" : "FAIL");
        ok &= pass;
    }
    // A missing matte is NOT a user bypass. Check every pixel, including alpha,
    // with both direct FBO readback and the diagnostic SinkRawData path.
    {
        BeautyParams ai;
        ai.chromaEnabled = true;
        ai.chromaSolidIndex = 2;
        PortraitMask opaque;
        opaque.valid = true;
        opaque.width = 32; opaque.height = 18; opaque.uploadSeq = 90;
        opaque.rgba.assign(size_t(opaque.width) * opaque.height * 4, 255);
        PortraitMask broken = opaque;
        broken.rgba.pop_back();  // bad byte count, same revision as a valid, opaque mask
        const auto solid = [&](const uint8_t* out, size_t count) {
            if (!out) return false;
            const auto& bg = GetSolidBgPreset(ai.chromaSolidIndex);
            for (size_t i = 0; i < count; ++i, out += 4) {
                if (std::abs(out[0] - 255 * bg.r) > 1 || std::abs(out[1] - 255 * bg.g) > 1 ||
                    std::abs(out[2] - 255 * bg.b) > 1 || out[3] != 255) return false;
            }
            return true;
        };
        Pixels raw, result;
        if (!render(chart, BeautyParams{}, raw)) return false;
        for (bool dynamic : {false, true}) {
            engine.SetDynamicBypassEnabled(dynamic);
            bool pass = true;
            for (int mode : {0, 2}) {
                ai.chromaBgMode = mode;
                engine.SetPortraitMask({});
                if (!render(chart, ai, result)) return false;
                pass &= engine.LastActivePassCount() == 1 && solid(result.data(), w*h);
                engine.SetPortraitMask(opaque);
                if (!render(chart, ai, result)) return false;
                pass &= result == raw;
                engine.SetPortraitMask(broken);
                if (!render(chart, ai, result)) return false;
                pass &= solid(result.data(), w*h);
                engine.SetPortraitMask(opaque);  // identical revision must work after invalidation
                if (!render(chart, ai, result)) return false;
                pass &= result == raw;
                engine.SetPortraitMask({});
                BeautyParams effects = ai;
                effects.smooth = effects.lipstick = 8.0f;
                effects.brightness = 0.4f;
                effects.toneStyle = 2;
                effects.toneStrength = 8.0f;
                if (!render(chart, effects, result)) return false;
                pass &= solid(result.data(), w*h);
            }
            for (int action = 0; action < 3; ++action) {
                BeautyParams off = ai;
                if (action == 0) off.bypass = true;
                if (action == 1) off.muteChroma = true;
                if (action == 2) off.chromaEnabled = false;
                if (!render(chart, off, result)) return false;
                pass &= result == raw;
                if (!render(chart, ai, result)) return false;
                pass &= solid(result.data(), w*h);
            }
            printf("[chroma] AI missing/invalid/recovered, bokeh, explicit bypass dynamic=%d %s\n",
                   int(dynamic), pass ? "OK" : "FAIL");
            ok &= pass;
        }
        // Compare image-only output to the existing all-background GPU composite.
        ai.chromaBgMode = 1;
        ai.chromaBgPath = ExeDirUtf8() + "\\backgrounds\\现代简约教室.jpg";
        if (!render(chart, ai, result)) return false;
        PortraitMask empty = opaque;
        ++empty.uploadSeq;
        std::fill(empty.rgba.begin(), empty.rgba.end(), 0);
        engine.SetPortraitMask(empty);
        Pixels image;
        if (!render(chart, ai, image)) return false;
        bool pass = image == result && image != raw && !solid(image.data(), w*h);
        engine.SetPortraitMask({});
        ai.chromaBgPath.clear();
        if (!render(chart, ai, result)) return false;
        pass &= solid(result.data(), w*h);
        // Even a totally uninitialised engine must not return camera pixels.
        BeautyEngine unavailable;
        unavailable.SetPortraitOutput(true);
        ai.crop43 = true;
        pass &= unavailable.Process(chart, ai) && unavailable.OutputWidth() == h &&
                unavailable.OutputHeight() == 240 && solid(unavailable.Output(), h*240);
        printf("[chroma] AI image, missing image, unavailable engine + crop/rotate %s\n",
               pass ? "OK" : "FAIL");
        ok &= pass;
    }
    // Same inference, three GPU texture sizes in succession. A ramp exercises
    // fractional alpha at the user's tightest edge setting, not just opaque pixels.
    {
        Frame flat;
        flat.Allocate(896, 504, PixelFormat::BGRA);
        std::fill(flat.data.begin(), flat.data.end(), 255);
        PortraitMask raw;
        raw.valid = raw.rawSpace = true;
        raw.width = 448; raw.height = 252;
        raw.engine = MatteEngine::RvmHairHd;
        raw.seq = 78; raw.generation = 8;
        raw.rgba.assign(size_t(raw.width)*raw.height*4, 255);
        for (int y = 0; y < raw.height; ++y) for (int x = 0; x < raw.width; ++x) {
            auto* q = raw.rgba.data() + (size_t(y)*raw.width+x)*4;
            q[0] = q[1] = q[2] = uint8_t(std::clamp((x-134)*2, 0, 255));
        }
        BeautyParams ai;
        ai.chromaEnabled = true;
        ai.chromaKeyMode = ai.chromaBgMode = 0;
        ai.chromaSimilarity = 9.62f;
        ai.chromaSmoothness = ai.chromaSpill = 0.0f;
        auto sample = [&](int x) { return alpha((size_t(240)*flat.width+x)*4); };
        Pixels reference;
        bool pass = true;
        int maxDelta = 0, soft = 0;
        for (int step = 0; step < 3; ++step) {
            TransformParams xf;
            if (step == 1) { xf.mirror = true; xf.zoom = 1.05f; }
            PortraitMask pm;
            PreparePortraitMaskForRender(raw, xf, 288, pm);
            if (!pm.valid || pm.width != (step == 1 ? 512 : 448)) return false;
            pm.uploadSeq = 91 + step;
            engine.SetPortraitMask(pm);
            if (!pair(flat, ai)) return false;
            pass &= sample(xf.mirror ? 840 : 50) < 0.01f && sample(xf.mirror ? 50 : 840) > 0.99f;
            if (step == 0) {
                reference = dark;
                for (int x = 0; x < flat.width; ++x)
                    soft += sample(x) > 0.05f && sample(x) < 0.95f;
                pass &= soft >= 16 && soft <= 32;
            } else if (step == 2) pass &= reference == dark;
        }
        ai.chromaSolidIndex = 4;
        engine.SetDynamicBypassEnabled(false);
        Pixels full;
        if (!render(flat, ai, full)) return false;
        engine.SetDynamicBypassEnabled(true);
        Pixels dynamic;
        if (!render(flat, ai, dynamic)) return false;
        for (size_t i = 0; i < full.size(); ++i)
            maxDelta = std::max(maxDelta, std::abs(int(full[i])-int(dynamic[i])));
        pass &= maxDelta == 0;
        ai.chromaSimilarity = 0;
        ai.chromaSmoothness = 10;
        if (!pair(flat, ai)) return false;
        pass &= std::fabs(sample(50)) < 0.01f;
        ai.chromaSimilarity = ai.chromaSpill = 10;
        if (!pair(flat, ai)) return false;
        pass &= dark[(size_t(240)*flat.width+840)*4] == 255;
        printf("[chroma] AI solid 448->512->448 soft=%d dynamicBypass maxDelta=%d %s\n",
               soft, maxDelta, pass ? "OK" : "FAIL");
        ok &= pass;
        engine.SetPortraitMask({});
    }
    BeautyParams legacy = keyParams({});
    legacy.chromaKeyR = legacy.chromaKeyG = legacy.chromaKeyB = 126.0f / 255;
    if (!pair(chart, legacy)) return false;
    ok &= check(chart, 163, 64, 181, 115, false, "legacy gray key");
    ok &= check(chart, 66, 64, 86, 115, true, "legacy black foreground");

    // Optional fixed 0.5 s preview capture from the review. The original chart
    // x coordinates exclude the 323-pixel horizontal padding on either side.
    char path[32768] = {};
    const DWORD len = GetEnvironmentVariableA("BEAUTY_CHROMA_PROBE_BMP", path, DWORD(sizeof(path)));
    if (!len) {
        printf("[chroma] real review frame NOT RUN (BEAUTY_CHROMA_PROBE_BMP unset)\n");
        return ok;
    }
    Frame real;
    if (len >= sizeof(path) || !LoadBmpBgra(path, real.data, real.width, real.height, real.stride) ||
        real.width != 1920 || real.height != 1080) {
        printf("[chroma] FAIL: expected 1920x1080 review BMP\n");
        return false;
    }
    const auto manual = chroma::SamplePatch(real, 523.5f / 1920, 399.5f / 1080);
    const auto multi = chroma::AutoSample(real, 323.0f / 1920, 0, 1597.0f / 1920, 1, identity);
    const auto raw = [&](int x, int y) { return real.data.data() + size_t(y) * real.stride + (323 + x) * 4; };
    double r = 0, g = 0, b = 0;
    for (int y = 396; y < 403; ++y) for (int x = 197; x < 204; ++x) {
        const auto* q = raw(x, y);
        r += q[2] / 49.0; g += q[1] / 49.0; b += q[0] / 49.0;
    }
    double oldSum = 0;
    int oldHoles = 0;
    for (int y = 990; y < 1050; ++y) for (int x = 400; x < 510; ++x) {
        const auto* q = raw(x, y);
        const double dr = q[2] - r, dg = q[1] - g, db = q[0] - b;
        const double cb = -0.1146 * dr - 0.3854 * dg + 0.5 * db;
        const double cr = 0.5 * dr - 0.4542 * dg - 0.0458 * db;
        const double t = std::clamp((std::sqrt(cb * cb + cr * cr) / 255 - 0.156) / 0.066, 0.0, 1.0);
        const double a = t * t * (3 - 2 * t);
        oldSum += a; oldHoles += a < 0.5;
    }
    printf("[chroma] review legacy key=(%.1f,%.1f,%.1f) alpha=%.4f holes=%.2f%%\n",
           r, g, b, oldSum / 6600, oldHoles / 66.0);
    ok &= std::fabs(oldSum / 6600 - 0.414) < 0.01 && std::abs(oldHoles - 5334) < 100;
    PersonSegmenter segmenter;
    std::string err;
    if (!segmenter.Init(ExeDirUtf8() + "\\models", err)) return false;
    segmenter.Submit(real.data.data(), real.width, real.height, real.stride, 1, {});
    segmenter.WaitIdle();
    PortraitMask person;
    const auto rawPerson = segmenter.Latest();
    WarpPortraitMaskToCanvas(rawPerson, {}, 512, 288, person);
    if (!person.valid || person.engine != MatteEngine::FastMediaPipe) return false;
    segmenter.Shutdown();
    for (bool protect : {false, true}) for (const auto& sample : {manual, multi}) {
        BeautyParams key = keyParams(sample);
        key.chromaProtectPerson = protect;
        engine.SetPortraitMask(protect ? person : PortraitMask{});
        if (sample.status != Status::Ok || sample.blue || !pair(real, key)) return false;
        printf("[chroma] review Fast protection=%d key=(%.1f,%.1f,%.1f)\n", int(protect),
               sample.r * 255, sample.g * 255, sample.b * 255);
        ok &= check(real, 723, 990, 833, 1050, true, "dark clothing");
        ok &= check(real, 483, 100, 633, 850, false, "left screen");
        ok &= check(real, 1343, 100, 1473, 830, false, "right screen");
        ok &= check(real, 383, 920, 483, 1050, false, "lower screen");
    }
    // The cheek used to be perforated at maximum similarity, where changing
    // smoothness from 0 to 10 barely changed even ten pixels. Exercise actual
    // transformed image pixels instead of relying on the solid patch checks.
    FaceTracker tracker;
    if (!tracker.Init(ExeDirUtf8() + "\\models", err)) return false;
    tracker.Submit(real.data.data(), real.width, real.height, real.stride, 1);
    tracker.WaitIdle();
    const auto face = tracker.Latest();
    tracker.Shutdown();
    if (!face.valid) return false;
    engine.SetLandmarks(face);
    BeautyParams zoom;
    zoom.zoom = 1.19f;
    zoom.panX = -0.01f;
    zoom.chromaEnabled = zoom.chromaProtectPerson = true;
    zoom.chromaKeyMode = 1;
    zoom.chromaKeySimilarity = 10;
    zoom.chromaKeySpill = zoom.chromaKeySmoothness = 0;
    PortraitMask aligned;
    WarpPortraitMaskToCanvas(rawPerson, BeautyEngine::Framing(zoom), 512, 288, aligned);
    aligned.uploadSeq = 999;
    engine.SetPortraitMask(aligned);
    if (!pair(real, zoom)) return false;
    // All three patches are inside the cheeks, before final 4:3 cropping.
    ok &= check(real, 1290, 675, 1316, 717, true, "cheek upper");
    ok &= check(real, 1280, 730, 1305, 773, true, "cheek lower");
    ok &= check(real, 856, 690, 884, 741, true, "opposite cheek");
    ok &= check(real, 1390, 100, 1550, 800, false, "screen beside face");
    // Range is the only screen control left. It must still act on the key:
    // a low range may leave shadowed screen, a high range clears it.
    zoom.chromaKeySimilarity = 0;
    if (!pair(real, zoom)) return false;
    int residual = 0;
    for (int y = 100; y < 800; ++y) for (int x = 1390; x < 1550; ++x)
        residual += alpha((size_t(y)*real.width+x)*4) > 0.05f;
    printf("[chroma] range 0 leaves %d/112000 screen pixels, range 10 leaves 0\n", residual);
    ok &= residual > 0;
    engine.SetLandmarks({});
    engine.SetPortraitMask({});
    return ok;
}

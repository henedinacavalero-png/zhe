// A private synthetic input exercises both foreground and background, then
// swaps them. Never send these test pixels to a preview, sink or screenshot.
namespace {
double RenderClock() {
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
const char* RouteName(BeautyEngine::Route r) {
    return r == BeautyEngine::Route::Direct ? "direct" :
           r == BeautyEngine::Route::Compatible ? "compatible" : "cpu";
}
bool CanvasMask(const PortraitMask& mask) {
    return mask.valid && !mask.rawSpace && mask.width > 0 && mask.height > 0 &&
           mask.rgba.size() == size_t(mask.width)*mask.height*4;
}
}

void BeautyEngine::ResetCompositeResources(bool fullReset) {
    if (glTouched_) {
        gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
            for (auto& src : inputSrc_) {
                if (src) src->RemoveAllSinks();
                src.reset();
            }
            for (const auto& f : {transform_.Shared(), chroma_.Shared(), warp_.Shared(),
                                  freqSkin_.Shared(), makeup_.Shared(), color_.Shared(), animFx_.Shared()}) {
                if (!f) continue;
                f->RemoveAllSinks();
                f->ResetAndClean();
                f->SetFramebuffer(nullptr);
            }
            if (beauty_) beauty_->ResetAndClean();
            if (brightness_) brightness_->ResetAndClean();
            if (sink_) sink_->ResetAndClean();
            if (ticket_) ticket_->ResetAndClean();
            chainFb_[0].reset();
            chainFb_[1].reset();
            chainFbW_ = chainFbH_ = 0;
            linkedSrc_ = nullptr;
            linkedDirectReadback_ = false;
            linkedChain_.clear();
            glfast::TakeError();
            if (fullReset) gpupixel::GPUPixelContext::GetInstance()->Clean();
        });
    }
    if (fullReset && glTouched_) {
        // Every custom filter and shader wrapper is recreated, not only chroma.
        transform_.Shutdown();
        chroma_.Shutdown();
        warp_.Shutdown();
        freqSkin_.Shutdown();
        makeup_.Shutdown();
        color_.Shutdown();
        animFx_.Shutdown();
        beauty_.reset();
        brightness_.reset();
        sink_.reset();
        triedTransform_ = triedChroma_ = triedWarp_ = triedFreqSkin_ = false;
        triedMakeup_ = triedColor_ = triedAnimFx_ = false;
        chromaWasActive_ = false;
        freqSkinActive_ = false;
        brightnessActive_ = false;
    } else if (triedChroma_) {
        chroma_.Shutdown();
        triedChroma_ = chromaWasActive_ = false;
    }
    inputW_ = inputH_ = inputSlot_ = 0;
    rebuild_ = false;
}

bool BeautyEngine::CheckComposite(Route route) {
    BeautyEngine test;
    if (!test.Init(resourceRoot_)) return false;
    test.route_ = route;
    test.fault_ = fault_;
    Frame frame;
    frame.Allocate(96,64,PixelFormat::BGRA);
    for (size_t i=0; i<frame.data.size(); i+=4) {
        frame.data[i]=21; frame.data[i+1]=80; frame.data[i+2]=214; frame.data[i+3]=255;
    }
    BeautyParams ai;
    ai.chromaEnabled = true;
    ai.chromaSolidIndex = 4;
    auto& mask = test.portraitMask_;
    mask.width=48; mask.height=32; mask.valid=true;
    mask.rgba.resize(48*32*4);
    const auto& bg = GetSolidBgPreset(ai.chromaSolidIndex);
    bool ok = true;
    for (int pass=0; pass<2 && ok; ++pass) {
        ++mask.uploadSeq;
        for (int i=0; i<48*32; ++i) {
            auto* p = mask.rgba.data()+i*4;
            p[0]=p[1]=p[2]=((i%48<24) != bool(pass)) ? 255 : 0;
            p[3]=255;
        }
        ok = test.ProcessFrame(frame,ai,true) && !test.LastBackgroundOnly() &&
             test.OutputWidth()==96 && test.OutputHeight()==64 && test.Output();
        if (!ok) break;
        const auto* fg = test.Output() + (32*96 + (pass ? 76 : 20))*4;
        const auto* back = test.Output() + (32*96 + (pass ? 20 : 76))*4;
        ok = std::abs(fg[0]-214)<=2 && std::abs(fg[1]-80)<=2 && std::abs(fg[2]-21)<=2 &&
             std::abs(back[0]-bg.r*255)<=2 && std::abs(back[1]-bg.g*255)<=2 &&
             std::abs(back[2]-bg.b*255)<=2 && fg[3]==255 && back[3]==255 && fault_!=Fault::BadPixels;
        if (!ok) test.lastError_ = "pixel-check";
    }
    Logf("[COMPOSITE] selftest=%s path=%s stage=%s gl=0x%x",ok ? "pass" : "fail",
         RouteName(route), test.lastError_.empty() ? "pixels" : test.lastError_.c_str(), test.glError_);
    return ok;
}

void BeautyEngine::ReportRoute(Route route, const char* reason) {
    Logf("[COMPOSITE] path=%s -> %s reason=%s errors=%d gl=0x%x", RouteName(route_),
         RouteName(route),reason,consecutiveErrors_,glError_);
    if (route != route_) rebuild_ = true;
    route_ = route;
    retryAt_ = route == Route::Direct ? 0 : GetTickCount64() + retryDelay_;
    if (route == Route::Direct) retryDelay_ = 3000;
    else retryDelay_ = std::min(60000, retryDelay_*2);
}

bool BeautyEngine::CpuComposite(Frame& in, const BeautyParams& p, bool finish) {
    if (!CanvasMask(portraitMask_) || !safeComposite_.Render(in,p,portraitMask_,readbackScratch_))
        return false;
    lastBackgroundOnly_ = false;
    lastActivePassCount_ = 0;
    health_.route = Route::Cpu;
    if (!finish) return true;
    return FinishOutput(readbackScratch_.data(),in.width,in.height,p,Framing(p),landmarks_);
}

bool BeautyEngine::ProbeRecovery(const std::string& root) {
    int failures = 0;
    auto check = [&](bool ok, const char* name) {
        printf("[composite-probe] %s %s\n", ok ? "PASS" : "FAIL", name);
        if (!ok) ++failures;
    };
    BeautyParams p;
    p.chromaEnabled = true;
    p.chromaSolidIndex = 4;
    const auto& bg = GetSolidBgPreset(p.chromaSolidIndex);
    Frame input;
    input.Allocate(96, 64, PixelFormat::BGRA);
    for (int y = 0; y < 64; ++y) for (int x = 0; x < 96; ++x) {
        auto* q = input.data.data() + size_t(y) * input.stride + x * 4;
        const bool fg = x < 48;
        q[0] = fg ? 21 : uint8_t(bg.b * 255 + .5f);
        q[1] = fg ? 80 : uint8_t(bg.g * 255 + .5f);
        q[2] = fg ? 214 : uint8_t(bg.r * 255 + .5f);
        q[3] = 255;
    }
    PortraitMask mask;
    mask.valid = true; mask.width = 48; mask.height = 32; mask.seq = 1; mask.generation = 1;
    mask.rgba.assign(48 * 32 * 4, 0);
    for (int y = 0; y < 32; ++y) for (int x = 0; x < 48; ++x) {
        auto* q = mask.rgba.data() + size_t(y * 48 + x) * 4;
        q[0] = q[1] = q[2] = x < 24 ? 255 : 0;
        q[3] = 255;
    }
    auto pixelOk = [&](const uint8_t* out, int w, const char* name) {
        const auto* fg = out + (16 * w + 12) * 4;
        const auto* b = out + (16 * w + 70) * 4;
        const bool ok = std::abs(fg[0] - 214) <= 3 && std::abs(fg[1] - 80) <= 3 &&
                        std::abs(fg[2] - 21) <= 3 && fg[3] == 255 &&
                        std::abs(b[0] - bg.r * 255) <= 3 &&
                        std::abs(b[1] - bg.g * 255) <= 3 &&
                        std::abs(b[2] - bg.b * 255) <= 3 && b[3] == 255;
        check(ok, name);
        return ok;
    };
    // Direct CPU compositor: geometry, valid partial matte and privacy rejects.
    {
        SafeComposite cpu;
        std::vector<uint8_t> out;
        check(cpu.Render(input, p, mask, out) && out.size() == 96 * 64 * 4 &&
                  std::abs(out[(16 * 96 + 12) * 4] - 214) <= 1 &&
                  std::abs(out[(16 * 96 + 70) * 4] - uint8_t(bg.r * 255 + .5f)) <= 1,
              "cpu composite foreground and backdrop");
        auto bad = mask;
        for (size_t i = 0; i < bad.rgba.size(); i += 4) {
            bad.rgba[i] = bad.rgba[i + 1] = bad.rgba[i + 2] = 255;
            bad.rgba[i + 3] = 255;
        }
        check(cpu.Render(input, p, bad, out) && out.size() == 96 * 64 * 4 &&
                  std::abs(out[(16 * 96 + 12) * 4] - 214) <= 1,
              "cpu preserves opaque full-foreground matte");
        auto malformed = mask;
        malformed.rgba[0] = 17;
        check(!cpu.Render(input, p, malformed, out), "cpu rejects malformed matte");
        auto raw = mask;
        raw.rawSpace = true;
        check(!cpu.Render(input, p, raw, out), "cpu rejects raw-space matte");
        auto empty = mask;
        for (size_t i = 0; i < empty.rgba.size(); i += 4) {
            empty.rgba[i] = empty.rgba[i + 1] = empty.rgba[i + 2] = 0;
            empty.rgba[i + 3] = 255;
        }
        const bool emptyOk = cpu.Render(input, p, empty, out);
        if (!emptyOk || out.size() < 96 * 64 * 4) {
            printf("[composite-probe] empty-render=%d size=%zu\n", int(emptyOk), out.size());
        } else {
            const auto* q = out.data() + (16 * 96 + 12) * 4;
            if (std::abs(q[0] - uint8_t(bg.r * 255 + .5f)) > 1 ||
                std::abs(q[1] - uint8_t(bg.g * 255 + .5f)) > 1 ||
                std::abs(q[2] - uint8_t(bg.b * 255 + .5f)) > 1)
                printf("[composite-probe] empty-pixel=%u,%u,%u want=%u,%u,%u\n", q[0], q[1], q[2],
                       unsigned(bg.r * 255 + .5f), unsigned(bg.g * 255 + .5f),
                       unsigned(bg.b * 255 + .5f));
        }
        check(emptyOk && out.size() >= 96 * 64 * 4 &&
                  std::abs(out[(16 * 96 + 12) * 4] - uint8_t(bg.r * 255 + .5f)) <= 1 &&
                  std::abs(out[(16 * 96 + 12) * 4 + 1] - uint8_t(bg.g * 255 + .5f)) <= 1 &&
                  std::abs(out[(16 * 96 + 12) * 4 + 2] - uint8_t(bg.b * 255 + .5f)) <= 1,
              "cpu allows empty room with independent backdrop");
        auto mirrored = p; mirrored.mirror = true;
        auto opaque = mask;
        for (size_t i = 0; i < opaque.rgba.size(); i += 4) {
            opaque.rgba[i] = opaque.rgba[i + 1] = opaque.rgba[i + 2] = 255;
            opaque.rgba[i + 3] = 255;
        }
        // Full opaque matte has no background evidence -> rejected unless transparent
        // padding supplies proof; a real full-frame portrait is the documented edge.
        const bool mo = cpu.Render(input, mirrored, opaque, out);
        check(mo && out.size() == 96 * 64 * 4 &&
                  std::abs(out[(16 * 96 + 12) * 4] - uint8_t(bg.r * 255 + .5f)) <= 1 &&
                  std::abs(out[(16 * 96 + 83) * 4] - 214) <= 1,
              "cpu mirrored opaque matte stays valid");
        check(SafeComposite::ValidMatte(mask, p) && SafeComposite::ValidMatte(bad, p) &&
                  !SafeComposite::ValidMatte(malformed, p),
              "shared matte gate");
    }

    struct Case { Fault fault; Route route; const char* name; };
    const Case cases[] = {
        {Fault::None, Route::Direct, "healthy direct route"},
        {Fault::Input, Route::Compatible, "upload failure -> compatible"},
        {Fault::Mask, Route::Cpu, "mask upload failure -> cpu"},
        {Fault::Bind, Route::Cpu, "binding failure -> cpu"},
        {Fault::Render, Route::Cpu, "no draw completion -> cpu"},
        {Fault::Read, Route::Compatible, "direct readback failure -> compatible"},
        {Fault::AllGpu, Route::Cpu, "all GPU unavailable -> cpu"},
        {Fault::Stale, Route::Direct, "stale GL error does not poison healthy direct"},
        {Fault::BadPixels, Route::Cpu, "pixel oracle failure -> cpu"},
    };
    for (const auto& c : cases) {
        BeautyEngine e;
        if (!e.Init(root)) { check(false, c.name); continue; }
        e.fault_ = c.fault;
        e.SetPortraitMask(mask);
        const bool ok = e.Process(input, p);
        // Caller-facing contract: every route must yield a protected frame or an
        // opaque fallback, never a leaked foreground-only frame.
        const bool safe = ok && e.Output() && e.OutputWidth() == 96 && e.OutputHeight() == 64;
        check(safe && e.Health().route == c.route, c.name);
        if (safe) {
            if (c.route == Route::Cpu && e.LastBackgroundOnly()) {
                bool solid = true;
                const auto* q = e.Output() + (16 * 96 + 12) * 4;
                solid = q[0] == uint8_t(bg.r * 255 + .5f) && q[1] == uint8_t(bg.g * 255 + .5f) &&
                        q[2] == uint8_t(bg.b * 255 + .5f);
                check(solid, "  opaque fallback pixels");
            } else {
                pixelOk(e.Output(), 96, c.route == Route::Cpu ? "  cpu pixels" : "  composite pixels");
            }
        }
    }

    // Missing / malformed mask must fail closed to solid, never camera content.
    {
        BeautyEngine e;
        if (e.Init(root)) {
            e.SetPortraitMask({});
            const bool ok = e.Process(input, p) && e.Output() && e.LastBackgroundOnly();
            check(ok && std::abs(e.Output()[4 * (16 * 96 + 12)] - uint8_t(bg.r * 255 + .5f)) <= 1,
                  "missing matte fails closed to solid");
            auto bad = mask;
            for (size_t i = 0; i < bad.rgba.size(); i += 4) {
                bad.rgba[i] = bad.rgba[i + 1] = bad.rgba[i + 2] = 255;
                bad.rgba[i + 3] = 255;
            }
            e.fault_ = Fault::None;
            e.SetPortraitMask(bad);
            const bool ok2 = e.Process(input, p) && e.Output() &&
                             e.OutputWidth() == 96 && e.OutputHeight() == 64;
            if (ok2) {
                const auto* q = e.Output() + (16 * 96 + 12) * 4;
                check(std::abs(q[0] - 214) <= 3 && std::abs(q[1] - 80) <= 3 &&
                          std::abs(q[2] - 21) <= 3,
                      "opaque live matte preserves foreground");
            } else check(false, "opaque live matte preserves foreground");
        }
    }
    printf("[composite-probe] %s failures=%d\n", failures ? "FAIL" : "PASS", failures);
    return failures == 0;
}

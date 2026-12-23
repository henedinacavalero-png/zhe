static bool RunClassroomRegression() {
    bool ok = true;
    auto check = [&](bool pass, const char* name) {
        if (!pass) printf("[classroom] FAIL %s\n", name);
        ok &= pass;
    };
    TransformParams p;
    float x, y;
    auto hit = [&](const chroma::Preview& view, float u, float v, float px, float py) {
        return view(u,v,x,y) && fabs(x-px)<0.0001 && fabs(y-py)<0.0001;
    };
    check(hit({p,1440,1080,0,1440,false},.03f,.6f,.03f,.6f), "native 4:3");
    check(hit({p,1920,1080,480,1440,true},.1f,.8f,.4f,.1f), "panned 4:3 portrait");
    p.mirror = true;
    p.canvasScale = .75f;
    p.canvasOffX = .1f;
    chroma::Preview placed(p,1920,1080,0,1920,false);
    check(hit(placed,.375f,.5f,.8f,.5f) && !placed(.2f,.5f,x,y), "mirror + canvas");
    Frame f;
    f.Allocate(320,180,PixelFormat::BGRA);
    for (size_t i = 0; i < f.data.size(); i+=4) f.data[i+1] = 180;
    check(placed.Pick(f,true,0,0).status==chroma::Status::Ok, "auto inside picture");
    p.cropL = .1f; p.cropR = .1f; p.flipV = true; p.zoom = 2; p.panX = .4f;
    check(hit({p,1920,1080,0,1920,false},.6f,.35f,.4f,.6f), "crop zoom flip");
    p = {};
    p.rotation = 1;
    chroma::Preview rotated(p,1920,1080,0,1920,false);
    check(!rotated(.125f,.5f,x,y) && hit(rotated,.5f,.7f,.7f,.5f) &&
          rotated.Pick(f,true,0,0).status==chroma::Status::Ok, "rotation padding");
    {
        MatteMotion motion;
        check(!motion.Still(f, 0) && motion.Still(f, 33) && !motion.Still(f, 42),
              "static matte refresh");
        f.data[5*f.stride + 5*4 + 1] = 70;
        check(!motion.Still(f, 33), "local motion despite small global mean");
        PendingVideoFrame prev;
        f.captureTickMs = 1000;
        const auto* buffer = f.data.data();
        prev.Exchange(f, 12, 10.0, true, false);
        check(!f.Valid() && prev.frame.data.data() == buffer && prev.seq == 12 &&
              prev.face && !prev.seg, "warmup retains submitted frame");
        f.Allocate(320,180,PixelFormat::BGRA);
        f.captureTickMs = 1066;
        prev.Exchange(f, 14, 76.0, false, true);
        check(f.data.data() == buffer && f.captureTickMs == 1000 && prev.frame.captureTickMs == 1066 &&
              prev.seq == 14 && !prev.face && prev.seg, "frame swap across skipped capture");
        prev = {};
        check(!prev.frame.Valid() && !prev.face && !prev.seg && prev.frame.data.capacity() == 0,
              "release delayed frame on source reset");
    }
    AutoFluentGuard g;
    auto overload = [&]() { return g.Observe(true,true,1,30,30,18,18,51); };
    for (int i=0;i<10;++i) {
        check(!g.Observe(true,true,1,30,30,30,30,15), "normal");
    }
    for (int i=0;i<4;++i) check(!overload(), "spike");
    check(!g.Observe(true,true,1,30,30,30,30,15), "recovered");
    for (int rate : {15,20,30}) for (int i=0;i<12;++i)
        check(!g.Observe(true,true,1,rate,std::min(rate,20),13,13,65), "slow input");
    for (int i=0;i<12;++i) check(!g.Observe(true,false,1,30,30,16,16,58), "nothing to reduce");
    for (int i=0;i<7;++i) check(!overload(), "warmup");
    check(!g.Observe(false,true,1,30,30,18,18,51), "stopped");
    for (int i=0;i<7;++i) check(!overload(), "restart");
    check(!g.Observe(true,true,1,30,0,0,0,0), "interruption");
    for (int i=0;i<7;++i) check(!overload(), "resume");
    g.Reset();
    for (int i=0;i<7;++i) check(!overload(), "new device");
    check(overload(), "sustained load");
    g.Decline(); g.Reset();
    for (int i=0;i<15;++i) check(!overload(), "session opt-out");
    printf("[classroom] preview mapping + load guard: %s\n", ok ? "PASS" : "FAIL");
    return ok;
}

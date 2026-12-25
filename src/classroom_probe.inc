#include "capture/capture_recovery_test.h"

static bool RunClassroomRegression() {
    bool ok = true;
    auto check = [&](bool pass, const char* name) {
        if (!pass) printf("[classroom] FAIL %s\n", name);
        ok &= pass;
    };
    check(CaptureRecoverySelfTest(), "camera recovery and identity");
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
    {
        using E = MatteEngine;
        using S = MatteContinuity::State;
        MatteContinuity history;
        PortraitMask mask;
        mask.valid = true;
        mask.seq = 10;
        mask.engine = E::RvmHairHd;
        mask.sourceMs = 100;
        auto classify = [&](double lag, double inference, bool protect = false) {
            return history.Check(mask, lag ? 20 : 10, 100+lag, 133+lag,
                                 E::RvmHairHd, inference, 33.33, protect);
        };
        check(classify(0,80)==S::Exact && classify(166,80)==S::Reused &&
              classify(166,80,true)==S::Expired && classify(251,200)==S::Expired,
              "slow AI holds briefly; screen and absolute expiry stay bounded");
        check(history.Check(mask,9,133,166,E::RvmHairHd,80,33,false)==S::Rejected &&
              history.Check(mask,11,133,166,E::RvmBalanced,80,33,false)==S::Rejected &&
              history.Check(mask,11,133,550,E::RvmHairHd,80,33,false)==S::Expired,
              "future, wrong engine, wall age");
        mask.rawSpace = true;
        PortraitMask next;
        auto bridge = [&](double now, bool protect = false, int failures = 0) {
            next = {};
            return history.Bridge(next,11,133,now,E::RvmBalanced,protect,failures);
        };
        auto arm = [&] { history.BeginSwitch(mask,E::RvmHairHd,E::RvmBalanced); };
        arm();
        check(bridge(166) && next.seq==10 && next.sourceMs==100 && next.engine==E::RvmHairHd,
              "short handover preserves source identity");
        next.engine = E::RvmBalanced;
        check(!history.Bridge(next,12,166,199,E::RvmBalanced,false,0) && !bridge(200),
              "first new mask retires bridge");
        arm(); check(!bridge(220), "handover wall deadline");
        arm(); check(!bridge(166,true), "no bridge to chroma protection");
        arm(); check(!bridge(166,false,1) && !bridge(167), "failure ends bridge");
        arm(); history.Reset(); check(!bridge(166), "no bridge across camera reset");
        arm();
        check(!history.Cut(f,10), "first observation is not a cut");
        std::fill(f.data.begin(), f.data.end(), 255);
        check(history.Cut(f,11) && classify(33,80)==S::Rejected && !bridge(166),
              "same-size scene cut fences old result");
        history.Reset();
        {
            FaceLandmarks face;
            face.valid = true; face.weight = 1; face.seq = mask.seq;
            face.boxX = .3f; face.boxY = .2f; face.boxW = face.boxH = .2f;
            auto shifted = mask;
            shifted.rawSpace = true;
            shifted.width = shifted.height = 100;
            shifted.rgba.assign(100*100*4, 0);
            shifted.rgba[(30*100+40)*4] = 255;
            shifted.rgba[(80*100+40)*4] = 255;
            check(!history.FollowHead(shifted,face,10), "exact mask stays unchanged");
            face.seq = 11; face.boxX += .05f; face.boxY -= .02f;
            check(history.FollowHead(shifted,face,11) && shifted.rgba[(28*100+45)*4]==255 &&
                  shifted.rgba[(30*100+40)*4]==0 && shifted.rgba[(80*100+40)*4]==255 &&
                  shifted.seq==10, "late mask follows head, not shoulders");
            face.seq = 12; face.boxX += .005f;
            shifted.seq = 11;
            check(history.FollowHead(shifted,face,12) &&
                  std::abs(int(shifted.rgba[(28*100+45)*4])-128)<=1 &&
                  std::abs(int(shifted.rgba[(28*100+46)*4])-128)<=1,
                  "sub-texel mask motion");
            history.Reset();
            check(!history.FollowHead(shifted,face,12), "no motion across reset");
        }
        int trials = 0;
        for (int fps : {5,10,15,24,25,30,60}) for (int ms : {15,30,45,80,120,200}) {
            // Simulate one worker, no pending queue. Collect N-1 before submitting N.
            const double dt = 1000.0/fps;
            PortraitMask last, pending;
            int valid = 0, expired = 0;
            for (int n=1; n<=300; ++n) {
                const double now = n*dt;
                if (pending.valid && now >= pending.sourceMs + ms) { last=pending; pending={}; }
                const auto state = history.Check(last,n-1,(n-1)*dt,now,E::RvmHairHd,ms,dt,false);
                if (n>20) {
                    valid += state==S::Exact || state==S::Reused;
                    expired += state==S::Expired;
                }
                if (!pending.valid) { pending=mask; pending.seq=n; pending.sourceMs=now; }
            }
            check(valid+expired==280 && valid>0, "bounded slow worker simulation");
            if (ms<=120) check(expired==0, "no periodic background dropout through 120ms");
            ++trials;
        }
        printf("[classroom] simulated input/inference combinations=%d\n", trials);
    }
    {
        using E = MatteEngine;
        AdaptivePerformance policy;
        PerformanceWindow w;
        w.seconds=1; w.target=30; w.masks=30; w.pushing=true; w.reducible=true;
        w.input=w.processed=w.fresh=30;
        w.inferenceMs=12; w.chainMs=14; w.chainP95=18;
        auto run = [&](int n) { for (int i=0;i<n;++i) policy.Observe(w); };
        policy.Configure(true,0,true,false);
        check(policy.Engine()==E::RvmBalanced, "auto starts balanced");
        run(24);
        check(policy.Engine()==E::RvmBalanced, "no early promotion");
        run(1);
        check(policy.Engine()==E::RvmHairHd, "auto recovers HD");
        w.compositeFailures=30; w.backgroundOnly=30; w.missing=30;
        run(10);
        check(policy.Engine()==E::RvmHairHd && std::string(policy.Reason())=="composite",
              "GPU errors do not lower segmentation quality");
        w.compositeFailures=w.backgroundOnly=w.missing=0;
        policy.Configure(true,0,true,true); run(25);
        check(policy.Engine()==E::RvmHairHd && !policy.Fluent(), "auto not pinned by manual fluent");
        policy.Configure(true,0,true,false); run(25);
        w.input=w.processed=w.fresh=10; w.inferenceMs=35;
        run(30);
        check(policy.Engine()==E::RvmHairHd && !policy.Fluent(), "low source is not overload");
        w.input=w.processed=30; w.fresh=20; w.convertMs=40; w.inferenceMs=14;
        run(12);
        check(policy.Engine()==E::RvmHairHd && !policy.Fluent() && policy.ReducePreview(),
              "sender bottleneck does not lower AI quality");
        w.convertMs=1; w.fresh=30; w.inferenceMs=80; w.busy=18;
        run(2);
        check(policy.Engine()==E::RvmHairHd, "ignore short inference spikes");
        run(1);
        check(policy.Engine()==E::RvmBalanced, "sustained overload steps down");
        w.busy=0; w.inferenceMs=12; run(25);
        check(policy.Engine()==E::RvmHairHd && !policy.ReducePreview(), "quiet recovery");
        policy.Configure(true,1,true,false);
        w.inferenceMs=80; w.busy=18; run(15);
        check(policy.Engine()==E::RvmHairHd, "preserve manual HD when still usable");
        w.failures=3; run(1);
        check(policy.Engine()==E::FastMediaPipe, "failed RVM falls back");
        w.failures=w.busy=0; w.inferenceMs=9; run(55);
        check(policy.Engine()==E::RvmHairHd, "manual preference restored");
        policy.Configure(true,2,true,false); run(90);
        check(policy.Engine()==E::RvmBalanced, "balanced ceiling");
        policy.Configure(true,1,false,false); run(90);
        check(policy.Engine()==E::FastMediaPipe, "missing RVM");
        w.processed=w.fresh=18; w.chainMs=51; w.chainP95=60; run(12);
        check(policy.Fluent() && policy.ReducePreview(), "render pressure");
        w.processed=w.fresh=30; w.chainMs=14; w.chainP95=18; run(45);
        check(!policy.Fluent() && !policy.ReducePreview(), "restore render quality");
        w.longFrames=1;
        policy.Observe(w);
        check(std::string(policy.Reason())=="ok", "isolated long frame is not jitter");
        w.longFrames=2;
        policy.Observe(w);
        check(std::string(policy.Reason())=="long-frame", "repeated long frames flagged");
        policy.Reset();
        policy.Configure(true,0,true,false);
        w.longFrames=1;
        w.masks=30; w.missing=w.busy=w.failures=0; w.convertMs=1;
        w.input=30; w.processed=w.fresh=18; w.chainMs=51; w.chainP95=60;
        for (int i=0;i<12;++i) policy.Observe(w);
        check(policy.ReducePreview(), "render pressure reduces preview");
        w.processed=w.fresh=30; w.chainMs=14; w.chainP95=18;
        for (int i=0;i<45;++i) policy.Observe(w);
        check(!policy.ReducePreview(), "isolated long frames do not block preview recovery");
        for (int i=0;i<100;++i) {
            policy.Configure(true,1,true,false);
            policy.Configure(false,1,true,false);
            check(policy.Engine()==E::FastMediaPipe, "screen protection always Fast");
            policy.Reset();
        }
    }
    {
        auto size = [&](int rw,int rh,int sw,int sh,bool crop,bool portrait,int w,int h) {
            int ow,oh;
            IdleOutputSize(rw,rh,sw,sh,crop,portrait,ow,oh);
            return ow==w && oh==h;
        };
        check(size(1920,1080,1280,720,false,false,1280,720) &&
              size(1280,720,1920,1080,false,false,1280,720) &&
              size(1280,720,1920,1080,true,true,720,960) &&
              size(1920,1080,640,480,true,false,640,480) &&
              size(1280,720,1440,600,false,false,1280,532) &&
              size(1920,1080,0,0,true,false,1440,1080), "idle source and launch limits");
    }
    {
        CaptureHealth health;
        CaptureHealth::Report report;
        using S = CaptureHealth::State;
        double now = 0;
        auto second = [&](int frames, int target) {
            for (int i=1; i<=frames; ++i) health.Arrive(now + i*1000.0/frames, false);
            now += 1000;
            return health.Sample(now,target,report);
        };
        health.Reset(now);
        for (int i=0; i<6; ++i) check(!second(15,15), "native 15 fps is healthy");
        for (int i=0; i<4; ++i) check(!second(10,30), "ignore short dip");
        check(second(10,30) && health.Current()==S::Slow && report.fps==10, "low supply");
        for (int i=0; i<3; ++i) second(30,30);
        check(health.Current()==S::Normal, "natural recovery");
        for (int i=0; i<4; ++i) second(0,30);
        check(health.Current()==S::Silent && report.ageMs==4000, "silent callback");
        health.Reset(now);
        check(!health.Sample(now+=60000,30,report) && health.Current()==S::Normal,
              "ignore sleep and source changes");
    }
    {
        AdaptivePerformance policy;
        policy.Configure(true,1,true,false);
        PerformanceWindow w;
        w.seconds=1; w.target=30; w.input=11.6; w.processed=w.fresh=4.4;
        w.chainMs=224.8; w.chainP95=276.2; w.inferenceMs=10; w.masks=5;
        policy.Observe(w);
        check(!policy.Emergency(), "single spike");
        policy.Observe(w);
        check(policy.Emergency() && policy.ReducePreview(), "combined capture and render stall");
        w.input=w.processed=w.fresh=30; w.chainMs=14; w.chainP95=19;
        for (int i=0;i<3;++i) policy.Observe(w);
        check(!policy.Emergency() && policy.ReducePreview(), "staged recovery");
        for (int i=0;i<17;++i) policy.Observe(w);
        check(!policy.ReducePreview() && policy.Engine()==MatteEngine::RvmHairHd,
              "full preview recovery without losing manual quality");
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

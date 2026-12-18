// Included by main.cc after the headers. Exercise the real WIC -> GPU ->
// RGBA readback path, not the placement function or a copy of its formulas.
#include <cmath>
#include "beauty/sticker_fit.h"

namespace {
std::wstring Utf8ToWideLocal(const std::string& s);
bool SaveSnapshotPngWic(const std::wstring& path, const uint8_t* rgba, int w, int h);

static bool RunStickerRegression(BeautyEngine& engine, const std::string& root) {
    // Golden measurements on the original, untrimmed artwork. For a black
    // background, pixel mass = alpha * max(R,G,B). Store the canonical contact
    // midpoint and the centroid offset, horizontal/vertical SD and total mass
    // in 640x480 pixels. This catches a shifted trim, a wrong asset, a wrong
    // pivot, aspect distortion and a missing/partially missing image separately.
    struct Golden {
        const char* file;
        double x, y, dx, dy, sx, sy, mass;
    };
    static constexpr Golden images[] = {
        {"软萌猫耳发箍.png",320,149.76, 0.125,-42.345,59.308,19.542,7454},
        {"奶油兔耳发箍.png",320,149.76, 0.087,-56.434,47.417,29.632,12370},
        {"圣诞麋鹿角.png",  320,149.76, 0.180,-44.586,60.992,25.917,3508},
        {"元气星光头饰.png",320,103.68, 0.298,-29.795,50.584,18.179,1666},
        {"学霸博士帽.png",  320,129.60, 8.958,-43.780,53.502,31.970,4976},
        {"金色小皇冠.png",  320,114.24, 0.032,-20.568,33.902,13.244,4262},
        {"天使光环.png",    320, 66.24, 0.038, -0.144,52.730,14.962,2948},
        {"樱花发卡.png",382.016,138.936,0.177, -3.555,21.636, 7.774,1671},
        {"粉色蝴蝶结.png",382.016,137.016,0.02, 1.483,24.432,10.923,2338},
        {"潮流黑框墨镜.png",320,205.272,-0.925,-0.779,37.588,10.709,845},
        {"星星眼角贴.png",  320,211.584,0.058,  1.608,58.143, 7.163,357},
        {"爱心腮红贴.png",  320,232.488,0.017, -1.497,56.875, 7.977,1486},
    };
    static constexpr float mesh[] = {
#include "beauty/probe_face.inc"
    };
    static_assert(sizeof(mesh) / sizeof(float) == 2 * FaceLandmarks::kCount);
    auto face = [](int width, double scale, double angle, double shift) {
        FaceLandmarks lm;
        lm.valid = true;
        lm.weight = 1;
        double x0 = 1, x1 = 0, y0 = 1, y1 = 0;
        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            const double u = (mesh[2*i] - 0.5) * 640 * scale;
            const double v = (mesh[2*i+1] - 0.5) * 480 * scale;
            const double x = 0.5 + (u * cos(angle) - v * sin(angle) + shift) / width;
            const double y = 0.5 + (u * sin(angle) + v * cos(angle)) / 480;
            lm.pts[2*i] = float(x); lm.pts[2*i+1] = float(y);
            x0 = std::min(x0,x); x1 = std::max(x1,x);
            y0 = std::min(y0,y); y1 = std::max(y1,y);
        }
        lm.boxX = float(x0); lm.boxY = float(y0);
        lm.boxW = float(x1-x0); lm.boxH = float(y1-y0);
        return lm;
    };
    Frame black, wide, head;
    black.Allocate(640, 480, PixelFormat::BGRA);
    wide.Allocate(864, 480, PixelFormat::BGRA);
    for (Frame* f : {&black, &wide})
        for (size_t i = 3; i < f->data.size(); i += 4) f->data[i] = 255;
    // A synthetic head with the same landmark spacing; no live images or
    // personal data are used. The contact sheet is supplementary evidence.
    head = black;
    auto ellipse = [&](int cx, int cy, int rx, int ry, unsigned rgb) {
        for (int y = -ry; y <= ry; ++y) for (int x = -rx; x <= rx; ++x) {
            if (double(x*x)/(rx*rx) + double(y*y)/(ry*ry) > 1) continue;
            uint8_t* b = head.data.data() + (cy+y) * head.stride + (cx+x) * 4;
            b[0] = uint8_t(rgb); b[1] = uint8_t(rgb >> 8); b[2] = uint8_t(rgb >> 16);
        }
    };
    std::fill(head.data.begin(), head.data.end(), uint8_t(180));
    for (size_t i = 3; i < head.data.size(); i += 4) head.data[i] = 255;
    ellipse(320,211,95,111,0x48362c); ellipse(320,240,84,96,0xefd1b8);
    for (int x : {286,354}) {
        ellipse(x,189,15,2,0x674532); ellipse(x,205,14,6,0xfff9ed);
        ellipse(x,205,6,6,0x544035); ellipse(x+2,203,2,2,0xffffff);
    }
    ellipse(320,242,6,3,0xd5a18a); ellipse(320,275,18,4,0xb86a62);
    constexpr int tileW = 320, tileH = 360, sheetW = tileW*4, sheetH = tileH*3;
    std::vector<uint8_t> sheet(sheetW * sheetH * 4);
    const FaceLandmarks normal = face(640,1,0,0);
    engine.SetPortraitOutput(false);
    bool ok = !IsBuiltinSticker("墨镜\\软萌猫耳发箍副本.png") && !IsBuiltinSticker("学霸博士帽.jpg");
    const std::string dir = root + "\\stickers\\";
    printf("\n=========== sticker geometry (GPU readback, canonical face) ===========\n");
    int checks = 0;
    auto render = [&](Frame& f, const BeautyParams& bp, const FaceLandmarks& lm, bool portrait) {
        engine.SetPortraitOutput(portrait);
        engine.SetLandmarks(lm);
        return engine.Process(f,bp) && engine.Output() &&
               engine.OutputWidth() == (portrait ? 480 : 640) &&
               engine.OutputHeight() == (portrait ? 640 : 480);
    };
    // Project GPU pixels back onto the expected roll axes. Use pixel centres,
    // including under the final portrait rotation and true 4:3 pan crop.
    auto check = [&](const Golden& g, const char* label, Frame& frame, const BeautyParams& bp,
                     const FaceLandmarks& lm, double size, double roll, double shift,
                     bool portrait = false, bool hidden = false) {
        ++checks;
        if (!render(frame,bp,lm,portrait)) {
            printf("  %s %s: render or dimensions FAIL\n",g.file,label);
            return false;
        }
        const double c = cos(roll), s = sin(roll);
        double mass = 0, x = 0, y = 0, xx = 0, yy = 0;
        const uint8_t* q = engine.Output();
        for (int j = 0; j < engine.OutputHeight(); ++j) {
            for (int i = 0; i < engine.OutputWidth(); ++i, q += 4) {
                const int v = std::max({q[0],q[1],q[2]});
                if (v <= 1) continue;
                const double u = (portrait ? 639-j : i) + 0.5 - 320 - shift;
                const double w = (portrait ? i : j) + 0.5 - 240;
                const double a = u*c + w*s, b = w*c - u*s;
                mass += v; x += v*a; y += v*b; xx += v*a*a; yy += v*b*b;
            }
        }
        if (hidden || mass == 0) {
            const bool pass = hidden && mass == 0;
            if (!pass) printf("  %s %s: visible mass %.1f FAIL\n",g.file,label,mass/255);
            return pass;
        }
        x /= mass; y /= mass;
        const double sx = sqrt(std::max(0.0,xx/mass-x*x));
        const double sy = sqrt(std::max(0.0,yy/mass-y*y));
        const double err = std::hypot(x - (g.x-320+g.dx)*size, y - (g.y-240+g.dy)*size);
        const double ratio = mass / (255*g.mass*size*size);
        const bool pass = err <= std::max(2.0,68.48*size*0.05) &&
            std::abs(sx - g.sx*size) <= std::max(0.65,0.05*g.sx*size) &&
            std::abs(sy - g.sy*size) <= std::max(0.65,0.05*g.sy*size) &&
            std::abs(ratio-1) <= (size < 0.3 ? 0.48 : 0.18);
        if (!pass || strcmp(label,"native") == 0)
            printf("  %s %s: anchor error %.2fpx, scale %.3f/%.3f, mass %.3f %s\n",
                   g.file,label,err,sx/(g.sx*size),sy/(g.sy*size),ratio,pass ? "OK" : "FAIL");
        return pass;
    };
    int tile = 0;
    for (const auto& g : images) {
        BeautyParams bp;
        bp.stickerPath = dir + g.file;
        ok = IsBuiltinSticker(bp.stickerPath) && ok;
        ok = check(g,"native",black,bp,normal,1,0,0) && ok;
        if (render(head,bp,normal,false)) {
            for (int y = 0; y < tileH; ++y) {
                const int row = (tile / 4 * tileH + y) * sheetW + tile % 4 * tileW;
                std::memcpy(sheet.data()+row*4,engine.Output()+(y*640+160)*4,tileW*4);
            }
        } else ok = false;
        ++tile;
        for (float scale : {0.15f,0.5f,2.0f}) {
            bp.canvasScale = scale;
            const double dist = scale == 2 ? 0.5 : 1.0;  // keep the tips in shot
            ok = check(g,scale == 2 ? "2x-far" : scale < 0.2f ? "0.15x" : "0.5x",
                       black,bp,face(640,dist,0,0),dist*scale,0,0) && ok;
        }
        bp.canvasScale = 1;
        bp.mirror = true;
        bp.crop43 = true;
        bp.crop43Pan = 0.5f; // x0=168 instead of 112; mirrored face shift = -23
        ok = check(g,"mirror+roll+4:3",wide,bp,face(864,0.75,0.35,23),0.75,-0.35,-79) && ok;
        bp.mirror = bp.crop43 = false;
        ok = check(g,"lost",black,bp,FaceLandmarks{},1,0,0,false,true) && ok;
        ok = check(g,"return+portrait",black,bp,face(640,0.88,0.32,-35),0.88,0.32,-35,true) && ok;
    }
    // Existing scene with the old compensating knobs: the canvas midpoint,
    // not the trimmed texture midpoint, belongs at (320,65.248).
    BeautyParams old;
    old.stickerPath = dir + "奶油兔耳发箍.png";
    old.stickerLegacyPlacement = true;
    old.stickerScale = 1.65f;
    old.stickerOffsetY = -0.5f;
    const Golden legacy{"rabbit",320,65.248,0.076,6.812,41.338,25.833,9401};
    ok = check(legacy,"legacy 1.65/-0.5",black,old,normal,1,0,0) && ok;
    old.stickerLegacyPlacement = false;
    old.stickerScale = 1;
    old.stickerOffsetY = 0;
    ok = check(images[1],"reset",black,old,normal,1,0,0) && ok;
    ok = check(images[1],"degenerate",black,old,face(640,0,0,0),1,0,0,false,true) && ok;
    const std::wstring logs = Utf8ToWideLocal(root + "\\logs");
    CreateDirectoryW(logs.c_str(),nullptr);
    // A copy WITHOUT a built-in name must preserve the deliberately padded
    // canvas. Use a unique temporary file and never overwrite a user's asset.
    wchar_t temp[MAX_PATH] = {};
    bool margins = false;
    if (GetTempFileNameW(logs.c_str(),L"stp",0,temp)) {
        if (CopyFileW(Utf8ToWideLocal(old.stickerPath).c_str(),temp,FALSE)) {
            char pathUtf8[MAX_PATH * 4] = {};
            if (WideCharToMultiByte(CP_UTF8,0,temp,-1,pathUtf8,sizeof(pathUtf8),nullptr,nullptr)) {
                old.stickerPath = pathUtf8;
                const Golden custom{"custom",320,113.184,0.046,4.128,25.053,15.656,3453};
                margins = check(custom,"padding",black,old,normal,1,0,0);
            }
        }
        DeleteFileW(temp);
    }
    const bool saved = SaveSnapshotPngWic(logs+L"\\sticker_fit.png",sheet.data(),sheetW,sheetH);
    engine.SetLandmarks(FaceLandmarks{});
    engine.SetPortraitOutput(false);
    printf("  %d checks, custom margins %s, logs/sticker_fit.png %s, stickers %s\n",
           checks,margins ? "OK" : "FAIL",saved ? "OK" : "NOT SAVED",
           ok && margins && saved ? "PASS" : "FAIL");
    return ok && margins && saved;
}
}  // namespace

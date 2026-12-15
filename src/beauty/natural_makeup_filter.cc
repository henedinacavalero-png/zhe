// Local post-sculpt UV patches + a single GLSL 1.20 colour composite.
#include "beauty/natural_makeup_filter.h"

#include <gpupixel/gpupixel.h>

#include "core/gpupixel_context.h"
#include "core/gpupixel_program.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <vector>

const LipShade& GetLipShade(int index) {
    static const LipShade kShades[kLipShadeCount] = {
        {"豆沙裸粉", 0.75f, 0.37f, 0.43f},
        {"烂番茄红", 0.84f, 0.28f, 0.24f},
        {"蜜桃乌龙", 0.88f, 0.47f, 0.44f},
        {"丝绒正红", 0.74f, 0.14f, 0.20f},
        {"焦糖奶茶", 0.74f, 0.44f, 0.36f},
        {"显白莓果", 0.66f, 0.18f, 0.36f},
        {"水嫩西柚", 0.92f, 0.44f, 0.38f},
        {"干枯玫瑰", 0.70f, 0.32f, 0.40f},
    };
    if (index < 0 || index >= kLipShadeCount) return kShades[0];
    return kShades[index];
}

const char* LipFinishNameZh(int index) {
    static const char* const kNames[kLipFinishCount] = {
        "丝绒哑光",
        "水光唇釉",
        "渐变咬唇",
    };
    if (index < 0 || index >= kLipFinishCount) return kNames[0];
    return kNames[index];
}

const char* BlushStyleNameZh(int index) {
    static const char* const kNames[kBlushStyleCount] = {
        "元气苹果肌",
        "日系微醺",
        "纯欲杏桃",
        "斜扫氛围",
    };
    if (index < 0 || index >= kBlushStyleCount) return kNames[0];
    return kNames[index];
}

const LipShade& GetEyeshadowShade(int index) {
    static const LipShade kShades[kEyeshadowShadeCount] = {
        {"大地奶咖", 0.56f, 0.39f, 0.30f},
        {"纯欲蜜桃", 0.86f, 0.52f, 0.52f},
        {"玫瑰碎金", 0.78f, 0.45f, 0.49f},
        {"日落橘棕", 0.82f, 0.46f, 0.32f},
        {"温柔芋紫", 0.64f, 0.48f, 0.66f},
        {"轻甜烟熏", 0.40f, 0.33f, 0.38f},
    };
    if (index < 0 || index >= kEyeshadowShadeCount) return kShades[0];
    return kShades[index];
}

const LipShade& GetBrowColor(int index) {
    static const LipShade kColors[kBrowColorCount] = {
        {"自然灰黑", 0.22f, 0.21f, 0.22f},
        {"柔雾深棕", 0.32f, 0.24f, 0.20f},
        {"奶茶浅棕", 0.46f, 0.36f, 0.28f},
        {"栗子红棕", 0.42f, 0.25f, 0.21f},
    };
    if (index < 0 || index >= kBrowColorCount) return kColors[0];
    return kColors[index];
}

const LipShade& GetContactShade(int index) {
    static const LipShade kColors[kContactShadeCount] = {
        {"焦糖暖棕", 0.58f, 0.38f, 0.22f},
        {"混血雾灰", 0.52f, 0.56f, 0.62f},
        {"星河微蓝", 0.32f, 0.48f, 0.68f},
        {"通透亮黑", 0.16f, 0.17f, 0.20f},
    };
    if (index < 0 || index >= kContactShadeCount) return kColors[0];
    return kColors[index];
}

namespace {
#include "natural_makeup_materials.inc"

// RGBA coverage atlas: mouth | midface ; left eye | right eye.
// The input is the already smoothed video. Keep its luma, including the
// natural creases, instead of alpha-blending solid RGB over the features.
constexpr char kMakeupShader[] = R"(
    varying vec2 textureCoordinate;
    varying vec2 textureCoordinate1;
    uniform sampler2D inputImageTexture;
    uniform sampler2D inputImageTexture1;
    uniform float weight;
    uniform float aspect;
    uniform vec2 pixelStep;
    uniform vec4 mouthRect, cheekRect, leftRect, rightRect;
    uniform vec4 lip, blush, shadow, brow, lens;
    uniform int lipFinish;
    uniform float teeth, contour, noseFlush, brightEye, liner, brownLiner, aegyo;
    uniform vec4 eyeL, eyeR;
    uniform float darkCircle, nasolabial;
    uniform vec4 dcL, dcR, nlL, nlR;
    uniform vec2 dcAxisL, dcAxisR, nlAxisL, nlAxisR;

    float lum(vec3 x) { return dot(x, vec3(0.299,0.587,0.114)); }
    vec3 chroma(vec3 x) { return x - vec3(lum(x)); }
    vec2 localUV(vec4 rect) { return (textureCoordinate1 - rect.xy) * rect.zw; }
    bool inside(vec2 q) {
        return q.x > 0.0 && q.x < 1.0 && q.y > 0.0 && q.y < 1.0;
    }
    float falloff(vec2 pos, vec4 shape, vec2 axis) {
        vec2 delta = pos - shape.xy;
        vec2 q = vec2(dot(delta,axis), dot(delta,vec2(-axis.y,axis.x))) / shape.zw;
        float s = 1.0 - smoothstep(0.0, 1.0, length(q));
        return s*s;
    }
    // Only used inside lip / brow masks. Edge-aware colour comes from the
    // centre sample; these four neighbours estimate local light, not RGB.
    float relief(float y) {
        vec2 dx = vec2(pixelStep.x,0.0), dy = vec2(0.0,pixelStep.y);
        vec3 sum = texture2D(inputImageTexture,textureCoordinate+dx).rgb +
                   texture2D(inputImageTexture,textureCoordinate-dx).rgb +
                   texture2D(inputImageTexture,textureCoordinate+dy).rgb +
                   texture2D(inputImageTexture,textureCoordinate-dy).rgb;
        return clamp(y - 0.25 * lum(sum), -0.095, 0.095);
    }
    void main() {
        vec4 src = texture2D(inputImageTexture, textureCoordinate);
        if (weight <= 0.01) { gl_FragColor = src; return; }
        vec3 rgb = src.rgb;
        float y = lum(rgb);
        float warmth = src.r - src.b;
        float mid = smoothstep(0.10,0.32,y) * (1.0-smoothstep(0.84,0.98,y));
        float skin = mid * smoothstep(-0.075,0.055,warmth);
        vec2 pos = vec2(textureCoordinate.x*aspect, textureCoordinate.y);
        vec2 mouthUV = localUV(mouthRect);
        vec2 leftUV = localUV(leftRect), rightUV = localUV(rightRect);
        vec2 cheekUV = localUV(cheekRect);
        bool leftSide = inside(leftUV);
        bool eyeArea = leftSide || inside(rightUV);
        vec4 eyeMask = vec4(0.0);
        if (eyeArea) {
            vec2 coord = leftSide ? leftUV : rightUV + vec2(1.0,0.0);
            eyeMask = texture2D(inputImageTexture1, (coord+vec2(0.0,1.0))*0.5);
            eyeMask.ba = (eyeMask.ba*255.0-128.0)/127.0;
            // Rolled faces can have overlapping screen-space bounding boxes.
            if (leftSide && inside(rightUV)) {
                vec4 other = texture2D(inputImageTexture1, (rightUV+vec2(1.0))*0.5);
                other.ba = (other.ba*255.0-128.0)/127.0;
                if (dot(other,other) > dot(eyeMask,eyeMask)) {
                    eyeMask = other;
                    leftSide = false;
                }
            }
        }
        vec4 lipMask = vec4(0.0);
        if (inside(mouthUV)) lipMask = texture2D(inputImageTexture1,mouthUV*0.5);

        if (inside(cheekUV) && skin > 0.001) {
            vec4 m = texture2D(inputImageTexture1, cheekUV*0.5+vec2(0.5,0.0));
            float k = weight * skin * (1.0-lipMask.r) * (1.0-abs(eyeMask.b));
            // Broad, slightly cooler half-shadow and broken satin bridge light.
            rgb -= rgb * vec3(0.087,0.104,0.109) * (k*contour*m.g);
            rgb += (1.0-rgb) * vec3(0.16,0.142,0.127) * (k*contour*m.b);
            float flush = max(m.r, m.a*noseFlush*0.33);
            float depth = 0.042 * (1.0-lum(blush.rgb));
            rgb += (chroma(blush.rgb)*0.217 - vec3(depth)) * (flush*k*blush.a);
        }

        // Keep the original under-eye and nasolabial correction masks, including
        // their independent controls and shadow/chroma selection.
        if (darkCircle > 0.001) {
            float m = max(falloff(pos,dcL,dcAxisL),falloff(pos,dcR,dcAxisR));
            float l = lum(rgb);
            float gate = smoothstep(0.16,0.34,l) * (1.0-smoothstep(0.62,0.86,l)) *
                         smoothstep(-0.04,0.06,rgb.r-rgb.b);
            rgb += vec3(0.26,0.21,0.14) * (m*gate*darkCircle*weight*0.36) * (1.0-rgb*0.45);
        }
        if (nasolabial > 0.001) {
            float m = max(falloff(pos,nlL,nlAxisL),falloff(pos,nlR,nlAxisR));
            float l = lum(rgb);
            float gate = smoothstep(0.14,0.32,l) * (1.0-smoothstep(0.55,0.80,l)) *
                         smoothstep(-0.02,0.08,rgb.r-rgb.b);
            rgb += vec3(0.24,0.20,0.16) * (m*gate*nasolabial*weight*0.32) * (1.0-rgb*0.40);
        }

        if (lipMask.r > 0.001 && lip.a > 0.001) {
            float detail = relief(y);
            float gleam = smoothstep(0.49,0.84,y+detail) * (1.0-smoothstep(0.07,0.24,warmth));
            float pigment = lipMask.r;
            if (lipFinish == 2) pigment = 0.21*lipMask.r + 0.95*lipMask.g;
            // Pigment replaces some existing chroma; luminosity changes only
            // with dye density. Protect the dark seam, teeth and real catchlights.
            float gate = smoothstep(0.045,0.23,y) * (1.0-0.84*gleam);
            float k = weight * lip.a * gate * min(pigment,1.0);
            float depth = 0.035 + 0.19*(0.60-lum(lip.rgb));
            float light = min(y,1.0-y) * 2.0;
            vec3 dye = chroma(lip.rgb) * (0.54 + 0.44*light);
            vec3 tint = rgb + 0.63*(dye-chroma(rgb)) - vec3(y*depth) + vec3(0.32*detail);
            rgb = mix(rgb,clamp(tint,0.0,1.0),k);
            if (lipFinish == 1) {
                float spec = lipMask.b * (0.08 + 0.29*smoothstep(0.31,0.79,y+detail*2.7));
                rgb += (1.0-rgb) * vec3(1.0,0.88,0.85) * (spec*weight*lip.a*gate);
            }
        }
        if (lipMask.a > 0.001 && teeth > 0.001) {
            float sat = max(src.r,max(src.g,src.b)) - min(src.r,min(src.g,src.b));
            float tooth = smoothstep(0.32,0.58,y) * (1.0-smoothstep(0.18,0.40,sat)) *
                          smoothstep(-0.02,0.08,warmth);
            vec3 bright = mix(rgb, vec3(y*1.06+0.05), 0.55);
            bright.b += 0.045;
            rgb = mix(rgb,clamp(bright,0.0,1.0),lipMask.a*tooth*teeth*weight*0.72);
        }

        if (eyeArea) {
            vec4 eye = leftSide ? eyeL : eyeR;
            float aperture = max(-eyeMask.b,0.0);
            if (aperture > 0.001 && lens.a > 0.001) {
                float d = length(pos-eye.xy)/eye.z;
                float rim = smoothstep(0.68,0.92,d)*(1.0-smoothstep(0.92,1.02,d));
                float ring = smoothstep(0.22,0.44,d)*(1.0-smoothstep(0.76,0.96,d));
                vec3 tint = mix(rgb, lens.rgb*(0.7075+0.6175*y), ring*0.78)*(1.0-0.315*rim);
                float gate = (1.0-smoothstep(0.36,0.62,y))*(1.0-smoothstep(0.82,1.02,d));
                rgb = mix(rgb,tint,aperture*gate*lens.a*weight*0.76);
            }
            if (aperture > 0.001 && brightEye > 0.001) {
                vec3 lift = rgb + (1.0-rgb)*(0.22*smoothstep(0.20,0.70,lum(rgb)));
                lift = (lift-0.45)*(1.0+0.24*brightEye)+0.45;
                rgb = mix(rgb,clamp(lift,0.0,1.0),aperture*brightEye*weight*0.65);
            }
            float lid = mid * weight * (1.0-aperture);
            float shadeDepth = 0.060 + 0.17*(1.0-lum(shadow.rgb));
            rgb += (chroma(shadow.rgb)*0.48-rgb*shadeDepth) * (lid*eyeMask.g*shadow.a);
            float puff = eyeMask.a * lid * aegyo;
            rgb += (1.0-rgb)*vec3(0.172,0.150,0.126)*max(0.0,puff);
            rgb += rgb*vec3(0.055,0.070,0.076)*min(0.0,puff);
            vec3 ink = mix(vec3(0.105,0.088,0.092),vec3(0.28,0.184,0.142),brownLiner);
            rgb = mix(rgb,min(rgb,ink+rgb*0.18),eyeMask.r*liner*weight*0.75);
            if (eyeMask.b > 0.001 && brow.a > 0.001) {
                // Reinforce real follicles and their contrast, never stamp
                // individual synthetic hairs or a flat, opaque brow shape.
                float detail = relief(y);
                float hair = 1.0-smoothstep(0.29,0.73,y+detail*1.5);
                float density = 0.39 + 0.45*hair + 0.16*smoothstep(0.0,0.06,-detail);
                float depth = 0.57-0.55*lum(brow.rgb);
                vec3 tone = rgb*(1.0-depth) + chroma(brow.rgb)*(0.35+0.40*y) + vec3(0.67*detail);
                float k = eyeMask.b*brow.a*weight*density*smoothstep(0.035,0.20,y);
                rgb = mix(rgb,clamp(tone,0.0,1.0),k);
            }
        }
        gl_FragColor = vec4(clamp(rgb,0.0,1.0),src.a);
    }
)";
static_assert(sizeof(kMakeupShader) < 16384, "Split the GLSL literal before MSVC C2026");

struct Region {
    Point centre, radius, axis;
    void Set(gpupixel::GPUPixelGLProgram* prog, const char* name, const char* direction) const {
        prog->SetUniformValue(name, centre.x, centre.y, radius.x, radius.y);
        prog->SetUniformValue(direction, gpupixel::Vector2(axis.x,axis.y));
    }
};

void SetRetouch(gpupixel::GPUPixelGLProgram* prog, const Face& f, const NaturalMakeupParams& p) {
    auto mean = [&](std::initializer_list<int> ids) {
        Point centre{};
        for (int i : ids) centre = centre + f[i];
        return centre * (1.0f / float(ids.size()));
    };
    auto axis = [](Point d) {
        const float len = Length(d);
        return len > 1e-6f ? d*(1.0f/len) : Point{1,0};
    };
    for (int side = 0; side < 2; ++side) {
        const EyeIds& ids = kEyes[side];
        const Point d = f[ids.upper[8]] - f[ids.upper[0]];
        const float radius = std::max(0.006f, Length(d)*0.56f);
        const Point centre = mean({ids.upper[0], ids.upper[8], ids.upper[4], ids.lower[4]});
        prog->SetUniformValue(side ? "eyeR" : "eyeL", centre.x, centre.y,
                              std::max(0.004f,radius*0.46f), 0.0f);
        if (p.darkCircle > 0.001f) {
            const Point dc = side ? mean({346,347,348,349,253,254}) : mean({117,118,119,120,23,24});
            const Region circle{dc,{std::max(0.010f,radius*1.05f),std::max(0.006f,radius*0.44f)},axis(d)};
            circle.Set(prog,side ? "dcR" : "dcL",side ? "dcAxisR" : "dcAxisL");
        }
        if (p.nasolabial > 0.001f) {
            const Point nl = side ? mean({425,426,436,432}) : mean({205,206,216,212});
            const Point along = side ? f[432]-f[425] : f[212]-f[205];
            const float len = std::max(0.015f,Length(along));
            const Region fold{nl,{len*0.62f,len*0.25f},axis(along)};
            fold.Set(prog,side ? "nlR" : "nlL",side ? "nlAxisR" : "nlAxisL");
        }
    }
}
}  // namespace

struct NaturalMakeupFilter::Materials {
    std::shared_ptr<gpupixel::SourceImage> neutral, texture;
    std::array<Swatch,PaintCount> maps;
    std::array<Tile,4> tiles;
    std::vector<Pixel> pixels;
    bool useTexture = false;

    bool Prepare(const Face& f, const NaturalMakeupParams& p, float& open) {
        for (Tile& t : tiles) t.Clear();
        if (p.lipstick > 0.001f || p.whitenTeeth > 0.001f) open = BuildMouth(tiles[0],f,p);
        if (p.blusher > 0.001f || p.contour > 0.001f) BuildCheeks(tiles[1],f,p);
        for (int i = 0; i < 2; ++i) BuildEye(tiles[2+i],f,kEyes[i],p);
        useTexture = false;
        for (const Tile& t : tiles) useTexture |= !t.triangles.empty();
        if (useTexture) pixels.assign(kAtlasW*kAtlasH,Pixel{});
        for (int i = 0; i < 4; ++i) {
            const int offset = (i%2)*kTileW + (i/2)*kTileH*kAtlasW;
            tiles[i].Bake(useTexture ? pixels.data()+offset : nullptr, i>=2, maps.data());
        }
        if (!useTexture) return true;
        static_assert(sizeof(Pixel) == 4, "RGBA upload must be packed");
        texture = gpupixel::SourceImage::CreateFromBuffer(kAtlasW,kAtlasH,4,pixels.front().data());
        return texture != nullptr;
    }
};

bool NaturalMakeupFilter::Init(const std::string& name) {
    auto materials = std::make_shared<Materials>();
    for (int i = 0; i < PaintCount; ++i) materials->maps[i].PaintMap(Paint(i));
    const uint8_t clear[] = {0,0,0,0};
    materials->neutral = gpupixel::SourceImage::CreateFromBuffer(1,1,4,clear);
    if (!materials->neutral) return false;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        // Do not subclass Filter across the gpupixel.dll boundary. As in the
        // other multi-input filters, the DLL creates both texture attributes.
        auto filter = gpupixel::Filter::CreateWithFragmentShaderString(gpupixel::kDefaultFragmentShader);
        if (!filter || !filter->InitWithFragmentShaderString(kMakeupShader,2)) return;
        auto* prog = filter->GetGlProgram();
        if (!prog || prog->GetUniformLocation("weight") == uint32_t(-1)) return;
        filter->SetFilterClassName(name);
        prog->SetUniformValue("weight",0.0f);
        materials_ = materials;
        filter_ = filter;
        wasActive_ = false;
    });
    return Ready();
}

void NaturalMakeupFilter::Shutdown() {
    if (!filter_ && !materials_) return;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        materials_.reset();
        filter_.reset();
    });
    wasActive_ = false;
}

void NaturalMakeupFilter::RenderMaterialInput() {
    if (!filter_) return;
    const auto& src = wasActive_ && materials_->useTexture && materials_->texture
                    ? materials_->texture : materials_->neutral;
    // GPUPixel clears both inputs after rendering. Rebind even on bypass;
    // SetInputFramebuffer does not itself fire the video chain.
    filter_->SetInputFramebuffer(src->GetFramebuffer(), gpupixel::NoRotation, 1);
}

void NaturalMakeupFilter::SetImageSize(int width, int height) {
    if (width > 0 && height > 0) {
        width_ = width;
        height_ = height;
    }
}

void NaturalMakeupFilter::Update(const FaceLandmarks& lm, const TransformParams& xf,
                                 const NaturalMakeupParams& p) {
    if (!filter_) return;
    const bool want = p.lipstick > 0.001f || p.blusher > 0.001f || p.contour > 0.001f ||
                      p.eyeshadow > 0.001f || p.eyeliner > 0.001f || p.aegyoSal > 0.001f ||
                      p.contactLens > 0.001f || p.brightEye > 0.001f || p.whitenTeeth > 0.001f ||
                      p.darkCircle > 0.001f || p.nasolabial > 0.001f || p.eyebrow > 0.001f;
    const float aspect = float(width_) / float(height_);
    bool on = want && lm.valid && lm.weight > 0.015f;
    Face face;
    float open = 0;
    if (on) {
        for (int i = 0; i < FaceLandmarks::kCount; ++i) {
            float x = lm.pts[i*2], y = lm.pts[i*2+1];
            TransformFilter::MapPointForward(xf,aspect,x,y);
            if (!std::isfinite(x) || !std::isfinite(y) || std::fabs(x)>32 || std::fabs(y)>32) {
                on = false;
                break;
            }
            face[i] = {x*aspect,y};
        }
        if (on) on = materials_->Prepare(face,p,open);
    }
    if (!on && !wasActive_) return;
    wasActive_ = on;
    gpupixel::GPUPixelContext::GetInstance()->SyncRunWithContext([&] {
        auto* prog = filter_->GetGlProgram();
        prog->SetUniformValue("weight",on ? (lm.weight * lm.yawFactor) : 0.0f);
        if (!on) return;
        prog->SetUniformValue("aspect",aspect);
        const float step = std::clamp(Length(face[291]-face[61])*0.018f,1.0f/height_,3.5f/height_);
        prog->SetUniformValue("pixelStep",gpupixel::Vector2(step/aspect,step));
        const auto& tiles = materials_->tiles;
        tiles[0].SetRect(prog,"mouthRect",aspect);
        tiles[1].SetRect(prog,"cheekRect",aspect);
        tiles[2].SetRect(prog,"leftRect",aspect);
        tiles[3].SetRect(prog,"rightRect",aspect);
        auto pigment = [&](const char* key, const LipShade& shade, float amount) {
            prog->SetUniformValue(key,shade.r,shade.g,shade.b,amount);
        };
        static const LipShade blushes[] = {
            {"",0.93f,0.54f,0.56f}, {"",0.93f,0.48f,0.55f},
            {"",0.95f,0.60f,0.49f}, {"",0.85f,0.52f,0.45f}
        };
        const int style = p.blushStyle >= 0 && p.blushStyle < kBlushStyleCount ? p.blushStyle : 0;
        pigment("lip",GetLipShade(p.lipShade),p.lipstick);
        pigment("blush",blushes[style],p.blusher);
        pigment("brow",GetBrowColor(p.browColor),p.eyebrow);
        pigment("shadow",GetEyeshadowShade(p.eyeshadowShade),p.eyeshadow);
        pigment("lens",GetContactShade(p.contactShade),p.contactLens);
        prog->SetUniformValue("lipFinish",p.lipFinish);
        prog->SetUniformValue("teeth",p.whitenTeeth*open);
        prog->SetUniformValue("contour",p.contour);
        prog->SetUniformValue("noseFlush",style == 1 ? 1.0f : 0.0f);
        prog->SetUniformValue("aegyo",p.aegyoSal);
        prog->SetUniformValue("liner",p.eyeliner);
        prog->SetUniformValue("brownLiner",p.eyelinerColor == 1 ? 1.0f : 0.0f);
        prog->SetUniformValue("brightEye",p.brightEye);
        prog->SetUniformValue("darkCircle",p.darkCircle);
        prog->SetUniformValue("nasolabial",p.nasolabial);
        SetRetouch(prog,face,p);
    });
}

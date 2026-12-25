// GLSL 1.20. All distances in the neighbourhood filter are in camera pixels,
// before the final lossless crop/rotation. Positive coverage means background.
static const char* kScreenEdges = R"GLSL(
    uniform vec2 pixelStep;
    uniform vec4 faceOval;    // centre in UV, inverse radii in image-height units
    uniform vec2 faceAxis;
    uniform vec4 prevX, prevY;
    uniform sampler2D inputImageTexture3;
    varying vec2 textureCoordinate3;

    float screenAmount(vec3 c, vec2 keyUnit, float keySat, float keyNorm, float keyY,
                       bool green, float face) {
        float peak = green ? c.g : c.b;
        float dom = peak - (green ? max(c.r,c.b) : max(c.r,c.g));
        vec2 cc = rgbToCbCr(c);
        float sat = length(cc);
        float norm = sat / max(peak, 0.12);
        float hue = clamp(dot(cc,keyUnit) / max(sat,0.0001), -1.0, 1.0);
        // At high tolerance expand the lighting/hue range, not the range
        // of nearly neutral colours. Reflected screen light is not a screen.
        float vivid = smoothstep(0.18,0.24,norm) * smoothstep(0.41,0.70,peak);
        float tolerance = similarity + vivid*0.29*smoothstep(0.05,0.40,similarity)*(1.0-similarity);
        float radius = 0.15 + 0.53 * tolerance;
        float ds = (norm-keyNorm) / (0.14 + 0.40*tolerance);
        float dy = (dot(c,vec3(0.2126,0.7152,0.0722))-keyY) / (0.58 + 1.40*similarity);
        float dist = sqrt(2.0*(1.0-hue)/(radius*radius) + ds*ds + dy*dy);
        float match = 1.0 - smoothstep(0.90,1.37,dist);
        float chromaFloor = min(green ? 0.050 : 0.076, 0.90*keySat);
        float evidence = smoothstep(chromaFloor*0.79,chromaFloor,sat);
        evidence *= smoothstep(0.018+peak*0.018,0.032+peak*0.030,dom);
        evidence *= smoothstep(0.050,0.09,dom/max(peak,0.12));
        evidence *= smoothstep(0.72,0.85,hue);
        // Accept bright, desaturated highlights and dim saturated folds.
        // A softly projected face is only a prior: true screen pixels win.
        float bright = smoothstep(0.76,0.92,peak);
        float lo = mix(0.093,0.055,bright) + face*0.035;
        float hi = mix(0.185,0.120,bright) + face*0.034;
        evidence *= smoothstep(min(lo,0.43*keyNorm),min(hi,0.94*keyNorm),norm);
        return match * evidence;
    }

    // Filter the decision at each uncertain tap, not the image. A 1-2 code
    // change near the dominance floor can flip coverage by well over 50%:
    // a large matte difference alone is not motion. Keep firm classifications
    // exact, and reject even modest RGB motion when coverage also changes.
    float stableScreen(vec3 c, vec2 uv, vec2 keyUnit, float keySat, float keyNorm, float keyY,
                       bool green, float face, bool inner) {
        float now = screenAmount(c,keyUnit,keySat,keyNorm,keyY,green,face);
        if (inner && prevX.w > 0.5 && now > 0.0 && now < 1.0) {
            vec3 p = vec3(uv,1.0);
            vec2 raw = vec2(dot(p,prevX.xyz),dot(p,prevY.xyz));
            vec3 last = texture2D(inputImageTexture3,clamp(raw,vec2(0.0),vec2(1.0))).rgb;
            if (prevY.w > 0.5) last = last.bgr;
            vec3 delta = abs(c-last);
            float motion = max(delta.r,max(delta.g,delta.b));
            float old = screenAmount(last,keyUnit,keySat,keyNorm,keyY,green,face);
            float movingEdge = smoothstep(0.008,0.024,motion)*smoothstep(0.12,0.52,abs(old-now));
            float still = (1.0-smoothstep(0.009,0.042,motion))*(1.0-movingEdge);
            // Symmetric taper: an old screen should not eat a newly firm
            // foreground pixel, nor should a firm screen retain a ghost.
            float uncertain = min(min(now,1.0-now),min(old,1.0-old));
            now = mix(now,old,0.48*still*smoothstep(0.0,0.10,uncertain));
        }
        return now;
    }

    float screenMatte(vec3 rgb, vec3 key, bool green, float guard, float person, float interior,
                      inout vec3 clean) {
        vec3 weights = vec3(0.2126,0.7152,0.0722);
        vec2 keyCC = rgbToCbCr(key);
        float keySat = length(keyCC);
        vec2 unitCC = keyCC / max(keySat,0.0001);
        float keyNorm = keySat / max(max(key.g,key.b),0.12);
        float keyY = dot(key,weights);
        vec2 d = (textureCoordinate-faceOval.xy)*vec2(frameAspect,1.0);
        vec2 local = vec2(dot(d,faceAxis),dot(d,vec2(-faceAxis.y,faceAxis.x)));
        float face = step(0.001,faceOval.z) * (1.0-smoothstep(0.93,1.21,length(local*faceOval.zw)));
        float centre = stableScreen(rgb,textureCoordinate3,unitCC,keySat,keyNorm,keyY,green,face,true);
        float sum = 0.0, total = 0.0, nearScreen = 0.0, second = 0.0;
        // The inner ring repairs isolated holes; the second ring controls
        // feather width. Never average the source colour or the face texture.
        for (int i=0; i<8; ++i) {
            float x = (i==0 || i==4 || i==6) ? -1.0 : (i==1 || i==5 || i==7) ? 1.0 : 0.0;
            float y = (i==2 || i==4 || i==5) ? -1.0 : (i==3 || i==6 || i==7) ? 1.0 : 0.0;
            float r = i<4 ? 1.0 : 1.0+smoothness*2.8;
            vec2 uv = clamp(textureCoordinate+vec2(x,y)*pixelStep*r,vec2(0.0),vec2(1.0));
            vec3 q = texture2D(inputImageTexture,uv).rgb;
            float amount = stableScreen(q,uv,unitCC,keySat,keyNorm,keyY,green,face,i<4);
            vec3 dc = q-rgb;
            float guide = 1.0 / (1.0+dot(dc,dc)*mix(110.0,18.0,smoothness));
            float w = (i<4 ? 1.0 : 0.58) * guide;
            sum += amount*w;
            total += w;
            second = max(second,min(nearScreen,amount));
            nearScreen = max(nearScreen,amount);
        }
        float average = sum/max(total,0.001);
        float support = smoothstep(0.35,2.8,total);
        float strength = mix(0.24,0.90,smoothness)*support;
        float isolated = smoothstep(0.56,0.94,abs(average-centre))*support;
        float bg = mix(centre,average,max(strength,isolated*0.92));
        // A coarse mask can include a step of pure screen above the hair.
        // In its boundary band, use full-resolution colour to recover strands.
        // Full-confidence interiors (including green clothing) stay protected.
        float peak = green ? rgb.g : rgb.b;
        float other = green ? rgb.b : rgb.g;
        float dom = peak-max(other,rgb.r);
        float rim = smoothstep(0.035,0.45,person) * (1.0-smoothstep(0.75,0.99,interior));
        float fabric = smoothstep(0.35,0.75,peak) * smoothstep(0.045,0.15,dom);
        float fine = (1.0-fabric) * smoothstep(0.03,0.42,person);
        float alpha = max(guard,1.0-bg);
        alpha = mix(alpha, max(1.0-bg,fine), rim);

        // Correct reflected colour even on opaque edge pixels. Near-neutral
        // skin, dark hair and genuinely saturated clothing are distinguished
        // from the transition by local context; preserve Rec.709 brightness.
        float excess = max(0.0,peak - mix(0.58*rgb.r+0.42*other,max(rgb.r,other),0.72));
        float pure = smoothstep(0.14,0.25,length(rgbToCbCr(rgb))/max(peak,0.12));
        // A single noisy tap must not pulse the full despill on an opaque
        // strand. Retain strong support from a real edge or the matte itself.
        float edge = max(mix(second,nearScreen,0.60),smoothstep(0.001,0.2,bg));
        float reflected = max(face,4.0*person*(1.0-person));
        float influence = max(edge,reflected*(1.0-pure));
        float amount = min(0.33,excess) * spill * influence;
        amount *= 1.0 - guard * (1.0-rim) * max(pure,1.0-face);
        // Green fabric often reflects cyan as well. Subtract the actual key
        // tint, not just its largest channel, to avoid magenta outlines.
        vec3 tint = max(key-vec3(min(key.r,min(key.g,key.b))),vec3(0.0));
        tint /= max(max(tint.g,tint.b),0.01);
        clean += amount*(vec3(dot(weights,tint))-tint);
        return alpha;
    }
)GLSL";

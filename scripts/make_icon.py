"""Generate src/resources/app.ico and src/resources/app_icon_256.png for 清颜相机.

Design: Modern studio beauty-camera icon (unisex, crisp at 16 px .. 256 px):
  - Smooth squircle background with a fresh mint-teal to deep-emerald studio gradient.
  - Clean white rounded camera silhouette with top viewfinder bump.
  - High-contrast dark-slate multi-ring glass lens with luminous teal-cyan optic
    core and crisp specular highlight.
  - Warm champagne-gold 4-point beauty sparkle star in the upper-right corner.

Every target size (16..256) is rendered cleanly at 8x/4x supersampling with
proper alpha compositing so there are zero jagged edges or downscale halos.
"""
import math
import os
from PIL import Image, ImageChops, ImageDraw

OUT_ICO = "src/resources/app.ico"
OUT_PNG = "src/resources/app_icon_256.png"
SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]

# Palette matching 清颜相机's clean studio UI (fresh mint-teal + crisp white + warm gold)
BG_TL = (34, 211, 182)   # luminous mint-cyan top-left
BG_BR = (13, 124, 138)   # rich studio teal bottom-right
CAM_WHITE = (255, 255, 255)
LENS_OUTER = (19, 78, 94)
LENS_INNER = (11, 46, 60)
LENS_GLOW = (56, 217, 198)
SPARK_GOLD = (255, 218, 86)
SPARK_CORE = (255, 249, 214)


def make_gradient(n):
    """Smooth diagonal gradient background (top-left mint -> bottom-right teal)."""
    img = Image.new("RGBA", (n, n))
    px = img.load()
    inv = 1.0 / max(1, 2 * (n - 1))
    r0, g0, b0 = BG_TL
    r1, g1, b1 = BG_BR
    dr, dg, db = r1 - r0, g1 - g0, b1 - b0
    for y in range(n):
        for x in range(n):
            t = (x + y) * inv
            # gentle ease for richer center luminance
            t = t * t * (3.0 - 2.0 * t)
            px[x, y] = (int(r0 + dr * t), int(g0 + dg * t), int(b0 + db * t), 255)
    return img


def draw_sparkle(d, cx, cy, r_outer, r_inner, fill):
    """Draw a crisp 4-point beauty star sparkle."""
    pts = []
    for i in range(8):
        ang = i * (math.pi / 4.0) - math.pi / 2.0
        rad = r_outer if (i % 2 == 0) else r_inner
        pts.append((cx + math.cos(ang) * rad, cy + math.sin(ang) * rad))
    d.polygon(pts, fill=fill)


def render(size):
    ss = 8 if size <= 48 else 4
    n = size * ss
    img = Image.new("RGBA", (n, n), (0, 0, 0, 0))

    # 1. Rounded squircle background with diagonal studio gradient
    grad = make_gradient(n)
    pad = n * 0.04
    bg_mask = Image.new("L", (n, n), 0)
    ImageDraw.Draw(bg_mask).rounded_rectangle(
        [pad, pad, n - 1 - pad, n - 1 - pad],
        radius=int(n * 0.23),
        fill=255,
    )
    grad.putalpha(bg_mask)
    img = Image.alpha_composite(img, grad)

    # Subtle soft radial highlight in upper-left for depth (skip at tiny 16px for crispness)
    if size >= 32:
        glow = Image.new("RGBA", (n, n), (0, 0, 0, 0))
        gd = ImageDraw.Draw(glow)
        gd.ellipse(
            [-n * 0.15, -n * 0.20, n * 0.75, n * 0.65],
            fill=(255, 255, 255, 28),
        )
        glow.putalpha(ImageChops.multiply(glow.getchannel("A"), bg_mask))
        img = Image.alpha_composite(img, glow)

    # 2. Camera body (clean white silhouette, slightly larger at <=24px for instant legibility)
    cam = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    cd = ImageDraw.Draw(cam)

    body_l = n * 0.16
    body_r = n * 0.84
    body_t = n * 0.30
    body_b = n * 0.78
    body_rad = int(n * 0.115)

    # Top viewfinder trapezoidal bump (centered, smoothly joined into body)
    bump_pts = [
        (n * 0.36, body_t + n * 0.02),
        (n * 0.405, n * 0.205),
        (n * 0.595, n * 0.205),
        (n * 0.64, body_t + n * 0.02),
    ]
    cd.polygon(bump_pts, fill=CAM_WHITE + (255,))
    # Round the top shoulders of the bump
    cd.rounded_rectangle(
        [n * 0.39, n * 0.205, n * 0.61, body_t + n * 0.06],
        radius=int(n * 0.045),
        fill=CAM_WHITE + (255,),
    )
    # Main camera body
    cd.rounded_rectangle(
        [body_l, body_t, body_r, body_b],
        radius=body_rad,
        fill=CAM_WHITE + (255,),
    )

    # 3. Studio multi-ring glass lens (centered on camera body)
    cx = n * 0.50
    cy = (body_t + body_b) * 0.50 + n * 0.01

    r_ring = n * 0.178
    cd.ellipse(
        [cx - r_ring, cy - r_ring, cx + r_ring, cy + r_ring],
        fill=LENS_OUTER + (255,),
    )

    r_optic = n * 0.128
    cd.ellipse(
        [cx - r_optic, cy - r_optic, cx + r_optic, cy + r_optic],
        fill=LENS_INNER + (255,),
    )

    # Luminous inner glass ring / crescent glow
    r_mid = n * 0.082
    cd.ellipse(
        [cx - r_mid, cy - r_mid, cx + r_mid, cy + r_mid],
        fill=LENS_GLOW + (225,),
    )
    r_pupil = n * 0.046
    cd.ellipse(
        [cx - r_pupil, cy - r_pupil, cx + r_pupil, cy + r_pupil],
        fill=LENS_INNER + (255,),
    )

    # Specular glass catchlight (upper-left of lens)
    hl_r = n * 0.032 if size >= 24 else n * 0.038
    hl_x = cx - n * 0.052
    hl_y = cy - n * 0.052
    cd.ellipse(
        [hl_x - hl_r, hl_y - hl_r, hl_x + hl_r, hl_y + hl_r],
        fill=(255, 255, 255, 245),
    )

    # Tiny secondary dot on upper-right of camera body (status LED) for >=32px
    if size >= 32:
        led_r = n * 0.024
        led_x = n * 0.745
        led_y = body_t + n * 0.085
        cd.ellipse(
            [led_x - led_r, led_y - led_r, led_x + led_r, led_y + led_r],
            fill=BG_TL + (255,),
        )

    img = Image.alpha_composite(img, cam)

    # 4. Warm champagne-gold 4-point beauty sparkle star (upper-right)
    sp = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    sd = ImageDraw.Draw(sp)
    sx = n * 0.785
    sy = n * 0.215
    draw_sparkle(sd, sx, sy, n * 0.115, n * 0.032, SPARK_GOLD + (255,))
    if size >= 32:
        draw_sparkle(sd, sx, sy, n * 0.068, n * 0.018, SPARK_CORE + (255,))
        # Small companion micro-sparkle
        draw_sparkle(sd, n * 0.675, n * 0.165, n * 0.042, n * 0.012, SPARK_CORE + (220,))
    img = Image.alpha_composite(img, sp)

    return img.resize((size, size), Image.Resampling.LANCZOS)


def main():
    os.makedirs(os.path.dirname(OUT_ICO), exist_ok=True)
    frames = [render(s) for s in SIZES]
    frames[-1].save(
        OUT_ICO,
        format="ICO",
        sizes=[(s, s) for s in SIZES],
        append_images=frames[:-1],
    )
    frames[-1].save(OUT_PNG, format="PNG")
    # Save a multi-size strip in scratch for visual inspection
    strip_dir = os.path.join(
        os.path.expanduser("~"),
        ".gemini", "antigravity", "brain", "85756cfe-172d-4eff-8ae0-fc193e73cf3c", "scratch",
    )
    os.makedirs(strip_dir, exist_ok=True)
    strip = Image.new("RGBA", (420, 140), (242, 245, 248, 255))
    x = 16
    for idx, s in [(8, 96), (5, 48), (3, 32), (2, 24), (0, 16)]:
        f = frames[idx].resize((s, s), Image.Resampling.LANCZOS) if frames[idx].size[0] != s else frames[idx]
        strip.alpha_composite(f, (x, (140 - s) // 2))
        x += s + 24
    strip.save(os.path.join(strip_dir, "icon_preview_strip.png"))
    print(f"OK: wrote {OUT_ICO} ({', '.join(str(s) for s in SIZES)}) and {OUT_PNG}")


if __name__ == "__main__":
    main()

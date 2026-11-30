"""Complete the GPUPixel 111-point table and render it on a face for validation.

Inputs
  testdata\map106.json                 parsed from the public 468->106 table
  mediapipe canonical contour order    known list of 36 jaw/contour indices

The contour (GPUPixel 0..32) is missing from that table, so both polylines are
resampled by arc length: MediaPipe jaw contour -> 33 points. Point 43 (between
the brows) is filled with 9. GPUPixel's own extra points 106..110 are derived
from their neighbours because the library only uses them as extra vertices.

Output: src/beauty/gpu111_from_468.json  +  a validation PNG
"""
import json
import re

import numpy as np

ROOT = r"C:\beauty_vcam_v1"

# MediaPipe jaw/face contour, ordered temple -> chin -> temple (36 points).
MP_CONTOUR = [10, 338, 297, 332, 284, 251, 389, 356, 454, 323, 361, 288,
              397, 365, 379, 378, 400, 377, 152, 148, 176, 149, 150, 136,
              172, 58, 132, 93, 234, 127, 162, 21, 54, 103, 67, 109]


def load_canonical():
    pts = []
    for line in open(ROOT + r"\testdata\canonical_face_model.obj", encoding="utf-8"):
        if line.startswith("v "):
            _, x, y, z = line.split()[:4]
            pts.append((float(x), -float(y)))
    return np.array(pts)


def load_uvs():
    src = open(ROOT + r"\third_party\gpupixel\src\filter\face_makeup_filter.cc",
               encoding="utf-8").read()
    s = src.index("FaceMakeupFilter::FaceTextureCoordinates()")
    e = src.index("return arr;", s)
    n = [float(v) for v in re.findall(r"-?\d+\.\d+", src[s:e])]
    return np.array(n).reshape(-1, 2)


def resample(poly, n):
    """n points evenly spaced by arc length along a polyline."""
    p = np.asarray(poly, dtype=float)
    d = np.linalg.norm(np.diff(p, axis=0), axis=1)
    t = np.concatenate([[0.0], np.cumsum(d)])
    t /= t[-1]
    want = np.linspace(0.0, 1.0, n)
    out = []
    for w in want:
        i = int(np.clip(np.searchsorted(t, w) - 1, 0, len(t) - 2))
        f = (w - t[i]) / max(t[i + 1] - t[i], 1e-9)
        out.append(p[i] * (1 - f) + p[i + 1] * f)
    return np.array(out)


def main():
    mp = load_canonical()
    uv = load_uvs()
    table = {int(k): v for k, v in json.load(open(ROOT + r"\testdata\map106.json")).items()}

    # --- contour: GPUPixel 0..32 are the 33 contour points in the UV table ---
    # GPUPixel contour 0..32 and MediaPipe MP_CONTOUR both run temple -> chin
    # -> temple, with 33 vs 36 points, so map them by proportional index.
    # (Arc-length + nearest-neighbour kept snapping the chin to 377 instead
    # of 152, which broke the whole lower face.)
    for i in range(33):
        j = int(round(i * (len(MP_CONTOUR) - 1) / 32.0))
        table[i] = MP_CONTOUR[j]

    table.setdefault(43, 9)   # between the eyebrows

    # --- GPUPixel-only vertices 106..110, derived from neighbours ---
    table[106] = 13           # between the lips
    table[107] = 9            # between the brows
    table[108] = 336          # right brow outer/inner midpoint
    table[109] = 205          # left cheek, nose side
    table[110] = 425          # right cheek, nose side

    missing = [i for i in range(111) if i not in table]
    dup = len(table) - len(set(table.values()))
    print(f"mapped {len(table)}/111  missing={missing}  duplicate targets={dup}")

    out = [table[i] for i in range(111)]
    json.dump({"note": "gpupixel 111 mesh -> mediapipe 468", "map": out},
              open(ROOT + r"\src\beauty\gpu111_from_468.json", "w"), indent=1)

    # --- validation render: draw the 111 points + contour on lena ---
    from PIL import Image, ImageDraw
    img = Image.open(ROOT + r"\testdata\lena.jpg").convert("RGB")
    dr = ImageDraw.Draw(img)
    w, h = img.size
    for i, m in enumerate(out):
        x, y = mp[m][0], mp[m][1]
        # canonical units -> pixels: fit the 468 spread into the image
        px = w * 0.5 + x * w * 0.11
        py = h * 0.52 + y * h * 0.075
        r = 2 if i < 33 else 2
        dr.ellipse([px - r, py - r, px + r, py + r], fill=(255, 0, 0) if i < 33 else (0, 255, 0))
        if i in (0, 16, 32, 84, 90, 52, 58, 43):
            dr.text((px + 3, py - 6), str(i), fill=(0, 0, 255))
    img.save(ROOT + r"\logs\mesh111_check.png")
    print("validation image: logs\\mesh111_check.png")


if __name__ == "__main__":
    main()

"""Derive the 468 (MediaPipe) -> 111 (GPUPixel face mesh) index mapping.

Both models describe the same canonical face, so instead of hand-writing 111
correspondences we align their 2D layouts and match nearest points:

  A: MediaPipe canonical_face_model.obj  -> orthographic (x, -y)
  B: GPUPixel FaceTextureCoordinates()   -> the UV table is a face layout

The atlas face is vertically squashed relative to the canonical model, so the
fit uses separate x/y scales anchored on the eye centres and the chin. A single
similarity transform leaves a 27% vertical error and produces a wrong table.

Semantic anchors (from GPUPixel's own triangle list) are asserted before the
table is written; the script exits non-zero instead of emitting a bad mapping.
"""
import json
import math
import re
import sys

import numpy as np

ROOT = r"C:\beauty_vcam_v1"
SRC = ROOT + r"\third_party\gpupixel\src\filter\face_makeup_filter.cc"
OBJ = ROOT + r"\testdata\canonical_face_model.obj"
OUT_JSON = ROOT + r"\src\beauty\gpu111_from_468.json"


def read_uvs():
    txt = open(SRC, encoding="utf-8").read()
    start = txt.index("FaceMakeupFilter::FaceTextureCoordinates()")
    end = txt.index("return arr;", start)
    nums = [float(x) for x in re.findall(r"-?\d+\.\d+", txt[start:end])]
    assert len(nums) == 222, len(nums)
    return np.array(nums, dtype=np.float64).reshape(-1, 2)


def read_canonical():
    pts = []
    for line in open(OBJ, encoding="utf-8"):
        if line.startswith("v "):
            _, x, y, z = line.split()[:4]
            pts.append((float(x), -float(y)))  # image space: y down
    pts = np.array(pts, dtype=np.float64)
    assert pts.shape[0] == 468, pts.shape
    return pts


def fit(uvs, canon):
    gp_l, gp_r, gp_chin = uvs[52:58].mean(0), uvs[58:64].mean(0), uvs[16]
    mp_l, mp_r, mp_chin = canon[[33, 133]].mean(0), canon[[362, 263]].mean(0), canon[152]
    sx = abs(mp_r[0] - mp_l[0]) / abs(gp_r[0] - gp_l[0])
    eg, em = (gp_l + gp_r) * 0.5, (mp_l + mp_r) * 0.5
    sy = (mp_chin[1] - em[1]) / (gp_chin[1] - eg[1])
    proj = np.stack([(uvs[:, 0] - eg[0]) * sx + em[0],
                     (uvs[:, 1] - eg[1]) * sy + em[1]], axis=1)
    return proj, sx, sy


def main():
    uvs, canon = read_uvs(), read_canonical()
    proj, sx, sy = fit(uvs, canon)
    print(f"fit: sx={sx:.3f} sy={sy:.3f}")

    d2 = ((proj[:, None, :] - canon[None, :, :]) ** 2).sum(2)
    flat = np.argsort(d2, axis=None)
    mapping, used = [-1] * len(uvs), set()
    for k in flat:                     # greedy unique assignment, closest first
        gi, mi = divmod(int(k), d2.shape[1])
        if mapping[gi] != -1 or mi in used:
            continue
        mapping[gi], _ = int(mi), used.add(int(mi))
    res = float(np.mean([math.sqrt(d2[i, mapping[i]]) for i in range(len(uvs))]))
    print(f"mean residual: {res:.4f} (canonical units)")

    LIPS = set(range(61, 68)) | set(range(291, 296)) | {
        0, 17, 84, 181, 314, 405, 78, 95, 88, 178, 87, 14, 317, 402, 318, 324, 308}
    EYE_L = {33, 133, 159, 145, 246, 7, 163, 144, 153, 154, 155, 173, 157, 158, 160, 161, 130, 25, 110, 24, 23}
    BROW = {107, 66, 105, 63, 70, 46, 53, 52, 65, 55, 285, 295, 282, 283, 276, 300, 293, 334, 296, 336, 9, 8, 168}
    CHIN = {152, 148, 176, 149, 150, 136, 172, 377, 400, 378, 379, 365, 397, 288, 361, 199, 175}

    ok = True
    for gi, expect, label in ((84, LIPS, "upper lip centre"),
                              (90, LIPS, "lower lip strip"),
                              (87, LIPS, "lip centre"),
                              (52, EYE_L, "left eye"),
                              (58, {362, 263, 386, 374, 380, 381, 382, 373, 390, 249, 466, 388, 387, 385, 384, 398},
                               "right eye"),
                              (43, BROW, "between the eyebrows"),
                              (9, CHIN | LIPS, "chin strip"),
                              (16, CHIN, "chin")):
        got = mapping[gi]
        good = got in expect
        ok &= good
        print(f"  gp[{gi:3d}] -> mp[{got:3d}]  {label:22s} {'OK' if good else 'WRONG'}")

    if not ok:
        print("SEMANTIC CHECK FAILED - table not written")
        return 1

    print(f"duplicate targets: {len(mapping) - len(set(mapping))}")
    json.dump({"note": "gpupixel 111-point mesh -> mediapipe 468 index", "map": mapping},
              open(OUT_JSON, "w", encoding="utf-8"), indent=1)
    print("written:", OUT_JSON)
    return 0


if __name__ == "__main__":
    sys.exit(main())
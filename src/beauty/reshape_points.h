// reshape_points.h - separate 468->GPUPixel mapping for FaceReshapeFilter only
//
// FaceReshapeFilter reads only 17 slots of the landmark array (see the
// thinFace()/bigEye() tables in third_party/gpupixel/src/filter/
// face_reshape_filter.cc):
//
//   thinFace pairs (origin contour -> inner anchor)
//     (3,44) (29,44)   temple / upper cheek
//     (7,45) (25,45)   mid cheek
//     (10,46) (22,46)  lower cheek
//     (14,49) (18,49)  jaw
//     (16,49)          chin
//   bigEye pairs (centre, radius source) -> radius = |source - centre| * 5
//     (74,72) (77,75)
//
// Our kGpu111To468 table was derived for the makeup mesh (lips 84..103 work
// there), and its entries for 44..49 / 72..77 are nose-bridge and temple
// points, which is why feeding it to the reshape shader tore the face apart:
// 46 and 49 even resolved to the same 468 point, making curveWarp() divide by
// a zero radius.
//
// So the reshape filter gets its own mapping. Only the slots above are
// overridden; everything else falls through to kGpu111To468 and is unused by
// the shader. Lipstick / blusher keep using kGpu111To468 untouched.
//
// IMPORTANT: slots 72, 74, 75 and 77 are NOT resolved here. The four eye
// values are computed per frame in BeautyEngine::Process() (see the pull()
// lambda in beauty_engine.cc), because
//   * MediaPipe's 468-point model has no iris vertex, so an eye centre has to
//     be averaged from the ring vertices instead of borrowed from a landmark;
//   * the radius source is synthesised as centre + 0.45 * (inner corner -
//     centre). A real corner yields a ~95 px disc that bulges the whole
//     mid-face, a real lid point a ~20 px disc that is invisible.
// Anything returned for those slots is therefore a dead fallback and never
// reaches the GPU. Do not "fix" them by putting a landmark id here.
#pragma once

#include "gpu111_table.h"

inline int ReshapePoint468(int i) {
    switch (i) {
        // Outer jaw / cheek contour (9 slots read by GPUPixel FaceReshapeFilter)
        // mapped to true MediaPipe 468 face-contour landmarks.
        case 3:  return 234;  // left temple / upper cheek
        case 7:  return 132;  // left mid cheek
        case 10: return 172;  // left jaw angle
        case 14: return 150;  // left lower jaw
        case 16: return 152;  // chin tip (menton)
        case 18: return 379;  // right lower jaw
        case 22: return 397;  // right jaw angle
        case 25: return 361;  // right mid cheek
        case 29: return 454;  // right temple / upper cheek
        // Face midline anchors, ordered top -> bottom so that each contour
        // pair pulls horizontally towards the centre of the face.
        case 44: return 168;  // nose root (nasion)
        case 45: return 4;    // nose tip
        case 46: return 0;    // philtrum / upper lip centre
        case 49: return 175;  // chin centre
        // 72 / 74 / 75 / 77: overridden by the engine, intentionally absent.
        default: return kGpu111To468[i];
    }
}

// Number of landmark slots the reshape shader actually declares
// (uniform float facePoints[106 * 2]); indices above 105 are never read.
static const int kReshapeSlots = 106;
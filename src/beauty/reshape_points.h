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
//   bigEye pairs (centre, corner) -> radius = |corner - centre| * 5
//     (74,72) (77,75)
//
// Our kGpu111To468 table was derived for the makeup mesh (lips 84..103 work
// there), and its entries for 44..49 / 72..77 are nose-bridge and temple
// points, which is why feeding it to the reshape shader tore the face apart:
// 46 and 49 even resolved to the same 468 point, making curveWarp() divide by
// a zero radius.
//
// So the reshape filter gets its own mapping. Only the 17 slots above are
// overridden; everything else falls through to kGpu111To468 and is unused by
// the shader. Lipstick / blusher keep using kGpu111To468 untouched.
#pragma once

#include "gpu111_table.h"

inline int ReshapePoint468(int i) {
    switch (i) {
        // Face midline anchors, ordered top -> bottom so that each contour
        // pair pulls horizontally towards the centre of the face.
        case 44: return 168;  // nose root (nasion)
        case 45: return 4;    // nose tip
        case 46: return 0;    // philtrum / upper lip centre
        case 49: return 175;  // chin centre
        // Eye zoom: centre + corner of the same eye.
        case 72: return 158;  // right upper lid (radius source, ~half eye height)
        case 74: return 159;  // right upper lid centre (zoom centre)
        case 75: return 385;  // left upper lid (radius source)
        case 77: return 386;  // left upper lid centre (zoom centre)
        default: return kGpu111To468[i];
    }
}

// Number of landmark slots the reshape shader actually declares
// (uniform float facePoints[106 * 2]); indices above 105 are never read.
static const int kReshapeSlots = 106;
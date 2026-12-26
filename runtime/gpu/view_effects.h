#pragma once
#include <cstdint>

namespace gpu {

constexpr uint32_t kViewEffectsBodyRows = 9;

// Motion blur of a title's 3D view, asked for by a game hook once the view is drawn and before the 2D over it (d3d::DrawEffects).
//
// What moved where is worked out from the depth buffer: a pixel's place in the view, times one matrix, is its place in the
// view one frame ago. Things that move by themselves (cars) are boxes with a matrix of their own. Matrices are three
// float4, dotted with (x, y, z, 1).
struct ViewEffects {
    static constexpr uint32_t kBodies = 8;
    float tan_x = 1, tan_y = 1;  // the view's half width and height at depth 1
    float far_z = 1;             // the depth a depth buffer value of 1 stands for (W-buffered)
    float shutter = 0;           // the share of the movement between the two frames that shows, 0 none
    float limit = 0;             // the longest blur, share of the frame's width
    float bodies = 0;            // how many of body are used
    float unused[2] = {};
    float world[12] = {};
    struct Body {
        float local[12] = {};             // place in the view to place in the body
        float was[12] = {};               // place in the view to place in the view one frame ago, moving with the body
        float centre[3] = {}, sharp = 0;  // the body's box; sharp 1: never blurred (the player's car)
        float half[3] = {}, pad = 0;
        float ground[4] = {0, 0, 0, 1};  // dotted with (place in the body, 1): what is not above 0 is the road under it
    } body[kBodies];
};
static_assert(sizeof(ViewEffects) == (5 + kViewEffectsBodyRows * ViewEffects::kBodies) * 16);

// entry points vs; psmotion (t0 the depth buffer) writes movement (share of the frame), depth and body; psblur (t0 the frame,
// t1 that) the picture. b1: the frame's w, h, 1 / w, 1 / h; a number that changes every frame; then the ViewEffects
extern const char* const kViewEffectsHlsl;

}  // namespace gpu

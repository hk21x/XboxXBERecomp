// The shaders of gpu::ViewEffects. The method is the usual one: the camera's movement from the depth buffer and the last
// frame's matrix (GPU Gems 3, chapter 27), each sample weighted by whether it can cover the pixel (McGuire et al., A
// Reconstruction Filter for Plausible Motion Blur, 2012), without that paper's tiles: a blur this short does without.
#include "gpu/view_effects.h"

namespace gpu {

const char* const kViewEffectsHlsl = R"(
struct Body { float4 local[3]; float4 was[3]; float4 centre; float4 extent; float4 ground; };
cbuffer B : register(b1) {
    float4 size;    // w, h, 1 / w, 1 / h
    float4 frame;   // x: changes every frame
    float4 view;    // tan x, tan y, far, shutter
    float4 look;    // limit, bodies
    float4 world[3];
    Body body[8];
};
Texture2D t0 : register(t0);
Texture2D t1 : register(t1);
SamplerState smooth : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float3 to(float4 m[3], float3 p) { return float3(dot(m[0], float4(p, 1)), dot(m[1], float4(p, 1)), dot(m[2], float4(p, 1))); }

float4 psmotion(O i) : SV_Target {
    float z = max(t0.Load(int3(i.p.xy, 0)).r, 1e-6) * view.z;
    float3 at = float3((i.uv.x * 2 - 1) * view.x, (1 - i.uv.y * 2) * view.y, 1) * z;
    float3 was = to(world, at);
    float id = 0;
    [loop] for (int n = 0; n < int(look.y); n++) {
        float3 l = to(body[n].local, at);
        if (all(abs(l - body[n].centre.xyz) < body[n].extent.xyz) && dot(body[n].ground, float4(l, 1)) > 0) {
            if (body[n].centre.w > 0) return float4(0, 0, z, -1);
            was = to(body[n].was, at);
            id = n + 1;
            break;
        }
    }
    float2 before = was.xy / max(was.z, 0.05) / view.xy * float2(0.5, -0.5) + 0.5;
    float2 v = (i.uv - before) * view.w;
    float aspect = size.y * size.z;  // of a step down, as a share of the width
    float len = length(v * float2(1, aspect));
    v *= min(1, look.x / max(len, 1e-6));
    return float4(v, z, id);
}

float4 psblur(O i) : SV_Target {
    int3 px = int3(i.p.xy, 0);
    float4 c = t0.Load(px), m = t1.Load(px);
    float3 colour = c.rgb;
    float len = length(m.xy * size.xy);
    if (len > 1) {
        int n = int(clamp(len / 3, 3, 14));
        // where the samples start differs from pixel to pixel and frame to frame, so few of them show no steps
        float at = frac(52.9829189 * frac(dot(i.p.xy + 5.588238 * frame.x, float2(0.06711056, 0.00583715))));
        float3 sum = c.rgb * c.rgb;
        float weight = 1;
        [loop] for (int k = 0; k < n; k++) {
            float t = (k + at) / n - 0.5;
            float2 uv = i.uv + m.xy * t;
            if (any(uv < 0) || any(uv > 1)) continue;
            float4 o = t1.Load(int3(uv * size.xy, 0));
            // nearer things cover this pixel only as far as they are blurred themselves: a sharp one does not smear out
            float w = 1;
            if (o.w < 0) w = 0;
            else if (o.z < m.z * 0.97 - 0.05) w = saturate(length(o.xy * size.xy) * 0.5 - abs(t) * len + 1);
            float3 s = t0.SampleLevel(smooth, uv, 0).rgb;
            sum += s * s * w;
            weight += w;
        }
        colour = sqrt(sum / weight);
    }
    return float4(colour, c.a);
}
)";

}  // namespace gpu

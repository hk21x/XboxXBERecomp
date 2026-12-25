// What the Direct3D 12 and Direct3D 11 renderers share (d3d_common.h)
#include "gpu/d3d_common.h"
#include "gpu/vertex_program.h"

#include <d3dcompiler.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "app/app.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "kernel/kernel.h"

namespace gpu {

// ---- the shader cache: "XBESHC1" and a zero byte, then records of hash (8 bytes), size (4) and the blob
namespace {
constexpr char kShaderCacheMagic[8] = {'X', 'B', 'E', 'S', 'H', 'C', '1', 0};
constexpr uint32_t kShaderCacheMaxBlob = 1u << 24;
struct ShaderCache {
    std::mutex m;
    bool loaded = false;
    std::unordered_map<uint64_t, std::string> blobs;
    FILE* out = nullptr;
};
ShaderCache& Shaders() {
    static ShaderCache c;
    return c;
}

// the records up to the first that is cut short; a file of another kind, too big or none is started again
void LoadShaderCache(ShaderCache& c) {
    c.loaded = true;
    const std::filesystem::path file = app::ExeDir() / "shadercache.bin";
    std::string all;
    if (std::ifstream in{file, std::ios::binary}) all.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    size_t good = 0;
    // past 64 MB (shaders an older SDK made, never asked for again) it starts again
    if (all.size() <= (64u << 20) && all.size() >= sizeof kShaderCacheMagic && std::memcmp(all.data(), kShaderCacheMagic, sizeof kShaderCacheMagic) == 0) {
        size_t at = good = sizeof kShaderCacheMagic;
        while (at + 12 <= all.size()) {
            uint64_t h;
            uint32_t n;
            std::memcpy(&h, all.data() + at, 8);
            std::memcpy(&n, all.data() + at + 8, 4);
            if (n > kShaderCacheMaxBlob || at + 12 + n > all.size()) break;
            c.blobs[h].assign(all.data() + at + 12, n);
            good = at += 12 + n;
        }
    }
    std::error_code ec;
    if (good == 0) {
        if (FILE* f = std::fopen(file.string().c_str(), "wb")) {
            std::fwrite(kShaderCacheMagic, 1, sizeof kShaderCacheMagic, f);
            std::fclose(f);
        }
    } else if (good != all.size()) {
        std::filesystem::resize_file(file, good, ec);
    }
    c.out = std::fopen(file.string().c_str(), "ab");
    LOGR("shaders: %zu compiled shaders kept from earlier runs (%s)%s", c.blobs.size(), file.filename().string().c_str(),
         c.out ? "" : ", not writable: new ones are compiled again next run");
}
}  // namespace

bool CachedShader(uint64_t hash, ID3DBlob** out) {
    ShaderCache& c = Shaders();
    std::lock_guard lock(c.m);
    if (!c.loaded) LoadShaderCache(c);
    auto it = c.blobs.find(hash);
    if (it == c.blobs.end() || it->second.empty()) return false;
    if (FAILED(D3DCreateBlob(it->second.size(), out))) return false;
    std::memcpy((*out)->GetBufferPointer(), it->second.data(), it->second.size());
    return true;
}

void KeepShader(uint64_t hash, ID3DBlob* code) {
    g_shaders_compiled++;
    if (!code || code->GetBufferSize() > kShaderCacheMaxBlob) return;
    ShaderCache& c = Shaders();
    std::lock_guard lock(c.m);
    if (!c.loaded) LoadShaderCache(c);
    const uint32_t n = uint32_t(code->GetBufferSize());
    if (!c.blobs.emplace(hash, std::string(static_cast<const char*>(code->GetBufferPointer()), n)).second || !c.out) return;
    std::fwrite(&hash, 8, 1, c.out);
    std::fwrite(&n, 4, 1, c.out);
    std::fwrite(code->GetBufferPointer(), 1, n, c.out);
    std::fflush(c.out);
}

namespace {
// 2: the key takes the geometry shader's hash (lines and points); version 1's blobs had none and are dropped
constexpr char kPipelineCacheMagic[8] = {'X', 'B', 'E', 'P', 'S', 'O', '2', 0};
constexpr size_t kPipelineCacheMax = size_t(512) << 20;  // past this it starts again
struct PipelineCache {
    std::mutex m;
    bool loaded = false;
    std::unordered_map<uint64_t, std::string> blobs;
    FILE* out = nullptr;
    size_t bytes = 0;
};
PipelineCache& Pipelines() {
    static PipelineCache c;
    return c;
}
std::filesystem::path PipelineCacheFile() { return app::ExeDir() / "pipelinecache.bin"; }
void StartPipelineCache(PipelineCache& c) {
    if (c.out) std::fclose(c.out);
    c.blobs.clear();
    c.out = std::fopen(PipelineCacheFile().string().c_str(), "wb");
    if (c.out) std::fwrite(kPipelineCacheMagic, 1, sizeof kPipelineCacheMagic, c.out);
    c.bytes = sizeof kPipelineCacheMagic;
}
// the records up to the first that is cut short, as the shader cache
void LoadPipelineCache(PipelineCache& c) {
    c.loaded = true;
    const auto file = PipelineCacheFile();
    std::string all;
    if (std::ifstream in{file, std::ios::binary}) all.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    if (all.size() > kPipelineCacheMax || all.size() < sizeof kPipelineCacheMagic || std::memcmp(all.data(), kPipelineCacheMagic, sizeof kPipelineCacheMagic)) {
        StartPipelineCache(c);
    } else {
        size_t good = sizeof kPipelineCacheMagic;
        while (good + 12 <= all.size()) {
            uint64_t k;
            uint32_t n;
            std::memcpy(&k, all.data() + good, 8);
            std::memcpy(&n, all.data() + good + 8, 4);
            if (good + 12 + size_t(n) > all.size()) break;
            c.blobs[k].assign(all.data() + good + 12, n);
            good += 12 + size_t(n);
        }
        std::error_code ec;
        if (good != all.size()) std::filesystem::resize_file(file, good, ec);
        c.out = std::fopen(file.string().c_str(), "ab");
        c.bytes = good;
    }
    LOGR("pipelines: %zu built pipelines kept from earlier runs, %.1f MB (%s)%s", c.blobs.size(), double(c.bytes) / 1048576.0,
         file.filename().string().c_str(), c.out ? "" : ", not writable: built again next run");
}
}  // namespace

const std::string* CachedPipeline(uint64_t key) {
    PipelineCache& c = Pipelines();
    std::lock_guard lock(c.m);
    if (!c.loaded) LoadPipelineCache(c);
    auto it = c.blobs.find(key);
    return it == c.blobs.end() || it->second.empty() ? nullptr : &it->second;
}

void KeepPipeline(uint64_t key, const void* data, size_t size) {
    if (!data || !size || size > 0xFFFFFFFFu) return;
    PipelineCache& c = Pipelines();
    std::lock_guard lock(c.m);
    if (!c.loaded) LoadPipelineCache(c);
    if (c.bytes + 12 + size > kPipelineCacheMax) StartPipelineCache(c);
    if (!c.out || !c.blobs.emplace(key, std::string(static_cast<const char*>(data), size)).second) return;
    const uint32_t n = uint32_t(size);
    std::fwrite(&key, 8, 1, c.out);
    std::fwrite(&n, 4, 1, c.out);
    std::fwrite(data, 1, size, c.out);
    std::fflush(c.out);
    c.bytes += 12 + size;
}

void ForgetPipelines() {
    PipelineCache& c = Pipelines();
    std::lock_guard lock(c.m);
    LOGR("pipelines: the driver refused a kept pipeline (a new driver or another GPU): %zu dropped, built again", c.blobs.size());
    StartPipelineCache(c);
}

const char* kBlitHlsl = R"(
cbuffer B : register(b1) { float4 uvrect; float4 opts; float4 crt; };
Texture2D img : register(t0);
Texture2D lut : register(t1);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uvrect.xy + t * uvrect.zw;
    return o;
}
float4 psmain(O i) : SV_Target {
    float4 c = 0;
    int n = max((int)opts.z, 1);
    float2 px = fwidth(i.uv);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) c += img.SampleLevel(ls, i.uv + px * ((float2(x, y) + 0.5) / n - 0.5), 0);
    c /= n * n;
    c.rgb *= opts.w;
    if (opts.x > 0) c.rgb = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
    return float4(c.rgb, opts.y > 0 ? c.a : 1);
}
// two finished frames mixed: this one (img) at the weight opts.w over the last (t2), gamma after, as one frame's would be
Texture2D last : register(t2);
float4 psmix(O i) : SV_Target {
    float4 c = lerp(last.SampleLevel(ls, i.uv, 0), img.SampleLevel(ls, i.uv, 0), opts.w);
    if (opts.x > 0) c.rgb = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
    return float4(c.rgb, 1);
}
// the finished frame, the settings' passes in one (the plain blit without them): opts.y bit 0 for FXAA, bit 1 for the
// sharp scaling filter, opts.z the sharpening 0 to 1, crt.x the CRT look 0 to 1 over crt.y lines. The filter: Catmull-Rom over source pixels going up; going down, the
// output pixel's area (four taps, even at a ratio that is not whole) less a little of its neighbours. FXAA: where the luma of a pixel and its four neighbours differs enough to be an edge, the colour is
// averaged along the edge's direction, found from the diagonal neighbours. Sharpening, contrast adaptive (as AMD's CAS):
// the pixel less its neighbours, weighted down where they already span much of the range, so strong edges get no halos;
// a source pixel or an output pixel apart, whichever is larger, so it still shows on a frame rendered above the screen's
float luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
float3 tap(float2 uv) { return img.SampleLevel(ls, uv, 0).rgb; }
float3 scaled(float2 uv, float2 t, float2 px) {
    float2 r = px / t;
    if (abs(r.x - 1) < 0.01 && abs(r.y - 1) < 0.01) return tap(uv);
    float3 c = 0;
    if (r.x > 1 || r.y > 1) {
        float2 stride = max(t, px);
        c = 0.25 * (tap(uv + stride * float2(-0.25, -0.25)) + tap(uv + stride * float2(0.25, -0.25)) +
                    tap(uv + stride * float2(-0.25, 0.25)) + tap(uv + stride * float2(0.25, 0.25)));
        float3 ring = tap(uv + float2(stride.x, 0)) + tap(uv - float2(stride.x, 0)) + tap(uv + float2(0, stride.y)) + tap(uv - float2(0, stride.y));
        c = c * 1.32 - ring * 0.08;
        return saturate(c);
    }
    float2 p = uv / t - 0.5, b = floor(p), f = p - b;
    float2 w0 = f * (-0.5 + f * (1 - 0.5 * f)), w1 = 1 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2 - 1.5 * f)), w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 p0 = (b - 0.5) * t, p12 = (b + 0.5 + w2 / w12) * t, p3 = (b + 2.5) * t;
    c += w0.x * w0.y * tap(float2(p0.x, p0.y)) + w12.x * w0.y * tap(float2(p12.x, p0.y)) + w3.x * w0.y * tap(float2(p3.x, p0.y));
    c += w0.x * w12.y * tap(float2(p0.x, p12.y)) + w12.x * w12.y * tap(float2(p12.x, p12.y)) + w3.x * w12.y * tap(float2(p3.x, p12.y));
    c += w0.x * w3.y * tap(float2(p0.x, p3.y)) + w12.x * w3.y * tap(float2(p12.x, p3.y)) + w3.x * w3.y * tap(float2(p3.x, p3.y));
    return saturate(c);
}
float3 fxaa(float3 m, float2 uv, float2 t) {
    float lm = luma(m);
    float ln = luma(tap(uv + float2(0, -t.y))), ls_ = luma(tap(uv + float2(0, t.y)));
    float le = luma(tap(uv + float2(t.x, 0))), lw = luma(tap(uv + float2(-t.x, 0)));
    float lo = min(lm, min(min(ln, ls_), min(le, lw))), hi = max(lm, max(max(ln, ls_), max(le, lw)));
    if (hi - lo < max(0.0312, hi * 0.125)) return m;
    float lnw = luma(tap(uv + float2(-t.x, -t.y))), lne = luma(tap(uv + float2(t.x, -t.y)));
    float lsw = luma(tap(uv + float2(-t.x, t.y))), lse = luma(tap(uv + float2(t.x, t.y)));
    float2 dir = float2(-((lnw + lne) - (lsw + lse)), (lnw + lsw) - (lne + lse));
    float reduce = max((lnw + lne + lsw + lse) * (0.25 / 8), 1.0 / 128);
    dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + reduce), -8, 8) * t;
    float3 a = 0.5 * (tap(uv + dir * (1.0 / 3 - 0.5)) + tap(uv + dir * (2.0 / 3 - 0.5)));
    float3 b = a * 0.5 + 0.25 * (tap(uv - dir * 0.5) + tap(uv + dir * 0.5));
    float lb = luma(b);
    return lb < lo || lb > hi ? a : b;
}
float3 sharpen(float3 c, float2 uv, float2 t, float amount) {
    float3 n = tap(uv + float2(0, -t.y)), s = tap(uv + float2(0, t.y));
    float3 e = tap(uv + float2(t.x, 0)), w = tap(uv + float2(-t.x, 0));
    float3 m = tap(uv);
    float3 lo = min(m, min(min(n, s), min(e, w))), hi = max(m, max(max(n, s), max(e, w)));
    float3 amp = sqrt(saturate(min(lo, 1 - hi) / max(hi, 1e-4)));
    float3 k = amp * amount * -0.2;  // from nothing: CAS's own scale starts at -0.125, grainy on the road textures
    return saturate(((n + s + e + w) * k + c) / (1 + 4 * k));
}
// a CRT's look, on the colour as shown, at amount 0 to 1: the picture in lines, each a beam wider where it is brighter,
// so dark lines are thin and bright ones meet; then an aperture grille, a red, green and blue stripe each screen pixel
// in turn. A line is a whole number of screen pixels, the nearest to the console's lines (2 at 1080, 3 at 1440, 4 or 5
// at 2160), as a fraction beats with the pixels; under 2 there is no room for one, and only the grille shows. In linear
// light, and each step keeps the light's average (the beam over its line's pixels, the grille over its three), so the
// screen gives out as much as without it; only highlights, clipped at a line's centre, lose some
float beamat(float d, float h) {
    float u = saturate(abs(d) / h);
    return (1 - u * u) * (1 - u * u);
}
float3 crtlook(float3 c, float2 uv, float2 pos, float amount, float lines) {
    float3 l = pow(saturate(c), 2.2);
    float3 lit = l;
    float rows = 1 / max(fwidth(uv.y), 1e-6);  // the frame's height on the screen
    int n = min((int)round(rows / lines), 8);  // screen pixels a line
    if (n >= 2) {
        // the frame's row, counted from its top; a line's centre on a row, its edges between rows
        int r = (int)floor(uv.y * rows) % n;
        float3 h = lerp(0.38, 0.7, sqrt(l));  // the beam's half width, in lines
        float3 sum = 0, here = 0;
        for (int j = 0; j < n; j++) {
            float d = frac(float(j) / n + 0.5) - 0.5;
            float3 b = float3(beamat(d, h.r), beamat(d, h.g), beamat(d, h.b));
            sum += b;
            if (j == r) here = b;
        }
        lit = saturate(l * here * n / max(sum, 1e-4));
    }
    uint m = uint(pos.x) % 3;
    float3 grille = float3(m == 0, m == 1, m == 2) * 0.45 + 0.85;
    return pow(saturate(lerp(l, lit * grille, amount)), 1 / 2.2);
}
float4 psfinal(O i) : SV_Target {
    float2 size;
    img.GetDimensions(size.x, size.y);
    float2 t = 1 / size;
    float2 px = max(t, fwidth(i.uv));
    int mode = (int)opts.y;
    float3 c = (mode & 2) != 0 ? scaled(i.uv, t, fwidth(i.uv)) : tap(i.uv);
    if ((mode & 1) != 0) c = fxaa(c, i.uv, t);
    if (opts.z > 0) c = sharpen(c, i.uv, px, opts.z);
    c *= opts.w;
    if (opts.x > 0) c = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
    if (crt.x > 0) c = crtlook(c, i.uv, i.p.xy, crt.x, crt.y);
    return float4(c, 1);
}
)";

const char* kDepthHlsl = R"(
Texture2D<float> img : register(t0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float psmain(O i) : SV_Depth { return img.SampleLevel(ps, i.uv, 0); }
)";

// an MSAA depth twin's first sample of each pixel, as the depth of a target of one sample
const char* kDepthResolveHlsl = R"(
Texture2DMS<float> img : register(t0);
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float psmain(O i) : SV_Depth { return img.Load(int2(i.p.xy), 0); }
)";

float Bits(uint32_t v) {
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

void Color(uint32_t argb, float* o) {
    o[0] = ((argb >> 16) & 255) / 255.0f;
    o[1] = ((argb >> 8) & 255) / 255.0f;
    o[2] = (argb & 255) / 255.0f;
    o[3] = (argb >> 24) / 255.0f;
}

// D3DBLEND, the console uses GL values
constexpr uint32_t kBlendDestColor = 0x306;  // D3DBLEND_DESTCOLOR

void BlendFactor(const State& s, float* o) {
    Color(SimpleState(s, kMBlendColor), o);
    uint32_t src = SimpleState(s, kMSrcBlend), dst = SimpleState(s, kMDestBlend);
    auto constant_alpha = [](uint32_t v) { return v == 0x8003 || v == 0x8004; };
    auto constant_colour = [](uint32_t v) { return v == 0x8001 || v == 0x8002; };
    if ((constant_alpha(src) || constant_alpha(dst)) && !constant_colour(src) && !constant_colour(dst))
        o[0] = o[1] = o[2] = o[3];
}

D3D12_BLEND Blend(uint32_t v, bool alpha) {
    switch (v) {
        case 0: return D3D12_BLEND_ZERO;
        case 1: return D3D12_BLEND_ONE;
        case 0x300: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
        case 0x301: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
        case 0x302: return D3D12_BLEND_SRC_ALPHA;
        case 0x303: return D3D12_BLEND_INV_SRC_ALPHA;
        case 0x304: return D3D12_BLEND_DEST_ALPHA;
        case 0x305: return D3D12_BLEND_INV_DEST_ALPHA;
        case kBlendDestColor: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
        case 0x307: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
        case 0x308: return D3D12_BLEND_SRC_ALPHA_SAT;
        case 0x8001: case 0x8003: return D3D12_BLEND_BLEND_FACTOR;
        case 0x8002: case 0x8004: return D3D12_BLEND_INV_BLEND_FACTOR;
        default: return D3D12_BLEND_ONE;
    }
}

// D3DBLENDOP, GL values
D3D12_BLEND_OP BlendOp(uint32_t v) {
    switch (v) {
        case 0x800A: return D3D12_BLEND_OP_SUBTRACT;
        case 0x800B: return D3D12_BLEND_OP_REV_SUBTRACT;
        case 0x8007: return D3D12_BLEND_OP_MIN;
        case 0x8008: return D3D12_BLEND_OP_MAX;
        default: return D3D12_BLEND_OP_ADD;
    }
}

// D3DCMP_NEVER 0x200 to D3DCMP_ALWAYS 0x207, D3D12's order from 1
D3D12_COMPARISON_FUNC Cmp(uint32_t v) {
    uint32_t n = v >= 0x200 && v <= 0x207 ? v - 0x200 : 7;
    return D3D12_COMPARISON_FUNC(n + 1);
}

// D3DSTENCILOP, GL values
D3D12_STENCIL_OP StencilOp(uint32_t v) {
    switch (v) {
        case 0: return D3D12_STENCIL_OP_ZERO;
        case 0x1E01: return D3D12_STENCIL_OP_REPLACE;
        case 0x1E02: return D3D12_STENCIL_OP_INCR_SAT;
        case 0x1E03: return D3D12_STENCIL_OP_DECR_SAT;
        case 0x150A: return D3D12_STENCIL_OP_INVERT;
        case 0x8507: return D3D12_STENCIL_OP_INCR;
        case 0x8508: return D3D12_STENCIL_OP_DECR;
        default: return D3D12_STENCIL_OP_KEEP;
    }
}

// D3DTADDRESS: 1 wrap, 2 mirror, 3 clamp, 4 border, 5 clamp to edge
D3D12_TEXTURE_ADDRESS_MODE Address(uint32_t v) {
    switch (v) {
        case 2: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        case 3: case 5: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        case 4: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        default: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    }
}

DXGI_FORMAT HostFormat(Host h) {
    switch (h) {
        case Host::BC1: return DXGI_FORMAT_BC1_UNORM;
        case Host::BC2: return DXGI_FORMAT_BC2_UNORM;
        case Host::BC3: return DXGI_FORMAT_BC3_UNORM;
        case Host::R32F: return DXGI_FORMAT_R32_FLOAT;
        default: return DXGI_FORMAT_B8G8R8A8_UNORM;
    }
}

constexpr uint32_t kFmtD16 = 0x2C;     // D3DFMT_D16
constexpr uint32_t kFmtLinD16 = 0x30;  // D3DFMT_LIN_D16

// TexInfo::shadow of a depth texture
uint8_t ShadowDepthKind(uint32_t format) { return format == kFmtD16 || format == kFmtLinD16 ? 2 : 1; }

// bytes per row of a 32 bit surface in guest memory, rounded to 64
uint32_t GuestPitch(uint32_t width) { return (width * 4 + 63) & ~63u; }

// a surface signature's hash: Hash in four independent lanes of 16 bytes over each 64, about three times as fast on
// the surfaces checked every frame (its values are its own: signatures are only compared with earlier ones)
uint64_t SigHash(const uint8_t* b, size_t n, uint64_t h) {
    if (n < 256) return Hash(b, n, h);
    constexpr uint64_t k0 = 0x9E3779B97F4A7C15ull, k1 = 0xE7037ED1A0B428DBull;
    auto mix = [](uint64_t a, uint64_t c) {
        unsigned __int128 r = static_cast<unsigned __int128>(a) * c;
        return uint64_t(r) ^ uint64_t(r >> 64);
    };
    uint64_t s[4] = {h ^ k0, h ^ k1, (h + k0) ^ k1, (h + k1) ^ k0};
    size_t i = 0;
    for (; i + 64 <= n; i += 64)
        for (int l = 0; l < 4; l++) {
            uint64_t x, y;
            std::memcpy(&x, b + i + l * 16, 8);
            std::memcpy(&y, b + i + l * 16 + 8, 8);
            s[l] = mix(x ^ k1, y ^ s[l]);
        }
    return Hash(b + i, n - i, Hash(s, sizeof(s), uint64_t(n)));
}

// a surface's bytes hashed: up to kSigWholeMax whole, a bigger one as evenly spaced samples
uint64_t SurfaceSig(uint32_t data, uint32_t total) {
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(data));
    uint64_t sig = Hash(&total, sizeof(total));
    if (total <= kSigWholeMax) return SigHash(p, total, sig);
    for (uint32_t i = 0; i < kSigSamples; i++) {
        const uint8_t* sample = p + uint64_t(total - kSigSampleBytes) * i / (kSigSamples - 1);
        sig = Hash(sample, kSigSampleBytes, sig);
    }
    return sig;
}

TexKind TextureKind(const TextureDesc& d) {
    if (d.cube) return kTexCube;
    if (d.depth > 1) return kTex3D;
    return kTex2D;
}

// D3DTEXF: 1 point, 2 linear, 3 anisotropic
constexpr uint32_t kTexfLinear = 2;
constexpr uint32_t kTexfAnisotropic = 3;
// D3DTADDRESS values the samplers test
constexpr uint32_t kTaddressWrap = 1;
constexpr uint32_t kTaddressClamp = 3;

D3D12_SAMPLER_DESC StageSampler(const State& s, int i, uint32_t mip_levels, uint8_t shadow, bool clamp, uint32_t aniso,
                                bool replaced) {
    D3D12_SAMPLER_DESC sd = {};
    const auto& t = s.tss[size_t(i)];
    uint32_t mag = t[kTssMagFilter];
    uint32_t min = t[kTssMinFilter];
    uint32_t mip = t[kTssMipFilter];
    auto lin = [](uint32_t f) { return f >= kTexfLinear; };
    D3D12_FILTER_TYPE fmin = lin(min) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE fmag = lin(mag) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE fmip = mip == kTexfLinear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    sd.Filter = D3D12_FILTER(fmin << 4 | fmag << 2 | fmip);
    bool anisotropic = min == kTexfAnisotropic || mag == kTexfAnisotropic;
    uint32_t an = anisotropic ? std::max<uint32_t>(t[kTssMaxAnisotropy], 1) : 1;
    // forced only where the title filters across mip levels and the texture has them
    if (aniso && lin(min) && mip && mip_levels > 1 && !shadow) an = aniso;
    if (an > 1) {
        sd.Filter = D3D12_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = std::min<uint32_t>(an, 16);
    }
    // clamp: the draw's coordinates all lie in 0..1 (UnitTexcoords), so wrap is read as clamp
    sd.AddressU = Address(clamp && t[kTssAddressU] == kTaddressWrap ? kTaddressClamp : t[kTssAddressU]);
    sd.AddressV = Address(clamp && t[kTssAddressV] == kTaddressWrap ? kTaddressClamp : t[kTssAddressV]);
    sd.AddressW = Address(t[kTssAddressW]);
    sd.MipLODBias = Bits(t[kTssMipLodBias]);
    sd.MinLOD = float(t[kTssMaxMipLevel]);
    sd.MaxLOD = mip ? D3D12_FLOAT32_MAX : sd.MinLOD;
    if (replaced && lin(min) && an == 1) {
        // larger than the console's texture, so drawn smaller: its levels keep it from shimmering
        sd.Filter = D3D12_FILTER(fmin << 4 | fmag << 2 | D3D12_FILTER_TYPE_LINEAR);
        sd.MinLOD = 0;
        sd.MaxLOD = D3D12_FLOAT32_MAX;
    }
    Color(t[kTssBorderColor], sd.BorderColor);
    if (shadow) {
        // the console tests texel OP r, D3D12 tests r OP texel
        static const uint8_t swap[8] = {0, 4, 2, 6, 1, 5, 3, 7};
        sd.Filter = lin(min) || lin(mag) ? D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT
                                         : D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
        sd.ComparisonFunc = D3D12_COMPARISON_FUNC(swap[Cmp(s.rs[kRsShadowFunc]) - 1] + 1);
        sd.MaxAnisotropy = 0;
    }
    return sd;
}

uint32_t SimpleState(const State& s, uint32_t method) {
    return s.simple[method >> 2];
}


DrawShaders ClassifyShaders(const State& s, const Assembled& a, uint32_t count) {
    DrawShaders sh;
    // a shader made from a declaration alone (no program) is the fixed function pipeline on those inputs
    sh.prog = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    // up to a quad with no depth test: it may be a pass over the whole target, see QuadHlsl; points never are
    bool points = a.topology == Topology::Points;
    sh.quad = count <= kQuadVertices && !s.rs[kRsZEnable] && !points;
    sh.fixed_transform = !sh.prog && !a.pretransformed;
    if (!sh.prog) sh.fk = MakeFixedKey(s);
    return sh;
}

// the program's hash is cached in the guest shader object
void EnsureProgramHash(const State& s) {
    if (!s.vs->hash) s.vs->hash = Hash(s.vs->program.data(), s.vs->program.size() * 4) | 1;
}

// vertex shader cache key salts
constexpr uint64_t kDeclarationSalt = 0x10000;    // fixed function seed, above the 16 bit register mask
constexpr uint64_t kPretransformedSalt = 0x5A5A;  // screen space fixed function vertices, apart from untransformed
constexpr uint64_t kQuadSalt = 0xC3C30000;        // the QuadHlsl variant, apart from the plain shader

uint64_t VertexKey(const State& s, const Assembled& a, const DrawShaders& sh) {
    uint64_t seed = sh.prog ? s.vs->hash ^ a.regs : Hash(&s.vs_handle, 4, a.regs | kDeclarationSalt);
    uint64_t vkey = Hash(&a.decode, 8, seed);
    if (!sh.prog && a.pretransformed) vkey ^= kPretransformedSalt;
    if (sh.quad) vkey ^= kQuadSalt;
    if (!sh.prog) vkey = Hash(&sh.fk, sizeof(sh.fk), vkey);
    return vkey;
}

std::string VertexHlsl(const State& s, const Assembled& a, const DrawShaders& sh) {
    if (sh.prog) return VertexProgramHlsl(s.vs->program, a.regs, a.decode);
    return FixedVertexHlsl(a.regs, a.pretransformed, a.decode, sh.fk);
}

void KeyBlend(const State& s, PsoKey& k) {
    k.blend = SimpleState(s, kMBlendEnable) != 0;
    if (k.blend) {
        k.src = SimpleState(s, kMSrcBlend);
        k.dst = SimpleState(s, kMDestBlend);
        k.op = SimpleState(s, kMBlendOp);
    }
    uint32_t cw = SimpleState(s, kMColorWriteEnable);
    // console ARGB bytes to D3D12 RGBA bits
    k.wmask = ((cw >> 16) & 1) | ((cw >> 8) & 1) << 1 | (cw & 1) << 2 | ((cw >> 24) & 1) << 3;
}

void KeyDepthStencil(const State& s, const Assembled& a, float ds_scale, PsoKey& k) {
    k.zen = s.rs[kRsZEnable] != 0;
    if (k.zen) {
        k.zwrite = SimpleState(s, kMZWriteEnable) != 0;
        k.zfunc = SimpleState(s, kMZFunc);
    }
    k.sten = s.rs[kRsStencilEnable] != 0;
    if (k.sten) {
        k.sfunc = SimpleState(s, kMStencilFunc);
        k.smask = SimpleState(s, kMStencilMask) & 0xFF;
        k.swmask = SimpleState(s, kMStencilWriteMask) & 0xFF;
        k.sfail = s.rs[kRsStencilFail];
        k.szfail = SimpleState(s, kMStencilZFail);
        k.spass = SimpleState(s, kMStencilPass);
    }
    // polygon offset: bias in depth buffer units, the target is always 24 bit; the slope is per console pixel,
    // and an upscaled target's pixels are smaller
    if (a.topology == Topology::Triangles && SimpleState(s, kMSolidOffsetEnable)) {
        k.zbias = int32_t(std::lround(Bits(SimpleState(s, kMDepthOffset)) * kDepth24Max / s.zscale));
        k.zslope = Bits(SimpleState(s, kMSlopeScale)) * ds_scale;
        // XBE_ZBIAS=N (experiment): both parts of every polygon offset times N
        static const float zmul = [] {
            const char* e = std::getenv("XBE_ZBIAS");
            float v = e && *e ? float(std::atof(e)) : 1.0f;
            if (v != 1.0f) LOGR("d3d12: XBE_ZBIAS=%g, polygon offsets scaled", v);
            return v;
        }();
        k.zbias = int32_t(std::lround(k.zbias * zmul));
        k.zslope *= zmul;
    }
}

void KeyRasterizer(const State& s, const Assembled& a, PsoKey& k) {
    uint32_t cull = s.rs[kRsCullMode];
    k.cull = cull != 0 && a.topology == Topology::Triangles;
    k.ccw = cull == kCullCw;  // culling clockwise leaves counter clockwise as the front
    k.fill = s.rs[kRsFillMode];
}

void BuildPipelineKey(const State& s, const Assembled& a, uint64_t vh, uint64_t ph, const PipelineTargets& t, PsoKey& k) {
    std::memset(&k, 0, sizeof(k));
    k.vs = vh;
    k.ps = ph;
    k.regs = a.regs;
    for (int r = 0; r < 16; r++) {
        if ((a.regs >> r) & 1) {
            const VertexElement& e = a.elements[size_t(r)];
            k.elements[r] = e.format | uint32_t(e.buffer) << 8 | uint32_t(e.offset) << 16;
        }
    }
    k.topo = uint32_t(a.topology);
    k.has_rt = t.rt;
    k.samples = t.samples;
    k.has_ds = t.ds;
    k.rtfmt = t.rtfmt;
    KeyBlend(s, k);
    if (k.has_ds) KeyDepthStencil(s, a, t.ds_scale, k);
    KeyRasterizer(s, a, k);
}

// alpha test off: compare always, in Cmp() minus 1 terms like the enabled test
constexpr float kAlphaTestAlways = float(D3D12_COMPARISON_FUNC_ALWAYS - 1);

// D3DRS_FOGTABLEMODE values
constexpr uint32_t kFogTableNone = 0;
constexpr float kFogTableLinear = 3.0f;

// table mode none under a vertex program: oFog is the blend factor, passed on as linear fog from 1 to 0
void FillFogConstants(const State& s, bool vertex_program, DrawConstants& c) {
    if (!s.rs[kRsFogEnable]) return;
    if (vertex_program && s.rs[kRsFogTableMode] == kFogTableNone) {
        c.fog[0] = 1.0f;
        c.fog[1] = 0.0f;
        c.fog[2] = 0.0f;
        c.fog[3] = kFogTableLinear;
        return;
    }
    c.fog[0] = Bits(s.rs[kRsFogStart]);
    c.fog[1] = Bits(s.rs[kRsFogEnd]);
    c.fog[2] = Bits(s.rs[kRsFogDensity]);
    c.fog[3] = float(s.rs[kRsFogTableMode]);
}

void FillSurfaceConstants(const State& s, GuestExtent size, DrawConstants& c) {
    c.surf[0] = float(size.w);
    c.surf[1] = float(size.h);
    c.surf[2] = 1.0f / s.zscale;
    std::memcpy(c.vattr, s.vattr.data(), sizeof(c.vattr));
    c.zclip[0] = s.depth_clip ? s.depth_clip_near / s.zscale : -2.0f;
    c.zclip[1] = s.depth_clip ? s.depth_clip_far / s.zscale : 2.0f;
    Color(s.rs[kRsFogColor], c.fog_color);
    c.misc[0] = float(SimpleState(s, kMAlphaRef) & 0xFF);
    c.misc[1] = SimpleState(s, kMAlphaTestEnable) ? float(Cmp(SimpleState(s, kMAlphaFunc)) - 1) : kAlphaTestAlways;
    c.misc[2] = float(Cmp(s.rs[kRsShadowFunc]) - 1);
    c.misc[3] = s.rs[kRsSpecularEnable] ? 1.0f : 0.0f;
    // point sprites: the geometry shader makes each point a square (PointHlsl)
    c.pts[0] = s.rs[kRsPointSpriteEnable] ? 1.0f : 0.0f;
    c.pts[1] = Bits(s.rs[kRsPointSizeMin]);
    c.pts[2] = Bits(s.rs[kRsPointSizeMax]);
    c.pts[3] = Bits(s.rs[kRsPointSize]);
}

void FillCombinerConstants(const State& s, DrawConstants& c) {
    for (int i = 0; i < 8; i++) {
        Color(SimpleState(s, kMPsConstant0 + i * 4), c.pc[i * 2]);
        Color(SimpleState(s, kMPsConstant1 + i * 4), c.pc[i * 2 + 1]);
    }
    Color(SimpleState(s, kMPsFinalConstant0), c.pc[16]);
    Color(SimpleState(s, kMPsFinalConstant1), c.pc[17]);
    Color(s.rs[kRsTextureFactor], c.tfactor);
}

constexpr float kGlowBoxTexels = 3.0f;  // console texels across the box each wide tap averages

void FillTexelConstants(int i, const TextureDesc& d, const StageReads& stages, DrawConstants& c) {
    // a smaller texture read from a bigger target's top left: its texel coordinates over the target's size
    uint32_t w = stages.size[i][0] ? stages.size[i][0] : d.width, h = stages.size[i][1] ? stages.size[i][1] : d.height;
    c.texsize[i][0] = float(w);
    c.texsize[i][1] = float(h);
    // the console samples pixels at integer positions, D3D12 half a pixel on: targets are read half a texel back
    if (!stages.rt[i]) return;
    float k = stages.k[i];
    c.texsize[i][2] = -0.5f / (float(w) * k);
    c.texsize[i][3] = -0.5f / (float(h) * k);
    // a 3 console texel box per tap keeps the console chain's glow width and brightness
    if (stages.wide[i] > 0) {
        float n = std::ceil(kGlowBoxTexels * stages.wide[i] * 0.5f);
        c.spread[i][0] = kGlowBoxTexels / (n * float(d.width) * k);
        c.spread[i][1] = kGlowBoxTexels / (n * float(d.height) * k);
        c.spread[i][2] = n;
    }
}

void FillTextureConstants(const State& s, const StageReads& stages, DrawConstants& c) {
    for (int i = 0; i < 4; i++) {
        TextureDesc d;
        if (s.textures[size_t(i)] && Describe(s.textures[size_t(i)], d)) FillTexelConstants(i, d, stages, c);
        const auto& t = s.tss[size_t(i)];
        c.bump[i][0] = Bits(t[kTssBumpEnvMat00]);
        c.bump[i][1] = Bits(t[kTssBumpEnvMat01]);
        c.bump[i][2] = Bits(t[kTssBumpEnvMat10]);
        c.bump[i][3] = Bits(t[kTssBumpEnvMat11]);
        c.bumpl[i][0] = Bits(t[kTssBumpEnvLScale]);
        c.bumpl[i][1] = Bits(t[kTssBumpEnvLOffset]);
    }
}

void MatMul(const float* x, const float* y, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) {
            o[r * 4 + col] = x[r * 4] * y[col] + x[r * 4 + 1] * y[4 + col] + x[r * 4 + 2] * y[8 + col] +
                             x[r * 4 + 3] * y[12 + col];
        }
    }
}

// HLSL mul(row vector, matrix) with column major packing wants the transpose
void Transpose(const float* m, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) o[col * 4 + r] = m[r * 4 + col];
    }
}

void InverseTranspose3x3(const float* wv, float* n) {
    float det = wv[0] * (wv[5] * wv[10] - wv[6] * wv[9]) - wv[1] * (wv[4] * wv[10] - wv[6] * wv[8]) +
                wv[2] * (wv[4] * wv[9] - wv[5] * wv[8]);
    float id = det != 0 ? 1.0f / det : 0.0f;
    for (int r = 0; r < 3; r++) {
        for (int col = 0; col < 3; col++) {
            int r1 = (r + 1) % 3;
            int r2 = (r + 2) % 3;
            int c1 = (col + 1) % 3;
            int c2 = (col + 2) % 3;
            n[r * 4 + col] = (wv[r1 * 4 + c1] * wv[r2 * 4 + c2] - wv[r1 * 4 + c2] * wv[r2 * 4 + c1]) * id;
        }
    }
}

// D3DTRANSFORMSTATETYPE indices into s.transforms
constexpr size_t kTsView = 2;
constexpr size_t kTsProjection = 3;
constexpr size_t kTsTexture0 = 16;
constexpr size_t kTsWorld = 256;

void FillTransformConstants(const State& s, GuestExtent size, DrawConstants& c) {
    uint32_t gw = size.w;
    uint32_t gh = size.h;
    // world, view, projection, then the viewport inside the target
    float wv[16];
    float wvp[16];
    MatMul(s.transforms[kTsWorld].data(), s.transforms[kTsView].data(), wv);
    MatMul(wv, s.transforms[kTsProjection].data(), wvp);
    const auto& v = s.viewport;
    float sx = float(v.w) / gw;
    float sy = float(v.h) / gh;
    float ox = (2.0f * v.x + v.w) / gw - 1;
    float oy = 1 - (2.0f * v.y + v.h) / gh;
    float vpm[16] = {sx, 0, 0, 0, 0, sy, 0, 0, 0, 0, v.max_z - v.min_z, 0, ox, oy, v.min_z, 1};
    float full[16];
    MatMul(wvp, vpm, full);
    Transpose(full, c.wvp);
    Transpose(wv, c.wv);
    // normals take the inverse transpose of the upper 3x3
    float n[16] = {};
    InverseTranspose3x3(wv, n);
    Transpose(n, c.wvn);
    for (int m = 0; m < 3; m++) {
        float bv[16], bn[16] = {};
        MatMul(s.transforms[kTsWorld + 1 + size_t(m)].data(), s.transforms[kTsView].data(), bv);
        Transpose(bv, c.bwv[m]);
        InverseTranspose3x3(bv, bn);
        Transpose(bn, c.bwvn[m]);
    }
    float pv[16];
    MatMul(s.transforms[kTsProjection].data(), vpm, pv);
    Transpose(pv, c.vpj);
    for (int t = 0; t < 4; t++) Transpose(s.transforms[kTsTexture0 + size_t(t)].data(), c.tm[t]);
}

// D3DLIGHT8 as floats: Type, Diffuse[4], Specular[4], Ambient[4], Position[3], Direction[3], Range, Falloff,
// Attenuation0 to 2, Theta, Phi
constexpr int kLightFloats = 26;
constexpr int kLightDiffuse = 1;
constexpr int kLightSpecular = 5;
constexpr int kLightAmbient = 9;
constexpr int kLightPosition = 13;
constexpr int kLightDirection = 16;
constexpr int kLightRange = 19;
constexpr int kLightFalloff = 20;
constexpr int kLightAttenuation0 = 21;
constexpr int kLightAttenuation1 = 22;
constexpr int kLightAttenuation2 = 23;
constexpr int kLightTheta = 24;
constexpr int kLightPhi = 25;

void LightToView(const std::array<uint32_t, kLightFloats>& l, const float* vm, float (&o)[7][4]) {
    float f[kLightFloats];
    std::memcpy(f, l.data(), sizeof(f));
    for (int j = 0; j < 4; j++) {
        o[0][j] = f[kLightDiffuse + j];
        o[1][j] = f[kLightSpecular + j];
        o[2][j] = f[kLightAmbient + j];
    }
    const float* pos = f + kLightPosition;
    const float* dir = f + kLightDirection;
    for (int j = 0; j < 3; j++) {
        o[3][j] = pos[0] * vm[j] + pos[1] * vm[4 + j] + pos[2] * vm[8 + j] + vm[12 + j];
        o[4][j] = dir[0] * vm[j] + dir[1] * vm[4 + j] + dir[2] * vm[8 + j];
    }
    o[3][3] = f[kLightRange];
    o[4][3] = f[kLightFalloff];
    o[5][0] = f[kLightAttenuation0];
    o[5][1] = f[kLightAttenuation1];
    o[5][2] = f[kLightAttenuation2];
    o[6][0] = std::cos(f[kLightTheta] * 0.5f);
    o[6][1] = std::cos(f[kLightPhi] * 0.5f);
}

void FillLightConstants(const State& s, const FixedKey& fk, DrawConstants& c) {
    std::memcpy(c.mat, s.material.data(), sizeof(float) * 16);
    c.mat[4][0] = s.material[16];
    Color(s.rs[kRsAmbient], c.amb);
    // lights to view space
    const float* vm = s.transforms[kTsView].data();
    for (int i = 0; i < 8; i++) {
        if (!((fk.types >> (i * 2)) & 3)) continue;
        LightToView(s.lights[size_t(i)], vm, c.lt[i]);
    }
}

// A small draw whose every float2 input lies in 0..1: sprites, HUD pieces, text, full screen passes. The console's
// pixel centres sample such a quad from its first texel to half a texel short of its far edge; upscaled, the far
// edge's last half texel is drawn too, and wrapped it blends in the opposite edge (thin dark lines on HUD sprites).
// Clamped, it takes the edge texel instead, which a wrapped texture used once over 0..1 has there anyway.
bool UnitTexcoords(const Assembled& a) {
    constexpr float kLo = -1e-4f;
    constexpr float kHi = 1.0001f;
    constexpr uint32_t kSmallDrawVertices = 4096;  // most vertices a small draw has
    if (!a.vertices.empty() || !a.vertex_count || a.vertex_count > kSmallDrawVertices) return false;
    bool any = false;
    for (int r = 0; r < 16; r++) {
        const VertexElement& e = a.elements[size_t(r)];
        if (!(a.regs >> r & 1) || e.format != DXGI_FORMAT_R32G32_FLOAT) continue;
        const VertexBuffer& vb = a.buffers[e.buffer];
        if (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes) return false;
        for (uint32_t v = 0; v < a.vertex_count; v++) {
            float uv[2];
            std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv));
            if (!(uv[0] >= kLo && uv[0] <= kHi && uv[1] >= kLo && uv[1] <= kHi)) return false;
        }
        any = true;
    }
    return any;
}

D3D_PRIMITIVE_TOPOLOGY PrimitiveTopology(const Assembled& a) {
    if (a.topology == Topology::Points) return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    if (a.topology == Topology::Lines) {
        return a.strip ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP : D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    }
    return a.strip ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
}

// CopyRects' guest lists: src_rects RECTs, dst_points POINTs, all int32
constexpr uint32_t kGuestRectBytes = 16;
constexpr uint32_t kRectLeft = 0;
constexpr uint32_t kRectTop = 4;
constexpr uint32_t kRectRight = 8;
constexpr uint32_t kRectBottom = 12;
constexpr uint32_t kGuestPointBytes = 8;
constexpr uint32_t kPointX = 0;
constexpr uint32_t kPointY = 4;



GuestRect ReadGuestRect(uint32_t rects, uint32_t i) {
    uint32_t r = rects + i * kGuestRectBytes;
    GuestRect g;
    g.left = int32_t(kernel::R32(r + kRectLeft));
    g.top = int32_t(kernel::R32(r + kRectTop));
    g.right = int32_t(kernel::R32(r + kRectRight));
    g.bottom = int32_t(kernel::R32(r + kRectBottom));
    return g;
}

GuestPoint ReadGuestPoint(uint32_t points, uint32_t i) {
    uint32_t p = points + i * kGuestPointBytes;
    GuestPoint g;
    g.x = int32_t(kernel::R32(p + kPointX));
    g.y = int32_t(kernel::R32(p + kPointY));
    return g;
}


// without dst_points the rect lands where it is
DrawnRect ReadDrawnRect(uint32_t src_rects, uint32_t dst_points, uint32_t i) {
    GuestRect g = ReadGuestRect(src_rects, i);
    DrawnRect r;
    r.x0 = float(g.left);
    r.y0 = float(g.top);
    r.x1 = float(g.right);
    r.y1 = float(g.bottom);
    r.dx = r.x0;
    r.dy = r.y0;
    if (dst_points) {
        GuestPoint p = ReadGuestPoint(dst_points, i);
        r.dx = float(p.x);
        r.dy = float(p.y);
    }
    return r;
}

// a guest coordinate read as unsigned, times the host scale
UINT ScaleUnsigned(int32_t v, float sc) { return UINT(uint32_t(v) * sc); }

// Ultrawide: a title lays out its 2D (HUD, menus) for 16:9 (app::HudAspect: GameInfo::hud_aspect, 4:3 for a title without
// widescreen or in its 4:3 mode, widened to a 16:10 screen);
// shown wider it would stretch. Pretransformed draws without a depth test on a stretched screen target are squeezed
// into the centred part of that shape, each corner on its own: one on
// the frame's left or right edge stays there (the vertex shader), so HUD bars from the edge still reach it and full
// screen passes (the frame's own copy, blurs, movies) and full width lines keep their width. Depth tested ones are
// squeezed only where they sit at the near plane (rhw 0.25 or more, the vertex shader: hud.z): PGR2 draws its title
// screens' 2D W-buffered with LESSEQUAL at rhw 0.5 to 1, while light glows and their visibility probes lie in the
// world (rhw about 0.01) and stay.
// depth on with a comparison that can fail (PGR1 draws its HUD with depth on and the comparison ALWAYS)
static uint32_t DisplayHz() {
    static const uint32_t hz = []() -> uint32_t {
#ifdef _WIN32
        DEVMODEW display{};
        display.dmSize = sizeof(display);
        if (EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &display)) return display.dmDisplayFrequency;
#endif
        return 0;
    }();
    return hz;
}

bool PresentUnsynced() {
    static const bool always = std::getenv("XBE_VSYNC_ALWAYS") != nullptr;
    const uint32_t hz = DisplayHz(), rate = app::g_paced_hz.load(std::memory_order_relaxed);
    if (always || hz <= 60 || !app::Get().fps_cap) return false;
    // 143 for a display at 143.98 Hz: one more divides too. Faster than the display, the menus' 60 decides
    const uint32_t by = rate && rate <= hz + 1 ? rate : 60;
    const bool uneven = hz % by != 0 && (hz + 1) % by != 0;
    static uint32_t told = 0;
    if (told != by * 2 + uneven) {
        told = by * 2 + uneven;
        LOGR("display: %u Hz, %u frames a second: %s", hz, by,
             uneven ? "not a multiple, frames are presented when paced, not at a refresh" : "presented at a refresh with vsync");
    }
    return uneven;
}

void NoteShown(bool synced, std::chrono::steady_clock::time_point drawn) {
    const uint32_t hz = DisplayHz(), rate = app::g_paced_hz.load(std::memory_order_relaxed);
    const bool each = synced && hz > 60 && (rate == hz || rate == hz + 1);
    const auto ns = [](std::chrono::steady_clock::time_point t) {
        return int64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count());
    };
    if (const int64_t last = app::g_shown_ns.load(std::memory_order_relaxed)) app::g_drew_ns.store(ns(drawn) - last, std::memory_order_relaxed);
    app::g_shown_ns.store(each ? ns(std::chrono::steady_clock::now()) : 0, std::memory_order_relaxed);
}

bool DepthTested(const State& s) { return s.rs[kRsZEnable] && SimpleState(s, kMZFunc) != 0x207; }

// the depth buffer is one of the draw's textures and the draw leaves it alone (no test that fails, no depth or
// stencil writes): the console reads it while it is bound, which D3D12 and D3D11 do not allow, so it is not bound
// (007: Everything or Nothing's weapon carousel reads its depth buffer as B8G8R8A8 colour so)
bool DepthOnlySampled(const State& s) {
    // XBE_BIND_SAMPLED_DEPTH=1 binds it all the same, to compare
    static const bool off = [] {
        const char* e = std::getenv("XBE_BIND_SAMPLED_DEPTH");
        bool v = e && *e == '1';
        if (v) LOGR("gpu: XBE_BIND_SAMPLED_DEPTH=1, a sampled depth buffer stays bound");
        return v;
    }();
    if (off || !s.zs.header || DepthTested(s) || SimpleState(s, kMZWriteEnable) || s.rs[kRsStencilEnable]) return false;
    for (uint32_t t : s.textures)
        if (t && (kernel::R32(t + 4) & 0x0FFFFFFF) == (s.zs.data & 0x0FFFFFFF)) return true;
    return false;
}

void DepthRead(uint32_t format, TexInfo& info) {
    if (!Format(format).depth && DepthBytesOrder(format)) {
        int order = DepthBytesOrder(format);
        info.flags |= kTexDepthBytes | (order == 2 ? kTexDepthAbgr : 0) | (order == 3 ? kTexDepthBgra : 0);
        LOG_FIRST(4, "gpu: a depth buffer read as colour format %X: its bytes, depth's top byte in alpha", format);
        return;
    }
    info.shadow = ShadowDepthKind(format);
}

void NoteSqueeze(const State& s, const Assembled& a, uint32_t rt, uint32_t gw, uint32_t gh, uint32_t w, float aspect,
                 float stretch, float squeeze) {
    if (!(a.pretransformed || ScreenDraw(s)) || aspect <= app::HudAspect() + 1e-3f) return;
    static std::mutex lock;
    static std::unordered_set<uint64_t> seen;  // each target with each outcome, once
    static int said = 0;
    int why = squeeze >= 1 ? 2 : DepthTested(s) ? 1 : 0;
    std::lock_guard l(lock);
    if (!seen.insert(uint64_t(rt) << 2 | uint64_t(why)).second || said++ >= 100) return;
    const char* text[] = {"squeezed into the centre", "depth tested: squeezed where at the near plane",
                          "not squeezed: not a screen shaped target"};
    LOGR("ultrawide: 2D on target %08X (%ux%u, %u pixels wide, stretch %.2f, depth %u func %X): %s", rt, gw, gh, w,
         stretch, s.rs[kRsZEnable], SimpleState(s, kMZFunc), text[why]);
}

// a draw by a program that only moves its position to the screen, or multiplies it by a 2D matrix, for a title asking
// (GameInfo::squeeze_screen_programs); the program's kind kept with the shader
bool ScreenDraw(const State& s) {
    if (!app::kGame.squeeze_screen_programs || !(s.vs_handle & 1) || !s.vs || s.vs->program.empty()) return false;
    if (s.vs->screen < 0) s.vs->screen = ScreenProgram(s.vs->program) ? 1 : 0;
    if (s.vs->screen == 1) return true;
    if (s.vs->matrix == -2) s.vs->matrix = MatrixProgram(s.vs->program);
    return s.vs->matrix >= 0 && OrthoConstants(s.vsc, s.vs->matrix);
}

// the screen x a draw's positions reach (lo to hi) and their screen y (top to bottom, without a matrix); false where they
// cannot be read. xs: each vertex's screen x too (the first 4096)
bool ScreenExtent(const State& s, const Assembled& a, float& lo, float& hi, float& top, float& bottom,
                  std::vector<float>* xs) {
    // the position (v0) of vertex i, from the converted vertices or the guest's own buffer
    const int regs = std::popcount(uint32_t(a.regs));
    const VertexElement& e = a.elements[0];
    const VertexBuffer& b = a.buffers[e.buffer];
    const bool converted = !a.vertices.empty();
    uint32_t count = converted ? a.vertex_count : (b.stride ? b.bytes / b.stride : 0);
    if (!(a.regs & 1) || !count) return false;
    if (!converted && (!b.src || (e.format != DXGI_FORMAT_R32G32B32A32_FLOAT && e.format != DXGI_FORMAT_R32G32B32_FLOAT &&
                                  e.format != DXGI_FORMAT_R32G32_FLOAT)))
        return false;
    // the screen x: pretransformed and pass-through programs give it, a matrix program's 2D matrix (OrthoConstants) gives
    // clip x, over the viewport
    const bool program = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    const int k = program && s.vs->screen != 1 ? s.vs->matrix : -1;
    if (program && s.vs->screen != 1 && k < 0) return false;
    lo = 1e30f, hi = -1e30f, top = 1e30f, bottom = -1e30f;
    count = std::min<uint32_t>(count, 4096);
    for (uint32_t i = 0; i < count; i++) {
        float p[4] = {0, 0, 0, 1};
        if (converted) {
            std::memcpy(p, &a.vertices[size_t(i) * size_t(regs) * 4], sizeof p);
        } else {
            size_t n = e.format == DXGI_FORMAT_R32G32_FLOAT ? 2 : e.format == DXGI_FORMAT_R32G32B32_FLOAT ? 3 : 4;
            std::memcpy(p, b.src + size_t(i) * b.stride + e.offset, n * 4);
        }
        float x = p[0];
        if (k >= 0) {
            const auto& m = s.vsc[size_t(k)];
            float clip = m[0] * p[0] + m[1] * p[1] + m[2] * p[2] + m[3];
            x = s.viewport.x + (clip + 1) * 0.5f * s.viewport.w;
        }
        if (xs) xs->push_back(x);
        lo = std::min(lo, x);
        hi = std::max(hi, x);
        top = std::min(top, p[1]);
        bottom = std::max(bottom, p[1]);
    }
    return true;
}

bool ProgramExtent(const State& s, const Assembled& a, float& lo, float& hi) {
    if (!(s.vs_handle & 1) || !s.vs || s.vs->program.empty() || !(a.regs & 1)) return false;
    const bool converted = !a.vertices.empty();
    const VertexElement& e = a.elements[0];
    const VertexBuffer& b = a.buffers[e.buffer];
    uint32_t count = converted ? a.vertex_count : (b.stride ? b.bytes / b.stride : 0);
    if (!count) return false;
    // the position as the input assembler reads it: floats, or 16 bit integers as they are (D3DVSDT_SHORT*: 50 Cent's
    // HUD text, the ammo count among it) or over 32767 (NORMSHORT*); what a format leaves out is 0, w 1
    const uint32_t decode = uint32_t(a.decode & 0xF);  // v0's
    int n = 0, kind = 0;                               // kind 0 float, 1 int16, 2 snorm16
    switch (e.format) {
        case DXGI_FORMAT_R32G32B32A32_FLOAT: n = 4; break;
        case DXGI_FORMAT_R32G32B32_FLOAT: n = 3; break;
        case DXGI_FORMAT_R32G32_FLOAT: n = 2; break;
        case DXGI_FORMAT_R16G16B16A16_SINT: n = decode == kDecodeIntW1 ? 3 : 4, kind = 1; break;
        case DXGI_FORMAT_R16G16_SINT: n = 2, kind = 1; break;
        case DXGI_FORMAT_R16G16B16A16_SNORM: n = decode == kDecodeW1 ? 3 : 4, kind = 2; break;
        case DXGI_FORMAT_R16G16_SNORM: n = 2, kind = 2; break;
        default: break;
    }
    if (!converted && (!b.src || !n)) return false;
    int regs = 0, slot[16];
    for (int r = 0; r < 16; r++) slot[r] = (a.regs >> r) & 1 ? regs++ : -1;
    lo = 1e30f, hi = -1e30f;
    count = std::min<uint32_t>(count, 1024);
    for (uint32_t i = 0; i < count; i++) {
        vp::VertexProgram p{s};
        for (int r = 0; r < 16; r++) {
            float v[4] = {0, 0, 0, 1};
            if (slot[r] >= 0 && converted) {
                std::memcpy(v, &a.vertices[(size_t(i) * size_t(regs) + size_t(slot[r])) * 4], sizeof v);
            } else if (r == 0 && !converted) {
                const uint8_t* at = b.src + size_t(i) * b.stride + e.offset;
                if (kind == 0) {
                    std::memcpy(v, at, size_t(n) * 4);
                } else {
                    for (int c = 0; c < n; c++) {
                        int16_t q;
                        std::memcpy(&q, at + c * 2, 2);
                        v[c] = kind == 1 ? float(q) : std::max(-1.0f, float(q) / 32767.0f);
                    }
                }
            } else {
                std::memcpy(v, s.vattr[size_t(r)].data(), sizeof v);
            }
            p.in[r] = vp::V(v[0], v[1], v[2], v[3]);
        }
        p.Run(s.vs->program);
        lo = std::min(lo, p.out[0][0]);
        hi = std::max(hi, p.out[0][0]);
    }
    return true;
}

Span DrawSpan(const State& s, const Assembled& a, float width) {
    constexpr float kEdgeSlack = 2.0f;  // guest pixels a fill may reach past an edge and still count as ending there
    float lo, hi, top, bottom;
    thread_local std::vector<float> xs;
    xs.clear();
    if (!ScreenExtent(s, a, lo, hi, top, bottom, app::kGame.edge_fills ? nullptr : &xs)) return kSpanFrame;
    const bool program = (s.vs_handle & 1) && s.vs && !s.vs->program.empty();
    const int k = program && s.vs->screen != 1 ? s.vs->matrix : -1;
    // within a pixel and a half of both edges (PGR2's result screen draws its blurred frame from x -1 to 639; the
    // shaders keep a corner that near an edge on it)
    if (lo <= kEdgeNear && hi >= width - kEdgeNear) {
        // GameInfo::edge_fills off: pieces drawn together (PGR2's HUD backdrops, five boxes in one quad list, some on
        // the left edge and some on the right) span the frame only where one triangle reaches both edges, as each of a
        // full screen quad's does
        if (app::kGame.edge_fills || a.topology != Topology::Triangles || a.strip || a.indices.size() < 6)
            return kSpanFrame;
        for (size_t t = 0; t + 2 < a.indices.size(); t += 3) {
            float tlo = 1e30f, thi = -1e30f;
            for (size_t j = 0; j < 3; j++) {
                const uint32_t v = a.indices[t + j];
                if (v >= xs.size()) return kSpanFrame;
                tlo = std::min(tlo, xs[v]);
                thi = std::max(thi, xs[v]);
            }
            if (tlo <= kEdgeNear && thi >= width - kEdgeNear) return kSpanFrame;
        }
        return kSpanNone;
    }
    // an untextured fill ending on one edge and not past it by more than a pixel or two (EoN's sniper scope: black bars
    // from x 0 to 176 and from 464 to 641 around the sight) keeps that edge too; textured pieces well past an edge (the
    // radar's tiles) do not (GameInfo::edge_fills)
    if (app::kGame.edge_fills && !s.textures[0] && lo >= -kEdgeSlack && hi <= width + kEdgeSlack && (lo <= 0.5f || hi >= width - 0.5f))
        return kSpanFrame;
    // a textured bar the viewport's full height so (GameInfo::edge_bars)
    if (app::kGame.edge_bars && s.textures[0] && k < 0 && lo >= -kEdgeSlack && hi <= width + kEdgeSlack &&
        (lo <= 0.5f || hi >= width - 0.5f) && top <= s.viewport.y + 0.5f && bottom >= s.viewport.y + s.viewport.h - 0.5f)
        return kSpanFrame;
    const float left = s.viewport.x, right = s.viewport.x + s.viewport.w;
    if (right - left < width - 1 && lo <= left + 0.5f && hi >= right - 0.5f) return kSpanViewport;
    return kSpanNone;
}

void SqueezeBeyond(const State& s, float hud[4]) {
    float k = hud[0];
    if (!s.squeeze_beyond || k >= 0.999f || k <= 0) return;
    // x' = c + (x + shift - c) k is a squeeze about c + shift k / (1 - k)
    hud[1] += s.squeeze_shift * k / (1 - k);
    hud[0] = -k;
}

void Pillarbox(const State& s, const Assembled& a, float aspect, float stretch, float hud[4], float zoom[2], float gh) {
    if (s.pillar_aspect <= 0 || !(a.pretransformed || ScreenDraw(s)) || stretch <= 1) return;
    const bool wider = aspect > s.pillar_aspect + 1e-3f;
    if (!wider && !s.pillar_fit) return;
    if (s.pillar_format && (!s.textures[0] || (::kernel::R32(s.textures[0] + 12) >> 8 & 0xFF) != s.pillar_format)) return;
    // only a picture spanning the frame, into a centred box: a panel narrowed in place showed hard edges inside the
    // vignette drawn over it at its old size (PGR2's title movie)
    if (DrawSpan(s, a, hud[1] * 2) != kSpanFrame) return;
    if (s.pillar_fit && gh > 0) {
        // y' = c + (y - c) z takes the picture's top to 0 and its bottom to gh
        float lo, hi, top, bottom;
        if (ScreenExtent(s, a, lo, hi, top, bottom) && bottom - top > gh + 0.5f) {
            const float z = gh / (bottom - top);
            zoom[0] = z;
            zoom[1] = -top * z / (1 - z);
        }
        if (wider) hud[0] = -(s.pillar_aspect / aspect);
        return;
    }
    if (s.pillar_fill && gh > 0) {
        // the frame's width kept, the picture's height enlarged to its shape about the centre (top and bottom cropped)
        hud[0] = 1;
        zoom[0] = aspect / s.pillar_aspect;
        zoom[1] = gh * 0.5f;
        return;
    }
    hud[0] = -(s.pillar_aspect / aspect);
}

float HudSqueeze(const State& s, const Assembled& a, float aspect, float stretch) {
    const float wide = app::HudAspect();
    if (!(a.pretransformed || ScreenDraw(s)) || aspect <= wide + 1e-3f || stretch <= 1) return 1;
    return wide / aspect;
}

}  // namespace gpu

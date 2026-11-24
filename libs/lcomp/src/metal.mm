// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <lcomp/metal.hpp>
#include <lcomp/filters.hpp>
#include <lcore/log.hpp>
#import <Metal/Metal.h>
#import <CoreVideo/CoreVideo.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <deque>
#include <limits>
#include <map>

namespace lcomp {
namespace {
// Same linear-light, premultiplied composition as the Vulkan backend. Packed sources and
// output are straight sRGB; isolated groups/precomps stay linear until the output pass.
constexpr auto shader = R"metal(
#include <metal_stdlib>
using namespace metal;
struct Params { int4 rect; int4 flags; float4 colour; float4 opacity; int4 crop; };
float3 linear_rgb(float3 c) {
    return select(pow((c + .055f) / 1.055f, float3(2.4f)), c / 12.92f, c <= .04045f);
}
float3 srgb(float3 c) {
    c = max(c, 0.f);
    return select(1.055f * pow(c, float3(1.f / 2.4f)) - .055f, c * 12.92f, c <= .0031308f);
}
float3 blend_rgb(float3 b, float3 s, int mode) {
    if (mode == 9) return min(float3(1), b + s);
    if (mode == 19) return max(float3(0), b - s);
    if (mode == 7) return b + s - b * s;
    if (mode == 3) return b * s;
    if (mode == 6) return max(b, s);
    if (mode == 2) return min(b, s);
    return s;
}
// Apple GPUs emulate 64-bit division, and merely compiling it in slows the whole kernel ~14x.
// 0 <= i < dest, so i * src < dest * src; when that fits in 32 bits the unsigned form is exact.
// A separate pipeline specialisation keeps the 64-bit path for rects zoomed past that range.
constant bool wide_axis [[function_constant(0)]];
int axis(int i, int dest, int src, bool flip) {
    const uint k = uint(flip ? dest - 1 - i : i);
    if (wide_axis) return int(long(k) * src / dest);
    return int(k * uint(src) / uint(dest));
}
kernel void clear_canvas(texture2d<float, access::write> target [[texture(0)]],
                         constant uint& opaque [[buffer(0)]], uint2 pos [[thread_position_in_grid]]) {
    if (pos.x < target.get_width() && pos.y < target.get_height())
        target.write(float4(0, 0, 0, opaque), pos);
}
kernel void composite(texture2d<float, access::read_write> target [[texture(0)]],
                      texture2d<float, access::read> source [[texture(1)]],
                      constant Params& p [[buffer(0)]], uint2 offset [[thread_position_in_grid]]) {
    int2 pos = int2(offset) + max(p.rect.xy, int2(0));
    if (any(pos >= min(p.rect.zw, int2(target.get_width(), target.get_height())))) return;
    float4 s = p.colour;
    if (p.flags.w != 0) {
        int2 i = pos - p.rect.xy, d = p.rect.zw - p.rect.xy;
        int2 n = int2(source.get_width(), source.get_height()) - p.crop.xy - p.crop.zw, uv;
        if (any(n <= 0)) return;
        if (p.flags.x == 1) uv = int2(axis(i.y,d.y,n.x,false),axis(i.x,d.x,n.y,true));
        else if (p.flags.x == 2) uv = int2(axis(i.x,d.x,n.x,true),axis(i.y,d.y,n.y,true));
        else if (p.flags.x == 3) uv = int2(axis(i.y,d.y,n.x,true),axis(i.x,d.x,n.y,false));
        else uv = int2(axis(i.x,d.x,n.x,false),axis(i.y,d.y,n.y,false));
        if (p.flags.y) uv.x = n.x - 1 - uv.x;
        if (p.flags.z) uv.y = n.y - 1 - uv.y;
        s = source.read(uint2(uv + p.crop.xy));
        if (s.a == 0) return;
        if (p.flags.w == 1) s.rgb = linear_rgb(s.rgb);
    }
    if (p.flags.w != 2) s.rgb *= s.a;
    s *= p.opacity.x;
    float4 b = target.read(uint2(pos));
    if (p.opacity.y != 0 && s.a > 0 && b.a > 0) {
        float3 straight_s = s.rgb / s.a;
        s.rgb = s.a * mix(straight_s, blend_rgb(b.rgb / b.a, straight_s, int(p.opacity.y)), b.a);
    }
    target.write(s + b * (1 - s.a), uint2(pos));
}
float4 yuv_pixel(float Y, float U, float V, uint matrix) {
    const bool bt709 = (matrix & 1u) != 0, full = (matrix & 2u) != 0;
    const float yn = full ? Y / 255.f : (Y - 16.f) / 219.f;
    const float u = (U - 128.f) / (full ? 255.f : 224.f), v = (V - 128.f) / (full ? 255.f : 224.f);
    const float3 rgb = bt709 ? float3(yn + 1.5748f * v, yn - .1873f * u - .4681f * v, yn + 1.8556f * u)
                             : float3(yn + 1.402f * v, yn - .344136f * u - .714136f * v, yn + 1.772f * u);
    return float4(clamp(rgb, 0.f, 1.f), 1.f);
}
// Camera YUV to straight RGBA8, matching swscale. Port of lrhi/shaders/yuv.comp.
// layout: 1 YUYV, 2 I420, 3 NV12; matrix bit 0 = BT.709, bit 1 = full range.
kernel void yuv_rgba(texture2d<float, access::write> target [[texture(0)]],
                     device const uchar* yuv [[buffer(0)]], constant uint2& format [[buffer(1)]],
                     uint2 pos [[thread_position_in_grid]]) {
    const uint w = target.get_width(), h = target.get_height();
    if (pos.x >= w || pos.y >= h) return;
    const uint x = pos.x, y = pos.y;
    float Y, U, V;
    if (format.x == 1) {
        const uint at = (y * w + (x & ~1u)) * 2u;
        Y = yuv[at + (x & 1u) * 2u]; U = yuv[at + 1u]; V = yuv[at + 3u];
    } else {
        const uint luma = w * h, c = (y >> 1) * (w >> 1) + (x >> 1);
        Y = yuv[y * w + x];
        if (format.x == 2) { U = yuv[luma + c]; V = yuv[luma + luma / 4u + c]; }
        else { const uint at = luma + (y >> 1) * w + (x & ~1u); U = yuv[at]; V = yuv[at + 1u]; }
    }
    target.write(yuv_pixel(Y, U, V, format.y), pos);
}
// Capture IOSurface NV12, sampled in place: Y plane R8, CbCr plane RG8 at half size.
kernel void nv12_rgba(texture2d<float, access::write> target [[texture(0)]],
                      texture2d<float, access::read> luma [[texture(1)]],
                      texture2d<float, access::read> chroma [[texture(2)]],
                      constant uint2& format [[buffer(1)]], uint2 pos [[thread_position_in_grid]]) {
    if (pos.x >= target.get_width() || pos.y >= target.get_height()) return;
    const float Y = luma.read(pos).r * 255.f;
    const float2 uv = chroma.read(pos / 2).rg * 255.f;
    target.write(yuv_pixel(Y, uv.x, uv.y, format.y), pos);
}
kernel void output_rgba(texture2d<float, access::write> target [[texture(0)]],
                        texture2d<float, access::read> source [[texture(1)]],
                        uint2 pos [[thread_position_in_grid]]) {
    uint2 size(target.get_width(), target.get_height());
    if (any(pos >= size)) return;
    float4 s = source.read(pos * uint2(source.get_width(), source.get_height()) / size);
    target.write(float4(srgb(s.a > 0 ? s.rgb / s.a : float3(0)), s.a), pos);
}
float3 encoded_pixel(texture2d<float, access::read> source, int2 pos) {
    pos = clamp(pos, int2(0), int2(source.get_width(), source.get_height()) - 1);
    float4 pixel = source.read(uint2(pos));
    return clamp(srgb(pixel.a > 0 ? pixel.rgb / pixel.a : float3(0)), 0.f, 1.f);
}
float3 resized_pixel(texture2d<float, access::read> source, uint2 pos, uint2 size) {
    uint2 source_size(source.get_width(), source.get_height());
    if (all(source_size == size)) return encoded_pixel(source, int2(pos));
    float2 scale = float2(source_size) / float2(size);
    float2 centre = (float2(pos) + .5f) * scale - .5f;
    // Widen the triangle on downscales to suppress aliasing, matching a bilinear low-pass.
    float2 radius = max(scale, 1.f);
    int2 first = int2(ceil(centre - radius)), last = int2(floor(centre + radius));
    float3 sum(0);
    float total = 0;
    for (int y = first.y; y <= last.y; ++y) for (int x = first.x; x <= last.x; ++x) {
        float2 weight = max(1.f - abs(float2(x, y) - centre) / radius, 0.f);
        float w = weight.x * weight.y;
        if (w > 0) { sum += encoded_pixel(source, int2(x, y)) * w; total += w; }
    }
    return sum / total;
}
kernel void output_nv12(texture2d<float, access::write> luma [[texture(0)]],
                        texture2d<float, access::write> chroma [[texture(1)]],
                        texture2d<float, access::read> source [[texture(2)]],
                        uint2 block [[thread_position_in_grid]]) {
    if (block.x >= chroma.get_width() || block.y >= chroma.get_height()) return;
    float3 average(0);
    const float3 weights(.2126f, .7152f, .0722f);
    for (uint y = 0; y < 2; ++y) for (uint x = 0; x < 2; ++x) {
        uint2 pos = block * 2 + uint2(x, y);
        float3 rgb = resized_pixel(source, pos, uint2(luma.get_width(), luma.get_height()));
        average += rgb * .25f;
        luma.write(float4((16.f + 219.f * dot(rgb, weights)) / 255.f), pos);
    }
    float yy = dot(average, weights);
    float2 uv = 128.f + 224.f * float2((average.b - yy) / (2.f * (1.f - weights.b)),
                                      (average.r - yy) / (2.f * (1.f - weights.r)));
    chroma.write(float4(uv / 255.f, 0, 1), block);
}
struct FilterParams { int4 info; float4 p[4]; };
// Port of lrhi/shaders/filter.comp. info.x is the VideoFilter kind; info.y = 1 reads straight
// sRGB uploads, 0 premultiplied linear intermediates. Output is premultiplied linear RGBA16F.
float4 read_pixel(texture2d<float, access::read> source, int2 pos, int raw) {
    float4 c = source.read(uint2(clamp(pos, int2(0), int2(source.get_width(), source.get_height()) - 1)));
    if (raw == 0) c.rgb = srgb(c.a > 0 ? c.rgb / c.a : float3(0));
    return c;
}
float filter_weight(float d, float ratio, int mode) {
    d = abs(d);
    if (mode == 4) return max(0.f, min(d + .5f, ratio * .5f) - max(d - .5f, -ratio * .5f));
    if (mode == 1) return max(0.f, 1.f - d);
    if (mode == 2) return d < 1 ? (1.5f * d - 2.5f) * d * d + 1 : d < 2 ? ((-.5f * d + 2.5f) * d - 4) * d + 2 : 0.f;
    if (d < 1e-6f) return 1.f;
    float v = M_PI_F * d;
    return d < 3 ? sin(v) * sin(v / 3) / (v * v / 3) : 0.f;
}
kernel void filter(texture2d<float, access::write> target [[texture(0)]],
                   texture2d<float, access::read> source [[texture(1)]],
                   texture2d<float, access::read> auxiliary [[texture(2)]],
                   constant FilterParams& f [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
    const int2 pos = int2(gid), size = int2(target.get_width(), target.get_height());
    if (any(pos >= size)) return;
    const int kind = f.info.x, raw = f.info.y;
    const int2 n = int2(source.get_width(), source.get_height());
    const float4 a = f.p[0], b = f.p[1];
    const float3 weights(.2126f, .7152f, .0722f);
    float4 mask(0);
    // Bilinear has exactly four taps; skip the generic loop and its zero-weight conversions.
    if (kind == 3 && int(a.x) == 1) {
        float2 centre = (float2(pos) + .5f) * float2(n) / float2(size) - .5f;
        int2 lo = int2(floor(centre));
        float2 t = fract(centre);
        float4 c00 = read_pixel(source, lo, raw), c10 = read_pixel(source, lo + int2(1, 0), raw);
        float4 c01 = read_pixel(source, lo + int2(0, 1), raw), c11 = read_pixel(source, lo + int2(1, 1), raw);
        c00.rgb *= c00.a; c10.rgb *= c10.a; c01.rgb *= c01.a; c11.rgb *= c11.a;
        float4 c = mix(mix(c00, c10, float4(t.x)), mix(c01, c11, float4(t.x)), float4(t.y));
        if (c.a == 0) { target.write(float4(0), gid); return; }
        c.rgb = linear_rgb(c.a > 1e-6f ? c.rgb / c.a : float3(0)) * c.a;
        target.write(c, gid);
        return;
    }
    if (kind == 8) {
        float2 m = float2(auxiliary.get_width(), auxiliary.get_height()), uv = (float2(pos) + .5f) / float2(size);
        if (a.z == 0) {
            float scale = min(float(size.x) / m.x, float(size.y) / m.y);
            uv = (uv - .5f) * float2(size) / (m * scale) + .5f;
        }
        mask = auxiliary.read(uint2(clamp(int2(uv * m), int2(0), int2(m) - 1)));
        // Alpha-only masks scale premultiplied linear pixels directly; no colour conversion.
        if (a.y < 2 && all(float3(a.w, b.xy) == float3(1))) {
            float alpha = (a.y == 0 ? dot(mask.rgb, float3(1.f / 3)) : mask.a) * a.x;
            target.write(source.read(uint2(min(pos, n - 1))) * alpha, gid);
            return;
        }
    }
    float4 c = read_pixel(source, pos, raw);
    if (kind == 2) {
        int2 uv = pos + int2(a.xy);
        c = any(uv < 0) || any(uv >= n) ? float4(0) : read_pixel(source, uv, raw);
    } else if (kind == 3) {
        float2 ratio = float2(n) / float2(size);
        int mode = int(a.x);
        if (mode == 0) c = read_pixel(source, int2(float2(pos) * ratio), raw);
        else {
            float2 centre = (float2(pos) + .5f) * ratio - .5f;
            float2 radius = mode == 4 ? ratio * .5f + .5f : float2(mode == 3 ? 3 : mode == 2 ? 2 : 1);
            int2 lo = int2(ceil(centre - radius)), hi = int2(floor(centre + radius));
            c = float4(0);
            float total = 0;
            for (int y = lo.y; y <= hi.y; ++y) for (int x = lo.x; x <= hi.x; ++x) {
                float w = filter_weight(float(x) - centre.x, ratio.x, mode) *
                          filter_weight(float(y) - centre.y, ratio.y, mode);
                float4 texel = read_pixel(source, int2(x, y), raw);
                texel.rgb *= texel.a; c += texel * w; total += w;
            }
            c.rgb = c.a > 1e-6f ? c.rgb / c.a : float3(0);
            c.a /= total;
        }
    } else if (kind == 1) {
        c.rgb = (pow(max(c.rgb, 0.f), float3(a.x)) - .5f) * a.y + .5f + a.z;
        float l = dot(c.rgb, weights);
        c.rgb = mix(float3(l), c.rgb, float3(a.w));
        float co = cos(b.x), si = sin(b.x), sum = (c.r + c.g + c.b) * (1 - co) / 3;
        c.rgb = c.rgb * co + (c.brg - c.gbr) * si / sqrt(3.f) + sum;
        c.a *= b.y;
        c.rgb = c.rgb * float3(b.zw, f.p[2].x) + f.p[2].yzw;
    } else if (kind == 4 || kind == 5) {
        float3 diff = c.rgb - a.rgb;
        float d = kind == 4 ? length(diff) : length(float2(dot(diff, float3(-.168736f, -.331264f, .5f)),
                                                           dot(diff, float3(.5f, -.418688f, -.081312f))));
        float base = d - a.w;
        c.a *= pow(clamp(base / b.x, 0.f, 1.f), 1.5f);
        if (kind == 5) c.rgb = mix(float3(dot(c.rgb, weights)), c.rgb, float3(pow(clamp(base / b.y, 0.f, 1.f), 1.5f)));
        c.a *= b.z;
        c.rgb = pow(max((c.rgb - .5f) * b.w + .5f + f.p[2].x, 0.f), float3(f.p[2].y));
    } else if (kind == 6) {
        float l = dot(c.rgb, weights);
        c.a *= (a.z > 0 ? clamp((l - a.x) / a.z, 0.f, 1.f) : float(l >= a.x)) *
               (a.w > 0 ? clamp((a.y - l) / a.w, 0.f, 1.f) : float(l <= a.y));
    } else if (kind == 7) {
        c.rgb += a.x * (4 * c.rgb - read_pixel(source, pos + int2(-1, 0), raw).rgb -
                        read_pixel(source, pos + int2(1, 0), raw).rgb -
                        read_pixel(source, pos + int2(0, -1), raw).rgb -
                        read_pixel(source, pos + int2(0, 1), raw).rgb);
    }
    if (kind == 8) {
        c.rgb *= float3(a.w, b.xy);
        if (a.y < 2) c.a *= (a.y == 0 ? dot(mask.rgb, float3(1.f / 3)) : mask.a) * a.x;
        else c.rgb = mix(c.rgb, a.y == 2 ? c.rgb * mask.rgb : a.y == 3 ? c.rgb + mask.rgb : c.rgb - mask.rgb, float3(a.x));
    }
    if (kind == 9) {
        int size3 = int(a.x);
        float3 coord = clamp((c.rgb - float3(a.zw, b.x)) / (b.yzw - float3(a.zw, b.x)), 0.f, 1.f) * float(size3 - 1);
        int3 lo = int3(coord), hi = min(lo + 1, int3(size3 - 1));
        float3 frac = fract(coord), result(0);
        for (int corner = 0; corner < 8; ++corner) {
            int r = (corner & 1) ? hi.x : lo.x, g = (corner & 2) ? hi.y : lo.y, z = (corner & 4) ? hi.z : lo.z;
            float w = ((corner & 1) ? frac.x : 1 - frac.x) * ((corner & 2) ? frac.y : 1 - frac.y) *
                      ((corner & 4) ? frac.z : 1 - frac.z);
            result += auxiliary.read(uint2(z * size3 + r, g)).rgb * w;
        }
        c.rgb = mix(c.rgb, result, float3(a.y));
    } else if (kind == 10) {
        int2 uv = pos - int2(a.xy);
        if (a.z > 0) uv = (uv % n + n) % n;
        c = any(uv < 0) || any(uv >= n) ? float4(0) : read_pixel(source, uv, raw);
    } else if (kind == 11 || kind == 12) {
        float3 lin;
        if (kind == 12) lin = pow(max(c.rgb, 0.f), float3(a.y)) * a.x;
        else {
            float3 nits;
            if (a.x == 0) {
                float3 v = pow(max(c.rgb, 0.f), float3(1.f / 78.84375f));
                nits = 10000 * pow(max(v - .8359375f, 0.f) / max(18.8515625f - 18.6875f * v, float3(1e-6f)),
                                   float3(1.f / .1593017578125f));
            } else if (a.x == 1)
                nits = select((exp((c.rgb - .55991073f) / .17883277f) + .28466892f) / 12, c.rgb * c.rgb / 3,
                              c.rgb <= .5f) * a.y;
            else nits = c.rgb * a.y;
            float3 v = nits / a.z;
            float white = a.y / a.z;
            lin = v * (1 + v / (white * white)) / (1 + v);
        }
        c.rgb = srgb(lin);
    }
    c = clamp(c, 0.f, 1.f);
    c.rgb = linear_rgb(c.rgb) * c.a;
    target.write(c, gid);
}
)metal";

static_assert(static_cast<int>(ldoc::BlendMode::LinearDodge) == 9 &&
              static_cast<int>(ldoc::BlendMode::Subtract) == 19 &&
              static_cast<int>(ldoc::BlendMode::Screen) == 7 &&
              static_cast<int>(ldoc::BlendMode::Multiply) == 3 &&
              static_cast<int>(ldoc::BlendMode::Lighten) == 6 &&
              static_cast<int>(ldoc::BlendMode::Darken) == 2);
struct Params {
    std::array<int, 4> rect{}, flags{};
    std::array<float, 4> colour{}, opacity{};
    std::array<int, 4> crop{};
};
struct NativeFrame {
    CVPixelBufferRef buffer = nullptr;
    CVMetalTextureRef luma = nullptr, chroma = nullptr;
    ~NativeFrame() {
        if (luma) CFRelease(luma);
        if (chroma) CFRelease(chroma);
        if (buffer) CVPixelBufferRelease(buffer);
    }
};
static_assert(sizeof(Params) == 80);
struct FilterParams {
    std::array<int, 4> info{};
    std::array<float, 16> values{};
};
static_assert(sizeof(FilterParams) == 80);
bool valid_size(int w, int h) {
    return w > 0 && h > 0 && w <= kMaxPreviewEdge && h <= kMaxPreviewEdge;
}
std::string message(NSError* error) {
    return error ? std::string(error.localizedDescription.UTF8String) : "Metal allocation failed";
}
void dispatch(id<MTLComputeCommandEncoder> encoder, id<MTLComputePipelineState> pipeline,
              int w, int h) {
    [encoder setComputePipelineState:pipeline];
    [encoder dispatchThreads:MTLSizeMake(static_cast<NSUInteger>(w), static_cast<NSUInteger>(h), 1)
       threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
}
}

// Host pixels copied into a linear, buffer-backed texture. A plain memcpy is several times
// faster than replaceRegion into a tiled read/write texture (0.14 ms vs 1.2 ms at 1080p).
struct Upload {
    id<MTLBuffer> buffer;
    id<MTLTexture> texture;
};

struct MetalCompositor::State {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> clear, composite, composite_wide, output, nv12, filter, yuv, surface_nv12;
    CVMetalTextureCacheRef cache = nullptr;
    CVPixelBufferPoolRef pool = nullptr;
    int pool_width = 0, pool_height = 0;
    bool nv12_notice = false;
    std::vector<id<MTLTexture>> textures;
    std::size_t cursor = 0, bytes = 0;
    // One command buffer and, between blits, one serial compute encoder per frame.
    id<MTLCommandBuffer> command = nil;
    id<MTLComputeCommandEncoder> compute = nil;
    std::vector<Gap> gaps;
    std::vector<Upload> uploads, outputs;
    std::size_t upload_cursor = 0, output_cursor = 0;
    // Immutable sources (stills, worker frames) stay uploaded while plans still name them.
    struct Kept {
        std::shared_ptr<const void> owner;
        Upload upload;
        bool used = false;
    };
    std::vector<Kept> kept;
    std::size_t kept_bytes = 0;
    std::vector<Upload> spares;
    std::vector<id<MTLBuffer>> yuv_buffers;
    std::size_t yuv_cursor = 0;
    std::vector<CVMetalTextureRef> imported;
    void release_imported() {
        for (auto texture : imported) CFRelease(texture);
        imported.clear();
    }
    struct Auxiliary {
        std::shared_ptr<Picture> pixels;
        id<MTLTexture> texture;
    };
    std::vector<Auxiliary> auxiliaries;
    struct History {
        int width = 0, height = 0;
        float delay = 0;
        std::uint64_t last = 0;
        std::deque<std::pair<std::uint64_t, id<MTLTexture>>> frames;
    };
    std::map<ldoc::Id, History> histories;
    std::vector<id<MTLTexture>> retired, recycled;

    ~State() {
        release_imported();
        if (pool) CVPixelBufferPoolRelease(pool);
        if (cache) CFRelease(cache);
    }

    id<MTLComputeCommandEncoder> encoder(std::string& error) {
        if (!compute) compute = [command computeCommandEncoder];
        if (!compute) error = "Cannot create Metal command encoder";
        return compute;
    }
    void end_compute() {
        if (compute) [compute endEncoding];
        compute = nil;
    }

    std::shared_ptr<NativeFrame> native_frame(int w, int h) {
        if (!valid_size(w, h) || (w % 2) || (h % 2)) return {};
        if (!cache && CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, device, nullptr, &cache))
            return {};
        if (!pool || w != pool_width || h != pool_height) {
            CVMetalTextureCacheFlush(cache, 0);
            if (pool) CVPixelBufferPoolRelease(pool);
            pool = nullptr;
            NSDictionary* attributes = @{
                (id)kCVPixelBufferWidthKey: @(w), (id)kCVPixelBufferHeightKey: @(h),
                (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
                (id)kCVPixelBufferMetalCompatibilityKey: @YES,
                (id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
            if (CVPixelBufferPoolCreate(kCFAllocatorDefault, nullptr,
                    (__bridge CFDictionaryRef)attributes, &pool)) return {};
            pool_width = w; pool_height = h;
        }
        auto frame = std::make_shared<NativeFrame>();
        // CoreVideo only recycles a surface after every consumer releases it, including VT.
        NSDictionary* limits = @{(id)kCVPixelBufferPoolAllocationThresholdKey: @8};
        auto allocated = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(kCFAllocatorDefault, pool,
                (__bridge CFDictionaryRef)limits, &frame->buffer);
        if (allocated == kCVReturnWouldExceedAllocationThreshold) {
            CVMetalTextureCacheFlush(cache, 0);
            allocated = CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(kCFAllocatorDefault, pool,
                (__bridge CFDictionaryRef)limits, &frame->buffer);
        }
        if (allocated) return {};
        NSDictionary* usage = @{(id)kCVMetalTextureUsage: @(MTLTextureUsageShaderWrite)};
        if (CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, cache, frame->buffer,
                (__bridge CFDictionaryRef)usage, MTLPixelFormatR8Unorm, static_cast<std::size_t>(w),
                static_cast<std::size_t>(h), 0, &frame->luma) ||
            CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, cache, frame->buffer,
                (__bridge CFDictionaryRef)usage, MTLPixelFormatRG8Unorm, static_cast<std::size_t>(w / 2),
                static_cast<std::size_t>(h / 2), 1, &frame->chroma)) return {};
        for (const auto& [key, value] : {
                std::pair{kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2},
                std::pair{kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2},
                std::pair{kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2}})
            CVBufferSetAttachment(frame->buffer, key, value, kCVAttachmentMode_ShouldPropagate);
        return frame;
    }

    id<MTLTexture> texture(int w, int h, MTLPixelFormat format, bool shared, std::string& error) {
        if (!valid_size(w, h)) { error = "Invalid Metal texture dimensions"; return nil; }
        const auto size = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) *
                          (format == MTLPixelFormatRGBA16Float ? 8u : 4u);
        // ponytail: bound working textures to 512 MiB; larger scenes use the CPU backend.
        // A future liveness-based texture pool can recycle isolated surfaces within a frame.
        if (size > 512u * 1024u * 1024u - bytes) {
            error = "Metal scene exceeds the 512 MiB texture budget"; return nil;
        }
        bytes += size;
        if (cursor == textures.size()) textures.push_back(nil);
        auto& result = textures[cursor++];
        const auto storage = shared ? MTLStorageModeShared : MTLStorageModePrivate;
        if (!result || result.width != static_cast<NSUInteger>(w) ||
            result.height != static_cast<NSUInteger>(h) || result.pixelFormat != format ||
            result.storageMode != storage) {
            auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                width:static_cast<NSUInteger>(w) height:static_cast<NSUInteger>(h) mipmapped:NO];
            desc.storageMode = storage;
            desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            result = [device newTextureWithDescriptor:desc];
        }
        if (!result) error = "Cannot allocate Metal scene texture";
        return result;
    }

    bool linear(Upload& upload, NSUInteger w, NSUInteger h, MTLPixelFormat format, MTLTextureUsage usage) {
        if (upload.texture && upload.texture.width == w && upload.texture.height == h &&
            upload.texture.pixelFormat == format && upload.texture.usage == usage) return true;
        const NSUInteger align = std::max<NSUInteger>(1, [device minimumLinearTextureAlignmentForPixelFormat:format]);
        const NSUInteger row = (w * 4 + align - 1) / align * align;
        if (!upload.buffer || upload.buffer.length < row * h)
            upload.buffer = [device newBufferWithLength:row * h options:MTLResourceStorageModeShared];
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
            width:w height:h mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = usage;
        upload.texture = upload.buffer ?
            [upload.buffer newTextureWithDescriptor:desc offset:0 bytesPerRow:row] : nil;
        return upload.texture != nil;
    }

    bool fill(Upload& upload, const Picture& image, bool bgra, std::string& error) {
        const auto format = bgra ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
        const auto w = static_cast<NSUInteger>(image.width), h = static_cast<NSUInteger>(image.height);
        if (!linear(upload, w, h, format, MTLTextureUsageShaderRead)) {
            error = "Cannot allocate Metal source texture"; return false;
        }
        const NSUInteger packed = w * 4, row = upload.texture.bufferBytesPerRow;
        auto* target = static_cast<std::uint8_t*>(upload.buffer.contents);
        const auto* source = image.read_from();
        if (row == packed && image.stride == packed) std::memcpy(target, source, packed * h);
        else for (NSUInteger y = 0; y < h; ++y)
            std::memcpy(target + y * row, source + y * image.stride, packed);
        return true;
    }

    id<MTLTexture> source(const DrawOp& op, const std::shared_ptr<const void>& inherited,
                          std::string& error) {
        const auto& owner = op.image.owner ? op.image.owner : op.frame_owner ? op.frame_owner : inherited;
        const auto format = op.bgra ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm;
        if (owner) {
            const auto hit = std::ranges::find_if(kept, [&](const Kept& entry) {
                return entry.owner == owner && entry.upload.texture.pixelFormat == format &&
                       entry.upload.texture.width == static_cast<NSUInteger>(op.image.width) &&
                       entry.upload.texture.height == static_cast<NSUInteger>(op.image.height);
            });
            if (hit != kept.end()) { hit->used = true; return hit->upload.texture; }
            const auto size = static_cast<std::size_t>(op.image.width) * static_cast<std::size_t>(op.image.height) * 4;
            // ponytail: at most 16 kept sources / 256 MiB; others upload every frame.
            if (kept.size() < 16 && kept_bytes + size <= 256u * 1024u * 1024u) {
                Kept entry{owner, {}, true};
                // Capture frames get a new owner every frame; reuse a dropped entry's buffer.
                const auto spare = std::ranges::find_if(spares, [&](const Upload& u) {
                    return u.buffer.length >= size;
                });
                if (spare != spares.end()) { entry.upload = std::move(*spare); spares.erase(spare); }
                if (!fill(entry.upload, op.image, op.bgra, error)) return nil;
                kept_bytes += size;
                kept.push_back(std::move(entry));
                return kept.back().upload.texture;
            }
        }
        if (upload_cursor == uploads.size()) uploads.emplace_back();
        auto& upload = uploads[upload_cursor++];
        return fill(upload, op.image, op.bgra, error) ? upload.texture : nil;
    }

    // Camera planes go up as-is (2 or 1.5 bytes a pixel) and become RGBA8 on the GPU.
    id<MTLTexture> convert_yuv(const DrawOp& op, std::string& error) {
        const auto pixels = static_cast<std::size_t>(op.image.width) * static_cast<std::size_t>(op.image.height);
        const auto size = op.yuv == 1 ? pixels * 2 : pixels * 3 / 2;
        if (yuv_cursor == yuv_buffers.size()) yuv_buffers.push_back(nil);
        auto& planes = yuv_buffers[yuv_cursor++];
        if (!planes || planes.length < size)
            planes = [device newBufferWithLength:size options:MTLResourceStorageModeShared];
        auto target = planes ? texture(op.image.width, op.image.height, MTLPixelFormatRGBA8Unorm, false, error) : nil;
        if (!planes || !target) { if (error.empty()) error = "Cannot allocate Metal YUV planes"; return nil; }
        std::memcpy(planes.contents, op.image.read_from(), size);
        auto pass = encoder(error);
        if (!pass) return nil;
        const std::array<std::uint32_t, 2> format{op.yuv, op.yuv_matrix};
        [pass setTexture:target atIndex:0];
        [pass setBuffer:planes offset:0 atIndex:0];
        [pass setBytes:format.data() length:sizeof(format) atIndex:1];
        dispatch(pass, yuv, op.image.width, op.image.height);
        return target;
    }

    // Capture IOSurface NV12, viewed through the texture cache: no host copy at all.
    id<MTLTexture> import_surface(const DrawOp& op, std::string& error) {
        auto* buffer = static_cast<CVPixelBufferRef>(const_cast<void*>(op.device_image));
        const auto type = CVPixelBufferGetPixelFormatType(buffer);
        const auto w = CVPixelBufferGetWidth(buffer), h = CVPixelBufferGetHeight(buffer);
        if ((type != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange &&
             type != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) || CVPixelBufferGetPlaneCount(buffer) != 2 ||
            w != static_cast<std::size_t>(op.image.width) || h != static_cast<std::size_t>(op.image.height) ||
            w % 2 || h % 2) {
            error = "Unsupported Metal capture surface"; return nil;
        }
        if (!cache && CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, device, nullptr, &cache)) {
            error = "Cannot create Metal texture cache"; return nil;
        }
        CVMetalTextureRef planes[2] = {nullptr, nullptr};
        const MTLPixelFormat formats[2] = {MTLPixelFormatR8Unorm, MTLPixelFormatRG8Unorm};
        for (std::size_t i = 0; i < 2; ++i)
            if (CVMetalTextureCacheCreateTextureFromImage(kCFAllocatorDefault, cache, buffer, nullptr,
                    formats[i], CVPixelBufferGetWidthOfPlane(buffer, i),
                    CVPixelBufferGetHeightOfPlane(buffer, i), i, &planes[i]) != kCVReturnSuccess) {
                for (auto plane : planes) if (plane) CFRelease(plane);
                error = "Cannot map Metal capture surface"; return nil;
            }
        // The CVMetalTextures must live until the GPU finishes reading the surface.
        for (auto plane : planes) imported.push_back(plane);
        auto target = texture(op.image.width, op.image.height, MTLPixelFormatRGBA8Unorm, false, error);
        auto pass = target ? encoder(error) : nil;
        if (!pass) return nil;
        const std::array<std::uint32_t, 2> format{3, op.yuv_matrix};
        [pass setTexture:target atIndex:0];
        [pass setTexture:CVMetalTextureGetTexture(planes[0]) atIndex:1];
        [pass setTexture:CVMetalTextureGetTexture(planes[1]) atIndex:2];
        [pass setBytes:format.data() length:sizeof(format) atIndex:1];
        dispatch(pass, surface_nv12, op.image.width, op.image.height);
        return target;
    }

    id<MTLTexture> auxiliary(const std::shared_ptr<Picture>& pixels, std::string& error) {
        const auto hit = std::ranges::find_if(auxiliaries, [&](const auto& entry) {
            return entry.pixels == pixels;
        });
        if (hit != auxiliaries.end()) return hit->texture;
        if (!valid_size(pixels->width, pixels->height) || !pixels->read_from() ||
            pixels->stride < static_cast<std::uint32_t>(pixels->width) * 4) {
            error = "Invalid Metal filter image"; return nil;
        }
        // Decode caches replace immutable pictures when files change; keep the last eight.
        if (auxiliaries.size() >= 8) auxiliaries.clear();
        auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:static_cast<NSUInteger>(pixels->width) height:static_cast<NSUInteger>(pixels->height)
            mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> result = [device newTextureWithDescriptor:desc];
        if (!result) { error = "Cannot allocate Metal filter image"; return nil; }
        [result replaceRegion:MTLRegionMake2D(0, 0, result.width, result.height) mipmapLevel:0
            withBytes:pixels->read_from() bytesPerRow:pixels->stride];
        auxiliaries.push_back({pixels, result});
        return result;
    }

    id<MTLTexture> filter_pass(id<MTLTexture> input, const VideoFilter& f, int straight, std::string& error) {
        auto result = texture(f.width, f.height, MTLPixelFormatRGBA16Float, false, error);
        if (!result) return nil;
        id<MTLTexture> extra = f.auxiliary ? auxiliary(f.auxiliary, error) : input;
        if (!extra) return nil;
        auto pass = encoder(error);
        if (!pass) return nil;
        FilterParams params{{f.kind, straight, 0, 0}, f.values};
        [pass setTexture:result atIndex:0];
        [pass setTexture:input atIndex:1];
        [pass setTexture:extra atIndex:2];
        [pass setBytes:&params length:sizeof(params) atIndex:0];
        dispatch(pass, filter, f.width, f.height);
        return result;
    }

    id<MTLTexture> cleared(int w, int h, std::string& error) {
        auto result = texture(w, h, MTLPixelFormatRGBA16Float, false, error);
        auto encoder = result ? this->encoder(error) : nil;
        if (!encoder) return nil;
        const unsigned opaque = 0;
        [encoder setTexture:result atIndex:0];
        [encoder setBytes:&opaque length:sizeof(opaque) atIndex:0];
        dispatch(encoder, clear, w, h);
        return result;
    }

    // Same history policy as the CPU and Vulkan executors: 256 MiB, at most 1200 frames.
    id<MTLTexture> delayed(id<MTLTexture> input, const VideoFilter& f, std::string& error) {
        const int w = static_cast<int>(input.width), h = static_cast<int>(input.height);
        auto& history = histories[f.id];
        if (history.width != w || history.height != h || history.delay != f.values[0] ||
            f.time_ns < history.last) {
            for (auto& frame : history.frames) retired.push_back(frame.second);
            history = {w, h, f.values[0], 0, {}};
        }
        const auto delay = static_cast<std::uint64_t>(f.values[0] * 1000000);
        const auto due = f.time_ns > delay ? f.time_ns - delay : 0;
        while (history.frames.size() > 1 && history.frames[1].first <= due) {
            retired.push_back(history.frames.front().second);
            history.frames.pop_front();
        }
        std::uint64_t stored = 0;
        for (const auto& [id, entry] : histories)
            stored += static_cast<std::uint64_t>(entry.width) * static_cast<std::uint64_t>(entry.height) *
                      8 * entry.frames.size();
        bool full = false;
        if (history.last != f.time_ns || history.frames.empty()) {
            const auto need = static_cast<std::uint64_t>(input.width) * input.height * 8;
            if (stored + need > 256ULL * 1024 * 1024 || history.frames.size() >= 1200) full = true;
            else {
                id<MTLTexture> saved = nil;
                const auto reuse = std::ranges::find_if(recycled, [&](id<MTLTexture> t) {
                    return t.width == input.width && t.height == input.height;
                });
                if (reuse != recycled.end()) { saved = *reuse; recycled.erase(reuse); }
                else {
                    auto desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
                        MTLPixelFormatRGBA16Float width:input.width height:input.height mipmapped:NO];
                    desc.storageMode = MTLStorageModePrivate;
                    desc.usage = MTLTextureUsageShaderRead;
                    saved = [device newTextureWithDescriptor:desc];
                    if (!saved) { error = "Cannot allocate Metal delay frame"; return nil; }
                }
                end_compute();
                auto blit = [command blitCommandEncoder];
                if (!blit) { error = "Cannot create Metal blit encoder"; return nil; }
                [blit copyFromTexture:input toTexture:saved];
                [blit endEncoding];
                history.frames.emplace_back(f.time_ns, saved);
            }
            history.last = f.time_ns;
        }
        if (!full && !history.frames.empty() && history.frames.front().first <= due)
            return history.frames.front().second;
        gaps.push_back({f.id, "Video delay", full ? GapReason::UnsupportedEffect : GapReason::NoFrame});
        return cleared(w, h, error);
    }

    id<MTLTexture> scene(const DrawPlan& plan, bool transparent, int depth,
                         const std::shared_ptr<const void>& inherited, std::string& error) {
        if (depth > 64) { error = "Metal scene nesting exceeds 64 levels"; return nil; }
        auto target = texture(plan.width, plan.height, MTLPixelFormatRGBA16Float, false, error);
        if (!target) return nil;
        auto encoder = this->encoder(error);
        if (!encoder) return nil;
        const unsigned opaque = transparent ? 0 : 1;
        [encoder setTexture:target atIndex:0];
        [encoder setBytes:&opaque length:sizeof(opaque) atIndex:0];
        dispatch(encoder, clear, plan.width, plan.height);
        for (const auto& op : plan.ops) {
            const int x0 = std::max(0, op.rect.x0), y0 = std::max(0, op.rect.y0);
            const int x1 = std::min(plan.width, op.rect.x1), y1 = std::min(plan.height, op.rect.y1);
            if (x1 <= x0 || y1 <= y0 || op.opacity <= 0) continue;
            const auto dw = static_cast<std::int64_t>(op.rect.x1) - op.rect.x0;
            const auto dh = static_cast<std::int64_t>(op.rect.y1) - op.rect.y0;
            if (dw > std::numeric_limits<int>::max() || dh > std::numeric_limits<int>::max() ||
                !std::isfinite(op.opacity) || !blend_supported(op.blend) ||
                std::ranges::any_of(op.crop, [](int edge) { return edge < 0 || edge > kMaxPreviewEdge; })) {
                error = "Invalid Metal draw operation"; return nil;
            }
            Params p;
            p.rect = {op.rect.x0, op.rect.y0, op.rect.x1, op.rect.y1};
            p.flags = {op.quarter, op.flip_x, op.flip_y,
                       !op.filters.empty() ? 2 : op.colour ? 0 : op.nested ? 2 : 1};
            p.opacity = {static_cast<float>(std::clamp(op.opacity, 0.0, 1.0)),
                         static_cast<float>(op.blend), 0, 0};
            p.crop = op.crop;
            const auto& owner = op.frame_owner ? op.frame_owner : inherited;
            const auto host_image = [&]() -> int {
                if (op.device_image) return valid_size(op.image.width, op.image.height) ? 1 : 0;
                if (!op.image.read_from() || !valid_size(op.image.width, op.image.height)) return 0;
                if (op.yuv) {
                    // CapturedPicture sizes were checked by plan_canvas; planes are packed.
                    if (op.yuv > 3 || (op.yuv != 1 && (op.image.width % 2 || op.image.height % 2))) {
                        error = "Unsupported Metal YUV layout"; return -1;
                    }
                    return 1;
                }
                const auto row = static_cast<std::size_t>(op.image.width) * 4;
                const auto need = static_cast<std::size_t>(op.image.stride) *
                                  static_cast<std::size_t>(op.image.height - 1) + row;
                if (op.image.stride < row || (!op.image.borrowed && op.image.pixels.size() < need)) {
                    error = "Metal source image has insufficient pixels"; return -1;
                }
                return 1;
            };
            id<MTLTexture> input = nil;
            if (op.filters.size() == 1 && op.filters.front().enabled &&
                op.filters.front().type == "filter.scale" && !op.nested && !op.colour) {
                // Scale straight sRGB uploads directly, without a linear intermediate.
                const int ready = host_image();
                if (ready < 0) return nil;
                if (!ready) continue;
                auto raw = op.device_image ? import_surface(op, error) :
                           op.yuv ? convert_yuv(op, error) : source(op, owner, error);
                if (!raw) return nil;
                input = filter_pass(raw, resolve_filter(op.filters.front(), op.image.width,
                                                        op.image.height, plan.time_ns), 1, error);
                if (!input) return nil;
            } else if (!op.filters.empty()) {
                auto raw = op;
                raw.filters.clear();
                raw.opacity = 1;
                raw.blend = ldoc::BlendMode::Normal;
                raw.crop = {};
                raw.quarter = 0;
                raw.flip_x = raw.flip_y = false;
                const int w = op.nested ? op.nested->width : op.image.width;
                const int h = op.nested ? op.nested->height : op.image.height;
                raw.rect = {0, 0, w, h};
                DrawPlan local;
                local.time_ns = plan.time_ns;
                local.width = w;
                local.height = h;
                local.ops.push_back(std::move(raw));
                local.filters = op.filters;
                input = scene(local, true, depth + 1, inherited, error);
                if (!input) return nil;
            } else if (op.colour) {
                const auto& c = *op.colour;
                p.colour = {static_cast<float>(c.r), static_cast<float>(c.g),
                            static_cast<float>(c.b), static_cast<float>(c.a)};
            } else if (op.nested) {
                // A letterboxed frame's nested draw shows the same immutable frame.
                input = scene(*op.nested, true, depth + 1, owner, error);
                if (!input) return nil;
            } else {
                const int ready = host_image();
                if (ready < 0) return nil;
                if (!ready) continue;
                input = op.device_image ? import_surface(op, error) :
                        op.yuv ? convert_yuv(op, error) : source(op, owner, error);
                if (!input) return nil;
            }
            encoder = this->encoder(error);
            if (!encoder) return nil;
            [encoder setTexture:target atIndex:0];
            // A solid still binds a valid read texture; it is never sampled by the shader.
            [encoder setTexture:input ? input : target atIndex:1];
            [encoder setBytes:&p length:sizeof(p) atIndex:0];
            // The 32-bit axis mapping is exact while rect extent * source extent fits in 32 bits.
            const auto fits = [](std::int64_t dest, std::int64_t src) {
                return dest * src < (std::int64_t{1} << 32);
            };
            const std::int64_t sw = input ? static_cast<std::int64_t>(input.width) : 1;
            const std::int64_t sh = input ? static_cast<std::int64_t>(input.height) : 1;
            const bool narrow = fits(dw, sw) && fits(dh, sh) && fits(dw, sh) && fits(dh, sw);
            dispatch(encoder, narrow ? composite : composite_wide, x1 - x0, y1 - y0);
        }
        id<MTLTexture> result = target;
        for (const auto& effect : plan.filters) {
            const auto* info = filter_info(effect.type);
            if (!effect.enabled || (info && info->audio)) continue;
            const auto f = resolve_filter(effect, static_cast<int>(result.width),
                                          static_cast<int>(result.height), plan.time_ns);
            if (f.kind == 0) continue;
            if (f.kind == 13) {
                if (f.values[0] > 0 && !(result = delayed(result, f, error))) return nil;
                continue;
            }
            if ((f.kind == 8 || f.kind == 9) && !f.auxiliary) continue;
            if (!(result = filter_pass(result, f, 0, error))) return nil;
        }
        return result;
    }
    // Linear output: readback is a row memcpy instead of a detiling getBytes.
    id<MTLTexture> convert(id<MTLTexture> source, int w, int h, std::string& error) {
        if (output_cursor == outputs.size()) outputs.emplace_back();
        auto& slot = outputs[output_cursor++];
        id<MTLTexture> target = linear(slot, static_cast<NSUInteger>(w), static_cast<NSUInteger>(h),
            MTLPixelFormatRGBA8Unorm, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite) ? slot.texture : nil;
        if (!target) error = "Cannot allocate Metal output texture";
        auto encoder = target ? this->encoder(error) : nil;
        if (!encoder) return nil;
        [encoder setTexture:target atIndex:0];
        [encoder setTexture:source atIndex:1];
        dispatch(encoder, output, w, h);
        return target;
    }
};
MetalCompositor::MetalCompositor() : state_(std::make_unique<State>()) {}
MetalCompositor::~MetalCompositor() = default;

std::unique_ptr<MetalCompositor> MetalCompositor::create(std::string& error) {
    error.clear();
    @autoreleasepool {
        auto result = std::unique_ptr<MetalCompositor>(new MetalCompositor());
        auto& s = *result->state_;
        s.device = MTLCreateSystemDefaultDevice();
        if (!s.device || !s.device.hasUnifiedMemory || s.device.readWriteTextureSupport < MTLReadWriteTextureTier2) {
            error = "Metal composition requires a unified-memory GPU with read/write texture support";
            return {};
        }
        s.queue = [s.device newCommandQueue];
        NSError* why = nil;
        auto options = [MTLCompileOptions new];
        options.languageVersion = MTLLanguageVersion2_4;
        auto library = [s.device newLibraryWithSource:[NSString stringWithUTF8String:shader]
                                             options:options error:&why];
        if (!library || !s.queue) { error = message(why); return {}; }
        for (const bool wide : {false, true}) {
            auto constants = [MTLFunctionConstantValues new];
            [constants setConstantValue:&wide type:MTLDataTypeBool atIndex:0];
            auto function = [library newFunctionWithName:@"composite" constantValues:constants error:&why];
            auto& pipeline = wide ? s.composite_wide : s.composite;
            pipeline = function ? [s.device newComputePipelineStateWithFunction:function error:&why] : nil;
            if (!pipeline) { error = message(why); return {}; }
        }
        for (const auto& [name, pipeline] : {
                 std::pair{"clear_canvas", &s.clear},
                 std::pair{"output_rgba", &s.output}, std::pair{"output_nv12", &s.nv12},
                 std::pair{"filter", &s.filter}, std::pair{"yuv_rgba", &s.yuv},
                 std::pair{"nv12_rgba", &s.surface_nv12}}) {
            auto function = [library newFunctionWithName:[NSString stringWithUTF8String:name]];
            *pipeline = [s.device newComputePipelineStateWithFunction:function error:&why];
            if (!*pipeline) { error = message(why); return {}; }
        }
        lc::info("Metal composite: {}", s.device.name.UTF8String);
        return result;
    }
}

bool MetalCompositor::supports(const DrawPlan& plan) {
    // Device images are capture IOSurfaces (NV12), imported in place.
    for (const auto& op : plan.ops)
        if ((op.device_image && op.yuv != 3) || (op.nested && !supports(*op.nested))) return false;
    return true;
}

std::optional<Picture> MetalCompositor::render(const DrawPlan& plan, std::uint32_t max_edge,
                                               std::string& error, Picture* full_output,
                                               std::array<std::uint32_t, 2> nv12_size) {
    error.clear();
    @autoreleasepool {
        if (!supports(plan)) { error = "This scene has a device image Metal cannot import"; return {}; }
        Picture picture;
        picture.width = plan.width; picture.height = plan.height;
        picture.status = plan.status; picture.gaps = plan.gaps;
        if (plan.status == PictureStatus::Unsupported) {
            if (full_output) *full_output = picture;
            return picture;
        }
        auto& s = *state_;
        s.cursor = s.bytes = s.upload_cursor = s.output_cursor = s.yuv_cursor = 0;
        s.gaps.clear();
        s.recycled.insert(s.recycled.end(), s.retired.begin(), s.retired.end());
        s.retired.clear();
        if (s.recycled.size() > 8) s.recycled.erase(s.recycled.begin(), s.recycled.end() - 8);
        for (auto& entry : s.kept) entry.used = false;
        std::erase_if(s.histories, [&](const auto& item) {
            return plan.time_ns > item.second.last && plan.time_ns - item.second.last > 21000000000ULL;
        });
        s.command = [s.queue commandBuffer];
        if (!s.command) { error = "Cannot create Metal command buffer"; return {}; }
        // Abandoned frames must not leave an open encoder on the next command buffer.
        struct Finish {
            State& s;
            ~Finish() { s.end_compute(); s.command = nil; s.release_imported(); }
        } finish{s};
        auto canvas = s.scene(plan, false, 0, {}, error);
        if (!canvas) return {};
        const int edge = std::max(plan.width, plan.height);
        const auto limit = max_edge ? std::min(max_edge, static_cast<std::uint32_t>(edge)) :
                                      static_cast<std::uint32_t>(edge);
        const int w = std::max(1, static_cast<int>(static_cast<std::int64_t>(plan.width) * limit / edge));
        const int h = std::max(1, static_cast<int>(static_cast<std::int64_t>(plan.height) * limit / edge));
        auto preview = s.convert(canvas, w, h, error);
        if (!preview) return {};
        id<MTLTexture> full = nil;
        std::shared_ptr<NativeFrame> native;
        if (full_output && nv12_size[0] && nv12_size[1]) {
            if (nv12_size[0] <= kMaxPreviewEdge && nv12_size[1] <= kMaxPreviewEdge)
                native = s.native_frame(static_cast<int>(nv12_size[0]), static_cast<int>(nv12_size[1]));
            if (native) {
                auto encoder = s.encoder(error);
                if (!encoder) return {};
                [encoder setTexture:CVMetalTextureGetTexture(native->luma) atIndex:0];
                [encoder setTexture:CVMetalTextureGetTexture(native->chroma) atIndex:1];
                [encoder setTexture:canvas atIndex:2];
                dispatch(encoder, s.nv12, nv12_size[0] / 2, nv12_size[1] / 2);
            } else if (!s.nv12_notice) {
                lc::info("Metal NV12 surface unavailable; using host recording frames");
                s.nv12_notice = true;
            }
        }
        if (full_output && !native) {
            full = w == plan.width && h == plan.height ? preview :
                s.convert(canvas, plan.width, plan.height, error);
            if (!full) return {};
        }
        s.end_compute();
        auto command = s.command;
        [command commit];
        [command waitUntilCompleted];
        if (command.status != MTLCommandBufferStatusCompleted) {
            error = message(command.error); return {};
        }
        std::erase_if(s.kept, [&](auto& entry) {
            if (entry.used) return false;
            s.kept_bytes -= static_cast<std::size_t>(entry.upload.texture.width) *
                            entry.upload.texture.height * 4;
            if (s.spares.size() < 4) s.spares.push_back(std::move(entry.upload));
            return true;
        });
        for (const auto& gap : s.gaps)
            if (std::ranges::none_of(picture.gaps, [&](const auto& existing) {
                    return existing.node == gap.node && existing.reason == gap.reason;
                })) picture.gaps.push_back(gap);
        if (!s.gaps.empty()) picture.status = PictureStatus::Partial;
        const auto read = [&](id<MTLTexture> image) {
            Picture out = picture;
            out.width = static_cast<int>(image.width); out.height = static_cast<int>(image.height);
            out.stride = static_cast<std::uint32_t>(out.width) * 4;
            out.pixels.resize(static_cast<std::size_t>(out.stride) * image.height);
            const auto* from = static_cast<const std::uint8_t*>(image.buffer.contents) + image.bufferOffset;
            const auto row = image.bufferBytesPerRow;
            if (row == out.stride) std::memcpy(out.pixels.data(), from, out.pixels.size());
            else for (NSUInteger y = 0; y < image.height; ++y)
                std::memcpy(out.pixels.data() + y * out.stride, from + y * row, out.stride);
            return out;
        };
        auto out = read(preview);
        if (full_output) {
            if (native) {
                *full_output = picture;
                full_output->apple_nv12 = std::shared_ptr<__CVBuffer>(native, native->buffer);
            } else *full_output = full == preview ? out : read(full);
        }
        s.textures.resize(s.cursor);
        s.uploads.resize(s.upload_cursor);
        s.outputs.resize(s.output_cursor);
        s.yuv_buffers.resize(s.yuv_cursor);
        return out;
    }
}
} // namespace lcomp

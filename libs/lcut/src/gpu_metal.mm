// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lcut/gpu.hpp"

#include "gpu_math.hpp"

#include <lcomp/composite.hpp>
#include <lcomp/filters.hpp>
#include <lcore/log.hpp>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <format>
#include <list>
#include <map>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>

namespace lcut {
namespace {

using K = ldoc::TransitionKind;
using M = ldoc::BlendMode;
// The shaders are written against these.
static_assert(int(M::Darken) == 2 && int(M::Luminosity) == 24);
static_assert(int(K::DipToBlack) == 2 && int(K::DipToWhite) == 5 && int(K::WipeRight) == 6 &&
              int(K::Iris) == 10 && int(K::ClockWipe) == 11);

/// shaders/cut_*.comp, and lrhi's filter.comp in the delivered gamma, line for line.
constexpr auto kShaders = R"metal(
#include <metal_stdlib>
using namespace metal;
using Read = texture2d<float, access::read>;
using Write = texture2d<float, access::write>;

int2 size_of(Read t) { return int2(t.get_width(), t.get_height()); }
float4 fetch(Read t, int2 at) { return t.read(uint2(at)); }

kernel void cut_clear(Write target [[texture(0)]], constant float4& colour [[buffer(0)]],
                      uint2 gid [[thread_position_in_grid]]) {
    if (gid.x < target.get_width() && gid.y < target.get_height()) target.write(colour, gid);
}

// ---- cut_yuv.comp

struct Yuv {
    int4 size;
    int4 how;      // and in the last, 256: one plane of A, Y, U and V; 512: U and V in one plane
    float4 scale;
    float4 matrix;
};

float4 taken(Read plane, float2 at, float2 n, constant Yuv& p) {
    float2 turned = (p.how.x % 2) != 0 ? float2(p.size.yx) : float2(p.size.xy);
    float2 reach = max(float2(1), n / turned);
    float2 centre = at * n - 0.5f;
    int2 lo = int2(ceil(centre - reach)), hi = int2(floor(centre + reach));
    int2 last = int2(n) - 1;
    if (all(reach == 1)) {
        // The same sum when nothing is made smaller, without looking for what is in reach.
        int2 i = int2(floor(centre));
        float2 w = centre - float2(i);
        return mix(mix(fetch(plane, clamp(i, int2(0), last)),
                       fetch(plane, clamp(i + int2(1, 0), int2(0), last)), w.x),
                   mix(fetch(plane, clamp(i + int2(0, 1), int2(0), last)),
                       fetch(plane, clamp(i + int2(1, 1), int2(0), last)), w.x), w.y);
    }
    float4 sum = float4(0);
    float total = 0;
    for (int y = lo.y; y <= hi.y; ++y) {
        float wy = 1 - abs(float(y) - centre.y) / reach.y;
        if (wy <= 0) continue;
        for (int x = lo.x; x <= hi.x; ++x) {
            float w = wy * (1 - abs(float(x) - centre.x) / reach.x);
            if (w <= 0) continue;
            sum += w * fetch(plane, clamp(int2(x, y), int2(0), last));
            total += w;
        }
    }
    return sum / total;
}

kernel void cut_yuv(Write target [[texture(0)]], Read luma [[texture(1)]],
                    Read first [[texture(2)]], Read second [[texture(3)]],
                    constant Yuv& p [[buffer(0)]], uint2 gid [[thread_position_in_grid]]) {
    int2 pos = int2(gid);
    if (any(pos >= p.size.xy)) return;
    float2 q = (float2(pos) + 0.5f) / float2(p.size.xy);
    float2 at = p.how.x == 1 ? float2(q.y, 1 - q.x)
              : p.how.x == 2 ? 1 - q
              : p.how.x == 3 ? float2(1 - q.y, q.x) : q;
    float2 full = float2(p.size.zw);
    float alpha = 1;
    float3 yuv;
    if (p.how.w & 256) {
        float4 s = taken(luma, at, full, p);
        yuv = float3(s.g, s[p.how.y], s[p.how.z]);
        alpha = s.r;
    } else {
        int2 by = int2(1) << int2(p.how.w & 15, p.how.w >> 4 & 15);
        float2 part = float2((p.size.zw + by - 1) / by);
        float4 u = taken(first, at, part, p);
        float4 v = p.how.w & 512 ? u : taken(second, at, part, p);
        yuv = float3(taken(luma, at, full, p).r, u[p.how.y], v[p.how.z]);
    }
    float y = yuv.x * p.scale.x + p.scale.y;
    float u = yuv.y * p.scale.z + p.scale.w;
    float v = yuv.z * p.scale.z + p.scale.w;
    target.write(float4(clamp(float3(y + p.matrix.x * v, y + p.matrix.y * u + p.matrix.z * v,
                                     y + p.matrix.w * u), 0.f, 1.f) * alpha, alpha), gid);
}

// ---- cut_place.comp

struct Place {
    int4 rect;
    float4 back;
    float4 edges;
    float4 more;
    float2 size;
    int mode;
};

float lum(float3 c) { return dot(c, float3(0.3f, 0.59f, 0.11f)); }
float low(float3 c) { return min(c.r, min(c.g, c.b)); }
float high(float3 c) { return max(c.r, max(c.g, c.b)); }
float3 with_lum(float3 c, float l) {
    c += l - lum(c);
    float n = low(c), x = high(c);
    if (n < 0 && l != n) c = l + (c - l) * l / (l - n);
    if (x > 1 && x != l) c = l + (c - l) * (1 - l) / (x - l);
    return c;
}
float3 with_sat(float3 c, float s) {
    float n = low(c), r = high(c) - n;
    return r > 0 ? (c - n) / r * s : float3(0);
}
float burn(float x, float y) { return x >= 1 ? 1.f : y <= 0 ? 0.f : 1 - min(1.f, (1 - x) / y); }
float dodge(float x, float y) { return x <= 0 ? 0.f : y >= 1 ? 1.f : min(1.f, x / (1 - y)); }
float mixed(int mode, float b, float s) {
    switch (mode) {
    case 2: return min(b, s);
    case 3: return b * s;
    case 4: return burn(b, s);
    case 5: return max(0.f, b + s - 1);
    case 6: return max(b, s);
    case 7: return b + s - b * s;
    case 8: return dodge(b, s);
    case 9: return min(1.f, b + s);
    case 10: return b < 0.5f ? 2 * b * s : 1 - 2 * (1 - b) * (1 - s);
    case 11: return s < 0.5f ? b - (1 - 2 * s) * b * (1 - b)
                             : b + (2 * s - 1) * ((b < 0.25f ? ((16 * b - 12) * b + 4) * b : sqrt(b)) - b);
    case 12: return s < 0.5f ? 2 * b * s : 1 - 2 * (1 - b) * (1 - s);
    case 13: return s < 0.5f ? burn(b, 2 * s) : dodge(b, 2 * (s - 0.5f));
    case 14: return clamp(b + 2 * s - 1, 0.f, 1.f);
    case 15: return s < 0.5f ? min(b, 2 * s) : max(b, 2 * (s - 0.5f));
    case 16: return b + s >= 1 - 1e-5f ? 1.f : 0.f;
    case 17: return abs(b - s);
    case 18: return b + s - 2 * b * s;
    case 19: return max(0.f, b - s);
    case 20: return s <= 0 ? 1.f : min(1.f, b / s);
    default: return s;
    }
}
float3 made(int mode, float3 under, float3 top) {
    if (mode == 21) return with_lum(with_sat(top, high(under) - low(under)), lum(under));
    if (mode == 22) return with_lum(with_sat(under, high(top) - low(top)), lum(under));
    if (mode == 23) return with_lum(top, lum(under));
    if (mode == 24) return with_lum(under, lum(top));
    return float3(mixed(mode, under.r, top.r), mixed(mode, under.g, top.g),
                  mixed(mode, under.b, top.b));
}

kernel void cut_place(texture2d<float, access::read_write> canvas [[texture(0)]],
                      Read picture [[texture(1)]], constant Place& p [[buffer(0)]],
                      uint2 gid [[thread_position_in_grid]]) {
    int2 pos = int2(gid) + p.rect.xy;
    if (any(pos >= p.rect.zw)) return;
    float2 r = float2(pos) + 0.5f - p.more.xy;
    float2 at = float2(p.back.x * r.x + p.back.y * r.y, p.back.z * r.x + p.back.w * r.y);
    float2 edge = min(at - p.edges.xy, p.edges.zw - at);
    if (any(edge * p.size <= float2(-0.5f))) return;
    float2 cover = min(float2(1), edge * p.size + 0.5f);
    if (p.more.w > 0) cover *= clamp(edge / p.more.w, 0.f, 1.f);
    float a = p.more.z * cover.x * cover.y;
    if (a <= 0) return;
    float2 f = at - 0.5f;
    int2 i = int2(floor(f + 1.0f / 1024.0f)), last = size_of(picture) - 1;
    float2 w = max(float2(0), floor((f - float2(i)) * 256 + 1.0f / 16.0f) / 256);
    float4 s = mix(mix(fetch(picture, clamp(i, int2(0), last)),
                       fetch(picture, clamp(i + int2(1, 0), int2(0), last)), w.x),
                   mix(fetch(picture, clamp(i + int2(0, 1), int2(0), last)),
                       fetch(picture, clamp(i + int2(1, 1), int2(0), last)), w.x), w.y);
    if (p.mode == 0) {
        a = floor(a + 0.5f) / 256;
        if (a <= 0) return;
        float4 d = a >= 1 && s.a >= 1 ? float4(0) : canvas.read(uint2(pos));
        canvas.write(s * a + d * (1 - s.a * a), uint2(pos));
        return;
    }
    float sa = s.a * a / 256;
    if (sa <= 0) return;
    float4 d = canvas.read(uint2(pos));
    float3 top = min(float3(1), s.rgb / s.a);
    float3 under = d.a > 0 ? min(float3(1), d.rgb / d.a) : float3(0);
    float3 c = sa * (1 - d.a) * top + sa * d.a * made(p.mode, under, top) + (1 - sa) * d.a * under;
    canvas.write(clamp(float4(c, sa + d.a * (1 - sa)), 0.f, 1.f), uint2(pos));
}

// ---- cut_transition.comp

struct Between {
    int kind;
    float t;
};

kernel void cut_transition(Write target [[texture(0)]], Read before [[texture(1)]],
                           Read after [[texture(2)]], constant Between& p [[buffer(0)]],
                           uint2 gid [[thread_position_in_grid]]) {
    int2 pos = int2(gid), n = int2(target.get_width(), target.get_height());
    if (any(pos >= n)) return;
    float2 at = float2(pos) + 0.5f, size = float2(n), c = at - size / 2;
    float4 a = before.read(gid), b = after.read(gid);
    float t = p.t, share = t;
    switch (p.kind) {
    case 2: case 5: {
        float m = floor(abs(t - 0.5f) * 2 * 256) / 256;
        target.write(mix(float4(float3(p.kind == 5 ? 1 : 0), 1), t < 0.5f ? a : b, m), gid);
        return;
    }
    case 6: share = t * (size.x + 1) - at.x + 0.5f; break;
    case 7: share = at.x - (1 - t) * (size.x + 1) + 0.5f; break;
    case 8: share = t * (size.y + 1) - at.y + 0.5f; break;
    case 9: share = at.y - (1 - t) * (size.y + 1) + 0.5f; break;
    case 10: share = length(size) / 2 * t - length(c) + 0.5f; break;
    case 11: {
        const float round = 6.283185307179586f;
        float turn = all(c == float2(0)) ? 0.f : atan2(c.x, -c.y) / round;
        share = (t - (turn < 0 ? turn + 1 : turn)) * round * length(c) + 0.5f;
        break;
    }
    default: break;
    }
    target.write(mix(a, b, floor(clamp(share, 0.f, 1.f) * 256) / 256), gid);
}

// ---- cut_wire.comp

constant float3 k = float3(0.2126f, 0.7152f, 0.0722f);
float2 colour(float3 c) {
    float y = dot(c, k);
    return 128 + 224 * float2((c.b - y) / (2 * (1 - k.b)), (c.r - y) / (2 * (1 - k.r)));
}
float grey(float3 c) { return 16 + 219 * dot(c, k); }
uint word(float4 v) {
    uint4 b = uint4(clamp(v, 0.f, 255.f) + 0.5f);
    return b.x | b.y << 8 | b.z << 16 | b.w << 24;
}
uint pair(float2 v) {
    uint2 b = uint2(clamp(v * 4, 0.f, 1023.f) + 0.5f);
    return b.x | b.y << 16;
}

kernel void cut_wire(Read picture [[texture(1)]], constant int4& info [[buffer(0)]],
                     device uint* data [[buffer(1)]], uint2 gid [[thread_position_in_grid]]) {
    uint w = info.x, h = info.y, row = info.z;
    uint x = gid.x * 4;
    const auto at = [&](uint ax, uint ay) {
        return fetch(picture, min(int2(ax, ay), info.xy - 1)).rgb;
    };
    if (info.w == 1) {
        uint y = gid.y;
        if (x >= w || y >= h) return;
        float3 a = at(x, y), b = at(x + 1, y), c = at(x + 2, y), d = at(x + 3, y);
        data[(y * row >> 2) + (x >> 1)] = pair(float2(grey(a), grey(b)));
        data[(y * row >> 2) + (x >> 1) + 1] = pair(float2(grey(c), grey(d)));
        float2 l = colour((a + b) / 2), r = colour((c + d) / 2);
        uint half_row = row / 2;
        data[(h * row + y * half_row + x) >> 2] = pair(float2(l.x, r.x));
        data[(h * row + h * half_row + y * half_row + x) >> 2] = pair(float2(l.y, r.y));
        return;
    }
    uint y = gid.y * 2;
    if (x >= w || y >= h) return;
    float3 c[8];
    for (uint i = 0; i < 8; ++i) c[i] = at(x + i % 4, y + i / 4);
    for (uint r = 0; r < 2 && y + r < h; ++r)
        data[((y + r) * row + x) >> 2] =
            word(float4(grey(c[r * 4]), grey(c[r * 4 + 1]), grey(c[r * 4 + 2]), grey(c[r * 4 + 3])));
    data[(h * row + y / 2 * row + x) >> 2] = word(float4(colour((c[0] + c[1] + c[4] + c[5]) / 4),
                                                         colour((c[2] + c[3] + c[6] + c[7]) / 4)));
}

// ---- filter.comp, with kGamma

struct Filter {
    int4 info;
    float4 p[4];
};

float3 srgb(float3 c) {
    c = max(c, float3(0));
    return select(1.055f * pow(c, float3(1.f / 2.4f)) - 0.055f, c * 12.92f, c <= float3(0.0031308f));
}
float4 read_pixel(Read source, int2 pos) {
    float4 c = fetch(source, clamp(pos, int2(0), size_of(source) - 1));
    c.rgb = c.a > 0 ? c.rgb / c.a : float3(0);
    return c;
}
float weight(float d, float ratio, int mode) {
    d = abs(d);
    if (mode == 4) return max(0.f, min(d + .5f, ratio * .5f) - max(d - .5f, -ratio * .5f));
    if (mode == 1) return max(0.f, 1 - d);
    if (mode == 2) return d < 1 ? (1.5f * d - 2.5f) * d * d + 1 : d < 2 ? ((-.5f * d + 2.5f) * d - 4) * d + 2 : 0;
    if (d < 1e-6f) return 1.f;
    float v = M_PI_F * d;
    return d < 3 ? sin(v) * sin(v / 3) / (v * v / 3) : 0;
}

kernel void cut_filter(Write target [[texture(0)]], Read source [[texture(1)]],
                       Read auxiliary [[texture(2)]], constant Filter& f [[buffer(0)]],
                       uint2 gid [[thread_position_in_grid]]) {
    int2 pos = int2(gid), size = int2(target.get_width(), target.get_height());
    if (any(pos >= size)) return;
    int kind = f.info.x;
    const float3 weights = float3(.2126f, .7152f, .0722f);
    float4 a = f.p[0], b = f.p[1], mask = float4(0);
    int2 n = size_of(source);
    if (kind == 3 && int(a.x) == 1) {
        float2 center = (float2(pos) + .5f) * float2(n) / float2(size) - .5f;
        int2 lo = int2(floor(center));
        float2 t = fract(center);
        float4 c00 = read_pixel(source, lo), c10 = read_pixel(source, lo + int2(1, 0));
        float4 c01 = read_pixel(source, lo + int2(0, 1)), c11 = read_pixel(source, lo + int2(1, 1));
        c00.rgb *= c00.a; c10.rgb *= c10.a; c01.rgb *= c01.a; c11.rgb *= c11.a;
        float4 c = mix(mix(c00, c10, t.x), mix(c01, c11, t.x), t.y);
        if (c.a == 0) { target.write(float4(0), gid); return; }
        c.rgb = (c.a > 1e-6f ? c.rgb / c.a : float3(0)) * c.a;
        target.write(c, gid);
        return;
    }
    if (kind == 8) {
        float2 m = float2(size_of(auxiliary)), uv = (float2(pos) + .5f) / float2(size);
        if (a.z == 0) {
            float scale = min(float(size.x) / m.x, float(size.y) / m.y);
            uv = (uv - .5f) * float2(size) / (m * scale) + .5f;
        }
        mask = fetch(auxiliary, clamp(int2(uv * m), int2(0), int2(m) - 1));
        if (a.y < 2 && all(float3(a.w, b.xy) == float3(1))) {
            float alpha = (a.y == 0 ? dot(mask.rgb, float3(1.f / 3)) : mask.a) * a.x;
            target.write(fetch(source, min(pos, n - 1)) * alpha, gid);
            return;
        }
    }
    float4 c = read_pixel(source, pos);
    if (kind == 2) {
        int2 uv = pos + int2(a.xy);
        c = any(uv < 0) || any(uv >= n) ? float4(0) : read_pixel(source, uv);
    } else if (kind == 3) {
        float2 ratio = float2(n) / float2(size);
        int mode = int(a.x);
        if (mode == 0) c = read_pixel(source, int2(float2(pos) * ratio));
        else {
            float2 center = (float2(pos) + .5f) * ratio - .5f;
            float2 radius = mode == 4 ? ratio * .5f + .5f : float2(mode == 3 ? 3 : mode == 2 ? 2 : 1);
            int2 lo = int2(ceil(center - radius)), hi = int2(floor(center + radius));
            c = float4(0);
            float total = 0;
            for (int y = lo.y; y <= hi.y; ++y) for (int x = lo.x; x <= hi.x; ++x) {
                float w = weight(float(x) - center.x, ratio.x, mode) * weight(float(y) - center.y, ratio.y, mode);
                float4 texel = read_pixel(source, int2(x, y));
                texel.rgb *= texel.a;
                c += texel * w;
                total += w;
            }
            c.rgb = c.a > 1e-6f ? c.rgb / c.a : float3(0);
            c.a /= total;
        }
    } else if (kind == 1) {
        c.rgb = (pow(max(c.rgb, float3(0)), float3(a.x)) - 0.5f) * a.y + 0.5f + a.z;
        float l = dot(c.rgb, weights);
        c.rgb = mix(float3(l), c.rgb, a.w);
        float co = cos(b.x), si = sin(b.x), sum = (c.r + c.g + c.b) * (1 - co) / 3;
        c.rgb = c.rgb * co + (c.brg - c.gbr) * si / sqrt(3.f) + sum;
        c.a *= b.y;
        c.rgb = c.rgb * float3(b.zw, f.p[2].x) + f.p[2].yzw;
    } else if (kind == 4 || kind == 5) {
        float3 diff = c.rgb - a.rgb;
        float d = kind == 4 ? length(diff)
                            : length(float2(dot(diff, float3(-.168736f, -.331264f, .5f)),
                                            dot(diff, float3(.5f, -.418688f, -.081312f))));
        float base = d - a.w;
        c.a *= pow(clamp(base / b.x, 0.f, 1.f), 1.5f);
        if (kind == 5) c.rgb = mix(float3(dot(c.rgb, weights)), c.rgb, pow(clamp(base / b.y, 0.f, 1.f), 1.5f));
        c.a *= b.z;
        c.rgb = pow(max((c.rgb - .5f) * b.w + .5f + f.p[2].x, float3(0)), float3(f.p[2].y));
    } else if (kind == 6) {
        float l = dot(c.rgb, weights);
        c.a *= (a.z > 0 ? clamp((l - a.x) / a.z, 0.f, 1.f) : float(l >= a.x)) *
               (a.w > 0 ? clamp((a.y - l) / a.w, 0.f, 1.f) : float(l <= a.y));
    } else if (kind == 7) {
        c.rgb += a.x * (4 * c.rgb - read_pixel(source, pos + int2(-1, 0)).rgb -
                        read_pixel(source, pos + int2(1, 0)).rgb -
                        read_pixel(source, pos + int2(0, -1)).rgb -
                        read_pixel(source, pos + int2(0, 1)).rgb);
    } else if (kind == 8) {
        c.rgb *= float3(a.w, b.xy);
        if (a.y < 2) c.a *= (a.y == 0 ? dot(mask.rgb, float3(1.f / 3)) : mask.a) * a.x;
        else c.rgb = mix(c.rgb, a.y == 2 ? c.rgb * mask.rgb : a.y == 3 ? c.rgb + mask.rgb : c.rgb - mask.rgb, a.x);
    } else if (kind == 9) {
        int m = int(a.x);
        float3 from = float3(a.zw, b.x);
        float3 coord = clamp((c.rgb - from) / (b.yzw - from), 0.f, 1.f) * float(m - 1);
        int3 lo = int3(coord), hi = min(lo + 1, int3(m - 1));
        float3 frac = fract(coord), result = float3(0);
        for (int corner = 0; corner < 8; ++corner) {
            int r = (corner & 1) != 0 ? hi.x : lo.x, g = (corner & 2) != 0 ? hi.y : lo.y,
                z = (corner & 4) != 0 ? hi.z : lo.z;
            float w = ((corner & 1) != 0 ? frac.x : 1 - frac.x) *
                      ((corner & 2) != 0 ? frac.y : 1 - frac.y) *
                      ((corner & 4) != 0 ? frac.z : 1 - frac.z);
            result += fetch(auxiliary, int2(z * m + r, g)).rgb * w;
        }
        c.rgb = mix(c.rgb, result, a.y);
    } else if (kind == 10) {
        int2 uv = pos - int2(a.xy);
        if (a.z > 0) uv = (uv % n + n) % n;
        c = any(uv < 0) || any(uv >= n) ? float4(0) : read_pixel(source, uv);
    } else if (kind == 11 || kind == 12) {
        float3 light;
        if (kind == 12) light = pow(max(c.rgb, float3(0)), float3(a.y)) * a.x;
        else {
            float3 nits;
            if (a.x == 0) {
                float3 v = pow(max(c.rgb, float3(0)), float3(1.f / 78.84375f));
                nits = 10000 * pow(max(v - .8359375f, float3(0)) / max(18.8515625f - 18.6875f * v, float3(1e-6f)),
                                   float3(1.f / .1593017578125f));
            } else if (a.x == 1)
                nits = select((exp((c.rgb - .55991073f) / .17883277f) + .28466892f) / 12, c.rgb * c.rgb / 3,
                              c.rgb <= float3(.5f)) * a.y;
            else nits = c.rgb * a.y;
            float3 v = nits / a.z;
            float white = a.y / a.z;
            light = v * (1 + v / (white * white)) / (1 + v);
        }
        c.rgb = srgb(light);
    }
    c = clamp(c, 0.f, 1.f);
    c.rgb *= c.a;
    target.write(c, gid);
}
)metal";

constexpr MTLPixelFormat kColour = MTLPixelFormatRGBA8Unorm;
constexpr MTLPixelFormat kWorked = MTLPixelFormatRGBA16Float;
/// Pictures kept for the next of their size. Asking for new memory takes milliseconds.
constexpr std::size_t kSpare = 192ULL * 1024 * 1024;
/// Decoded frames waiting to be converted. Each is held until it is, and one can be 25 MB.
constexpr int kFrames = 16;
/// The biggest side a texture can have. Metal ends the program over a bigger one.
constexpr int kMost = 16384;
/// Threads to a group, both ways, but for the wire's.
constexpr int kGroup = 16;

std::string why(NSError* error, const char* otherwise) {
    return error ? error.localizedDescription.UTF8String : otherwise;
}

struct Surface {
    id<MTLTexture> texture = nil;
    std::size_t size = 0;
    Gpu::Shared shared;
};

using SurfacePtr = std::shared_ptr<Surface>;

/// The card, FFmpeg's device on it, and the pictures there are to use again.
struct Card : std::enable_shared_from_this<Card> {
    AVBufferRef* ref = nullptr;
    id<MTLDevice> device = nil;
    id<MTLLibrary> library = nil;
    id<MTLComputePipelineState> clear = nil;
    id<MTLComputePipelineState> yuv = nil;
    id<MTLComputePipelineState> place = nil;
    id<MTLComputePipelineState> mix = nil;
    id<MTLComputePipelineState> wire = nil;
    id<MTLComputePipelineState> filter = nil;

    std::mutex mutex;
    std::list<std::unique_ptr<Surface>> spare;
    std::size_t spare_bytes = 0;
    std::uint64_t ids = 0;

    static std::shared_ptr<Card> open() {
        static std::mutex one;
        static std::weak_ptr<Card> known;
        const std::scoped_lock lock(one);
        if (auto card = known.lock())
            return card;
        auto card = std::make_shared<Card>();
        card->init();
        known = card;
        return card;
    }

    void init() {
        device = MTLCreateSystemDefaultDevice();
        // Shared memory is what lets a picture be sent and fetched without a copy on the way, and
        // tier 2 is what lets a shader read the RGBA8 it is writing.
        if (!device || !device.hasUnifiedMemory ||
            device.readWriteTextureSupport < MTLReadWriteTextureTier2)
            throw std::runtime_error("no Metal device with shared memory and read-write textures");
        if (av_hwdevice_ctx_create(&ref, AV_HWDEVICE_TYPE_VIDEOTOOLBOX, nullptr, nullptr, 0) < 0)
            throw std::runtime_error("no VideoToolbox device for video");
        MTLCompileOptions* options = [MTLCompileOptions new];
        // The processor makes these pictures too, and they have to be the same ones.
        if (@available(macOS 15.0, *)) {
            options.mathMode = MTLMathModeSafe;
        } else {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            options.fastMathEnabled = NO;
#pragma clang diagnostic pop
        }
        NSError* error = nil;
        library = [device newLibraryWithSource:@(kShaders) options:options error:&error];
        if (!library)
            throw std::runtime_error(why(error, "shaders"));
        clear = pipeline(@"cut_clear");
        yuv = pipeline(@"cut_yuv");
        place = pipeline(@"cut_place");
        mix = pipeline(@"cut_transition");
        wire = pipeline(@"cut_wire");
        filter = pipeline(@"cut_filter");
        lc::info("Timeline pictures: {}", device.name.UTF8String);
    }

    ~Card() { av_buffer_unref(&ref); }

    id<MTLComputePipelineState> pipeline(NSString* name) const {
        NSError* error = nil;
        id<MTLFunction> function = [library newFunctionWithName:name];
        id<MTLComputePipelineState> made =
            function ? [device newComputePipelineStateWithFunction:function error:&error] : nil;
        if (!made || made.maxTotalThreadsPerThreadgroup < NSUInteger(kGroup * kGroup))
            throw std::runtime_error(why(error, "pipeline"));
        return made;
    }

    std::unique_ptr<Surface> make(int w, int h, MTLPixelFormat format) const {
        if (w <= 0 || h <= 0 || w > kMost || h > kMost)
            throw std::runtime_error(std::format("a picture of {} by {}", w, h));
        MTLTextureDescriptor* d =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                               width:NSUInteger(w)
                                                              height:NSUInteger(h)
                                                           mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        // Planes are only ever sent and read.
        d.usage = format == kColour || format == kWorked
                      ? MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite
                      : MTLTextureUsageShaderRead;
        auto s = std::make_unique<Surface>();
        s->texture = [device newTextureWithDescriptor:d];
        if (!s->texture)
            throw std::runtime_error("no memory for a picture");
        s->size = s->texture.allocatedSize;
        s->shared.handle = (__bridge void*)s->texture;
        s->shared.width = w;
        s->shared.height = h;
        s->shared.size = s->size;
        return s;
    }

    SurfacePtr take(int w, int h, MTLPixelFormat format) {
        std::unique_ptr<Surface> s;
        {
            const std::scoped_lock lock(mutex);
            const auto it = std::ranges::find_if(spare, [&](const auto& x) {
                return x->texture.pixelFormat == format && x->shared.width == w &&
                       x->shared.height == h;
            });
            if (it != spare.end()) {
                s = std::move(*it);
                spare.erase(it);
                spare_bytes -= s->size;
            }
        }
        if (!s) {
            s = make(w, h, format);
            const std::scoped_lock lock(mutex);
            s->shared.id = ++ids;
        }
        return {s.release(), [card = shared_from_this()](Surface* p) { card->give(p); }};
    }

    void let_go() {
        std::list<std::unique_ptr<Surface>> gone;
        const std::scoped_lock lock(mutex);
        gone.swap(spare);
        spare_bytes = 0;
    }

    void give(Surface* p) {
        std::list<std::unique_ptr<Surface>> gone;
        const std::scoped_lock lock(mutex);
        spare_bytes += p->size;
        spare.emplace_front(p);
        while (spare_bytes > kSpare && spare.size() > 1) {
            spare_bytes -= spare.back()->size;
            gone.splice(gone.end(), spare, std::prev(spare.end()));
        }
    }
};

} // namespace

struct Gpu::Impl {
    std::shared_ptr<Card> card;
    id<MTLCommandQueue> queue = nil;
    id<MTLCommandBuffer> cmd = nil;
    id<MTLComputeCommandEncoder> encoder = nil;
    CVMetalTextureCacheRef cache = nullptr;
    /// What the encoder is given is written here by the card.
    id<MTLBuffer> back = nil;
    /// In use by what has been written down, until the card has done it.
    std::vector<std::shared_ptr<const void>> busy;
    int frames = 0;
    /// Masks and colour tables, by the picture they were sent from.
    std::map<const void*, std::pair<std::weak_ptr<lcomp::Picture>, SurfacePtr>> tables;
    bool failed = false;

    explicit Impl(std::shared_ptr<Card> c) : card(std::move(c)) {
        queue = [card->device newCommandQueue];
        if (!queue || CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, card->device, nullptr,
                                                &cache) != kCVReturnSuccess)
            throw std::runtime_error("no command queue");
    }

    ~Impl() {
        @autoreleasepool {
            // Whatever was sent has been waited for; what was only written down is dropped.
            [encoder endEncoding];
            encoder = nil;
            cmd = nil;
            clear_up();
            tables.clear();
            CFRelease(cache);
            card->let_go();
        }
    }

    /// Everything written down here is done in order: the card sees to that for its own textures.
    id<MTLComputeCommandEncoder> recording() {
        if (!encoder) {
            cmd = [queue commandBuffer];
            encoder = [cmd computeCommandEncoder];
            if (!encoder)
                throw std::runtime_error("no command buffer");
        }
        return encoder;
    }

    /// A picture to write all of. What it had in it before is gone.
    SurfacePtr fresh(int w, int h, MTLPixelFormat format) {
        SurfacePtr s = card->take(w, h, format);
        busy.push_back(s);
        return s;
    }

    /// Nothing the card has yet to do uses a fresh one, so it can be filled in at once.
    SurfacePtr sent_up(const std::uint8_t* from, std::size_t stride, int w, int h,
                       MTLPixelFormat format) {
        SurfacePtr s = fresh(w, h, format);
        [s->texture replaceRegion:MTLRegionMake2D(0, 0, NSUInteger(w), NSUInteger(h))
                      mipmapLevel:0
                        withBytes:from
                      bytesPerRow:stride];
        return s;
    }

    SurfacePtr on_card(const Image& image) {
        if (!image.card) {
            if (image.px.empty())
                throw std::runtime_error("a picture with nothing in it");
            image.card =
                sent_up(image.px.data(), image.stride(), image.width, image.height, kColour);
        } else {
            busy.push_back(image.card);
        }
        return std::static_pointer_cast<Surface>(image.card);
    }

    /// The first texture is the one written, the rest are read.
    template <typename Push>
    void run(id<MTLComputePipelineState> pipeline, const Push& push,
             const std::array<id<MTLTexture>, 4>& textures, int across, int down,
             int group = kGroup) {
        if (across <= 0 || down <= 0)
            return;
        id<MTLComputeCommandEncoder> e = recording();
        [e setComputePipelineState:pipeline];
        for (NSUInteger i = 0; i < textures.size(); ++i)
            [e setTexture:textures[i] ? textures[i] : textures[1] atIndex:i];
        // A struct with a vector in it is a multiple of sixteen bytes to a shader.
        alignas(16) std::array<std::byte, (sizeof(Push) + 15) / 16 * 16> bytes{};
        std::memcpy(bytes.data(), &push, sizeof push);
        [e setBytes:bytes.data() length:bytes.size() atIndex:0];
        [e dispatchThreadgroups:MTLSizeMake(NSUInteger((across + group - 1) / group),
                                            NSUInteger((down + group - 1) / group), 1)
            threadsPerThreadgroup:MTLSizeMake(NSUInteger(group), NSUInteger(group), 1)];
    }

    void clear_up() {
        busy.clear();
        frames = 0;
        CVMetalTextureCacheFlush(cache, 0);
    }

    /// Hand over what is written down so far, and wait for it.
    void all_done() {
        if (encoder) {
            [encoder endEncoding];
            encoder = nil;
            id<MTLCommandBuffer> sent = std::exchange(cmd, nil);
            [sent commit];
            [sent waitUntilCompleted];
            if (sent.status != MTLCommandBufferStatusCompleted)
                throw std::runtime_error(why(sent.error, "the card did not finish"));
        }
        clear_up();
    }

    void place(const SurfacePtr& canvas, const SurfacePtr& picture, const Placement& where) {
        const auto push = place_push(canvas->shared.width, canvas->shared.height,
                                     picture->shared.width, picture->shared.height, where);
        if (push)
            run(card->place, *push, {canvas->texture, picture->texture},
                push->rect[2] - push->rect[0], push->rect[3] - push->rect[1]);
    }

    /// One plane of a decoder's picture, as the card has it. Nil when it cannot be looked at.
    id<MTLTexture> plane(CVPixelBufferRef buffer, std::size_t i, MTLPixelFormat format) {
        CVMetalTextureRef made = nullptr;
        if (CVMetalTextureCacheCreateTextureFromImage(
                kCFAllocatorDefault, cache, buffer, nullptr, format,
                CVPixelBufferGetWidthOfPlane(buffer, i), CVPixelBufferGetHeightOfPlane(buffer, i),
                i, &made) != kCVReturnSuccess ||
            !made)
            return nil;
        busy.emplace_back(made, [](const void* p) { CFRelease(p); });
        return CVMetalTextureGetTexture(made);
    }

    std::shared_ptr<Image> decoded(const AVFrame& f, int w, int h, int turns);
};

namespace {

Image as_image(const SurfacePtr& s, bool opaque) {
    Image out;
    out.width = s->shared.width;
    out.height = s->shared.height;
    out.opaque = opaque;
    out.card = s;
    return out;
}

std::shared_ptr<AVFrame> owned(AVFrame* frame) {
    return {frame, [](AVFrame* p) { av_frame_free(&p); }};
}

} // namespace

std::shared_ptr<Image> Gpu::Impl::decoded(const AVFrame& f, int w, int h, int turns) {
    const bool there = f.format == AV_PIX_FMT_VIDEOTOOLBOX;
    if (there && !f.hw_frames_ctx)
        return nullptr;
    const auto format = AVPixelFormat(
        there ? reinterpret_cast<const AVHWFramesContext*>(f.hw_frames_ctx->data)->sw_format
              : f.format);
    auto known = yuv_layout(format);
    // ProRes with an alpha channel, which the decoder gives as one plane of all four.
    const bool clear = there && format == AV_PIX_FMT_AYUV64LE;
    if (clear)
        known = YuvLayout{av_pix_fmt_desc_get(format), 2, true};
    if (!known || f.width > kMost || f.height > kMost)
        return nullptr;
    const auto& [desc, bytes, pair] = *known;

    // Now and not in the middle, where it would let go of what is being put together here.
    if (frames >= kFrames)
        all_done();
    ++frames;
    const MTLPixelFormat one = bytes == 1 ? MTLPixelFormatR8Unorm : MTLPixelFormatR16Unorm;
    const MTLPixelFormat two = bytes == 1 ? MTLPixelFormatRG8Unorm : MTLPixelFormatRG16Unorm;
    std::array<id<MTLTexture>, 4> textures{};
    if (there) {
        // The decoder is done with it, but would have it back to use again.
        const auto kept = owned(av_frame_clone(&f));
        if (!kept)
            throw std::bad_alloc();
        busy.push_back(kept);
        const auto buffer = reinterpret_cast<CVPixelBufferRef>(f.data[3]);
        if (clear) {
            textures[1] = plane(buffer, 0, MTLPixelFormatRGBA16Unorm);
        } else {
            textures[1] = plane(buffer, 0, one);
            textures[2] = plane(buffer, 1, two);
        }
        if (!textures[1] || (!clear && !textures[2])) {
            // Decoded, but not where a shader can see it. By way of memory, then.
            const auto soft = owned(av_frame_alloc());
            if (clear || !soft || av_hwframe_transfer_data(soft.get(), &f, 0) < 0 ||
                av_frame_copy_props(soft.get(), &f) < 0)
                return nullptr;
            return decoded(*soft, w, h, turns);
        }
    } else {
        for (int i = 0; i < (pair ? 2 : 3); ++i) {
            if (!f.data[i] || f.linesize[i] <= 0)
                return nullptr;
            const int pw = i ? AV_CEIL_RSHIFT(f.width, desc->log2_chroma_w) : f.width;
            const int ph = i ? AV_CEIL_RSHIFT(f.height, desc->log2_chroma_h) : f.height;
            textures[std::size_t(i) + 1] = sent_up(f.data[i], std::size_t(f.linesize[i]), pw, ph,
                                                   i && pair ? two : one)
                                               ->texture;
        }
    }
    YuvPush push = yuv_push(f, format, *known, w, h, turns);
    push.how[3] |= clear ? 256 : pair ? 512 : 0;
    const SurfacePtr out = fresh(w, h, kColour);
    textures[0] = out->texture;
    run(card->yuv, push, textures, w, h);
    return std::make_shared<Image>(as_image(out, !clear));
}

Gpu::Gpu(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Gpu::~Gpu() = default;

std::shared_ptr<Gpu> Gpu::open() {
    if (const char* wanted = std::getenv("MUNKICAST_RENDER_BACKEND");
        wanted && std::string_view{wanted} == "cpu")
        return nullptr;
    @autoreleasepool {
        try {
            return std::shared_ptr<Gpu>(new Gpu(std::make_unique<Impl>(Card::open())));
        } catch (const std::exception& e) {
            lc::warn("Timeline pictures are made without the graphics card: {}", e.what());
            return nullptr;
        }
    }
}

bool Gpu::failed() const {
    return impl_->failed;
}

AVBufferRef* Gpu::device() const {
    return impl_->card->ref;
}

namespace {
/// Do `work`, and if the card gives up remember that it has. Nothing after that is tried. These
/// run on threads that have no pool of their own to put what Metal hands out in.
template <typename Work>
void attempt(bool& failed, const Work& work) {
    if (failed)
        return;
    @autoreleasepool {
        try {
            work();
        } catch (const std::exception& e) {
            lc::warn("The graphics card gave up on a timeline picture: {}", e.what());
            failed = true;
        }
    }
}
} // namespace

Image Gpu::canvas(int w, int h, bool black) {
    Image out;
    out.width = w;
    out.height = h;
    attempt(impl_->failed, [&] {
        const SurfacePtr s = impl_->fresh(w, h, kColour);
        impl_->run(impl_->card->clear, std::array{0.0F, 0.0F, 0.0F, black ? 1.0F : 0.0F},
                   {s->texture}, w, h);
        out = as_image(s, black);
    });
    return out;
}

void Gpu::place(Image& canvas, const Image& picture, const Placement& where) {
    attempt(impl_->failed,
            [&] { impl_->place(impl_->on_card(canvas), impl_->on_card(picture), where); });
}

Image Gpu::transition(K kind, const Image& from, const Image& to, double t) {
    t = std::clamp(t, 0.0, 1.0);
    if (auto placed = placed_transition(*this, kind, from, to, t))
        return *std::move(placed);
    const int w = from.width;
    const int h = from.height;
    Image out;
    out.width = w;
    out.height = h;
    attempt(impl_->failed, [&] {
        const SurfacePtr a = impl_->on_card(from);
        const SurfacePtr b = impl_->on_card(to);
        const SurfacePtr s = impl_->fresh(w, h, kColour);
        struct {
            int kind;
            float t;
        } push{int(kind), float(t)};
        impl_->run(impl_->card->mix, push, {s->texture, a->texture, b->texture}, w, h);
        out = as_image(s, false);
    });
    return out;
}

Image Gpu::filtered(const Image& picture, const lcomp::VideoFilter& filter) {
    Image out = picture;
    attempt(impl_->failed, [&] {
        const SurfacePtr from = impl_->on_card(picture);
        SurfacePtr table;
        if (filter.auxiliary) {
            auto& tables = impl_->tables;
            std::erase_if(tables, [](const auto& t) { return t.second.first.expired(); });
            auto& [weak, known] = tables[filter.auxiliary.get()];
            if (!known) {
                const lcomp::Picture& p = *filter.auxiliary;
                known = impl_->sent_up(p.read_from(), p.stride, p.width, p.height, kColour);
                weak = filter.auxiliary;
            } else {
                impl_->busy.push_back(known);
            }
            table = known;
        }
        const SurfacePtr s = impl_->fresh(filter.width, filter.height, kWorked);
        struct {
            std::array<int, 4> info;
            std::array<float, 16> values;
        } push{{(filter.kind == 8 || filter.kind == 9) && !table ? 0 : filter.kind, 0, 0, 0},
               filter.values};
        impl_->run(impl_->card->filter, push,
                   {s->texture, from->texture, table ? table->texture : nil}, filter.width,
                   filter.height);
        out = as_image(s, false);
    });
    return out;
}

ImagePtr Gpu::decoded(const AVFrame& frame, int w, int h, int turns) {
    ImagePtr out;
    attempt(impl_->failed, [&] { out = impl_->decoded(frame, w, h, turns); });
    return out;
}

bool Gpu::finish(Image& image, bool memory) {
    attempt(impl_->failed, [&] {
        SurfacePtr s;
        if (memory) {
            s = impl_->on_card(image);
            if (s->texture.pixelFormat != kColour) {
                Image plain = canvas(image.width, image.height);
                Placement whole;
                whole.right = image.width;
                whole.bottom = image.height;
                place(plain, image, whole);
                s = impl_->on_card(plain);
                image.card = plain.card;
            }
        }
        impl_->all_done();
        if (memory) {
            image.px.resize(image.stride() * std::size_t(image.height));
            [s->texture getBytes:image.px.data()
                     bytesPerRow:image.stride()
                      fromRegion:MTLRegionMake2D(0, 0, NSUInteger(image.width),
                                                 NSUInteger(image.height))
                     mipmapLevel:0];
        }
    });
    return !impl_->failed;
}

std::span<const std::uint8_t> Gpu::wire(const Image& image, Wire layout) {
    // The shader writes whole words, which is four pixels across.
    if (image.width % 4 || image.height % 2)
        return {};
    const bool ten = layout == Wire::Yuv422p10;
    const std::size_t w = std::size_t(image.width);
    const std::size_t h = std::size_t(image.height);
    const std::size_t size = ten ? w * h * 4 : w * h * 3 / 2;
    attempt(impl_->failed, [&] {
        if (impl_->back.length < size) {
            impl_->back = [impl_->card->device newBufferWithLength:size
                                                           options:MTLResourceStorageModeShared];
            if (!impl_->back)
                throw std::runtime_error("no memory for the encoder's picture");
        }
        const std::array<int, 4> push{image.width, image.height, image.width * (ten ? 2 : 1), ten};
        [impl_->recording() setBuffer:impl_->back offset:0 atIndex:1];
        impl_->run(impl_->card->wire, push, {nil, impl_->on_card(image)->texture}, image.width / 4,
                   image.height / (ten ? 1 : 2), 8);
        impl_->all_done();
    });
    if (impl_->failed)
        return {};
    return {static_cast<const std::uint8_t*>(impl_->back.contents), size};
}

const Gpu::Shared* Gpu::shared(const Image& image) {
    const auto* s = static_cast<const Surface*>(image.card.get());
    return s && s->texture.pixelFormat == kColour ? &s->shared : nullptr;
}

} // namespace lcut

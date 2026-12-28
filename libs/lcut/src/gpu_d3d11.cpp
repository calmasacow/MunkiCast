// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "gpu_math.hpp"
#include "lcut/gpu.hpp"

#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <lcomp/composite.hpp>
#include <lcomp/filters.hpp>
#include <lcore/log.hpp>
#include <wrl.h>
extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <d3dcompiler.h>
#include <format>
#include <list>
#include <map>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace lcut {
namespace {
using Microsoft::WRL::ComPtr;
using K = ldoc::TransitionKind;
using M = ldoc::BlendMode;
static_assert(int(M::Darken) == 2 && int(M::Luminosity) == 24);
static_assert(int(K::DipToBlack) == 2 && int(K::DipToWhite) == 5 && int(K::WipeRight) == 6 &&
              int(K::Iris) == 10 && int(K::ClockWipe) == 11);
constexpr DXGI_FORMAT kColour = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kWorked = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr std::size_t kSpare = 192ULL * 1024 * 1024;

void checked(HRESULT result, const char* what) {
    if (FAILED(result))
        throw std::runtime_error(std::format("{}: HRESULT {:08x}", what, ULONG(result)));
}

/// shaders/cut_*.comp, and lrhi's filter.comp in the delivered gamma, line for line.
static constexpr char kYuv[] = R"HLSL(
RWTexture2D<float4> target:register(u0);
Texture2D<float4> luma:register(t0), first:register(t1), second:register(t2);
struct Push { int4 size; int4 how; float4 scale; float4 conversion; }; cbuffer Constants:register(b0) { Push p; }

int2 dimensions(Texture2D<float4> tex) { uint w=0,h=0; tex.GetDimensions(w,h); return int2(w,h); }
float3 mix(float3 a,float3 b,float t) { return lerp(a,b,t); }
float3 mix(float3 a,float3 b,bool3 t) { return float3(t.x?b.x:a.x,t.y?b.y:a.y,t.z?b.z:a.z); }
float4 mix(float4 a,float4 b,float t) { return lerp(a,b,t); }

// A decoded frame, whatever its layout and depth, to solid RGBA at the size it will be shown.
// The same filter swscale's bilinear is: a triangle as wide as one pixel of whichever side has
// the bigger ones, so a picture made small is an average and not a sampling.

float4 taken(Texture2D<float4> plane, float2 at, float2 n) {
    // `at` is 0..1 across the frame, `n` the plane's own size.
    float2 turned = (p.how.x & 1) != 0 ? (float2)(p.size.yx) : (float2)(p.size.xy);
    float2 reach = max((float2)(1), n / turned);
    float2 centre = at * n - 0.5;
    float4 sum = 0;
    float total = 0;
    int2 last=int2(n)-1;
    [branch] if (all(reach == 1)) {
        // A unit-radius triangle has exactly four taps.
        int2 base=int2(floor(centre));
        float2 share=centre-base;
        float4 a=plane.Load(int3(clamp(base,int2(0,0),last),0));
        float4 b=plane.Load(int3(clamp(base+int2(1,0),int2(0,0),last),0));
        float4 c=plane.Load(int3(clamp(base+int2(0,1),int2(0,0),last),0));
        float4 d=plane.Load(int3(clamp(base+int2(1,1),int2(0,0),last),0));
        sum=lerp(lerp(a,b,share.x),lerp(c,d,share.x),share.y);
        total=1;
    } else {
        int2 lo=int2(ceil(centre-reach)), hi=int2(floor(centre+reach));
        [loop] for (int y=lo.y; y<=hi.y; ++y) {
            float wy=1-abs(float(y)-centre.y)/reach.y;
            if (wy<=0) continue;
            [loop] for (int x=lo.x; x<=hi.x; ++x) {
                float weight=wy*(1-abs(float(x)-centre.x)/reach.x);
                if (weight<=0) continue;
                sum+=weight*plane.Load(int3(clamp(int2(x,y),int2(0,0),last),0));
                total+=weight;
            }
        }
    }
    return sum / total;
}

[numthreads(16,16,1)]
void main(uint3 dispatchThreadID:SV_DispatchThreadID) {
    int2 pos = (int2)(dispatchThreadID.xy);
    if (any(((pos)>=(p.size.xy)))) return;
    float2 q = ((float2)(pos) + 0.5) / (float2)(p.size.xy);
    float2 at = p.how.x == 1 ? float2(q.y,1 - q.x)
            : p.how.x == 2 ? 1 - q
            : p.how.x == 3 ? float2(1 - q.y,q.x) : q;
    float2 full = (float2)(p.size.zw);
    // As shifts, across and four bits up from that down. Not from the planes' own sizes: a
    // decoder's surface can be bigger than its picture.
    int2 by = (int2)(1) << int2(p.how.w & 15,p.how.w >> 4);
    float2 part = (float2)((p.size.zw + by - 1) >> int2(p.how.w & 15, p.how.w >> 4));
    float y = taken(luma, at, full).r * p.scale.x + p.scale.y;
    float u = taken(first, at, part)[p.how.y] * p.scale.z + p.scale.w;
    float v = taken(second, at, part)[p.how.z] * p.scale.z + p.scale.w;
    target[pos] = float4(clamp(float3(y + p.conversion.x * v,y + p.conversion.y * u + p.conversion.z * v,y + p.conversion.w * u), 0, 1),1);
}

)HLSL";

static constexpr char kPlace[] = R"HLSL(
RWTexture2D<float4> canvas:register(u0); Texture2D<float4> picture:register(t0);
Texture2D<float4> previous:register(t3);
struct Push { int4 rect; float4 back; float4 edges; float4 more; float2 size; int mode; }; cbuffer Constants:register(b0) { Push p; }
float4 load_canvas(int2 at) {
#if TYPED_UAV_LOAD
return canvas[at];
#else
return previous.Load(int3(at,0));
#endif
}

int2 dimensions(Texture2D<float4> tex) { uint w=0,h=0; tex.GetDimensions(w,h); return int2(w,h); }
float3 mix(float3 a,float3 b,float t) { return lerp(a,b,t); }
float3 mix(float3 a,float3 b,bool3 t) { return float3(t.x?b.x:a.x,t.y?b.y:a.y,t.z?b.z:a.z); }
float4 mix(float4 a,float4 b,float t) { return lerp(a,b,t); }

// One picture on another: moved, zoomed, turned, cropped and blended. What place() in image.cpp
// does, to the same rounding of its weights, so the two make the same picture.

float lum(float3 c) { return dot(c, float3(0.3,0.59,0.11)); }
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
    return r > 0 ? (c - n) / r * s : (float3)(0);
}
float burn(float x, float y) { return x >= 1 ? 1 : y <= 0 ? 0 : 1 - min(1, (1 - x) / y); }
float dodge(float x, float y) { return x <= 0 ? 0 : y >= 1 ? 1 : min(1, x / (1 - y)); }
// Matches ldoc::BlendMode, which each gpu_*.cpp checks.
float mixed(float b, float s) {
    switch (p.mode) {
    case 2: return min(b, s);
    case 3: return b * s;
    case 4: return burn(b, s);
    case 5: return max(0, b + s - 1);
    case 6: return max(b, s);
    case 7: return b + s - b * s;
    case 8: return dodge(b, s);
    case 9: return min(1, b + s);
    case 10: return b < 0.5 ? 2 * b * s : 1 - 2 * (1 - b) * (1 - s);
    case 11: return s < 0.5 ? b - (1 - 2 * s) * b * (1 - b)
                            : b + (2 * s - 1) * ((b < 0.25 ? ((16 * b - 12) * b + 4) * b : sqrt(b)) - b);
    case 12: return s < 0.5 ? 2 * b * s : 1 - 2 * (1 - b) * (1 - s);
    case 13: return s < 0.5 ? burn(b, 2 * s) : dodge(b, 2 * (s - 0.5));
    case 14: return clamp(b + 2 * s - 1, 0, 1);
    case 15: return s < 0.5 ? min(b, 2 * s) : max(b, 2 * (s - 0.5));
    // A little under one: eighths of a bit are lost where the CPU's sum is exact.
    case 16: return b + s >= 1 - 1e-5 ? 1 : 0;
    case 17: return abs(b - s);
    case 18: return b + s - 2 * b * s;
    case 19: return max(0, b - s);
    case 20: return s <= 0 ? 1 : min(1, b / s);
    default: return s;
    }
}
float3 made(float3 under, float3 top) {
    if (p.mode == 21) return with_lum(with_sat(top, high(under) - low(under)), lum(under));
    if (p.mode == 22) return with_lum(with_sat(under, high(top) - low(top)), lum(under));
    if (p.mode == 23) return with_lum(top, lum(under));
    if (p.mode == 24) return with_lum(under, lum(top));
    return float3(mixed(under.r, top.r),mixed(under.g, top.g),mixed(under.b, top.b));
}

[numthreads(16,16,1)]
void main(uint3 dispatchThreadID:SV_DispatchThreadID) {
    int2 pos = (int2)(dispatchThreadID.xy) + p.rect.xy;
    if (any(((pos)>=(p.rect.zw)))) return;
    float2 r = (float2)(pos) + 0.5 - p.more.xy;
    float2 at = float2(p.back.x * r.x + p.back.y * r.y,p.back.z * r.x + p.back.w * r.y);
    float2 edge = min(at - p.edges.xy, p.edges.zw - at);
    if (any(((edge * p.size)<=((float2)(-0.5))))) return;
    float2 cover = min((float2)(1), edge * p.size + 0.5);
    if (p.more.w > 0) cover *= clamp(edge / p.more.w, 0, 1);
    float a = p.more.z * cover.x * cover.y;
    if (a <= 0) return;
    float2 f = at - 0.5;
    int2 i = (int2)(floor(f + 1.0 / 1024.0)), last = dimensions(picture) - 1;
    float2 w = max((float2)(0), floor((f - (float2)(i)) * 256 + 1.0 / 16.0) / 256);
    float4 s = mix(mix(picture.Load(int3(clamp(i, (int2)(0), last),0)),
                     picture.Load(int3(clamp(i + int2(1,0), (int2)(0), last),0)), w.x),
                 mix(picture.Load(int3(clamp(i + int2(0,1), (int2)(0), last),0)),
                     picture.Load(int3(clamp(i + int2(1,1), (int2)(0), last),0)), w.x), w.y);
    if (p.mode == 0) {
        a = floor(a + 0.5) / 256;
        if (a <= 0) return;
        float4 d = a >= 1 && s.a >= 1 ? (float4)(0) : load_canvas(pos);
        canvas[pos] = s * a + d * (1 - s.a * a);
        return;
    }
    float sa = s.a * a / 256;
    if (sa <= 0) return;
    float4 d = load_canvas(pos);
    float3 top = min((float3)(1), s.rgb / s.a), under = d.a > 0 ? min((float3)(1), d.rgb / d.a) : (float3)(0);
    float3 c = sa * (1 - d.a) * top + sa * d.a * made(under, top) + (1 - sa) * d.a * under;
    canvas[pos] = clamp(float4(c,sa + d.a * (1 - sa)), 0, 1);
}

)HLSL";

static constexpr char kTransition[] = R"HLSL(
RWTexture2D<float4> target:register(u0);
Texture2D<float4> before:register(t0), after:register(t1);
struct Push { int kind; float t; }; cbuffer Constants:register(b0) { Push p; }
int2 target_size() { uint w=0,h=0; target.GetDimensions(w,h); return int2(w,h); }

int2 dimensions(Texture2D<float4> tex) { uint w=0,h=0; tex.GetDimensions(w,h); return int2(w,h); }
float3 mix(float3 a,float3 b,float t) { return lerp(a,b,t); }
float3 mix(float3 a,float3 b,bool3 t) { return float3(t.x?b.x:a.x,t.y?b.y:a.y,t.z?b.z:a.z); }
float4 mix(float4 a,float4 b,float t) { return lerp(a,b,t); }

// The transitions that are not one picture placed on another; those are two of cut_place.

// Kinds as in ldoc::TransitionKind, which each gpu_*.cpp checks.

[numthreads(16,16,1)]
void main(uint3 dispatchThreadID:SV_DispatchThreadID) {
    int2 pos = (int2)(dispatchThreadID.xy), n = target_size();
    if (any(((pos)>=(n)))) return;
    float2 at = (float2)(pos) + 0.5, size = (float2)(n), c = at - size / 2;
    float4 a = before.Load(int3(pos,0)), b = after.Load(int3(pos,0));
    float t = p.t, share = t;
    switch (p.kind) {
    case 2: case 5: {
        float m = floor(abs(t - 0.5) * 2 * 256) / 256;
        target[pos] = mix(float4((float3)(p.kind == 5 ? 1 : 0),1), t < 0.5 ? a : b, m);
        return;
    }
    case 6: share = t * (size.x + 1) - at.x + 0.5; break;
    case 7: share = at.x - (1 - t) * (size.x + 1) + 0.5; break;
    case 8: share = t * (size.y + 1) - at.y + 0.5; break;
    case 9: share = at.y - (1 - t) * (size.y + 1) + 0.5; break;
    case 10: share = length(size) / 2 * t - length(c) + 0.5; break;
    case 11: {
        const float circle = 6.283185307179586;
        // The middle of an odd-sized picture has no direction.
        float turn = all(c == (float2)(0)) ? 0 : atan2(c.x, -c.y) / circle;
        share = (t - (turn < 0 ? turn + 1 : turn)) * circle * length(c) + 0.5;
        break;
    }
    default: break;
    }
    target[pos] = mix(a, b, floor(clamp(share, 0, 1) * 256) / 256);
}

)HLSL";

static constexpr char kWire[] = R"HLSL(
RWBuffer<uint> data:register(u0); Texture2D<float4> picture:register(t0);
struct Push { int4 info; }; cbuffer Constants:register(b0) { Push p; }

int2 dimensions(Texture2D<float4> tex) { uint w=0,h=0; tex.GetDimensions(w,h); return int2(w,h); }
float3 mix(float3 a,float3 b,float t) { return lerp(a,b,t); }
float3 mix(float3 a,float3 b,bool3 t) { return float3(t.x?b.x:a.x,t.y?b.y:a.y,t.z?b.z:a.z); }
float4 mix(float4 a,float4 b,float t) { return lerp(a,b,t); }

// A finished picture as an encoder wants it: BT.709, video range, NV12 or ten-bit 4:2:2.
// An invocation owns four pixels across (and two down, for NV12), so every store is a whole word.

// Width, height, bytes to a row of Y; and 0 for NV12 or 1 for 4:2:2.

static const float3 k = float3(0.2126,0.7152,0.0722);
float3 at(uint x, uint y) {
    return picture.Load(int3(min(int2(x,y), p.info.xy - 1),0)).rgb;
}
float2 colour(float3 c) {
    float y = dot(c, k);
    return 128 + 224 * float2((c.b - y) / (2 * (1 - k.b)),(c.r - y) / (2 * (1 - k.r)));
}
float grey(float3 c) { return 16 + 219 * dot(c, k); }
uint word(float4 v) {
    uint4 b = (uint4)(clamp(v, 0, 255) + 0.5);
    return b.x | b.y << 8 | b.z << 16 | b.w << 24;
}
uint pair(float2 v) {
    uint2 b = (uint2)(clamp(v * 4, 0, 1023) + 0.5);
    return b.x | b.y << 16;
}
[numthreads(8,8,1)]
void main(uint3 dispatchThreadID:SV_DispatchThreadID) {
    uint w = p.info.x, h = p.info.y, row = p.info.z;
    uint x = dispatchThreadID.x * 4;
    if (p.info.w == 1) {
        uint y = dispatchThreadID.y;
        if (x >= w || y >= h) return;
        float3 a = at(x, y), b = at(x + 1, y), c = at(x + 2, y), d = at(x + 3, y);
        data[(y * row >> 2) + (x >> 1)] = pair(float2(grey(a),grey(b)));
        data[(y * row >> 2) + (x >> 1) + 1] = pair(float2(grey(c),grey(d)));
        float2 l = colour((a + b) / 2), r = colour((c + d) / 2);
        uint half_row = row / 2;
        data[(h * row + y * half_row + x) >> 2] = pair(float2(l.x,r.x));
        data[(h * row + h * half_row + y * half_row + x) >> 2] = pair(float2(l.y,r.y));
        return;
    }
    uint y = dispatchThreadID.y * 2;
    if (x >= w || y >= h) return;
    float3 c[8];
    [loop] for(uint i = 0; i < 8; ++i) c[i] = at(x + i % 4, y + i / 4);
    [loop] for(uint r = 0; r < 2 && y + r < h; ++r)
        data[((y + r) * row + x) >> 2] =
            word(float4(grey(c[r * 4]),grey(c[r * 4 + 1]),grey(c[r * 4 + 2]),grey(c[r * 4 + 3])));
    data[(h * row + y / 2 * row + x) >> 2] = word(float4(colour((c[0] + c[1] + c[4] + c[5]) / 4),colour((c[2] + c[3] + c[6] + c[7]) / 4)));
}

)HLSL";

static constexpr char kFilter[] = R"HLSL(
RWTexture2D<float4> target:register(u0);
Texture2D<float4> source:register(t0), auxiliary:register(t1);
struct Push { int4 info; float4 p[4]; }; cbuffer Constants:register(b0) { Push f; }
int2 target_size() { uint w=0,h=0; target.GetDimensions(w,h); return int2(w,h); }
static const bool kGamma=true;

int2 dimensions(Texture2D<float4> tex) { uint w=0,h=0; tex.GetDimensions(w,h); return int2(w,h); }
float3 mix(float3 a,float3 b,float t) { return lerp(a,b,t); }
float3 mix(float3 a,float3 b,bool3 t) { return float3(t.x?b.x:a.x,t.y?b.y:a.y,t.z?b.z:a.z); }
float4 mix(float4 a,float4 b,float t) { return lerp(a,b,t); }

// The live compositor keeps its pictures in light; the Edit page keeps its in the gamma they are
// delivered in, and asks for that when it builds the pipeline.

float3 linear_rgb(float3 c) { return c; }
float3 srgb(float3 c) { c=max(c,(float3)(0)); return mix(1.055*pow(c,(float3)(1./2.4))-0.055,c*12.92,((c)<=((float3)(0.0031308)))); }
float4 read_pixel(int2 pos) {
    float4 c=source.Load(int3(clamp(pos,(int2)(0),dimensions(source)-1),0));
    if(f.info.y==0){c.rgb=c.a>0 ? c.rgb/c.a : (float3)(0);if(!kGamma)c.rgb=srgb(c.rgb);} return c;
}
float weight(float d,float ratio,int mode) {
    d=abs(d);
    if(mode==4)return max(0.,min(d+.5,ratio*.5)-max(d-.5,-ratio*.5));
    if(mode==1)return max(0.,1-d);
    if(mode==2)return d<1 ? (1.5*d-2.5)*d*d+1 : d<2 ? ((-.5*d+2.5)*d-4)*d+2 : 0;
    if(d<1e-6)return 1.;
    float v=3.141592653589793*d;return d<3 ? sin(v)*sin(v/3)/(v*v/3) : 0;
}
[numthreads(16,16,1)]
void main(uint3 dispatchThreadID:SV_DispatchThreadID) {
    int2 pos=(int2)(dispatchThreadID.xy), size=target_size();
    if(any(((pos)>=(size))))return;
    int kind=f.info.x;
    float4 a=f.p[0], b=f.p[1], mask=(float4)(0);
    // Bilinear has exactly four taps. Avoid the generic variable-radius loop
    // and its zero-weight samples (each read converts light pixels to sRGB).
    if(kind==3 && int(a.x)==1) {
        float2 center=((float2)(pos)+.5)*(float2)(dimensions(source))/(float2)(size)-.5;
        int2 lo=(int2)(floor(center));float2 t=frac(center);
        float4 c00=read_pixel(lo),c10=read_pixel(lo+int2(1,0));
        float4 c01=read_pixel(lo+int2(0,1)),c11=read_pixel(lo+int2(1,1));
        c00.rgb*=c00.a;c10.rgb*=c10.a;c01.rgb*=c01.a;c11.rgb*=c11.a;
        float4 c=mix(mix(c00,c10,t.x),mix(c01,c11,t.x),t.y);
        if(c.a==0){target[pos] = (float4)(0);return;}
        c.rgb=linear_rgb(c.a>1e-6 ? c.rgb/c.a : (float3)(0))*c.a;
        target[pos] = c;
        return;
    }
    if(kind==8) {
        float2 n=(float2)(dimensions(auxiliary)),uv=((float2)(pos)+.5)/(float2)(size);
        if(a.z==0){float scale=min(float(size.x)/n.x,float(size.y)/n.y);uv=(uv-.5)*(float2)(size)/(n*scale)+.5;}
        mask=auxiliary.Load(int3(clamp((int2)(uv*n),(int2)(0),(int2)(n)-1),0));
        // Alpha-only masks scale premultiplied light pixels directly; no colour conversion.
        if(a.y<2 && all(((float3(a.w,b.xy))==((float3)(1))))) {
            float alpha=(a.y==0?dot(mask.rgb,(float3)(1./3)):mask.a)*a.x;
            target[pos] = source.Load(int3(pos,0))*alpha;
            return;
        }
    }
    float4 c=read_pixel(pos);
    if(kind==2) {
        int2 uv=pos+(int2)(a.xy);
        c=any(((uv)<((int2)(0)))) || any(((uv)>=(dimensions(source)))) ? (float4)(0) : read_pixel(uv);
    } else if(kind==3) {
        float2 ratio=(float2)(dimensions(source))/(float2)(size);
        int mode=int(a.x);
        if(mode==0)c=read_pixel((int2)((float2)(pos)*ratio));
        else {
            float2 center=((float2)(pos)+.5)*ratio-.5;
            float2 radius=mode==4 ? ratio*.5+.5 : (float2)(mode==3 ? 3 : mode==2 ? 2 : 1);
            int2 lo=(int2)(ceil(center-radius)),hi=(int2)(floor(center+radius));
            c=(float4)(0);float total=0;
            [loop] for(int y=lo.y;y<=hi.y;++y)[loop] for(int x=lo.x;x<=hi.x;++x) {
                float w=weight(float(x)-center.x,ratio.x,mode)*weight(float(y)-center.y,ratio.y,mode);
                float4 texel=read_pixel(int2(x,y));texel.rgb*=texel.a;c+=texel*w;total+=w;
            }
            c.rgb=c.a>1e-6 ? c.rgb/c.a : (float3)(0);c.a/=total;
        }
    }
    else if(kind==1) {
        c.rgb=(pow(max(c.rgb,(float3)(0)),(float3)(a.x))-0.5)*a.y+0.5+a.z;
        float l=dot(c.rgb,float3(.2126,.7152,.0722)); c.rgb=mix((float3)(l),c.rgb,a.w);
        float co=cos(b.x),si=sin(b.x),sum=(c.r+c.g+c.b)*(1-co)/3;
        c.rgb=c.rgb*co+(c.brg-c.gbr)*si/sqrt(3.)+sum; c.a*=b.y;
        c.rgb=c.rgb*float3(b.zw,f.p[2].x)+f.p[2].yzw;
    } else if(kind==4 || kind==5) {
        float3 diff=c.rgb-a.rgb;
        float d=kind==4 ? length(diff) : length(float2(dot(diff,float3(-.168736,-.331264,.5)),dot(diff,float3(.5,-.418688,-.081312))));
        float base=d-a.w; c.a*=pow(clamp(base/b.x,0,1),1.5);
        if(kind==5)c.rgb=mix((float3)(dot(c.rgb,float3(.2126,.7152,.0722))),c.rgb,pow(clamp(base/b.y,0,1),1.5));
        c.a*=b.z;c.rgb=pow(max((c.rgb-.5)*b.w+.5+f.p[2].x,(float3)(0)),(float3)(f.p[2].y));
    } else if(kind==6) {
        float l=dot(c.rgb,float3(.2126,.7152,.0722));
        c.a*=(a.z>0 ? clamp((l-a.x)/a.z,0,1) : float(l>=a.x))*(a.w>0 ? clamp((a.y-l)/a.w,0,1) : float(l<=a.y));
    } else if(kind==7)c.rgb+=a.x*(4*c.rgb-read_pixel(pos+int2(-1,0)).rgb-read_pixel(pos+int2(1,0)).rgb-read_pixel(pos+int2(0,-1)).rgb-read_pixel(pos+int2(0,1)).rgb);
    if(kind==8) {
        c.rgb*=float3(a.w,b.xy);
        if(a.y<2)c.a*=(a.y==0?dot(mask.rgb,(float3)(1./3)):mask.a)*a.x;
        else c.rgb=mix(c.rgb,a.y==2?c.rgb*mask.rgb:a.y==3?c.rgb+mask.rgb:c.rgb-mask.rgb,a.x);
    }
    if(kind==9) {
        int n=int(a.x);float3 coord=clamp((c.rgb-float3(a.zw,b.x))/(b.yzw-float3(a.zw,b.x)),0,1)*float(n-1);
        int3 lo=(int3)(coord),hi=min(lo+1,(int3)(n-1));float3 fraction=frac(coord),result=(float3)(0);
        [loop] for(int corner=0;corner<8;++corner) {
            int r=(corner&1)!=0?hi.x:lo.x,g=(corner&2)!=0?hi.y:lo.y,z=(corner&4)!=0?hi.z:lo.z;
            float weight=((corner&1)!=0?fraction.x:1-fraction.x)*((corner&2)!=0?fraction.y:1-fraction.y)*((corner&4)!=0?fraction.z:1-fraction.z);
            result+=auxiliary.Load(int3(int2(z*n+r,g),0)).rgb*weight;
        }
        c.rgb=mix(c.rgb,result,a.y);
    } else if(kind==10) {
        int2 uv=pos-(int2)(a.xy),n=dimensions(source);
        if(a.z>0){int2 r=int2(uint2(abs(uv))%uint2(n));uv=int2(uv.x<0&&r.x>0?n.x-r.x:r.x,uv.y<0&&r.y>0?n.y-r.y:r.y);}
        c=any(((uv)<((int2)(0)))) || any(((uv)>=(n)))?(float4)(0):read_pixel(uv);
    } else if(kind==11 || kind==12) {
        float3 light;
        if(kind==12)light=pow(max(c.rgb,(float3)(0)),(float3)(a.y))*a.x;
        else {
            float3 nits;
            if(a.x==0){float3 v=pow(max(c.rgb,(float3)(0)),(float3)(1./78.84375));nits=10000*pow(max(v-.8359375,(float3)(0))/max(18.8515625-18.6875*v,(float3)(1e-6)),(float3)(1./.1593017578125));}
            else if(a.x==1)nits=mix((exp((c.rgb-.55991073)/.17883277)+.28466892)/12,c.rgb*c.rgb/3,((c.rgb)<=((float3)(.5))))*a.y;
            else nits=c.rgb*a.y;
            float3 v=nits/a.z;float white=a.y/a.z;light=v*(1+v/(white*white))/(1+v);
        }
        c.rgb=srgb(light);
    }
    c=clamp(c,0,1); c.rgb=linear_rgb(c.rgb)*c.a; target[pos] = c;
}

)HLSL";

struct Surface {
    ComPtr<ID3D11Texture2D> texture;
    std::array<ComPtr<ID3D11ShaderResourceView>, 2> views;
    ComPtr<ID3D11UnorderedAccessView> target;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ID3D11Device* device = nullptr;
    std::size_t bytes = 0;
    Gpu::Shared shared;
};

using SurfacePtr = std::shared_ptr<Surface>;

int adapter_index() {
    const char* value = std::getenv("QT_D3D_ADAPTER_INDEX");
    if (!value || !*value)
        return 0;
    char* end = nullptr;
    const long index = std::strtol(value, &end, 10);
    if (*end || index < 0 || index > 255)
        throw std::runtime_error("invalid QT_D3D_ADAPTER_INDEX");
    return int(index);
}

struct Card : std::enable_shared_from_this<Card> {
    AVBufferRef* ref = nullptr;
    AVD3D11VADeviceContext* hw = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11ComputeShader> yuv, place, mix, filter, wire;
    std::array<std::uint8_t, 16> identity{};
    bool typed_load = false;
    std::mutex pool_mutex;
    std::list<std::unique_ptr<Surface>> spare;
    std::size_t spare_bytes = 0;

    ~Card() {
        if (hw && hw->lock && context) {
            hw->lock(hw->lock_ctx);
            context->ClearState();
            context->Flush();
            hw->unlock(hw->lock_ctx);
        }
        av_buffer_unref(&ref);
    }

    static std::shared_ptr<Card> open() {
        static std::mutex mutex;
        static std::map<int, std::weak_ptr<Card>> known;
        const std::scoped_lock lock(mutex);
        const int index = adapter_index();
        if (auto card = known[index].lock()) {
            checked(card->device->GetDeviceRemovedReason(), "timeline device removed");
            return card;
        }
        auto card = std::make_shared<Card>();
        card->init(index);
        known[index] = card;
        return card;
    }

    ComPtr<ID3D11ComputeShader> shader(const char* source, const char* name) {
        const D3D_SHADER_MACRO definitions[] = {{"TYPED_UAV_LOAD", typed_load ? "1" : "0"},
                                                {nullptr, nullptr}};
        ComPtr<ID3DBlob> code, errors;
        const HRESULT result =
            D3DCompile(source, std::strlen(source), name, definitions, nullptr, "main", "cs_5_0",
                       D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_IEEE_STRICTNESS |
                           D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_WARNINGS_ARE_ERRORS,
                       0, &code, &errors);
        if (FAILED(result))
            throw std::runtime_error(errors ? static_cast<const char*>(errors->GetBufferPointer())
                                            : std::format("{} did not compile", name));
        ComPtr<ID3D11ComputeShader> out;
        checked(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(),
                                            nullptr, &out),
                name);
        return out;
    }

    void init(int index) {
        ComPtr<IDXGIFactory1> factory;
        ComPtr<IDXGIAdapter1> adapter;
        checked(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "DXGI factory");
        checked(factory->EnumAdapters1(UINT(index), &adapter), "Qt D3D adapter");
        DXGI_ADAPTER_DESC1 description{};
        checked(adapter->GetDesc1(&description), "adapter description");
        if (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
            throw std::runtime_error("the selected adapter is software");
        std::memcpy(identity.data(), &description.AdapterLuid, sizeof(LUID));
        D3D_FEATURE_LEVEL level{};
        checked(
            D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                              D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                              nullptr, 0, D3D11_SDK_VERSION, &device, &level, &context),
            "D3D11 timeline device");
        if (level < D3D_FEATURE_LEVEL_11_0)
            throw std::runtime_error("timeline compute needs feature level 11");
        ComPtr<ID3D11Multithread> threads;
        checked(context.As(&threads), "D3D11 multithread protection");
        threads->SetMultithreadProtected(TRUE);
        for (DXGI_FORMAT format : {kColour, kWorked}) {
            UINT support = 0;
            checked(device->CheckFormatSupport(format, &support), "timeline texture support");
            constexpr UINT need = D3D11_FORMAT_SUPPORT_TEXTURE2D |
                                  D3D11_FORMAT_SUPPORT_SHADER_LOAD |
                                  D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
            if ((support & need) != need)
                throw std::runtime_error("timeline texture format is unavailable");
        }
        D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support{kColour, 0};
        typed_load = SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support,
                                                           sizeof support)) &&
                     (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
        ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
        if (!ref)
            throw std::bad_alloc();
        auto* owner = reinterpret_cast<AVHWDeviceContext*>(ref->data);
        hw = static_cast<AVD3D11VADeviceContext*>(owner->hwctx);
        hw->device = device.Get();
        hw->device->AddRef();
        hw->device_context = context.Get();
        hw->device_context->AddRef();
        if (av_hwdevice_ctx_init(ref) < 0)
            throw std::runtime_error("FFmpeg D3D11VA device initialization failed");
        yuv = shader(kYuv, "timeline-yuv");
        place = shader(kPlace, "timeline-place");
        mix = shader(kTransition, "timeline-transition");
        filter = shader(kFilter, "timeline-filter");
        wire = shader(kWire, "timeline-wire");
        char name[256]{};
        WideCharToMultiByte(CP_UTF8, 0, description.Description, -1, name, sizeof name, nullptr,
                            nullptr);
        lc::info("Timeline pictures: {} (D3D11VA, Qt adapter {}, typed UAV loads {})", name, index,
                 typed_load);
    }

    std::unique_ptr<Surface> make(int w, int h, DXGI_FORMAT format) {
        if (w <= 0 || h <= 0 || w > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            h > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
            throw std::runtime_error("invalid timeline picture dimensions");
        auto surface = std::make_unique<Surface>();
        surface->format = format;
        surface->device = device.Get();
        surface->bytes = std::size_t(w) * std::size_t(h) * (format == kWorked ? 8 : 4);
        surface->shared.width = w;
        surface->shared.height = h;
        surface->shared.card = identity;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = UINT(w);
        desc.Height = UINT(h);
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = format;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (format == kColour || format == kWorked)
            desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
        if (format == kColour)
            desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
        checked(device->CreateTexture2D(&desc, nullptr, &surface->texture), "timeline texture");
        if (format == DXGI_FORMAT_NV12 || format == DXGI_FORMAT_P010) {
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
            view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            view.Texture2D.MipLevels = 1;
            view.Format = format == DXGI_FORMAT_NV12 ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R16_UNORM;
            checked(
                device->CreateShaderResourceView(surface->texture.Get(), &view, &surface->views[0]),
                "decoder luma view");
            view.Format =
                format == DXGI_FORMAT_NV12 ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R16G16_UNORM;
            checked(
                device->CreateShaderResourceView(surface->texture.Get(), &view, &surface->views[1]),
                "decoder chroma view");
        } else {
            checked(device->CreateShaderResourceView(surface->texture.Get(), nullptr,
                                                     &surface->views[0]),
                    "timeline sampled view");
        }
        if (desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS)
            checked(device->CreateUnorderedAccessView(surface->texture.Get(), nullptr,
                                                      &surface->target),
                    "timeline storage view");
        if (format == kColour) {
            ComPtr<IDXGIResource> resource;
            checked(surface->texture.As(&resource), "shared timeline resource");
            // GetSharedHandle returns a KMT handle, owned by the texture, not CloseHandle.
            checked(resource->GetSharedHandle(&surface->shared.handle), "shared timeline handle");
        }
        static std::atomic<std::uint64_t> ids{0};
        surface->shared.id = ++ids;
        return surface;
    }

    SurfacePtr take(int w, int h, DXGI_FORMAT format) {
        std::unique_ptr<Surface> surface;
        {
            const std::scoped_lock lock(pool_mutex);
            const auto it = std::ranges::find_if(spare, [&](const auto& s) {
                return s->format == format && s->shared.width == w && s->shared.height == h;
            });
            if (it != spare.end()) {
                surface = std::move(*it);
                spare.erase(it);
                spare_bytes -= surface->bytes;
            }
        }
        if (!surface)
            surface = make(w, h, format);
        return {surface.release(), [card = shared_from_this()](Surface* p) {
                    std::list<std::unique_ptr<Surface>> gone;
                    {
                        const std::scoped_lock lock(card->pool_mutex);
                        card->spare_bytes += p->bytes;
                        card->spare.emplace_front(p);
                        while (card->spare_bytes > kSpare && card->spare.size() > 1) {
                            card->spare_bytes -= card->spare.back()->bytes;
                            gone.splice(gone.end(), card->spare, std::prev(card->spare.end()));
                        }
                    }
                }};
    }
};

struct Lock {
    AVD3D11VADeviceContext* hw;

    explicit Lock(Card& card) : hw(card.hw) { hw->lock(hw->lock_ctx); }

    ~Lock() { hw->unlock(hw->lock_ctx); }
};

Image as_image(const SurfacePtr& surface, bool opaque) {
    Image out;
    out.width = surface->shared.width;
    out.height = surface->shared.height;
    out.opaque = opaque;
    out.card = surface;
    return out;
}
} // namespace

struct Gpu::Impl {
    std::shared_ptr<Card> card;
    bool failed = false;
    ComPtr<ID3D11Buffer> constants;
    /// Wakes this thread when the card is done. Before Windows 10 there is only asking, by `done`.
    ComPtr<ID3D11Fence> fence;
    ComPtr<ID3D11DeviceContext4> signaller;
    HANDLE woken = nullptr;
    std::uint64_t sent = 0;
    ComPtr<ID3D11Query> done;
    ComPtr<ID3D11Texture2D> staging;
    ComPtr<ID3D11Buffer> packed, packed_staging;
    ComPtr<ID3D11UnorderedAccessView> packed_view;
    UINT packed_size = 0;
    std::vector<std::uint8_t> bytes;
    std::map<const lcomp::Picture*, std::pair<std::weak_ptr<lcomp::Picture>, SurfacePtr>> tables;

    explicit Impl(std::shared_ptr<Card> c) : card(std::move(c)) {
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = 128;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        checked(card->device->CreateBuffer(&desc, nullptr, &constants), "timeline constants");
        const D3D11_QUERY_DESC query{D3D11_QUERY_EVENT, 0};
        checked(card->device->CreateQuery(&query, &done), "timeline completion query");
        ComPtr<ID3D11Device5> newer;
        woken = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!woken || FAILED(card->device.As(&newer)) || FAILED(card->context.As(&signaller)) ||
            FAILED(newer->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
            fence.Reset();
    }

    ~Impl() {
        if (woken)
            CloseHandle(woken);
    }

    template <typename Work>
    void attempt(Work&& work) {
        if (failed)
            return;
        try {
            Lock lock(*card);
            checked(card->device->GetDeviceRemovedReason(), "timeline device removed");
            work();
            checked(card->device->GetDeviceRemovedReason(), "timeline device removed");
        } catch (const std::exception& e) {
            failed = true;
            lc::warn("The graphics card gave up on a timeline picture: {}", e.what());
        }
    }

    /// Until the card has done all it was given. The lock is let go of meanwhile: the decoders
    /// need it, and so does the other viewer.
    void wait() {
        auto* ctx = card->context.Get();
        const auto resting = [&](const auto& rest) {
            card->hw->unlock(card->hw->lock_ctx);
            rest();
            card->hw->lock(card->hw->lock_ctx);
        };
        if (fence) {
            checked(signaller->Signal(fence.Get(), ++sent), "timeline completion");
            checked(fence->SetEventOnCompletion(sent, woken), "timeline completion");
            ctx->Flush();
            DWORD result = WAIT_FAILED;
            resting([&] { result = WaitForSingleObject(woken, 5000); });
            checked(card->device->GetDeviceRemovedReason(), "timeline device removed");
            if (result != WAIT_OBJECT_0)
                throw std::runtime_error("timeline completion timed out");
            return;
        }
        ctx->End(done.Get());
        ctx->Flush();
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (;;) {
            const HRESULT result = ctx->GetData(done.Get(), nullptr, 0, 0);
            checked(result, "timeline completion");
            if (result == S_OK)
                return;
            checked(card->device->GetDeviceRemovedReason(), "timeline device removed");
            if (std::chrono::steady_clock::now() >= until)
                throw std::runtime_error("timeline completion timed out");
            resting([] { std::this_thread::yield(); });
        }
    }

    SurfacePtr upload(const void* pixels, UINT pitch, int w, int h, DXGI_FORMAT format) {
        auto surface = card->take(w, h, format);
        const UINT sample = format == DXGI_FORMAT_R8_UNORM ? 1
                            : format == DXGI_FORMAT_R8G8_UNORM || format == DXGI_FORMAT_R16_UNORM
                                ? 2
                                : 4;
        if (!pixels || pitch < UINT(w) * sample)
            throw std::runtime_error("invalid timeline upload stride or pixels");
        card->context->UpdateSubresource(surface->texture.Get(), 0, nullptr, pixels, pitch, 0);
        return surface;
    }

    SurfacePtr on_card(const Image& image) {
        if (image.card) {
            auto s = std::static_pointer_cast<Surface>(image.card);
            if (s->device != card->device.Get())
                throw std::runtime_error("timeline picture belongs to another device");
            return s;
        }
        if (image.empty() || image.px.size() < image.stride() * std::size_t(image.height))
            throw std::runtime_error("invalid timeline pixels");
        auto s = upload(image.px.data(), UINT(image.stride()), image.width, image.height, kColour);
        image.card = s;
        return s;
    }

    template <typename Push>
    void run(ID3D11ComputeShader* shader, const Push& push, ID3D11UnorderedAccessView* target,
             std::array<ID3D11ShaderResourceView*, 4> sources, int x, int y) {
        static_assert(sizeof push <= 128);
        std::array<std::byte, 128> data{};
        std::memcpy(data.data(), &push, sizeof push);
        auto* ctx = card->context.Get();
        ctx->UpdateSubresource(constants.Get(), 0, nullptr, data.data(), 0, 0);
        ID3D11Buffer* buffer = constants.Get();
        ctx->CSSetConstantBuffers(0, 1, &buffer);
        ctx->CSSetShader(shader, nullptr, 0);
        ctx->CSSetShaderResources(0, UINT(sources.size()), sources.data());
        ctx->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
        ctx->Dispatch(UINT(x), UINT(y), 1);
        target = nullptr;
        sources.fill(nullptr);
        ctx->CSSetUnorderedAccessViews(0, 1, &target, nullptr);
        ctx->CSSetShaderResources(0, UINT(sources.size()), sources.data());
    }

    void place(const SurfacePtr& canvas, const SurfacePtr& picture, const Placement& where) {
        const auto push = place_push(canvas->shared.width, canvas->shared.height,
                                     picture->shared.width, picture->shared.height, where);
        if (!push)
            return;
        SurfacePtr back;
        if (!card->typed_load) {
            back = card->take(canvas->shared.width, canvas->shared.height, canvas->format);
            card->context->CopyResource(back->texture.Get(), canvas->texture.Get());
        }
        run(card->place.Get(), *push, canvas->target.Get(),
            {picture->views[0].Get(), nullptr, nullptr, back ? back->views[0].Get() : nullptr},
            (push->rect[2] - push->rect[0] + 15) / 16, (push->rect[3] - push->rect[1] + 15) / 16);
    }

    SurfacePtr plain(const Image& image) {
        auto source = on_card(image);
        if (source->format == kColour)
            return source;
        auto out = card->take(image.width, image.height, kColour);
        const float zero[4]{};
        card->context->ClearUnorderedAccessViewFloat(out->target.Get(), zero);
        Placement whole;
        whole.right = image.width;
        whole.bottom = image.height;
        place(out, source, whole);
        return out;
    }

    SurfacePtr decoded(const AVFrame& frame, int w, int h, int turns) {
        AVPixelFormat format = AVPixelFormat(frame.format);
        const bool hardware = format == AV_PIX_FMT_D3D11;
        const auto* frames =
            frame.hw_frames_ctx
                ? reinterpret_cast<const AVHWFramesContext*>(frame.hw_frames_ctx->data)
                : nullptr;
        if (hardware) {
            if (!frames)
                return {};
            format = frames->sw_format;
        }
        const auto layout = yuv_layout(format);
        if (!layout)
            return {};
        std::array<ID3D11ShaderResourceView*, 4> views{};
        std::array<SurfacePtr, 3> planes;
        if (hardware) {
            auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame.data[0]);
            if (!texture || (format != AV_PIX_FMT_NV12 && format != AV_PIX_FMT_P010))
                return {};
            ComPtr<ID3D11Device> device;
            texture->GetDevice(&device);
            if (device.Get() != card->device.Get())
                throw std::runtime_error("decoder and timeline devices differ");
            D3D11_TEXTURE2D_DESC desc{};
            texture->GetDesc(&desc);
            const auto slice = reinterpret_cast<std::uintptr_t>(frame.data[1]);
            if (slice >= desc.ArraySize || frame.width > int(desc.Width) ||
                frame.height > int(desc.Height))
                return {};
            // Decoder arrays need not be shader-readable. Copy this slice entirely on the GPU;
            // yuv_push still limits every sample to the actual, unpadded picture.
            planes[0] = card->take(int(desc.Width), int(desc.Height), desc.Format);
            card->context->CopySubresourceRegion(
                planes[0]->texture.Get(), 0, 0, 0, 0, texture,
                D3D11CalcSubresource(0, UINT(slice), desc.MipLevels), nullptr);
            views = {planes[0]->views[0].Get(), planes[0]->views[1].Get(),
                     planes[0]->views[1].Get(), nullptr};
        } else {
            for (int i = 0; i < (layout->pair ? 2 : 3); ++i) {
                if (!frame.data[i] || frame.linesize[i] <= 0)
                    return {};
                const int pw =
                    i ? AV_CEIL_RSHIFT(frame.width, layout->desc->log2_chroma_w) : frame.width;
                const int ph =
                    i ? AV_CEIL_RSHIFT(frame.height, layout->desc->log2_chroma_h) : frame.height;
                const bool pair = i && layout->pair;
                const DXGI_FORMAT pf =
                    layout->bytes == 1 ? (pair ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8_UNORM)
                                       : (pair ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R16_UNORM);
                planes[std::size_t(i)] = upload(frame.data[i], UINT(frame.linesize[i]), pw, ph, pf);
                views[std::size_t(i)] = planes[std::size_t(i)]->views[0].Get();
            }
            if (layout->pair)
                views[2] = views[1];
        }
        auto out = card->take(w, h, kColour);
        run(card->yuv.Get(), yuv_push(frame, format, *layout, w, h, turns), out->target.Get(),
            views, (w + 15) / 16, (h + 15) / 16);
        // The decoder can recycle its array slice as soon as this returns. Commands using
        // that slice and our copy are ordered on the same context, under FFmpeg's lock.
        return out;
    }
};

Gpu::Gpu(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Gpu::~Gpu() = default;

std::shared_ptr<Gpu> Gpu::open() {
    if (const char* wanted = std::getenv("MUNKICAST_RENDER_BACKEND");
        wanted && std::string_view(wanted) == "cpu")
        return {};
    try {
        return std::shared_ptr<Gpu>(new Gpu(std::make_unique<Impl>(Card::open())));
    } catch (const std::exception& e) {
        lc::warn("Timeline pictures are made without the graphics card: {}", e.what());
        return {};
    }
}

bool Gpu::failed() const {
    if (FAILED(impl_->card->device->GetDeviceRemovedReason()))
        impl_->failed = true;
    return impl_->failed;
}

AVBufferRef* Gpu::device() const {
    return impl_->card->ref;
}

Image Gpu::canvas(int w, int h, bool black) {
    Image out;
    out.width = w;
    out.height = h;
    impl_->attempt([&] {
        auto surface = impl_->card->take(w, h, kColour);
        const float clear[4]{0, 0, 0, black ? 1.0F : 0.0F};
        impl_->card->context->ClearUnorderedAccessViewFloat(surface->target.Get(), clear);
        out = as_image(surface, black);
    });
    return out;
}

void Gpu::place(Image& canvas, const Image& picture, const Placement& where) {
    impl_->attempt([&] {
        auto under = impl_->on_card(canvas), over = impl_->on_card(picture);
        // A whole opaque picture replaces the canvas without resampling or blending.
        if (picture.opaque && picture.width == canvas.width && picture.height == canvas.height &&
            over->format == under->format && where.mode == ldoc::BlendMode::Normal &&
            where.xx == 1.0 && where.yy == 1.0 && where.xy == 0.0 && where.yx == 0.0 &&
            where.tx == 0.0 && where.ty == 0.0 && where.left <= 0.0 && where.top <= 0.0 &&
            where.right >= picture.width && where.bottom >= picture.height && where.soft == 0.0 &&
            where.opacity >= 1.0) {
            if (under != over)
                impl_->card->context->CopyResource(under->texture.Get(), over->texture.Get());
            canvas.opaque = true;
            return;
        }
        impl_->place(under, over, where);
    });
}

Image Gpu::transition(K kind, const Image& from, const Image& to, double t) {
    t = std::clamp(t, 0.0, 1.0);
    if (auto placed = placed_transition(*this, kind, from, to, t))
        return *std::move(placed);
    Image out;
    impl_->attempt([&] {
        auto a = impl_->on_card(from), b = impl_->on_card(to);
        auto target = impl_->card->take(from.width, from.height, kColour);
        struct {
            int kind;
            float t;
        } push{int(kind), float(t)};
        impl_->run(impl_->card->mix.Get(), push, target->target.Get(),
                   {a->views[0].Get(), b->views[0].Get(), nullptr, nullptr}, (from.width + 15) / 16,
                   (from.height + 15) / 16);
        out = as_image(target, from.opaque && to.opaque);
    });
    return out;
}

Image Gpu::filtered(const Image& picture, const lcomp::VideoFilter& filter) {
    Image out = picture;
    impl_->attempt([&] {
        auto from = impl_->on_card(picture);
        SurfacePtr table;
        if (filter.auxiliary) {
            std::erase_if(impl_->tables,
                          [](const auto& entry) { return entry.second.first.expired(); });
            auto& [weak, known] = impl_->tables[filter.auxiliary.get()];
            if (!known) {
                const auto& p = *filter.auxiliary;
                known = impl_->upload(p.read_from(), p.stride, p.width, p.height, kColour);
                weak = filter.auxiliary;
            }
            table = known;
        }
        auto target = impl_->card->take(filter.width, filter.height, kWorked);
        struct {
            std::array<int, 4> info;
            std::array<float, 16> values;
        } push{{(filter.kind == 8 || filter.kind == 9) && !table ? 0 : filter.kind, 0, 0, 0},
               filter.values};
        impl_->run(impl_->card->filter.Get(), push, target->target.Get(),
                   {from->views[0].Get(), table ? table->views[0].Get() : from->views[0].Get(),
                    nullptr, nullptr},
                   (filter.width + 15) / 16, (filter.height + 15) / 16);
        out = as_image(target, false);
    });
    return out;
}

ImagePtr Gpu::decoded(const AVFrame& frame, int w, int h, int turns) {
    ImagePtr out;
    impl_->attempt([&] {
        if (auto surface = impl_->decoded(frame, w, h, turns))
            out = std::make_shared<Image>(as_image(surface, true));
    });
    return out;
}

bool Gpu::finish(Image& image, bool memory) {
    impl_->attempt([&] {
        if (!memory) {
            impl_->wait();
            return;
        }
        auto surface = impl_->plain(image);
        D3D11_TEXTURE2D_DESC desc{};
        surface->texture->GetDesc(&desc);
        D3D11_TEXTURE2D_DESC old{};
        if (impl_->staging)
            impl_->staging->GetDesc(&old);
        if (!impl_->staging || old.Width != desc.Width || old.Height != desc.Height) {
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = desc.MiscFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            impl_->staging.Reset();
            checked(impl_->card->device->CreateTexture2D(&desc, nullptr, &impl_->staging),
                    "timeline readback");
        }
        auto* ctx = impl_->card->context.Get();
        ctx->CopyResource(impl_->staging.Get(), surface->texture.Get());
        impl_->wait();
        D3D11_MAPPED_SUBRESOURCE mapped{};
        checked(ctx->Map(impl_->staging.Get(), 0, D3D11_MAP_READ, 0, &mapped),
                "timeline readback map");
        try {
            image.px.resize(image.stride() * std::size_t(image.height));
            for (int y = 0; y < image.height; ++y)
                std::memcpy(image.row(y),
                            static_cast<const std::uint8_t*>(mapped.pData) +
                                std::size_t(y) * mapped.RowPitch,
                            image.stride());
        } catch (...) {
            ctx->Unmap(impl_->staging.Get(), 0);
            throw;
        }
        ctx->Unmap(impl_->staging.Get(), 0);
        image.card = surface;
    });
    return !impl_->failed;
}

std::span<const std::uint8_t> Gpu::wire(const Image& image, Wire layout) {
    if (image.width % 4 || image.height % 2 || image.empty())
        return {};
    const bool ten = layout == Wire::Yuv422p10;
    const UINT size = UINT(image.width) * UINT(image.height) * (ten ? 4 : 3) / (ten ? 1 : 2);
    impl_->attempt([&] {
        if (impl_->packed_size < size) {
            impl_->packed_view.Reset();
            impl_->packed.Reset();
            impl_->packed_staging.Reset();
            D3D11_BUFFER_DESC desc{};
            desc.ByteWidth = size;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            checked(impl_->card->device->CreateBuffer(&desc, nullptr, &impl_->packed),
                    "encoder buffer");
            D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
            view.Format = DXGI_FORMAT_R32_UINT;
            view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            view.Buffer.NumElements = size / 4;
            checked(impl_->card->device->CreateUnorderedAccessView(impl_->packed.Get(), &view,
                                                                   &impl_->packed_view),
                    "encoder buffer view");
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            checked(impl_->card->device->CreateBuffer(&desc, nullptr, &impl_->packed_staging),
                    "encoder readback");
            impl_->packed_size = size;
        }
        const std::array<int, 4> push{image.width, image.height, image.width * (ten ? 2 : 1), ten};
        auto source = impl_->on_card(image);
        impl_->run(impl_->card->wire.Get(), push, impl_->packed_view.Get(),
                   {source->views[0].Get(), nullptr, nullptr, nullptr}, (image.width / 4 + 7) / 8,
                   (image.height / (ten ? 1 : 2) + 7) / 8);
        auto* ctx = impl_->card->context.Get();
        ctx->CopyResource(impl_->packed_staging.Get(), impl_->packed.Get());
        impl_->wait();
        impl_->bytes.resize(size);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        checked(ctx->Map(impl_->packed_staging.Get(), 0, D3D11_MAP_READ, 0, &mapped),
                "encoder readback map");
        std::memcpy(impl_->bytes.data(), mapped.pData, size);
        ctx->Unmap(impl_->packed_staging.Get(), 0);
    });
    return impl_->failed ? std::span<const std::uint8_t>{}
                         : std::span<const std::uint8_t>(impl_->bytes.data(), size);
}

const Gpu::Shared* Gpu::shared(const Image& image) {
    const auto* surface = static_cast<const Surface*>(image.card.get());
    return surface && surface->format == kColour && surface->shared.handle ? &surface->shared
                                                                           : nullptr;
}
} // namespace lcut

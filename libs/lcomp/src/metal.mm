// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <lcomp/metal.hpp>
#include <lcore/log.hpp>
#import <Metal/Metal.h>
#import <CoreVideo/CoreVideo.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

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
int axis(int i, int dest, int src, bool flip) {
    return int(long(flip ? dest - 1 - i : i) * src / dest);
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
    [encoder endEncoding];
}
}

struct MetalCompositor::State {
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLComputePipelineState> clear, composite, output, nv12;
    CVMetalTextureCacheRef cache = nullptr;
    CVPixelBufferPoolRef pool = nullptr;
    int pool_width = 0, pool_height = 0;
    bool nv12_notice = false;
    std::vector<id<MTLTexture>> textures;
    std::size_t cursor = 0, bytes = 0;
    ~State() {
        if (pool) CVPixelBufferPoolRelease(pool);
        if (cache) CFRelease(cache);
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
    id<MTLTexture> scene(const DrawPlan& plan, id<MTLCommandBuffer> command, bool transparent,
                         int depth, std::string& error) {
        if (depth > 64) { error = "Metal scene nesting exceeds 64 levels"; return nil; }
        auto target = texture(plan.width, plan.height, MTLPixelFormatRGBA16Float, false, error);
        if (!target) return nil;
        auto encoder = [command computeCommandEncoder];
        if (!encoder) { error = "Cannot create Metal command encoder"; return nil; }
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
            p.flags = {op.quarter, op.flip_x, op.flip_y, op.colour ? 0 : op.nested ? 2 : 1};
            p.opacity = {static_cast<float>(std::clamp(op.opacity, 0.0, 1.0)),
                         static_cast<float>(op.blend), 0, 0};
            p.crop = op.crop;
            id<MTLTexture> input = nil;
            if (op.colour) {
                const auto& c = *op.colour;
                p.colour = {static_cast<float>(c.r), static_cast<float>(c.g),
                            static_cast<float>(c.b), static_cast<float>(c.a)};
            } else if (op.nested) {
                input = scene(*op.nested, command, true, depth + 1, error);
                if (!input) return nil;
            } else {
                if (!op.image.read_from() || !valid_size(op.image.width, op.image.height)) continue;
                const auto row = static_cast<std::size_t>(op.image.width) * 4;
                const auto need = static_cast<std::size_t>(op.image.stride) *
                                  static_cast<std::size_t>(op.image.height - 1) + row;
                if (op.image.stride < row || (!op.image.borrowed && op.image.pixels.size() < need)) {
                    error = "Metal source image has insufficient pixels"; return nil;
                }
                input = texture(op.image.width, op.image.height,
                    op.bgra ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA8Unorm, true, error);
                if (!input) return nil;
                [input replaceRegion:MTLRegionMake2D(0, 0, input.width, input.height) mipmapLevel:0
                    withBytes:op.image.read_from() bytesPerRow:op.image.stride];
            }
            encoder = [command computeCommandEncoder];
            if (!encoder) { error = "Cannot create Metal command encoder"; return nil; }
            [encoder setTexture:target atIndex:0];
            // A solid still binds a valid read texture; it is never sampled by the shader.
            [encoder setTexture:input ? input : target atIndex:1];
            [encoder setBytes:&p length:sizeof(p) atIndex:0];
            dispatch(encoder, composite, x1 - x0, y1 - y0);
        }
        return target;
    }
    id<MTLTexture> convert(id<MTLTexture> source, int w, int h, id<MTLCommandBuffer> command,
                           std::string& error) {
        auto target = texture(w, h, MTLPixelFormatRGBA8Unorm, true, error);
        if (!target) return nil;
        auto encoder = [command computeCommandEncoder];
        if (!encoder) { error = "Cannot create Metal output encoder"; return nil; }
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
        for (const auto& [name, pipeline] : {
                 std::pair{"clear_canvas", &s.clear}, std::pair{"composite", &s.composite},
                 std::pair{"output_rgba", &s.output}, std::pair{"output_nv12", &s.nv12}}) {
            auto function = [library newFunctionWithName:[NSString stringWithUTF8String:name]];
            *pipeline = [s.device newComputePipelineStateWithFunction:function error:&why];
            if (!*pipeline) { error = message(why); return {}; }
        }
        lc::info("Metal composite: {}", s.device.name.UTF8String);
        return result;
    }
}

bool MetalCompositor::supports(const DrawPlan& plan) {
    // ponytail: existing filter semantics stay on CPU until their Metal kernels are validated.
    if (!plan.filters.empty()) return false;
    for (const auto& op : plan.ops)
        if (!op.filters.empty() || op.device_image || op.yuv ||
            (op.nested && !supports(*op.nested))) return false;
    return true;
}

std::optional<Picture> MetalCompositor::render(const DrawPlan& plan, std::uint32_t max_edge,
                                               std::string& error, Picture* full_output,
                                               std::array<std::uint32_t, 2> nv12_size) {
    error.clear();
    @autoreleasepool {
        if (!supports(plan)) { error = "This scene requires CPU filters or source conversion"; return {}; }
        Picture picture;
        picture.width = plan.width; picture.height = plan.height;
        picture.status = plan.status; picture.gaps = plan.gaps;
        if (plan.status == PictureStatus::Unsupported) {
            if (full_output) *full_output = picture;
            return picture;
        }
        auto& s = *state_;
        s.cursor = s.bytes = 0;
        auto command = [s.queue commandBuffer];
        if (!command) { error = "Cannot create Metal command buffer"; return {}; }
        auto canvas = s.scene(plan, command, false, 0, error);
        if (!canvas) return {};
        const int edge = std::max(plan.width, plan.height);
        const auto limit = max_edge ? std::min(max_edge, static_cast<std::uint32_t>(edge)) :
                                     static_cast<std::uint32_t>(edge);
        const int w = std::max(1, static_cast<int>(static_cast<std::int64_t>(plan.width) * limit / edge));
        const int h = std::max(1, static_cast<int>(static_cast<std::int64_t>(plan.height) * limit / edge));
        auto preview = s.convert(canvas, w, h, command, error);
        if (!preview) return {};
        id<MTLTexture> full = nil;
        std::shared_ptr<NativeFrame> native;
        if (full_output && nv12_size[0] && nv12_size[1]) {
            if (nv12_size[0] <= kMaxPreviewEdge && nv12_size[1] <= kMaxPreviewEdge)
                native = s.native_frame(static_cast<int>(nv12_size[0]), static_cast<int>(nv12_size[1]));
            if (native) {
                auto encoder = [command computeCommandEncoder];
                if (!encoder) { error = "Cannot create Metal NV12 encoder"; return {}; }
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
                s.convert(canvas, plan.width, plan.height, command, error);
            if (!full) return {};
        }
        [command commit];
        [command waitUntilCompleted];
        if (command.status != MTLCommandBufferStatusCompleted) {
            error = message(command.error); return {};
        }
        const auto read = [&](id<MTLTexture> image) {
            Picture out = picture;
            out.width = static_cast<int>(image.width); out.height = static_cast<int>(image.height);
            out.stride = static_cast<std::uint32_t>(out.width) * 4;
            out.pixels.resize(static_cast<std::size_t>(out.stride) * image.height);
            [image getBytes:out.pixels.data() bytesPerRow:out.stride
                fromRegion:MTLRegionMake2D(0, 0, image.width, image.height) mipmapLevel:0];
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
        return out;
    }
}
} // namespace lcomp

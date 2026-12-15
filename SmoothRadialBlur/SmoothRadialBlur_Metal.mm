/*
    Metal path for Smooth Radial Blur: same passes as the CPU path (SRB_Common.h),
    with float textures so the GPU's own bilinear filter does the sampling.
    Compiled at runtime from source (no Metal toolchain needed to build).
*/

#import <Metal/Metal.h>
#include "SRB_Common.h"

static const char* kShaderSource = R"METAL(
#include <metal_stdlib>
using namespace metal;

struct LoadP { int w, h, pitch; };
struct PassP { int w, h, n, pitch; float2 c, dstOrg, srcOrg, srcInv; float weight; int repeatEdge, store, add; };

// AE GPU worlds are BGRA float, straight alpha. Work textures are premultiplied.
kernel void load_src(device const float4* in [[buffer(0)]], texture2d<float, access::write> dst [[texture(0)]],
                     constant LoadP& p [[buffer(1)]], uint2 g [[thread_position_in_grid]])
{
    if ((int)g.x >= p.w || (int)g.y >= p.h) return;
    float4 c = in[(int)g.y * p.pitch + (int)g.x];
    dst.write(float4(c.xyz * c.w, c.w), g);
}

static float4 gather(texture2d<float> src, float2 q, constant PassP& p, constant float2* taps)
{
    constexpr sampler edge(coord::normalized, address::clamp_to_edge, filter::linear);
    constexpr sampler zero(coord::normalized, address::clamp_to_zero, filter::linear);
    float4 acc = float4(0.0);
    float2 base = (p.c - p.srcOrg) * p.srcInv, dir = (q - p.c) * p.srcInv;
    if (p.repeatEdge)
        for (int i = 0; i < p.n; ++i) acc += taps[i].y * src.sample(edge, base + dir * taps[i].x);
    else
        for (int i = 0; i < p.n; ++i) acc += taps[i].y * src.sample(zero, base + dir * taps[i].x);
    return acc;
}

kernel void pass_tex(texture2d<float> src [[texture(0)]], texture2d<float, access::write> dst [[texture(1)]],
                     constant PassP& p [[buffer(0)]], constant float2* taps [[buffer(1)]],
                     uint2 g [[thread_position_in_grid]])
{
    if ((int)g.x >= p.w || (int)g.y >= p.h) return;
    dst.write(gather(src, float2(g) + 0.5 + p.dstOrg, p, taps), g);
}

kernel void pass_out(texture2d<float> src [[texture(0)]], device float4* out [[buffer(2)]],
                     constant PassP& p [[buffer(0)]], constant float2* taps [[buffer(1)]],
                     uint2 g [[thread_position_in_grid]])
{
    if ((int)g.x >= p.w || (int)g.y >= p.h) return;
    float4 v = gather(src, float2(g) + 0.5 + p.dstOrg, p, taps) * p.weight;
    device float4& o = out[(int)g.y * p.pitch + (int)g.x];
    if (p.add) v += o;
    if (p.store) v = v.w > 1e-6 ? float4(v.xyz / v.w, v.w) : float4(0.0);
    o = v;
}
)METAL";

struct LoadP { int w, h, pitch; };
struct PassP
{
    int w, h, n, pitch;
    float c[2], dstOrg[2], srcOrg[2], srcInv[2];
    float weight;
    int repeatEdge, store, add;
};

struct MetalCtx
{
    id<MTLComputePipelineState> load, passTex, passOut;
    MTLPixelFormat fmt;
};

void* SRB_MetalSetup(void* devicePV)
{
    @autoreleasepool
    {
        id<MTLDevice> device = (id<MTLDevice>)devicePV;
        NSError* error = nil;
        id<MTLLibrary> lib = [[device newLibraryWithSource:[NSString stringWithUTF8String:kShaderSource]
                                                   options:nil
                                                     error:&error] autorelease];
        if (!lib)
        {
            NSLog(@"SmoothRadialBlur: Metal compile failed: %@", error);
            return nullptr;
        }
        auto make = [&](NSString* name) -> id<MTLComputePipelineState> {
            id<MTLFunction> fn = [[lib newFunctionWithName:name] autorelease];
            NSError* e = nil;
            return fn ? [device newComputePipelineStateWithFunction:fn error:&e] : nil;
        };
        MetalCtx* ctx = new MetalCtx();
        ctx->load = make(@"load_src");
        ctx->passTex = make(@"pass_tex");
        ctx->passOut = make(@"pass_out");
        ctx->fmt = device.supports32BitFloatFiltering ? MTLPixelFormatRGBA32Float : MTLPixelFormatRGBA16Float;
        if (!ctx->load || !ctx->passTex || !ctx->passOut)
        {
            SRB_MetalSetdown(ctx);
            return nullptr;
        }
        return ctx;
    }
}

void SRB_MetalSetdown(void* p)
{
    MetalCtx* ctx = reinterpret_cast<MetalCtx*>(p);
    if (!ctx)
    {
        return;
    }
    [ctx->load release];
    [ctx->passTex release];
    [ctx->passOut release];
    delete ctx;
}

bool SRB_MetalRender(void* pv, const SRB_GPUJob& job)
{
    MetalCtx* ctx = reinterpret_cast<MetalCtx*>(pv);
    if (!ctx)
    {
        return false;
    }
    @autoreleasepool
    {
        id<MTLDevice> device = (id<MTLDevice>)job.device;
        id<MTLCommandQueue> queue = (id<MTLCommandQueue>)job.queue;
        const MTLSize tg = MTLSizeMake(16, 16, 1);
        auto groups = [](int w, int h) { return MTLSizeMake((w + 15) / 16, (h + 15) / 16, 1); };
        auto newTex = [&](int w, int h) -> id<MTLTexture> {
            if (w > 16384 || h > 16384)
            {
                return nil;
            }
            MTLTextureDescriptor* d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:ctx->fmt
                                                                                        width:std::max(w, 1)
                                                                                       height:std::max(h, 1)
                                                                                    mipmapped:NO];
            d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            d.storageMode = MTLStorageModePrivate;
            return [[device newTextureWithDescriptor:d] autorelease];
        };

        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLTexture> input = job.hasInput ? newTex(job.inW, job.inH) : nil;
        if (!cb || !input)
        {
            return false;
        }
        // Everything that can fail is allocated before encoding starts.
        const double rmax = SRB_MaxRadius(job.out, job.cx, job.cy);
        const std::vector<SRB_Run> runs = SRB_BuildRuns(job.range, rmax);
        std::vector<std::vector<SRB_Rect>> rects(runs.size());
        std::vector<std::vector<id<MTLTexture>>> tex(runs.size());
        for (size_t r = 0; r < runs.size(); ++r)
        {
            for (size_t i = 0; i < runs[r].passes.size(); ++i)
            {
                rects[r].push_back(SRB_PassRect(job.out, job.cx, job.cy, runs[r].passes[i].reach));
                const bool last = i + 1 == runs[r].passes.size();
                tex[r].push_back(last ? nil : newTex(rects[r][i].W(), rects[r][i].H()));
                if (!last && !tex[r][i])
                {
                    return false;
                }
            }
        }

        id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];
        LoadP lp = {job.inW, job.inH, job.inPitch};
        [enc setComputePipelineState:ctx->load];
        [enc setBuffer:(id<MTLBuffer>)job.inMem offset:0 atIndex:0];
        [enc setBytes:&lp length:sizeof(lp) atIndex:1];
        [enc setTexture:input atIndex:0];
        [enc dispatchThreadgroups:groups(job.inW, job.inH) threadsPerThreadgroup:tg];

        std::vector<float> s, w, taps;
        for (size_t r = 0; r < runs.size(); ++r)
        {
            const SRB_Run& run = runs[r];
            id<MTLTexture> src = input;
            SRB_Rect sr = {job.inL, job.inT, job.inL + job.inW, job.inT + job.inH};
            for (size_t i = 0; i < run.passes.size(); ++i)
            {
                const bool last = i + 1 == run.passes.size();
                const SRB_Rect dr = rects[r][i];
                SRB_Taps(run.passes[i], run.mirror && i == 0, s, w);
                taps.resize(s.size() * 2);
                for (size_t k = 0; k < s.size(); ++k)
                {
                    taps[2 * k] = s[k];
                    taps[2 * k + 1] = w[k];
                }
                PassP p;
                p.w = dr.W();
                p.h = dr.H();
                p.n = (int)s.size();
                p.pitch = job.outPitch;
                p.c[0] = job.cx;
                p.c[1] = job.cy;
                p.dstOrg[0] = dr.l;
                p.dstOrg[1] = dr.t;
                p.srcOrg[0] = sr.l;
                p.srcOrg[1] = sr.t;
                p.srcInv[0] = 1.0f / sr.W();
                p.srcInv[1] = 1.0f / sr.H();
                p.weight = run.weight;
                p.repeatEdge = job.repeatEdge || i > 0;
                p.store = last && r + 1 == runs.size();
                p.add = r > 0;
                [enc setComputePipelineState:last ? ctx->passOut : ctx->passTex];
                [enc setTexture:src atIndex:0];
                [enc setBytes:&p length:sizeof(p) atIndex:0];
                // setBytes is limited to 4 KB
                if (taps.size() * 4 <= 4096)
                {
                    [enc setBytes:taps.data() length:taps.size() * 4 atIndex:1];
                }
                else
                {
                    id<MTLBuffer> tb = [[device newBufferWithBytes:taps.data()
                                                            length:taps.size() * 4
                                                           options:MTLResourceStorageModeShared] autorelease];
                    [enc setBuffer:tb offset:0 atIndex:1];
                }
                if (last)
                {
                    [enc setBuffer:(id<MTLBuffer>)job.outMem offset:0 atIndex:2];
                }
                else
                {
                    [enc setTexture:tex[r][i] atIndex:1];
                }
                [enc dispatchThreadgroups:groups(p.w, p.h) threadsPerThreadgroup:tg];
                src = tex[r][i];
                sr = dr;
            }
        }
        [enc endEncoding];
        [cb commit];

        static bool logged = false; // one line per process, to confirm the GPU path is live
        if (!logged)
        {
            logged = true;
            NSLog(@"SmoothRadialBlur: Metal render active (%@)", device.name);
        }
        return true;
    }
}

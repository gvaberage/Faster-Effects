/*
    Metal path for Smooth Compound Blur.

    Same algorithm as the CPU path (see SCB_Common.h): per-pixel sigma, blend
    of two neighbouring Gaussian levels computed on a box-downsampled pyramid.
    Compiled at runtime from source (no Metal toolchain needed to build).
*/

#import <Metal/Metal.h>
#include <algorithm>
#include <cmath>
#include "SCB_Common.h"

static const char* kShaderSource = R"METAL(
#include <metal_stdlib>
using namespace metal;

struct LoadP  { int inW, inH, inPitch, offX, offY, bufW, bufH, repeatEdge, hasInput; };
struct DownP  { int sw, sh, dw, dh; };
struct FirP   { int w, h, radius, horizontal; };
struct SigP   { int outW, outH, mapW, mapH, mapPitch; float ax, bx, ay, by, maxSigma; int invert, useAlpha; };
struct BlendP { int outW, outH, outPitch, pad; float sigA, sigB; int fA, fB, wA, hA, wB, hB, first, last, hasSigma; };

// AE GPU worlds are BGRA float, straight alpha. Work buffers are premultiplied.
kernel void load_src(device const float4* in [[buffer(0)]], device float4* out [[buffer(1)]],
                     constant LoadP& p [[buffer(2)]], uint2 g [[thread_position_in_grid]])
{
    if ((int)g.x >= p.bufW || (int)g.y >= p.bufH) return;
    float4 v = float4(0.0);
    if (p.hasInput)
    {
        int ix = (int)g.x + p.offX, iy = (int)g.y + p.offY;
        bool inside = ix >= 0 && iy >= 0 && ix < p.inW && iy < p.inH;
        if (p.repeatEdge)
        {
            ix = clamp(ix, 0, p.inW - 1);
            iy = clamp(iy, 0, p.inH - 1);
            inside = true;
        }
        if (inside)
        {
            float4 c = in[iy * p.inPitch + ix];
            v = float4(c.xyz * c.w, c.w);
        }
    }
    out[g.y * p.bufW + g.x] = v;
}

kernel void down2(device const float4* src [[buffer(0)]], device float4* dst [[buffer(1)]],
                  constant DownP& p [[buffer(2)]], uint2 g [[thread_position_in_grid]])
{
    if ((int)g.x >= p.dw || (int)g.y >= p.dh) return;
    int x0 = min(2 * (int)g.x, p.sw - 1), x1 = min(2 * (int)g.x + 1, p.sw - 1);
    int y0 = min(2 * (int)g.y, p.sh - 1), y1 = min(2 * (int)g.y + 1, p.sh - 1);
    dst[g.y * p.dw + g.x] = 0.25 * (src[y0 * p.sw + x0] + src[y0 * p.sw + x1] + src[y1 * p.sw + x0] + src[y1 * p.sw + x1]);
}

kernel void fir(device const float4* src [[buffer(0)]], device float4* dst [[buffer(1)]],
                constant FirP& p [[buffer(2)]], constant float* wts [[buffer(3)]], uint2 g [[thread_position_in_grid]])
{
    if ((int)g.x >= p.w || (int)g.y >= p.h) return;
    float4 acc = float4(0.0);
    if (p.horizontal)
    {
        int row = (int)g.y * p.w;
        for (int i = -p.radius; i <= p.radius; ++i)
            acc += wts[i + p.radius] * src[row + clamp((int)g.x + i, 0, p.w - 1)];
    }
    else
    {
        for (int i = -p.radius; i <= p.radius; ++i)
            acc += wts[i + p.radius] * src[clamp((int)g.y + i, 0, p.h - 1) * p.w + g.x];
    }
    dst[g.y * p.w + g.x] = acc;
}

kernel void sigma_from_map(device const float4* map [[buffer(0)]], device float* sig [[buffer(1)]],
                           constant SigP& p [[buffer(2)]], uint2 g [[thread_position_in_grid]])
{
    if ((int)g.x >= p.outW || (int)g.y >= p.outH) return;
    float mx = p.ax * (float)g.x + p.bx, my = p.ay * (float)g.y + p.by;
    int x0 = (int)floor(mx), y0 = (int)floor(my);
    float fx = mx - x0, fy = my - y0;
    int xa = clamp(x0, 0, p.mapW - 1), xb = clamp(x0 + 1, 0, p.mapW - 1);
    int ya = clamp(y0, 0, p.mapH - 1), yb = clamp(y0 + 1, 0, p.mapH - 1);
    float4 c00 = map[ya * p.mapPitch + xa], c10 = map[ya * p.mapPitch + xb];
    float4 c01 = map[yb * p.mapPitch + xa], c11 = map[yb * p.mapPitch + xb];
    // alpha or luma * alpha per sample (BGRA), then bilinear
    float3 k = float3(0.0722, 0.7152, 0.2126);
    float l00 = c00.w, l10 = c10.w, l01 = c01.w, l11 = c11.w;
    if (!p.useAlpha)
    {
        l00 *= dot(c00.xyz, k);
        l10 *= dot(c10.xyz, k);
        l01 *= dot(c01.xyz, k);
        l11 *= dot(c11.xyz, k);
    }
    float v = clamp(mix(mix(l00, l10, fx), mix(l01, l11, fx), fy), 0.0, 1.0);
    if (p.invert) v = 1.0 - v;
    sig[g.y * p.outW + g.x] = v * p.maxSigma;
}

static float4 sample_level(device const float4* L, int w, int h, int f, float X, float Y)
{
    float u = (X + 0.5) / (float)f - 0.5, v = (Y + 0.5) / (float)f - 0.5;
    int x0 = (int)floor(u), y0 = (int)floor(v);
    float fx = u - x0, fy = v - y0;
    int xa = clamp(x0, 0, w - 1), xb = clamp(x0 + 1, 0, w - 1);
    int ya = clamp(y0, 0, h - 1), yb = clamp(y0 + 1, 0, h - 1);
    return mix(mix(L[ya * w + xa], L[ya * w + xb], fx), mix(L[yb * w + xa], L[yb * w + xb], fx), fy);
}

kernel void blend(device const float* sig [[buffer(0)]], device const float4* A [[buffer(1)]],
                  device const float4* B [[buffer(2)]], device float4* out [[buffer(3)]],
                  constant BlendP& p [[buffer(4)]], uint2 g [[thread_position_in_grid]])
{
    if ((int)g.x >= p.outW || (int)g.y >= p.outH) return;
    float s = p.hasSigma ? sig[g.y * p.outW + g.x] : 0.0;
    if (!p.first && s < p.sigA) return;
    if (!p.last && s >= p.sigB) return;

    float X = (float)((int)g.x + p.pad), Y = (float)((int)g.y + p.pad);
    float4 a = sample_level(A, p.wA, p.hA, p.fA, X, Y);
    float4 v = a;
    if (p.sigB > p.sigA && s > p.sigA)
    {
        float t = clamp((s * s - p.sigA * p.sigA) / (p.sigB * p.sigB - p.sigA * p.sigA), 0.0, 1.0);
        v = mix(a, sample_level(B, p.wB, p.hB, p.fB, X, Y), t);
    }
    float4 o = float4(0.0);
    if (v.w > 1e-6) o = float4(v.xyz / v.w, v.w);
    out[g.y * p.outPitch + g.x] = o;
}
)METAL";

struct LoadP  { int inW, inH, inPitch, offX, offY, bufW, bufH, repeatEdge, hasInput; };
struct DownP  { int sw, sh, dw, dh; };
struct FirP   { int w, h, radius, horizontal; };
struct SigP   { int outW, outH, mapW, mapH, mapPitch; float ax, bx, ay, by, maxSigma; int invert, useAlpha; };
struct BlendP { int outW, outH, outPitch, pad; float sigA, sigB; int fA, fB, wA, hA, wB, hB, first, last, hasSigma; };

struct MetalCtx
{
    id<MTLComputePipelineState> load, down, fir, sigma, blend;
};

void* SCB_MetalSetup(void* devicePV)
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
            NSLog(@"SmoothCompoundBlur: Metal compile failed: %@", error);
            return nullptr;
        }
        auto make = [&](const char* name) -> id<MTLComputePipelineState> {
            id<MTLFunction> fn = [[lib newFunctionWithName:[NSString stringWithUTF8String:name]] autorelease];
            NSError* e = nil;
            return fn ? [device newComputePipelineStateWithFunction:fn error:&e] : nil;
        };
        MetalCtx* ctx = new MetalCtx();
        ctx->load = make("load_src");
        ctx->down = make("down2");
        ctx->fir = make("fir");
        ctx->sigma = make("sigma_from_map");
        ctx->blend = make("blend");
        if (!ctx->load || !ctx->down || !ctx->fir || !ctx->sigma || !ctx->blend)
        {
            SCB_MetalSetdown(ctx);
            return nullptr;
        }
        return ctx;
    }
}

void SCB_MetalSetdown(void* p)
{
    MetalCtx* ctx = reinterpret_cast<MetalCtx*>(p);
    if (!ctx)
    {
        return;
    }
    [ctx->load release];
    [ctx->down release];
    [ctx->fir release];
    [ctx->sigma release];
    [ctx->blend release];
    delete ctx;
}

namespace
{
MTLSize Groups(int w, int h)
{
    return MTLSizeMake((w + 15) / 16, (h + 15) / 16, 1);
}
} // namespace

bool SCB_MetalRender(void* p, const SCB_GPUJob& job)
{
    MetalCtx* ctx = reinterpret_cast<MetalCtx*>(p);
    if (!ctx)
    {
        return false;
    }

    @autoreleasepool
    {
        id<MTLDevice> device = (id<MTLDevice>)job.device;
        id<MTLCommandQueue> queue = (id<MTLCommandQueue>)job.queue;
        const MTLSize tg = MTLSizeMake(16, 16, 1);

        const int bufW = job.outW + 2 * job.pad, bufH = job.outH + 2 * job.pad;
        const NSUInteger full = (NSUInteger)bufW * bufH * 16;
        const MTLResourceOptions priv = MTLResourceStorageModePrivate;

        std::vector<float> sig = SCB_BuildLevels(job.maxSigma, job.quality);
        const bool hasSigma = job.mapMem && job.maxSigma > 0;
        if (!hasSigma)
        {
            sig.assign(1, 0.0f);
        }
        std::vector<SCB_Level> levels;
        int maxF = 1;
        for (float s : sig)
        {
            levels.push_back(SCB_MakeLevel(s));
            maxF = std::max(maxF, levels.back().f);
        }

        // pyramid: pyr[0] = src at full res, pyr[k] = factor 2^k
        std::vector<id<MTLBuffer>> pyr;
        std::vector<int> pw, ph;
        pyr.push_back([device newBufferWithLength:full options:priv]);
        pw.push_back(bufW);
        ph.push_back(bufH);
        for (int f = 2; f <= maxF; f *= 2)
        {
            int w = (pw.back() + 1) / 2, h = (ph.back() + 1) / 2;
            pyr.push_back([device newBufferWithLength:(NSUInteger)w * h * 16 options:priv]);
            pw.push_back(w);
            ph.push_back(h);
        }
        const bool multi = levels.size() > 1;
        id<MTLBuffer> tmp = multi ? [device newBufferWithLength:full options:priv] : nil;
        id<MTLBuffer> slot[2] = {multi ? [device newBufferWithLength:full options:priv] : nil,
                                 multi ? [device newBufferWithLength:full options:priv] : nil};
        id<MTLBuffer> sigBuf =
            hasSigma ? [device newBufferWithLength:(NSUInteger)job.outW * job.outH * 4 options:priv] : nil;

        bool ok = pyr[0] && (!multi || (tmp && slot[0] && slot[1])) && (!hasSigma || sigBuf);
        for (auto b : pyr)
        {
            ok = ok && b;
        }

        if (ok)
        {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cb computeCommandEncoder];

            LoadP lp = {job.inW, job.inH, job.inPitch, job.inOffX, job.inOffY, bufW, bufH, job.repeatEdge, job.hasInput};
            [enc setComputePipelineState:ctx->load];
            [enc setBuffer:(id<MTLBuffer>)job.inMem offset:0 atIndex:0];
            [enc setBuffer:pyr[0] offset:0 atIndex:1];
            [enc setBytes:&lp length:sizeof(lp) atIndex:2];
            [enc dispatchThreadgroups:Groups(bufW, bufH) threadsPerThreadgroup:tg];

            [enc setComputePipelineState:ctx->down];
            for (size_t k = 1; k < pyr.size(); ++k)
            {
                DownP dp = {pw[k - 1], ph[k - 1], pw[k], ph[k]};
                [enc setBuffer:pyr[k - 1] offset:0 atIndex:0];
                [enc setBuffer:pyr[k] offset:0 atIndex:1];
                [enc setBytes:&dp length:sizeof(dp) atIndex:2];
                [enc dispatchThreadgroups:Groups(pw[k], ph[k]) threadsPerThreadgroup:tg];
            }

            if (hasSigma)
            {
                SigP sp = {job.outW, job.outH, job.mapW, job.mapH, job.mapPitch,
                           job.mapAx, job.mapBx, job.mapAy, job.mapBy, job.maxSigma, job.invert, job.mapUseAlpha};
                [enc setComputePipelineState:ctx->sigma];
                [enc setBuffer:(id<MTLBuffer>)job.mapMem offset:0 atIndex:0];
                [enc setBuffer:sigBuf offset:0 atIndex:1];
                [enc setBytes:&sp length:sizeof(sp) atIndex:2];
                [enc dispatchThreadgroups:Groups(job.outW, job.outH) threadsPerThreadgroup:tg];
            }

            // level k lives in: k == 0 -> pyr[0], else slot[(k - 1) % 2]
            auto levelBuf = [&](int k) { return k == 0 ? pyr[0] : slot[(k - 1) % 2]; };
            auto levelPyr = [&](int k) { return levels[k].pyr; };

            const int nInt = (int)levels.size() - 1;
            for (int k = 0; k <= std::max(nInt - 1, 0); ++k)
            {
                const int kb = nInt > 0 ? k + 1 : 0;
                if (nInt > 0)
                {
                    // compute level k+1: FIR on its pyramid level
                    const int pi = levelPyr(kb);
                    const int w = pw[pi], h = ph[pi];
                    const std::vector<float> wts = SCB_Kernel(levels[kb].sigmaL);
                    const int r = (int)wts.size() / 2;

                    [enc setComputePipelineState:ctx->fir];
                    FirP fh = {w, h, r, 1};
                    [enc setBuffer:pyr[pi] offset:0 atIndex:0];
                    [enc setBuffer:tmp offset:0 atIndex:1];
                    [enc setBytes:&fh length:sizeof(fh) atIndex:2];
                    [enc setBytes:wts.data() length:wts.size() * sizeof(float) atIndex:3];
                    [enc dispatchThreadgroups:Groups(w, h) threadsPerThreadgroup:tg];

                    FirP fv = {w, h, r, 0};
                    [enc setBuffer:tmp offset:0 atIndex:0];
                    [enc setBuffer:levelBuf(kb) offset:0 atIndex:1];
                    [enc setBytes:&fv length:sizeof(fv) atIndex:2];
                    [enc dispatchThreadgroups:Groups(w, h) threadsPerThreadgroup:tg];
                }

                const int pa = levelPyr(k), pb = levelPyr(kb);
                BlendP bp = {job.outW, job.outH, job.outPitch, job.pad,
                             levels[k].sigma, levels[kb].sigma,
                             levels[k].f, levels[kb].f, pw[pa], ph[pa], pw[pb], ph[pb],
                             k == 0, k >= nInt - 1, hasSigma};
                [enc setComputePipelineState:ctx->blend];
                [enc setBuffer:sigBuf ? sigBuf : pyr[0] offset:0 atIndex:0];
                [enc setBuffer:levelBuf(k) offset:0 atIndex:1];
                [enc setBuffer:levelBuf(kb) offset:0 atIndex:2];
                [enc setBuffer:(id<MTLBuffer>)job.outMem offset:0 atIndex:3];
                [enc setBytes:&bp length:sizeof(bp) atIndex:4];
                [enc dispatchThreadgroups:Groups(job.outW, job.outH) threadsPerThreadgroup:tg];
            }

            [enc endEncoding];
            [cb commit];
            ok = cb.error == nil;

            static bool logged = false; // one line per process, to confirm the GPU path is live
            if (!logged)
            {
                logged = true;
                NSLog(@"SmoothCompoundBlur: Metal render active (%@)", device.name);
            }
        }

        // command buffer retains what it uses
        for (auto b : pyr)
        {
            [b release];
        }
        [tmp release];
        [slot[0] release];
        [slot[1] release];
        [sigBuf release];
        return ok;
    }
}

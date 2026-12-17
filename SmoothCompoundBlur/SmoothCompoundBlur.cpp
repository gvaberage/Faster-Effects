/*
    Smooth Compound Blur

    Variable-radius Gaussian blur driven by the luma or alpha of another layer.
    Replacement for Adobe's Compound Blur, which pixelates-and-scales and
    produces visible square blocks / stepping.

    Algorithm:
      * per output pixel sigma = MaxSigma * map(x, y)
      * a ladder of true Gaussian levels (sigma_0 = 0 ... sigma_N = MaxSigma),
        spaced geometrically (ratio depends on Quality)
      * each pixel blends the two neighbouring levels with variance-matched
        weights, so the blur amount is continuous: no steps, no square kernels
      * levels are separable FIR on a box-downsampled pyramid (SCB_Common.h),
        so cost barely depends on radius; CPU and GPU share the same math
      * blur runs on premultiplied float RGBA; 8/16/32 bpc supported
      * Metal GPU path in SmoothCompoundBlur_Metal.mm (macOS only; Windows
        renders on the CPU path until a DirectX/CUDA path exists)
*/

#define PF_DEEP_COLOR_AWARE 1

#include "AEConfig.h"
#include "entry.h"
#include "AE_Effect.h"
#include "AE_EffectCB.h"
#include "AE_Macros.h"
#include "Param_Utils.h"
#include "AE_EffectCBSuites.h"
#include "AE_EffectGPUSuites.h"
#include "SCB_Common.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

#define NAME "Smooth Compound Blur"
#define MATCH_NAME "GV Smooth Compound Blur"
#define CATEGORY "Blur & Sharpen"

#define MAJOR_VERSION 1
#define MINOR_VERSION 1
#define BUG_VERSION 0
#define STAGE_VERSION PF_Stage_DEVELOP
#define BUILD_VERSION 1

#ifdef AE_OS_MAC
#define SCB_GPU 1
#else
#define SCB_GPU 0
#endif

enum
{
    SCB_INPUT = 0,
    SCB_LAYER,
    SCB_MAP_CHANNEL,
    SCB_MAX_BLUR,
    SCB_SIZES,
    SCB_INVERT,
    SCB_QUALITY,
    SCB_REPEAT_EDGE,
    SCB_NUM_PARAMS
};

enum
{
    LAYER_DISK_ID = 1,
    MAX_BLUR_DISK_ID,
    SIZES_DISK_ID,
    INVERT_DISK_ID,
    QUALITY_DISK_ID,
    REPEAT_EDGE_DISK_ID,
    MAP_CHANNEL_DISK_ID // added in 1.1; disk ids must never be renumbered
};

enum
{
    SIZES_CENTER = 1,
    SIZES_STRETCH
};

enum
{
    MAP_LUMA = 1, // luma * alpha, the only behaviour in 1.0
    MAP_ALPHA
};

// Calibrated against Adobe Compound Blur in AE 2026 (checker contrast falloff
// over a linear ramp): equal "Maximum Blur" values give comparable strength.
static const double kSigmaPerRadius = 1.0;

enum
{
    CHECKOUT_INPUT = 0,
    CHECKOUT_MAP = 1
};

struct PreRenderData
{
    PF_LRect outRect;
    A_long inRefW, inRefH;
    A_long mapRefW, mapRefH;
    bool hasMap;
};

static void DeletePreRenderData(void* p)
{
    delete reinterpret_cast<PreRenderData*>(p);
}

// ---------------------------------------------------------------------------
// threading

template <class F> static void ParallelFor(int n, F&& f)
{
    if (n <= 0)
    {
        return;
    }
    int threads = (int)std::max(1u, std::thread::hardware_concurrency());
    threads = std::min(threads, n);
    if (threads == 1)
    {
        for (int i = 0; i < n; ++i)
        {
            f(i);
        }
        return;
    }
    std::atomic<int> next(0);
    auto worker = [&]() {
        for (int i; (i = next.fetch_add(1)) < n;)
        {
            f(i);
        }
    };
    std::vector<std::thread> pool;
    pool.reserve(threads - 1);
    for (int t = 0; t < threads - 1; ++t)
    {
        pool.emplace_back(worker);
    }
    worker();
    for (auto& t : pool)
    {
        t.join();
    }
}

// ---------------------------------------------------------------------------
// pyramid + separable FIR on interleaved float RGBA (4 floats / pixel)

// 2x box downsample, edge-clamped for odd sizes.
static void Down2(const float* src, int sw, int sh, float* dst, int dw, int dh)
{
    ParallelFor(dh, [&](int y) {
        const int y0 = std::min(2 * y, sh - 1), y1 = std::min(2 * y + 1, sh - 1);
        const float* r0 = src + (size_t)y0 * sw * 4;
        const float* r1 = src + (size_t)y1 * sw * 4;
        float* o = dst + (size_t)y * dw * 4;
        for (int x = 0; x < dw; ++x)
        {
            const int x0 = std::min(2 * x, sw - 1) * 4, x1 = std::min(2 * x + 1, sw - 1) * 4;
            for (int c = 0; c < 4; ++c)
            {
                o[x * 4 + c] = 0.25f * (r0[x0 + c] + r0[x1 + c] + r1[x0 + c] + r1[x1 + c]);
            }
        }
    });
}

// src -> dst, using tmp (all W*H*4). dst may not alias src.
static void FirBlur(const float* src, float* dst, float* tmp, int W, int H, float sigma)
{
    const size_t rowF = (size_t)W * 4;
    const std::vector<float> k = SCB_Kernel(sigma);
    const int r = (int)k.size() / 2;

    ParallelFor(H, [&](int y) {
        const float* in = src + y * rowF;
        float* out = tmp + y * rowF;
        for (int x = 0; x < W; ++x)
        {
            float a0 = 0, a1 = 0, a2 = 0, a3 = 0;
            for (int i = -r; i <= r; ++i)
            {
                const float* p = in + std::min(std::max(x + i, 0), W - 1) * 4;
                const float w = k[i + r];
                a0 += w * p[0];
                a1 += w * p[1];
                a2 += w * p[2];
                a3 += w * p[3];
            }
            float* o = out + x * 4;
            o[0] = a0;
            o[1] = a1;
            o[2] = a2;
            o[3] = a3;
        }
    });

    ParallelFor(H, [&](int y) {
        float* out = dst + y * rowF;
        std::fill(out, out + rowF, 0.0f);
        for (int i = -r; i <= r; ++i)
        {
            const float* in = tmp + std::min(std::max(y + i, 0), H - 1) * rowF;
            const float w = k[i + r];
            for (size_t j = 0; j < rowF; ++j)
            {
                out[j] += w * in[j];
            }
        }
    });
}

// Bilinear sample of a level stored at factor f, at full-res pixel (X, Y).
static inline void SampleLevel(const float* L, int w, int h, int f, int X, int Y, float* o)
{
    if (f == 1)
    {
        const float* p = L + ((size_t)Y * w + X) * 4;
        o[0] = p[0];
        o[1] = p[1];
        o[2] = p[2];
        o[3] = p[3];
        return;
    }
    const float u = (X + 0.5f) / f - 0.5f, v = (Y + 0.5f) / f - 0.5f;
    const int x0 = (int)std::floor(u), y0 = (int)std::floor(v);
    const float fx = u - x0, fy = v - y0;
    const int xa = std::min(std::max(x0, 0), w - 1), xb = std::min(std::max(x0 + 1, 0), w - 1);
    const int ya = std::min(std::max(y0, 0), h - 1), yb = std::min(std::max(y0 + 1, 0), h - 1);
    const float* p00 = L + ((size_t)ya * w + xa) * 4;
    const float* p10 = L + ((size_t)ya * w + xb) * 4;
    const float* p01 = L + ((size_t)yb * w + xa) * 4;
    const float* p11 = L + ((size_t)yb * w + xb) * 4;
    for (int c = 0; c < 4; ++c)
    {
        const float t = p00[c] + (p10[c] - p00[c]) * fx;
        const float b = p01[c] + (p11[c] - p01[c]) * fx;
        o[c] = t + (b - t) * fy;
    }
}

// ---------------------------------------------------------------------------
// pixel IO

template <typename P> struct PixTraits;
template <> struct PixTraits<PF_Pixel8>
{
    static float Scale() { return 1.0f / PF_MAX_CHAN8; }
    static A_u_char Out(float v)
    {
        return (A_u_char)std::min(std::max(v * PF_MAX_CHAN8 + 0.5f, 0.0f), (float)PF_MAX_CHAN8);
    }
};
template <> struct PixTraits<PF_Pixel16>
{
    static float Scale() { return 1.0f / PF_MAX_CHAN16; }
    static A_u_short Out(float v)
    {
        return (A_u_short)std::min(std::max(v * PF_MAX_CHAN16 + 0.5f, 0.0f), (float)PF_MAX_CHAN16);
    }
};
template <> struct PixTraits<PF_PixelFloat>
{
    static float Scale() { return 1.0f; }
    static PF_FpShort Out(float v) { return v; }
};

template <typename P> static inline const P* PixelAt(const PF_EffectWorld* w, int x, int y)
{
    return reinterpret_cast<const P*>(reinterpret_cast<const char*>(w->data) + (size_t)y * w->rowbytes) + x;
}

// Straight-alpha world -> premultiplied float RGBA buffer covering the layer
// rect [left, top, left+W, top+H). Outside the input: transparent or edge-repeat.
template <typename P>
static void LoadPremult(const PF_EffectWorld* in, int left, int top, int W, int H, bool repeatEdge, float* buf)
{
    const float sc = PixTraits<P>::Scale();
    const bool empty = !in || in->width <= 0 || in->height <= 0;

    ParallelFor(H, [&](int by) {
        float* o = buf + (size_t)by * W * 4;
        int iy = top + by - (empty ? 0 : in->origin_y);
        bool rowIn = !empty && iy >= 0 && iy < in->height;
        if (!empty && repeatEdge)
        {
            iy = std::min(std::max(iy, 0), in->height - 1);
            rowIn = true;
        }
        for (int bx = 0; bx < W; ++bx, o += 4)
        {
            int ix = left + bx - (empty ? 0 : in->origin_x);
            bool inside = rowIn && ix >= 0 && ix < in->width;
            if (!empty && repeatEdge)
            {
                ix = std::min(std::max(ix, 0), in->width - 1);
                inside = true;
            }
            if (!inside)
            {
                o[0] = o[1] = o[2] = o[3] = 0.0f;
                continue;
            }
            const P* p = PixelAt<P>(in, ix, iy);
            float a = p->alpha * sc;
            o[0] = p->red * sc * a;
            o[1] = p->green * sc * a;
            o[2] = p->blue * sc * a;
            o[3] = a;
        }
    });
}

// Map layer -> blur amount 0..1: luma * alpha (like a luma matte) or alpha only.
template <typename P> static void LoadMap(const PF_EffectWorld* m, bool useAlpha, std::vector<float>& amount)
{
    const float sc = PixTraits<P>::Scale();
    amount.resize((size_t)m->width * m->height);
    ParallelFor(m->height, [&](int y) {
        float* o = amount.data() + (size_t)y * m->width;
        for (int x = 0; x < m->width; ++x)
        {
            const P* p = PixelAt<P>(m, x, y);
            float v = p->alpha * sc;
            if (!useAlpha)
            {
                v *= (0.2126f * p->red + 0.7152f * p->green + 0.0722f * p->blue) * sc;
            }
            o[x] = std::min(std::max(v, 0.0f), 1.0f);
        }
    });
}

template <typename P> static void StoreUnpremult(const float* buf, int W, int H, int bufW, int pad, PF_EffectWorld* out)
{
    ParallelFor(H, [&](int y) {
        const float* s = buf + ((size_t)(y + pad) * bufW + pad) * 4;
        P* o = reinterpret_cast<P*>(reinterpret_cast<char*>(out->data) + (size_t)y * out->rowbytes);
        for (int x = 0; x < W; ++x, s += 4, ++o)
        {
            float a = s[3];
            if (a > 1e-6f)
            {
                float inv = 1.0f / a;
                o->red = PixTraits<P>::Out(s[0] * inv);
                o->green = PixTraits<P>::Out(s[1] * inv);
                o->blue = PixTraits<P>::Out(s[2] * inv);
                o->alpha = PixTraits<P>::Out(a);
            }
            else
            {
                o->red = o->green = o->blue = o->alpha = PixTraits<P>::Out(0.0f);
            }
        }
    });
}

// ---------------------------------------------------------------------------

static PF_Err About(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    PF_SPRINTF(out_data->return_msg,
               "%s v%d.%d\rVariable Gaussian blur driven by the luma or alpha of another layer.",
               NAME,
               MAJOR_VERSION,
               MINOR_VERSION);
    return PF_Err_NONE;
}

static PF_Err GlobalSetup(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    out_data->my_version = PF_VERSION(MAJOR_VERSION, MINOR_VERSION, BUG_VERSION, STAGE_VERSION, BUILD_VERSION);
    out_data->out_flags = PF_OutFlag_DEEP_COLOR_AWARE | PF_OutFlag_I_EXPAND_BUFFER;
    out_data->out_flags2 = PF_OutFlag2_SUPPORTS_SMART_RENDER | PF_OutFlag2_FLOAT_COLOR_AWARE |
                           PF_OutFlag2_SUPPORTS_THREADED_RENDERING;
#if SCB_GPU
    out_data->out_flags2 |= PF_OutFlag2_SUPPORTS_GPU_RENDER_F32;
#endif
    return PF_Err_NONE;
}

static PF_Err ParamsSetup(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    PF_Err err = PF_Err_NONE;
    PF_ParamDef def;

    AEFX_CLR_STRUCT(def);
    PF_ADD_LAYER("Blur Layer", PF_LayerDefault_MYSELF, LAYER_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_POPUP("Map Channel", 2, MAP_LUMA, "Luma|Alpha", MAP_CHANNEL_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Maximum Blur", 0, 2000, 0, 200, 20, PF_Precision_TENTHS, 0, 0, MAX_BLUR_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_POPUP("If Layer Sizes Differ", 2, SIZES_STRETCH, "Center|Stretch Map to Fit", SIZES_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_CHECKBOXX("Invert Blur", FALSE, 0, INVERT_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_POPUP("Quality", 3, QUALITY_NORMAL, "Draft|Normal|High", QUALITY_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_CHECKBOXX("Repeat Edge Pixels", FALSE, 0, REPEAT_EDGE_DISK_ID);

    out_data->num_params = SCB_NUM_PARAMS;
    return err;
}

static double DownsampleX(const PF_InData* in_data)
{
    return in_data->downsample_x.den ? (double)in_data->downsample_x.num / in_data->downsample_x.den : 1.0;
}

static double DownsampleY(const PF_InData* in_data)
{
    return in_data->downsample_y.den ? (double)in_data->downsample_y.num / in_data->downsample_y.den : 1.0;
}

static int PadFor(double maxSigma)
{
    return maxSigma > 0 ? (int)std::ceil(maxSigma * 3.0) + 2 : 0;
}

static PF_Err PreRender(PF_InData* in_data, PF_OutData* out_data, PF_PreRenderExtra* extra)
{
    PF_Err err = PF_Err_NONE;
    PF_ParamDef blurP, edgeP;
    AEFX_CLR_STRUCT(blurP);
    AEFX_CLR_STRUCT(edgeP);

    ERR(PF_CHECKOUT_PARAM(
        in_data, SCB_MAX_BLUR, in_data->current_time, in_data->time_step, in_data->time_scale, &blurP));
    ERR(PF_CHECKOUT_PARAM(
        in_data, SCB_REPEAT_EDGE, in_data->current_time, in_data->time_step, in_data->time_scale, &edgeP));
    if (err)
    {
        return err;
    }

    const double ds = std::max(DownsampleX(in_data), DownsampleY(in_data));
    const double maxSigma = blurP.u.fs_d.value * kSigmaPerRadius * ds;
    const int pad = PadFor(maxSigma);
    const bool repeatEdge = edgeP.u.bd.value != 0;

    PF_RenderRequest req = extra->input->output_request;
    req.preserve_rgb_of_zero_alpha = FALSE;
    req.rect.left -= pad;
    req.rect.top -= pad;
    req.rect.right += pad;
    req.rect.bottom += pad;

    PF_CheckoutResult inRes;
    ERR(extra->cb->checkout_layer(in_data->effect_ref,
                                  SCB_INPUT,
                                  CHECKOUT_INPUT,
                                  &req,
                                  in_data->current_time,
                                  in_data->time_step,
                                  in_data->time_scale,
                                  &inRes));

    PF_RenderRequest mapReq = extra->input->output_request;
    mapReq.rect.left = mapReq.rect.top = -30000;
    mapReq.rect.right = mapReq.rect.bottom = 30000;
    mapReq.channel_mask = PF_ChannelMask_ARGB;
    mapReq.preserve_rgb_of_zero_alpha = FALSE;

    PF_CheckoutResult mapRes;
    AEFX_CLR_STRUCT(mapRes);
    ERR(extra->cb->checkout_layer(in_data->effect_ref,
                                  SCB_LAYER,
                                  CHECKOUT_MAP,
                                  &mapReq,
                                  in_data->current_time,
                                  in_data->time_step,
                                  in_data->time_scale,
                                  &mapRes));
    if (err)
    {
        return err;
    }

    const PF_LRect& want = extra->input->output_request.rect;
    PF_LRect result = inRes.result_rect;
    PF_LRect maxResult = inRes.max_result_rect;
    if (!repeatEdge)
    {
        result.left -= pad;
        result.top -= pad;
        result.right += pad;
        result.bottom += pad;
        maxResult.left -= pad;
        maxResult.top -= pad;
        maxResult.right += pad;
        maxResult.bottom += pad;
    }
    result.left = std::max(result.left, want.left);
    result.top = std::max(result.top, want.top);
    result.right = std::min(result.right, want.right);
    result.bottom = std::min(result.bottom, want.bottom);
    if (result.right < result.left)
    {
        result.right = result.left;
    }
    if (result.bottom < result.top)
    {
        result.bottom = result.top;
    }

    extra->output->result_rect = result;
    extra->output->max_result_rect = maxResult;
    extra->output->solid = FALSE;
#if SCB_GPU
    extra->output->flags = PF_RenderOutputFlag_GPU_RENDER_POSSIBLE;
#endif

    PreRenderData* prd = new PreRenderData();
    prd->outRect = result;
    prd->inRefW = inRes.ref_width;
    prd->inRefH = inRes.ref_height;
    prd->mapRefW = mapRes.ref_width;
    prd->mapRefH = mapRes.ref_height;
    prd->hasMap = mapRes.ref_width > 0 && mapRes.ref_height > 0;
    extra->output->pre_render_data = prd;
    extra->output->delete_pre_render_data_func = DeletePreRenderData;
    return err;
}

// Output pixel (x, y) -> map pixel coords: mx = ax * x + bx, my = ay * y + by.
static void MapTransform(const PF_InData* in_data,
                         const PreRenderData* prd,
                         const PF_EffectWorld* map,
                         int sizes,
                         double& ax,
                         double& bx,
                         double& ay,
                         double& by)
{
    const double dsx = DownsampleX(in_data), dsy = DownsampleY(in_data);
    const double inW = prd->inRefW > 0 ? prd->inRefW : prd->mapRefW;
    const double inH = prd->inRefH > 0 ? prd->inRefH : prd->mapRefH;
    double sx = 1, sy = 1, ox = 0, oy = 0; // full-res layer coords -> full-res map coords
    if (sizes == SIZES_STRETCH)
    {
        sx = prd->mapRefW / inW;
        sy = prd->mapRefH / inH;
    }
    else
    {
        ox = (prd->mapRefW - inW) * 0.5;
        oy = (prd->mapRefH - inH) * 0.5;
    }
    // pixel centres: m = ((out + x + 0.5) / ds * s + o) * ds - origin - 0.5
    ax = sx;
    bx = (prd->outRect.left + 0.5) * sx + ox * dsx - map->origin_x - 0.5;
    ay = sy;
    by = (prd->outRect.top + 0.5) * sy + oy * dsy - map->origin_y - 0.5;
}

template <typename P>
static void Render(PF_InData* in_data,
                   const PreRenderData* prd,
                   PF_EffectWorld* input,
                   PF_EffectWorld* map,
                   PF_EffectWorld* output,
                   int mapChannel,
                   double maxRadius,
                   int sizes,
                   bool invert,
                   int quality,
                   bool repeatEdge)
{
    const double dsx = DownsampleX(in_data), dsy = DownsampleY(in_data);
    const float maxSigma = (float)(maxRadius * kSigmaPerRadius * std::max(dsx, dsy));
    const int pad = PadFor(maxSigma);

    const int outW = output->width, outH = output->height;
    const int bufW = outW + 2 * pad, bufH = outH + 2 * pad;
    const size_t npix = (size_t)bufW * bufH;

    std::vector<float> src(npix * 4);
    LoadPremult<P>(input, prd->outRect.left - pad, prd->outRect.top - pad, bufW, bufH, repeatEdge, src.data());

    // per output pixel sigma
    std::vector<float> sigma((size_t)outW * outH, 0.0f);
    const bool haveMap = map && map->width > 0 && map->height > 0 && prd->hasMap && maxSigma > 0;
    if (haveMap)
    {
        std::vector<float> amount;
        LoadMap<P>(map, mapChannel == MAP_ALPHA, amount);

        double ax, bx, ay, by;
        MapTransform(in_data, prd, map, sizes, ax, bx, ay, by);

        const int mw = map->width, mh = map->height;
        ParallelFor(outH, [&](int y) {
            double my = ay * y + by;
            int y0 = (int)std::floor(my);
            float fy = (float)(my - y0);
            int ya = std::min(std::max(y0, 0), mh - 1), yb = std::min(std::max(y0 + 1, 0), mh - 1);
            const float* ra = amount.data() + (size_t)ya * mw;
            const float* rb = amount.data() + (size_t)yb * mw;
            float* o = sigma.data() + (size_t)y * outW;
            for (int x = 0; x < outW; ++x)
            {
                double mx = ax * x + bx;
                int x0 = (int)std::floor(mx);
                float fx = (float)(mx - x0);
                int xa = std::min(std::max(x0, 0), mw - 1), xb = std::min(std::max(x0 + 1, 0), mw - 1);
                float top = ra[xa] + (ra[xb] - ra[xa]) * fx;
                float bot = rb[xa] + (rb[xb] - rb[xa]) * fx;
                float v = top + (bot - top) * fy;
                if (invert)
                {
                    v = 1.0f - v;
                }
                o[x] = v * maxSigma;
            }
        });
    }

    std::vector<SCB_Level> levels;
    for (float ls : SCB_BuildLevels(maxSigma, quality))
    {
        levels.push_back(SCB_MakeLevel(ls));
    }
    const int nInt = (int)levels.size() - 1;

    // interval index and variance-matched blend weight per pixel
    std::vector<short> idx((size_t)outW * outH, -1);
    std::vector<float> wt((size_t)outW * outH, 0.0f);
    std::vector<char> used(std::max(nInt, 1), 0);
    if (nInt > 0)
    {
        std::vector<std::vector<char>> usedRows(outH, std::vector<char>(nInt, 0));
        ParallelFor(outH, [&](int y) {
            for (int x = 0; x < outW; ++x)
            {
                size_t i = (size_t)y * outW + x;
                float s = sigma[i];
                if (s <= 0.0f)
                {
                    continue;
                }
                int k = 0;
                while (k < nInt - 1 && s >= levels[k + 1].sigma)
                {
                    ++k;
                }
                float a = levels[k].sigma, b = levels[k + 1].sigma;
                float t = (s * s - a * a) / (b * b - a * a);
                idx[i] = (short)k;
                wt[i] = std::min(std::max(t, 0.0f), 1.0f);
                usedRows[y][k] = 1;
            }
        });
        for (auto& r : usedRows)
        {
            for (int k = 0; k < nInt; ++k)
            {
                used[k] |= r[k];
            }
        }
    }

    // result starts as the unblurred source
    std::vector<float> result(src);

    if (nInt > 0)
    {
        // pyramid: pyr[0] is src, pyr[i] is factor 2^i
        int maxPyr = 0;
        for (const auto& l : levels)
        {
            maxPyr = std::max(maxPyr, l.pyr);
        }
        std::vector<std::vector<float>> pyr(maxPyr + 1);
        std::vector<int> pw(1, bufW), ph(1, bufH);
        for (int i = 1; i <= maxPyr; ++i)
        {
            pw.push_back((pw[i - 1] + 1) / 2);
            ph.push_back((ph[i - 1] + 1) / 2);
            pyr[i].resize((size_t)pw[i] * ph[i] * 4);
            Down2(i == 1 ? src.data() : pyr[i - 1].data(), pw[i - 1], ph[i - 1], pyr[i].data(), pw[i], ph[i]);
        }
        auto pyrData = [&](int i) { return i == 0 ? src.data() : pyr[i].data(); };

        std::vector<float> tmp(npix * 4);
        std::vector<float> slot[2];
        int slotLevel[2] = {-1, -1};

        auto getLevel = [&](int k, int avoid) -> const float* {
            if (k == 0)
            {
                return src.data();
            }
            for (int i = 0; i < 2; ++i)
            {
                if (slotLevel[i] == k)
                {
                    return slot[i].data();
                }
            }
            const int i = slotLevel[0] == avoid ? 1 : 0;
            const int pi = levels[k].pyr;
            slot[i].resize((size_t)pw[pi] * ph[pi] * 4);
            FirBlur(pyrData(pi), slot[i].data(), tmp.data(), pw[pi], ph[pi], levels[k].sigmaL);
            slotLevel[i] = k;
            return slot[i].data();
        };

        for (int k = 0; k < nInt; ++k)
        {
            if (!used[k])
            {
                continue;
            }
            const float* A = getLevel(k, -1);
            const float* B = getLevel(k + 1, k);
            const SCB_Level &la = levels[k], &lb = levels[k + 1];
            const int wA = pw[la.pyr], hA = ph[la.pyr], wB = pw[lb.pyr], hB = ph[lb.pyr];
            ParallelFor(outH, [&](int y) {
                float a[4], b[4];
                for (int x = 0; x < outW; ++x)
                {
                    size_t i = (size_t)y * outW + x;
                    if (idx[i] != k)
                    {
                        continue;
                    }
                    const float t = wt[i];
                    const int X = x + pad, Y = y + pad;
                    SampleLevel(A, wA, hA, la.f, X, Y, a);
                    SampleLevel(B, wB, hB, lb.f, X, Y, b);
                    float* o = result.data() + ((size_t)Y * bufW + X) * 4;
                    for (int c = 0; c < 4; ++c)
                    {
                        o[c] = a[c] + (b[c] - a[c]) * t;
                    }
                }
            });
        }
    }

    StoreUnpremult<P>(result.data(), outW, outH, bufW, pad, output);
}

#if SCB_GPU
static PF_Err RenderGPU(PF_InData* in_data,
                        PF_OutData* out_data,
                        PF_SmartRenderExtra* extra,
                        const PreRenderData* prd,
                        PF_EffectWorld* input,
                        PF_EffectWorld* map,
                        PF_EffectWorld* output,
                        int mapChannel,
                        double maxRadius,
                        int sizes,
                        bool invert,
                        int quality,
                        bool repeatEdge)
{
    PF_Err err = PF_Err_NONE;
    const PF_GPUDeviceSuite1* gpu = NULL;
    PF_WorldSuite2* ws = NULL;
    SPBasicSuite* sp = in_data->pica_basicP;
    if (sp->AcquireSuite(kPFGPUDeviceSuite, kPFGPUDeviceSuiteVersion1, (const void**)&gpu) || !gpu)
    {
        return PF_Err_INTERNAL_STRUCT_DAMAGED;
    }
    if (sp->AcquireSuite(kPFWorldSuite, kPFWorldSuiteVersion2, (const void**)&ws) || !ws)
    {
        sp->ReleaseSuite(kPFGPUDeviceSuite, kPFGPUDeviceSuiteVersion1);
        return PF_Err_INTERNAL_STRUCT_DAMAGED;
    }

    PF_PixelFormat fmt = PF_PixelFormat_INVALID;
    ERR(ws->PF_GetPixelFormat(output, &fmt));
    if (!err && fmt != PF_PixelFormat_GPU_BGRA128)
    {
        err = PF_Err_UNRECOGNIZED_PARAM_TYPE;
    }

    PF_GPUDeviceInfo dev;
    AEFX_CLR_STRUCT(dev);
    ERR(gpu->GetDeviceInfo(in_data->effect_ref, extra->input->device_index, &dev));

    SCB_GPUJob job;
    memset(&job, 0, sizeof(job));
    job.device = dev.devicePV;
    job.queue = dev.command_queuePV;

    const double ds = std::max(DownsampleX(in_data), DownsampleY(in_data));
    job.maxSigma = (float)(maxRadius * kSigmaPerRadius * ds);
    job.pad = PadFor(job.maxSigma);
    job.quality = quality;
    job.mapUseAlpha = mapChannel == MAP_ALPHA;
    job.invert = invert;
    job.repeatEdge = repeatEdge;

    const A_long bpp = 16;
    job.hasInput = input && input->width > 0 && input->height > 0;
    if (!err && job.hasInput)
    {
        ERR(gpu->GetGPUWorldData(in_data->effect_ref, input, &job.inMem));
        job.inW = input->width;
        job.inH = input->height;
        job.inPitch = input->rowbytes / bpp;
        job.inOffX = prd->outRect.left - job.pad - input->origin_x;
        job.inOffY = prd->outRect.top - job.pad - input->origin_y;
    }
    if (!err && map && map->width > 0 && map->height > 0 && prd->hasMap)
    {
        ERR(gpu->GetGPUWorldData(in_data->effect_ref, map, &job.mapMem));
        if (!err && !job.mapMem)
        {
            err = PF_Err_INTERNAL_STRUCT_DAMAGED; // never render unblurred silently
        }
        job.mapW = map->width;
        job.mapH = map->height;
        job.mapPitch = map->rowbytes / bpp;
        double ax, bx, ay, by;
        MapTransform(in_data, prd, map, sizes, ax, bx, ay, by);
        job.mapAx = (float)ax;
        job.mapBx = (float)bx;
        job.mapAy = (float)ay;
        job.mapBy = (float)by;
    }
    ERR(gpu->GetGPUWorldData(in_data->effect_ref, output, &job.outMem));
    job.outW = output->width;
    job.outH = output->height;
    job.outPitch = output->rowbytes / bpp;

    if (!err && job.hasInput && !job.inMem)
    {
        job.hasInput = false;
    }
    if (!err && !SCB_MetalRender(const_cast<void*>(extra->input->gpu_data), job))
    {
        err = PF_Err_INTERNAL_STRUCT_DAMAGED;
    }

    sp->ReleaseSuite(kPFWorldSuite, kPFWorldSuiteVersion2);
    sp->ReleaseSuite(kPFGPUDeviceSuite, kPFGPUDeviceSuiteVersion1);
    return err;
}

static PF_Err GPUDeviceSetup(PF_InData* in_data, PF_OutData* out_data, PF_GPUDeviceSetupExtra* extra)
{
    if (extra->input->what_gpu != PF_GPU_Framework_METAL)
    {
        return PF_Err_NONE; // no GPU flag -> AE uses the CPU path
    }
    const PF_GPUDeviceSuite1* gpu = NULL;
    SPBasicSuite* sp = in_data->pica_basicP;
    if (sp->AcquireSuite(kPFGPUDeviceSuite, kPFGPUDeviceSuiteVersion1, (const void**)&gpu) || !gpu)
    {
        return PF_Err_NONE;
    }
    PF_GPUDeviceInfo dev;
    AEFX_CLR_STRUCT(dev);
    PF_Err err = gpu->GetDeviceInfo(in_data->effect_ref, extra->input->device_index, &dev);
    sp->ReleaseSuite(kPFGPUDeviceSuite, kPFGPUDeviceSuiteVersion1);

    void* ctx = err ? NULL : SCB_MetalSetup(dev.devicePV);
    if (ctx)
    {
        extra->output->gpu_data = ctx;
        out_data->out_flags2 = PF_OutFlag2_SUPPORTS_GPU_RENDER_F32;
    }
    return PF_Err_NONE;
}

static PF_Err GPUDeviceSetdown(PF_InData* in_data, PF_OutData* out_data, PF_GPUDeviceSetdownExtra* extra)
{
    if (extra->input->what_gpu == PF_GPU_Framework_METAL)
    {
        SCB_MetalSetdown(extra->input->gpu_data);
    }
    return PF_Err_NONE;
}
#endif

static PF_Err SmartRender(PF_InData* in_data, PF_OutData* out_data, PF_SmartRenderExtra* extra, bool isGPU)
{
    PF_Err err = PF_Err_NONE, err2 = PF_Err_NONE;
    const PreRenderData* prd = reinterpret_cast<const PreRenderData*>(extra->input->pre_render_data);

    PF_EffectWorld *input = NULL, *map = NULL, *output = NULL;
    ERR(extra->cb->checkout_layer_pixels(in_data->effect_ref, CHECKOUT_INPUT, &input));
    if (!err && prd && prd->hasMap)
    {
        // Pass checkout errors (e.g. PF_Interrupt_CANCEL while scrubbing) back to AE.
        // Rendering unblurred instead would put a wrong frame into the cache.
        ERR(extra->cb->checkout_layer_pixels(in_data->effect_ref, CHECKOUT_MAP, &map));
    }
    ERR(extra->cb->checkout_output(in_data->effect_ref, &output));

    PF_ParamDef chanP, blurP, sizesP, invP, qualP, edgeP;
    AEFX_CLR_STRUCT(chanP);
    AEFX_CLR_STRUCT(blurP);
    AEFX_CLR_STRUCT(sizesP);
    AEFX_CLR_STRUCT(invP);
    AEFX_CLR_STRUCT(qualP);
    AEFX_CLR_STRUCT(edgeP);
    const A_long t = in_data->current_time, ts = in_data->time_step;
    const A_u_long tsc = in_data->time_scale;
    ERR(PF_CHECKOUT_PARAM(in_data, SCB_MAP_CHANNEL, t, ts, tsc, &chanP));
    ERR(PF_CHECKOUT_PARAM(in_data, SCB_MAX_BLUR, t, ts, tsc, &blurP));
    ERR(PF_CHECKOUT_PARAM(in_data, SCB_SIZES, t, ts, tsc, &sizesP));
    ERR(PF_CHECKOUT_PARAM(in_data, SCB_INVERT, t, ts, tsc, &invP));
    ERR(PF_CHECKOUT_PARAM(in_data, SCB_QUALITY, t, ts, tsc, &qualP));
    ERR(PF_CHECKOUT_PARAM(in_data, SCB_REPEAT_EDGE, t, ts, tsc, &edgeP));

    if (!err && prd && output && output->width > 0 && output->height > 0)
    {
        try
        {
            const int chan = chanP.u.pd.value;
            const double radius = blurP.u.fs_d.value;
            const int sizes = sizesP.u.pd.value;
            const bool inv = invP.u.bd.value != 0;
            const int qual = qualP.u.pd.value;
            const bool edge = edgeP.u.bd.value != 0;
#if SCB_GPU
            if (isGPU)
            {
                err = RenderGPU(in_data, out_data, extra, prd, input, map, output, chan, radius, sizes, inv, qual, edge);
            }
            else
#endif
            if (extra->input->bitdepth == 32)
            {
                Render<PF_PixelFloat>(in_data, prd, input, map, output, chan, radius, sizes, inv, qual, edge);
            }
            else if (extra->input->bitdepth == 16)
            {
                Render<PF_Pixel16>(in_data, prd, input, map, output, chan, radius, sizes, inv, qual, edge);
            }
            else
            {
                Render<PF_Pixel8>(in_data, prd, input, map, output, chan, radius, sizes, inv, qual, edge);
            }
        }
        catch (std::bad_alloc&)
        {
            err = PF_Err_OUT_OF_MEMORY;
        }
    }

    ERR2(PF_CHECKIN_PARAM(in_data, &chanP));
    ERR2(PF_CHECKIN_PARAM(in_data, &blurP));
    ERR2(PF_CHECKIN_PARAM(in_data, &sizesP));
    ERR2(PF_CHECKIN_PARAM(in_data, &invP));
    ERR2(PF_CHECKIN_PARAM(in_data, &qualP));
    ERR2(PF_CHECKIN_PARAM(in_data, &edgeP));
    return err;
}

extern "C" DllExport PF_Err PluginDataEntryFunction2(PF_PluginDataPtr inPtr,
                                                    PF_PluginDataCB2 inPluginDataCallBackPtr,
                                                    SPBasicSuite* inSPBasicSuitePtr,
                                                    const char* inHostName,
                                                    const char* inHostVersion)
{
    PF_Err result = PF_Err_INVALID_CALLBACK;
    result = PF_REGISTER_EFFECT_EXT2(
        inPtr, inPluginDataCallBackPtr, NAME, MATCH_NAME, CATEGORY, AE_RESERVED_INFO, "EffectMain", "");
    return result;
}

extern "C" DllExport PF_Err EffectMain(
    PF_Cmd cmd, PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output, void* extra)
{
    PF_Err err = PF_Err_NONE;
    try
    {
        switch (cmd)
        {
        case PF_Cmd_ABOUT:
            err = About(in_data, out_data, params, output);
            break;
        case PF_Cmd_GLOBAL_SETUP:
            err = GlobalSetup(in_data, out_data, params, output);
            break;
        case PF_Cmd_PARAMS_SETUP:
            err = ParamsSetup(in_data, out_data, params, output);
            break;
        case PF_Cmd_SMART_PRE_RENDER:
            err = PreRender(in_data, out_data, (PF_PreRenderExtra*)extra);
            break;
        case PF_Cmd_SMART_RENDER:
            err = SmartRender(in_data, out_data, (PF_SmartRenderExtra*)extra, false);
            break;
#if SCB_GPU
        case PF_Cmd_SMART_RENDER_GPU:
            err = SmartRender(in_data, out_data, (PF_SmartRenderExtra*)extra, true);
            break;
        case PF_Cmd_GPU_DEVICE_SETUP:
            err = GPUDeviceSetup(in_data, out_data, (PF_GPUDeviceSetupExtra*)extra);
            break;
        case PF_Cmd_GPU_DEVICE_SETDOWN:
            err = GPUDeviceSetdown(in_data, out_data, (PF_GPUDeviceSetdownExtra*)extra);
            break;
#endif
        }
    }
    catch (PF_Err& thrown_err)
    {
        err = thrown_err;
    }
    catch (...)
    {
        err = PF_Err_INTERNAL_STRUCT_DAMAGED;
    }
    return err;
}

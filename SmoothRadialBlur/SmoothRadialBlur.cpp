/*
    Smooth Radial Blur (zoom), with a fade along the streaks

    Noise-free, faster replacement for the Zoom type of Adobe's Radial Blur.
    Same geometry: Amount gives the same streak length (see SRB_Common.h), up to
    the mirrored part above 400. Adobe samples at random positions (grain grows
    with the distance from the centre); here the taps are regular and dense, and
    several short passes multiply into thousands of samples.

      * blur runs on premultiplied float RGBA; 8/16/32 bpc supported
      * Repeat Edge Pixels on = like Adobe (layer bounds stay, edges repeat);
        off = transparent outside, the blur grows beyond the layer
      * Metal GPU path in SmoothRadialBlur_Metal.mm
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
#include "SRB_Common.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

// SRB_FADE_COMPAT builds the same effect under the match name of the former separate
// "Fade" variant: hidden from the menu, it only keeps projects that use it working.
#ifdef SRB_FADE_COMPAT
#define NAME "Smooth Radial Blur Fade"
#define MATCH_NAME "GV Smooth Radial Blur Fade"
#define COMPAT_FLAGS PF_OutFlag_I_AM_OBSOLETE
#else
#define NAME "Smooth Radial Blur"
#define MATCH_NAME "GV Smooth Radial Blur"
#define COMPAT_FLAGS 0
#endif
#define CATEGORY "Blur & Sharpen"

#define MAJOR_VERSION 1
#define MINOR_VERSION 1
#define BUG_VERSION 0
#define STAGE_VERSION PF_Stage_DEVELOP
#define BUILD_VERSION 1

#ifdef AE_OS_MAC
#define SRB_GPU 1
#else
#define SRB_GPU 0
#endif

enum
{
    SRB_INPUT = 0,
    SRB_AMOUNT,
    SRB_OUTWARD,
    SRB_INWARD,
    SRB_FADE_TOPIC,
    SRB_FADE_START,
    SRB_FADE_END,
    SRB_FADE_CURVE,
    SRB_FADE_TOPIC_END,
    SRB_CENTER,
    SRB_REPEAT_EDGE,
    SRB_NUM_PARAMS
};

enum
{
    AMOUNT_DISK_ID = 1,
    CENTER_DISK_ID,
    REPEAT_EDGE_DISK_ID,
    OUTWARD_DISK_ID,
    INWARD_DISK_ID,
    FADE_TOPIC_DISK_ID,
    FADE_START_DISK_ID,
    FADE_END_DISK_ID,
    FADE_CURVE_DISK_ID,
    FADE_TOPIC_END_DISK_ID
};

enum
{
    CHECKOUT_INPUT = 0
};

struct PreRenderData
{
    SRB_Rect out;
    SRB_Range range;
    SRB_Fade fade;
    double cx, cy;
    bool repeatEdge;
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
// CPU passes on interleaved premultiplied float RGBA

typedef float F4 __attribute__((vector_size(16)));

static inline F4 Load4(const float* p)
{
    F4 v;
    memcpy(&v, p, 16);
    return v;
}

struct Plane
{
    std::vector<float> px;
    SRB_Rect r;
};

// One pass: dst(q) = sum w[i] * src(c + (q - c) * s[i]), bilinear.
static void RunPass(const Plane& src, Plane& dst, double cx, double cy, const std::vector<float>& s,
                    const std::vector<float>& w, bool repeatEdge)
{
    const int W = dst.r.W(), H = dst.r.H(), sw = src.r.W(), sh = src.r.H();
    dst.px.assign((size_t)W * H * 4, 0.0f);
    if (sw <= 0 || sh <= 0)
    {
        return;
    }
    const float* S = src.px.data();
    static const float kZero[4] = {0, 0, 0, 0};
    ParallelFor(H, [&](int y) {
        float* row = dst.px.data() + (size_t)y * W * 4;
        for (size_t i = 0; i < s.size(); ++i)
        {
            const double t = s[i];
            double v = cy + (dst.r.t + y + 0.5 - cy) * t - src.r.t - 0.5;
            if (!repeatEdge && (v <= -1.0 || v >= sh))
            {
                continue;
            }
            v = std::min(std::max(v, -1.0), (double)sh);
            const int y0 = (int)std::floor(v);
            const float fy = (float)(v - y0);
            float wa = w[i] * (1 - fy), wb = w[i] * fy;
            if (!repeatEdge)
            {
                wa = y0 < 0 ? 0 : wa;
                wb = y0 + 1 >= sh ? 0 : wb;
            }
            const float* ra = S + (size_t)std::min(std::max(y0, 0), sh - 1) * sw * 4;
            const float* rb = S + (size_t)std::min(std::max(y0 + 1, 0), sh - 1) * sw * 4;
            const double u0 = cx + (dst.r.l + 0.5 - cx) * t - src.r.l - 0.5;
            auto tap = [&](int x, int xa, int xb, float fx, bool za, bool zb) {
                const F4 a = Load4(za ? kZero : ra + (size_t)xa * 4) * wa + Load4(za ? kZero : rb + (size_t)xa * 4) * wb;
                const F4 b = Load4(zb ? kZero : ra + (size_t)xb * 4) * wa + Load4(zb ? kZero : rb + (size_t)xb * 4) * wb;
                F4 o = Load4(row + x * 4) + a + (b - a) * fx;
                memcpy(row + x * 4, &o, 16);
            };
            // [x0, x1): pixels whose two source columns are both inside
            double e0 = (0.0 - u0) / t, e1 = (sw - 1.001 - u0) / t;
            if (e0 > e1)
            {
                std::swap(e0, e1);
            }
            const int x0 = (int)std::min(std::max(std::ceil(e0) + 1, 0.0), (double)W);
            const int x1 = (int)std::min(std::max(std::floor(e1), (double)x0), (double)W);
            auto slow = [&](int from, int to) {
                for (int x = from; x < to; ++x)
                {
                    const double u = std::min(std::max(u0 + x * t, -1.0), (double)sw);
                    const int c = (int)std::floor(u);
                    const bool za = !repeatEdge && (c < 0 || c >= sw), zb = !repeatEdge && (c + 1 < 0 || c + 1 >= sw);
                    tap(x, std::min(std::max(c, 0), sw - 1), std::min(std::max(c + 1, 0), sw - 1), (float)(u - c), za, zb);
                }
            };
            slow(0, x0);
            for (int x = x0; x < x1; ++x)
            {
                const double u = u0 + x * t;
                const int c = (int)u;
                tap(x, c, c + 1, (float)(u - c), false, false);
            }
            slow(x1, W);
        }
    });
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

template <typename P> static void LoadPremult(const PF_EffectWorld* in, Plane& out)
{
    const float sc = PixTraits<P>::Scale();
    out.r = SRB_Rect{in->origin_x, in->origin_y, in->origin_x + in->width, in->origin_y + in->height};
    out.px.resize((size_t)in->width * in->height * 4);
    ParallelFor(in->height, [&](int y) {
        const P* p = PixelAt<P>(in, 0, y);
        float* o = out.px.data() + (size_t)y * in->width * 4;
        for (int x = 0; x < in->width; ++x, ++p, o += 4)
        {
            const float a = p->alpha * sc;
            o[0] = p->red * sc * a;
            o[1] = p->green * sc * a;
            o[2] = p->blue * sc * a;
            o[3] = a;
        }
    });
}

template <typename P> static void StoreUnpremult(const float* buf, PF_EffectWorld* out)
{
    ParallelFor(out->height, [&](int y) {
        const float* s = buf + (size_t)y * out->width * 4;
        P* o = reinterpret_cast<P*>(reinterpret_cast<char*>(out->data) + (size_t)y * out->rowbytes);
        for (int x = 0; x < out->width; ++x, s += 4, ++o)
        {
            const float a = s[3], inv = a > 1e-6f ? 1.0f / a : 0.0f;
            o->red = PixTraits<P>::Out(s[0] * inv);
            o->green = PixTraits<P>::Out(s[1] * inv);
            o->blue = PixTraits<P>::Out(s[2] * inv);
            o->alpha = PixTraits<P>::Out(inv > 0 ? a : 0.0f);
        }
    });
}

template <typename P> static void Render(const PreRenderData* prd, const PF_EffectWorld* input, PF_EffectWorld* output)
{
    const size_t n = (size_t)output->width * output->height * 4;
    std::vector<float> result;
    if (!input || input->width <= 0 || input->height <= 0)
    {
        result.assign(n, 0.0f);
        StoreUnpremult<P>(result.data(), output);
        return;
    }
    Plane in;
    LoadPremult<P>(input, in);
    const SRB_Rect out = {prd->out.l, prd->out.t, prd->out.l + output->width, prd->out.t + output->height};
    std::vector<float> s, w;
    for (const SRB_Run& run : SRB_BuildRuns(prd->range, prd->fade, SRB_MaxRadius(out, prd->cx, prd->cy)))
    {
        Plane a, b;
        const Plane* src = &in;
        for (size_t i = 0; i < run.passes.size(); ++i)
        {
            Plane& dst = i % 2 ? b : a;
            dst.r = SRB_PassRect(out, prd->cx, prd->cy, run.passes[i].reach);
            SRB_Taps(run, i, s, w);
            RunPass(*src, dst, prd->cx, prd->cy, s, w, prd->repeatEdge || i > 0);
            src = &dst;
        }
        if (result.empty())
        {
            result.assign(n, 0.0f);
        }
        for (size_t i = 0; i < n; ++i)
        {
            result[i] += src->px[i] * run.weight;
        }
    }
    StoreUnpremult<P>(result.data(), output);
}

// ---------------------------------------------------------------------------

static PF_Err About(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    PF_SPRINTF(out_data->return_msg,
               "%s v%d.%d\rNoise-free zoom blur. Amount matches Adobe Radial Blur (Zoom).\rInward 0 = light rays away from the centre.",
               NAME,
               MAJOR_VERSION,
               MINOR_VERSION);
    return PF_Err_NONE;
}

static PF_Err GlobalSetup(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    out_data->my_version = PF_VERSION(MAJOR_VERSION, MINOR_VERSION, BUG_VERSION, STAGE_VERSION, BUILD_VERSION);
    out_data->out_flags = PF_OutFlag_DEEP_COLOR_AWARE | PF_OutFlag_I_EXPAND_BUFFER | COMPAT_FLAGS;
    out_data->out_flags2 = PF_OutFlag2_SUPPORTS_SMART_RENDER | PF_OutFlag2_FLOAT_COLOR_AWARE |
                           PF_OutFlag2_SUPPORTS_THREADED_RENDERING;
#if SRB_GPU
    out_data->out_flags2 |= PF_OutFlag2_SUPPORTS_GPU_RENDER_F32;
#endif
    return PF_Err_NONE;
}

static PF_Err ParamsSetup(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    PF_Err err = PF_Err_NONE;
    PF_ParamDef def;

    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Amount", 0, 1000, 0, 100, 10, PF_Precision_TENTHS, 0, 0, AMOUNT_DISK_ID);

    // streaks away from the centre / towards it; Inward 0 = light rays
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Outward", 0, 100, 0, 100, 100, PF_Precision_TENTHS, PF_ValueDisplayFlag_PERCENT, 0, OUTWARD_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Inward", 0, 100, 0, 100, 100, PF_Precision_TENTHS, PF_ValueDisplayFlag_PERCENT, 0, INWARD_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_TOPIC("Fade", FADE_TOPIC_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Fade Start", 0, 100, 0, 100, 0, PF_Precision_TENTHS, PF_ValueDisplayFlag_PERCENT, 0, FADE_START_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Fade End", 0, 100, 0, 100, 0, PF_Precision_TENTHS, PF_ValueDisplayFlag_PERCENT, 0, FADE_END_DISK_ID);

    // 0 linear, plus = softer, minus = sharper
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Fade Curve", -100, 100, -100, 100, 0, PF_Precision_TENTHS, 0, 0, FADE_CURVE_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_END_TOPIC(FADE_TOPIC_END_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_POINT("Center", 50, 50, FALSE, CENTER_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_CHECKBOXX("Repeat Edge Pixels", TRUE, 0, REPEAT_EDGE_DISK_ID);

    out_data->num_params = SRB_NUM_PARAMS;
    return err;
}

static SRB_Rect Intersect(const SRB_Rect& a, const PF_LRect& b)
{
    SRB_Rect o = {std::max(a.l, (int)b.left), std::max(a.t, (int)b.top), std::min(a.r, (int)b.right), std::min(a.b, (int)b.bottom)};
    o.r = std::max(o.r, o.l);
    o.b = std::max(o.b, o.t);
    return o;
}

static PF_Err PreRender(PF_InData* in_data, PF_OutData* out_data, PF_PreRenderExtra* extra)
{
    PF_Err err = PF_Err_NONE;
    PF_ParamDef amountP, outP, inP, startP, endP, curveP, centerP, edgeP;
    AEFX_CLR_STRUCT(startP);
    AEFX_CLR_STRUCT(endP);
    AEFX_CLR_STRUCT(curveP);
    AEFX_CLR_STRUCT(outP);
    AEFX_CLR_STRUCT(inP);
    AEFX_CLR_STRUCT(amountP);
    AEFX_CLR_STRUCT(centerP);
    AEFX_CLR_STRUCT(edgeP);
    const A_long t = in_data->current_time, ts = in_data->time_step;
    const A_u_long tsc = in_data->time_scale;
    ERR(PF_CHECKOUT_PARAM(in_data, SRB_AMOUNT, t, ts, tsc, &amountP));
    ERR(PF_CHECKOUT_PARAM(in_data, SRB_OUTWARD, t, ts, tsc, &outP));
    ERR(PF_CHECKOUT_PARAM(in_data, SRB_INWARD, t, ts, tsc, &inP));
    ERR(PF_CHECKOUT_PARAM(in_data, SRB_FADE_START, t, ts, tsc, &startP));
    ERR(PF_CHECKOUT_PARAM(in_data, SRB_FADE_END, t, ts, tsc, &endP));
    ERR(PF_CHECKOUT_PARAM(in_data, SRB_FADE_CURVE, t, ts, tsc, &curveP));
    ERR(PF_CHECKOUT_PARAM(in_data, SRB_CENTER, t, ts, tsc, &centerP));
    ERR(PF_CHECKOUT_PARAM(in_data, SRB_REPEAT_EDGE, t, ts, tsc, &edgeP));
    if (err)
    {
        return err;
    }
    const SRB_Range range = SRB_MakeRange(amountP.u.fs_d.value, outP.u.fs_d.value, inP.u.fs_d.value);
    const SRB_Fade fade = SRB_MakeFade(startP.u.fs_d.value, endP.u.fs_d.value, curveP.u.fs_d.value);
    const double cx = centerP.u.td.x_value / 65536.0, cy = centerP.u.td.y_value / 65536.0;
    const bool repeatEdge = edgeP.u.bd.value != 0;

    const PF_LRect want = extra->input->output_request.rect;
    const SRB_Rect wantR = {(int)want.left, (int)want.top, (int)want.right, (int)want.bottom};
    PF_RenderRequest req = extra->input->output_request;
    const SRB_Rect need = range.Empty() ? wantR : SRB_ScaleRect(wantR, cx, cy, range.lo, range.hi, 2);
    req.rect.left = need.l;
    req.rect.top = need.t;
    req.rect.right = need.r;
    req.rect.bottom = need.b;
    req.channel_mask = PF_ChannelMask_ARGB;
    req.preserve_rgb_of_zero_alpha = FALSE;

    PF_CheckoutResult inRes;
    AEFX_CLR_STRUCT(inRes);
    ERR(extra->cb->checkout_layer(in_data->effect_ref, SRB_INPUT, CHECKOUT_INPUT, &req, t, ts, tsc, &inRes));
    if (err)
    {
        return err;
    }

    auto grow = [&](const PF_LRect& r) {
        SRB_Rect o = {(int)r.left, (int)r.top, (int)r.right, (int)r.bottom};
        if (!repeatEdge && !range.Empty() && o.W() > 0 && o.H() > 0)
        {
            // content at q lands at q / s; as s -> 0 that is infinity, so stop at 16x / 20000 px
            o = SRB_ScaleRect(o, cx, cy, range.lo < 0 ? -16.0 : 1 / range.hi, 1 / std::max(range.lo, 1.0 / 16), 2);
            const int lim = 20000;
            o = SRB_Rect{std::max(o.l, -lim), std::max(o.t, -lim), std::min(o.r, lim), std::min(o.b, lim)};
        }
        return o;
    };
    const SRB_Rect maxR = grow(inRes.max_result_rect);
    // With repeated edges every pixel of the layer gets a value, even where the input request was cropped.
    const SRB_Rect out = Intersect(inRes.result_rect.right > inRes.result_rect.left ? maxR : SRB_Rect{0, 0, 0, 0}, want);

    extra->output->result_rect = PF_LRect{out.l, out.t, out.r, out.b};
    extra->output->max_result_rect = PF_LRect{maxR.l, maxR.t, maxR.r, maxR.b};
    extra->output->solid = FALSE;
#if SRB_GPU
    extra->output->flags = PF_RenderOutputFlag_GPU_RENDER_POSSIBLE;
#endif
    extra->output->pre_render_data = new PreRenderData{out, range, fade, cx, cy, repeatEdge};
    extra->output->delete_pre_render_data_func = DeletePreRenderData;

    PF_Err err2 = PF_Err_NONE;
    ERR2(PF_CHECKIN_PARAM(in_data, &amountP));
    ERR2(PF_CHECKIN_PARAM(in_data, &outP));
    ERR2(PF_CHECKIN_PARAM(in_data, &inP));
    ERR2(PF_CHECKIN_PARAM(in_data, &startP));
    ERR2(PF_CHECKIN_PARAM(in_data, &endP));
    ERR2(PF_CHECKIN_PARAM(in_data, &curveP));
    ERR2(PF_CHECKIN_PARAM(in_data, &centerP));
    ERR2(PF_CHECKIN_PARAM(in_data, &edgeP));
    return err;
}

#if SRB_GPU
static PF_Err RenderGPU(PF_InData* in_data, PF_SmartRenderExtra* extra, const PreRenderData* prd, PF_EffectWorld* input,
                        PF_EffectWorld* output)
{
    PF_Err err = PF_Err_NONE;
    const PF_GPUDeviceSuite1* gpu = NULL;
    SPBasicSuite* sp = in_data->pica_basicP;
    if (sp->AcquireSuite(kPFGPUDeviceSuite, kPFGPUDeviceSuiteVersion1, (const void**)&gpu) || !gpu)
    {
        return PF_Err_INTERNAL_STRUCT_DAMAGED;
    }
    PF_GPUDeviceInfo dev;
    AEFX_CLR_STRUCT(dev);
    ERR(gpu->GetDeviceInfo(in_data->effect_ref, extra->input->device_index, &dev));

    SRB_GPUJob job;
    memset(&job, 0, sizeof(job));
    job.device = dev.devicePV;
    job.queue = dev.command_queuePV;
    job.range = prd->range;
    job.fade = prd->fade;
    job.cx = (float)prd->cx;
    job.cy = (float)prd->cy;
    job.repeatEdge = prd->repeatEdge;
    job.out = SRB_Rect{prd->out.l, prd->out.t, prd->out.l + output->width, prd->out.t + output->height};
    const A_long bpp = 16;
    job.hasInput = input && input->width > 0 && input->height > 0;
    if (!err && job.hasInput)
    {
        ERR(gpu->GetGPUWorldData(in_data->effect_ref, input, &job.inMem));
        job.inW = input->width;
        job.inH = input->height;
        job.inPitch = input->rowbytes / bpp;
        job.inL = input->origin_x;
        job.inT = input->origin_y;
    }
    ERR(gpu->GetGPUWorldData(in_data->effect_ref, output, &job.outMem));
    job.outPitch = output->rowbytes / bpp;
    if (!err && (!job.inMem || !job.outMem || !SRB_MetalRender(const_cast<void*>(extra->input->gpu_data), job)))
    {
        err = PF_Err_INTERNAL_STRUCT_DAMAGED;
    }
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

    void* ctx = err ? NULL : SRB_MetalSetup(dev.devicePV);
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
        SRB_MetalSetdown(extra->input->gpu_data);
    }
    return PF_Err_NONE;
}
#endif

static PF_Err SmartRender(PF_InData* in_data, PF_OutData* out_data, PF_SmartRenderExtra* extra, bool isGPU)
{
    PF_Err err = PF_Err_NONE;
    const PreRenderData* prd = reinterpret_cast<const PreRenderData*>(extra->input->pre_render_data);
    PF_EffectWorld *input = NULL, *output = NULL;
    // Checkout errors (e.g. PF_Interrupt_CANCEL while scrubbing) go back to AE as they are.
    ERR(extra->cb->checkout_layer_pixels(in_data->effect_ref, CHECKOUT_INPUT, &input));
    ERR(extra->cb->checkout_output(in_data->effect_ref, &output));
    if (err || !prd || !output || output->width <= 0 || output->height <= 0)
    {
        return err;
    }
    try
    {
#if SRB_GPU
        if (isGPU)
        {
            return RenderGPU(in_data, extra, prd, input, output);
        }
#endif
        if (extra->input->bitdepth == 32)
        {
            Render<PF_PixelFloat>(prd, input, output);
        }
        else if (extra->input->bitdepth == 16)
        {
            Render<PF_Pixel16>(prd, input, output);
        }
        else
        {
            Render<PF_Pixel8>(prd, input, output);
        }
    }
    catch (std::bad_alloc&)
    {
        err = PF_Err_OUT_OF_MEMORY;
    }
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
#if SRB_GPU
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

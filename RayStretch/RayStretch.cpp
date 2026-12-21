/*
    Ray Stretch

    A ray from Start to End. Every "row" across the ray (a line perpendicular
    to it) is scaled sideways around the ray: not at all at Start, by Width
    Scale at End, with a curve in between. Optionally the rows also get thinner
    or thicker along the ray (Height Scale), like the squeeze of a page turn;
    the picture is pinned at Start. Past End the End values hold, before Start
    the picture is untouched.

      * inverse mapping: for an output pixel find the source row along the ray
        (table of the accumulated row height), then divide the sideways offset
        by that row's width scale; bilinear, adaptive supersampling where the
        picture gets squeezed
      * premultiplied float RGBA; 8/16/32 bpc; CPU only (multithreaded)
      * transparent outside the layer, the output grows past the layer bounds
*/

#define PF_DEEP_COLOR_AWARE 1

#include "AEConfig.h"
#include "entry.h"
#include "AE_Effect.h"
#include "AE_EffectCB.h"
#include "AE_Macros.h"
#include "Param_Utils.h"
#include "AE_EffectCBSuites.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

#define NAME "Ray Stretch"
#define MATCH_NAME "GV Ray Stretch"
#define CATEGORY "Distort"

#define MAJOR_VERSION 0
#define MINOR_VERSION 1
#define BUG_VERSION 0
#define STAGE_VERSION PF_Stage_DEVELOP
#define BUILD_VERSION 1

enum
{
    RS_INPUT = 0,
    RS_START,
    RS_END,
    RS_W_TOPIC,
    RS_W_SCALE,
    RS_W_CURVE,
    RS_W_POWER,
    RS_W_P25,
    RS_W_P50,
    RS_W_P75,
    RS_W_TOPIC_END,
    RS_H_TOPIC,
    RS_H_SCALE,
    RS_H_CURVE,
    RS_H_POWER,
    RS_H_P25,
    RS_H_P50,
    RS_H_P75,
    RS_H_TOPIC_END,
    RS_NUM_PARAMS
};

// disk ids: never reuse or renumber
enum
{
    START_DISK_ID = 1,
    END_DISK_ID,
    W_TOPIC_DISK_ID,
    W_SCALE_DISK_ID,
    W_CURVE_DISK_ID,
    W_POWER_DISK_ID,
    W_P25_DISK_ID,
    W_P50_DISK_ID,
    W_P75_DISK_ID,
    W_TOPIC_END_DISK_ID,
    H_TOPIC_DISK_ID,
    H_SCALE_DISK_ID,
    H_CURVE_DISK_ID,
    H_POWER_DISK_ID,
    H_P25_DISK_ID,
    H_P50_DISK_ID,
    H_P75_DISK_ID,
    H_TOPIC_END_DISK_ID
};

enum
{
    CURVE_LINEAR = 1,
    CURVE_EASE_IN,
    CURVE_EASE_OUT,
    CURVE_EASE_IN_OUT,
    CURVE_CUSTOM,
    CURVE_COUNT = CURVE_CUSTOM
};
#define CURVE_NAMES "Linear|Ease In|Ease Out|Ease In-Out|Custom (25/50/75)"

enum
{
    CHECKOUT_INPUT = 0
};

// ---------------------------------------------------------------------------
// geometry

struct Curve
{
    int shape = CURVE_LINEAR;
    double power = 2, p[5] = {0, 0.25, 0.5, 0.75, 1};

    // 0 at Start, 1 at End
    double Eval(double t) const
    {
        t = std::min(std::max(t, 0.0), 1.0);
        switch (shape)
        {
        case CURVE_EASE_IN:
            return std::pow(t, power);
        case CURVE_EASE_OUT:
            return 1 - std::pow(1 - t, power);
        case CURVE_EASE_IN_OUT:
            return t < 0.5 ? 0.5 * std::pow(2 * t, power) : 1 - 0.5 * std::pow(2 - 2 * t, power);
        case CURVE_CUSTOM:
        {
            // Catmull-Rom through (0,0) (.25,a) (.5,b) (.75,c) (1,1)
            const double x = t * 4;
            const int i = std::min((int)x, 3);
            const double f = x - i;
            auto P = [&](int k) {
                if (k < 0)
                    return 2 * p[0] - p[1];
                if (k > 4)
                    return 2 * p[4] - p[3];
                return p[k];
            };
            const double p0 = P(i - 1), p1 = P(i), p2 = P(i + 1), p3 = P(i + 2);
            return 0.5 * ((2 * p1) + (-p0 + p2) * f + (2 * p0 - 5 * p1 + 4 * p2 - p3) * f * f +
                          (-p0 + 3 * p1 - 3 * p2 + p3) * f * f * f);
        }
        default:
            return t;
        }
    }
};

struct RSRect
{
    int l, t, r, b;
    int W() const { return r - l; }
    int H() const { return b - t; }
    bool Empty() const { return r <= l || b <= t; }
};

struct Geo
{
    double sx = 0, sy = 0; // Start, layer px
    double dx = 0, dy = -1; // unit vector Start -> End
    double nx = 1, ny = 0;  // unit normal (sideways)
    double L = 0;           // ray length, px
    double wScale = 1, hScale = 1;
    Curve wc, hc;
    std::vector<double> T; // accumulated row height at s = i * L / (N-1)
    double tEnd = 0;

    bool Identity() const { return L < 0.5 || (std::fabs(wScale - 1) < 1e-6 && std::fabs(hScale - 1) < 1e-6); }

    double Width(double s) const { return 1 + (wScale - 1) * wc.Eval(s / L); }
    double Height(double s) const { return 1 + (hScale - 1) * hc.Eval(s / L); }

    void Build()
    {
        const int N = 2049;
        T.assign(N, 0.0);
        const double ds = L / (N - 1);
        for (int i = 1; i < N; ++i)
        {
            // Simpson over one step
            const double a = (i - 1) * ds, b = i * ds;
            T[i] = T[i - 1] + ds / 6 * (std::max(Height(a), 0.0) + 4 * std::max(Height((a + b) / 2), 0.0) +
                                          std::max(Height(b), 0.0));
        }
        tEnd = T[N - 1];
    }

    // source distance along the ray -> output distance
    double Forward(double s) const
    {
        if (s <= 0)
            return s;
        if (s >= L)
            return tEnd + (s - L) * std::max(Height(L), 0.0);
        const double x = s / L * (T.size() - 1);
        const int i = std::min((int)x, (int)T.size() - 2);
        return T[i] + (T[i + 1] - T[i]) * (x - i);
    }

    // output distance along the ray -> source distance; false = nothing lands there
    bool Inverse(double t, double& s) const
    {
        if (t <= 0)
        {
            s = t;
            return true;
        }
        if (t >= tEnd)
        {
            const double h = Height(L);
            if (h < 1e-6)
                return false;
            s = L + (t - tEnd) / h;
            return true;
        }
        const auto it = std::lower_bound(T.begin(), T.end(), t);
        const int i = std::max((int)(it - T.begin()), 1);
        const double a = T[i - 1], b = T[i];
        const double f = b > a ? (t - a) / (b - a) : 0;
        s = (i - 1 + f) * L / (T.size() - 1);
        return true;
    }

    void FwdPoint(double x, double y, double& ox, double& oy) const
    {
        const double rx = x - sx, ry = y - sy;
        const double s = rx * dx + ry * dy, u = rx * nx + ry * ny;
        const double sc = std::min(std::max(s, 0.0), L);
        const double t = Forward(s), uo = u * Width(sc);
        ox = sx + dx * t + nx * uo;
        oy = sy + dy * t + ny * uo;
    }

    // bounding box of the image of rect r (its border is enough: the map is continuous and one-to-one)
    RSRect FwdRect(const RSRect& r) const
    {
        if (r.Empty())
            return r;
        double l = 1e30, t = 1e30, rr = -1e30, b = -1e30;
        auto add = [&](double x, double y) {
            double ox, oy;
            FwdPoint(x, y, ox, oy);
            l = std::min(l, ox);
            t = std::min(t, oy);
            rr = std::max(rr, ox);
            b = std::max(b, oy);
        };
        const int nw = std::min(std::max(r.W(), 2), 8000), nh = std::min(std::max(r.H(), 2), 8000);
        for (int i = 0; i <= nw; ++i)
        {
            const double x = r.l + (double)r.W() * i / nw;
            add(x, r.t);
            add(x, r.b);
        }
        for (int i = 0; i <= nh; ++i)
        {
            const double y = r.t + (double)r.H() * i / nh;
            add(r.l, y);
            add(r.r, y);
        }
        const int lim = 20000;
        RSRect o = {(int)std::floor(l) - 2, (int)std::floor(t) - 2, (int)std::ceil(rr) + 2, (int)std::ceil(b) + 2};
        o.l = std::max(o.l, -lim);
        o.t = std::max(o.t, -lim);
        o.r = std::min(o.r, lim);
        o.b = std::min(o.b, lim);
        return o;
    }
};

struct PreRenderData
{
    RSRect out;
    Geo geo;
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
        return;
    int threads = (int)std::max(1u, std::thread::hardware_concurrency());
    threads = std::min(threads, n);
    if (threads == 1)
    {
        for (int i = 0; i < n; ++i)
            f(i);
        return;
    }
    std::atomic<int> next(0);
    auto worker = [&]() {
        for (int i; (i = next.fetch_add(1)) < n;)
            f(i);
    };
    std::vector<std::thread> pool;
    pool.reserve(threads - 1);
    for (int t = 0; t < threads - 1; ++t)
        pool.emplace_back(worker);
    worker();
    for (auto& t : pool)
        t.join();
}

// ---------------------------------------------------------------------------
// pixel IO

struct Plane
{
    std::vector<float> px;
    RSRect r;
};

template <typename P> struct PixTraits;
template <> struct PixTraits<PF_Pixel8>
{
    static float Scale() { return 1.0f / PF_MAX_CHAN8; }
    static A_u_char Out(float v) { return (A_u_char)std::min(std::max(v * PF_MAX_CHAN8 + 0.5f, 0.0f), (float)PF_MAX_CHAN8); }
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

template <typename P> static void LoadPremult(const PF_EffectWorld* in, Plane& out)
{
    const float sc = PixTraits<P>::Scale();
    out.r = RSRect{in->origin_x, in->origin_y, in->origin_x + in->width, in->origin_y + in->height};
    out.px.resize((size_t)in->width * in->height * 4);
    ParallelFor(in->height, [&](int y) {
        const P* p = reinterpret_cast<const P*>(reinterpret_cast<const char*>(in->data) + (size_t)y * in->rowbytes);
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

// bilinear, transparent outside; (x, y) in layer px, pixel centres at +0.5
static inline void Sample(const Plane& src, double x, double y, float* acc)
{
    const double u = x - src.r.l - 0.5, v = y - src.r.t - 0.5;
    const int W = src.r.W(), H = src.r.H();
    if (u <= -1 || v <= -1 || u >= W || v >= H)
        return;
    const int x0 = (int)std::floor(u), y0 = (int)std::floor(v);
    const float fx = (float)(u - x0), fy = (float)(v - y0);
    const float w[4] = {(1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy};
    const int xs[4] = {x0, x0 + 1, x0, x0 + 1}, ys[4] = {y0, y0, y0 + 1, y0 + 1};
    for (int k = 0; k < 4; ++k)
    {
        if (xs[k] < 0 || ys[k] < 0 || xs[k] >= W || ys[k] >= H)
            continue;
        const float* p = src.px.data() + ((size_t)ys[k] * W + xs[k]) * 4;
        acc[0] += p[0] * w[k];
        acc[1] += p[1] * w[k];
        acc[2] += p[2] * w[k];
        acc[3] += p[3] * w[k];
    }
}

template <typename P> static void Render(const PreRenderData* prd, const PF_EffectWorld* input, PF_EffectWorld* output)
{
    const Geo& g = prd->geo;
    Plane in;
    const bool hasInput = input && input->width > 0 && input->height > 0;
    if (hasInput)
        LoadPremult<P>(input, in);
    const int W = output->width, H = output->height;
    const int ox = prd->out.l, oy = prd->out.t;
    const bool ident = g.Identity();

    ParallelFor(H, [&](int y) {
        P* o = reinterpret_cast<P*>(reinterpret_cast<char*>(output->data) + (size_t)y * output->rowbytes);
        for (int x = 0; x < W; ++x, ++o)
        {
            float acc[4] = {0, 0, 0, 0};
            if (hasInput)
            {
                const double qx = ox + x + 0.5, qy = oy + y + 0.5;
                if (ident)
                {
                    Sample(in, qx, qy, acc);
                }
                else
                {
                    // how much the picture is squeezed here -> subsamples per axis
                    double s0;
                    int n = 1;
                    if (g.Inverse((qx - g.sx) * g.dx + (qy - g.sy) * g.dy, s0))
                    {
                        const double sc = std::min(std::max(s0, 0.0), g.L);
                        const double m = std::min({std::fabs(g.Width(sc)), std::max(g.Height(sc), 0.0), 1.0});
                        n = m > 0.999 ? 1 : std::min(4, (int)std::ceil(1.0 / std::max(m, 0.25)));
                    }
                    int cnt = 0;
                    for (int j = 0; j < n; ++j)
                        for (int i = 0; i < n; ++i)
                        {
                            const double px = qx + ((i + 0.5) / n - 0.5), py = qy + ((j + 0.5) / n - 0.5);
                            const double rx = px - g.sx, ry = py - g.sy;
                            const double t = rx * g.dx + ry * g.dy, u = rx * g.nx + ry * g.ny;
                            ++cnt;
                            double s;
                            if (!g.Inverse(t, s))
                                continue;
                            const double wsc = g.Width(std::min(std::max(s, 0.0), g.L));
                            if (std::fabs(wsc) < 1e-6)
                                continue;
                            const double us = u / wsc;
                            Sample(in, g.sx + g.dx * s + g.nx * us, g.sy + g.dy * s + g.ny * us, acc);
                        }
                    const float inv = 1.0f / cnt;
                    for (float& a : acc)
                        a *= inv;
                }
            }
            const float a = acc[3], ia = a > 1e-6f ? 1.0f / a : 0.0f;
            o->red = PixTraits<P>::Out(acc[0] * ia);
            o->green = PixTraits<P>::Out(acc[1] * ia);
            o->blue = PixTraits<P>::Out(acc[2] * ia);
            o->alpha = PixTraits<P>::Out(ia > 0 ? a : 0.0f);
        }
    });
}

// ---------------------------------------------------------------------------

static PF_Err About(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    PF_SPRINTF(out_data->return_msg,
               "%s v%d.%d\rStretches rows sideways from a ray, more and more from Start to End.\rHeight Scale squeezes the rows along the ray.",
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
    return PF_Err_NONE;
}

static PF_Err AddCurveGroup(PF_InData* in_data, const char* topic, const char* scale, const char* curve, const char* power,
                          int topicId, int scaleId, int curveId, int powerId, int p25Id, int p50Id, int p75Id, int endId)
{
    PF_Err err = PF_Err_NONE;
    PF_ParamDef def;
    AEFX_CLR_STRUCT(def);
    PF_ADD_TOPIC(topic, topicId);
    // 100% = unchanged; at End the rows are this much of their size
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX(scale, 0, 10000, 0, 400, 100, PF_Precision_TENTHS, PF_ValueDisplayFlag_PERCENT, 0, scaleId);
    AEFX_CLR_STRUCT(def);
    PF_ADD_POPUPX(curve, CURVE_COUNT, CURVE_LINEAR, CURVE_NAMES, 0, curveId);
    // 2 = quadratic, 3 = cubic (Ease curves only)
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX(power, 1, 20, 1, 6, 2, PF_Precision_HUNDREDTHS, 0, 0, powerId);
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Custom at 25%", -100, 200, 0, 100, 25, PF_Precision_TENTHS, PF_ValueDisplayFlag_PERCENT, 0, p25Id);
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Custom at 50%", -100, 200, 0, 100, 50, PF_Precision_TENTHS, PF_ValueDisplayFlag_PERCENT, 0, p50Id);
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Custom at 75%", -100, 200, 0, 100, 75, PF_Precision_TENTHS, PF_ValueDisplayFlag_PERCENT, 0, p75Id);
    AEFX_CLR_STRUCT(def);
    PF_END_TOPIC(endId);
    return err;
}

static PF_Err ParamsSetup(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    PF_Err err = PF_Err_NONE;
    PF_ParamDef def;

    AEFX_CLR_STRUCT(def);
    PF_ADD_POINT("Start", 50, 90, FALSE, START_DISK_ID);
    AEFX_CLR_STRUCT(def);
    PF_ADD_POINT("End", 50, 10, FALSE, END_DISK_ID);

    err = AddCurveGroup(in_data, "Width", "Width Scale", "Width Curve", "Width Power", W_TOPIC_DISK_ID, W_SCALE_DISK_ID,
                  W_CURVE_DISK_ID, W_POWER_DISK_ID, W_P25_DISK_ID, W_P50_DISK_ID, W_P75_DISK_ID, W_TOPIC_END_DISK_ID);
    ERR(AddCurveGroup(in_data, "Height", "Height Scale", "Height Curve", "Height Power", H_TOPIC_DISK_ID, H_SCALE_DISK_ID,
                  H_CURVE_DISK_ID, H_POWER_DISK_ID, H_P25_DISK_ID, H_P50_DISK_ID, H_P75_DISK_ID, H_TOPIC_END_DISK_ID));

    out_data->num_params = RS_NUM_PARAMS;
    return err;
}

static PF_Err ReadParams(PF_InData* in_data, Geo& g)
{
    PF_Err err = PF_Err_NONE, err2 = PF_Err_NONE;
    const A_long t = in_data->current_time, ts = in_data->time_step;
    const A_u_long tsc = in_data->time_scale;
    const int ids[] = {RS_START, RS_END, RS_W_SCALE, RS_W_CURVE, RS_W_POWER, RS_W_P25, RS_W_P50, RS_W_P75,
                       RS_H_SCALE, RS_H_CURVE, RS_H_POWER, RS_H_P25, RS_H_P50, RS_H_P75};
    const int n = sizeof(ids) / sizeof(ids[0]);
    PF_ParamDef p[n];
    for (int i = 0; i < n; ++i)
    {
        AEFX_CLR_STRUCT(p[i]);
        ERR(PF_CHECKOUT_PARAM(in_data, ids[i], t, ts, tsc, &p[i]));
    }
    if (!err)
    {
        g.sx = p[0].u.td.x_value / 65536.0;
        g.sy = p[0].u.td.y_value / 65536.0;
        const double ex = p[1].u.td.x_value / 65536.0, ey = p[1].u.td.y_value / 65536.0;
        g.L = std::hypot(ex - g.sx, ey - g.sy);
        if (g.L > 1e-9)
        {
            g.dx = (ex - g.sx) / g.L;
            g.dy = (ey - g.sy) / g.L;
        }
        g.nx = -g.dy;
        g.ny = g.dx;
        auto curve = [&](int k, Curve& c) {
            c.shape = p[k].u.pd.value;
            c.power = std::max(p[k + 1].u.fs_d.value, 0.01);
            c.p[1] = p[k + 2].u.fs_d.value / 100;
            c.p[2] = p[k + 3].u.fs_d.value / 100;
            c.p[3] = p[k + 4].u.fs_d.value / 100;
        };
        g.wScale = p[2].u.fs_d.value / 100;
        curve(3, g.wc);
        g.hScale = p[8].u.fs_d.value / 100;
        curve(9, g.hc);
        if (g.L >= 0.5)
            g.Build();
    }
    for (int i = 0; i < n; ++i)
        ERR2(PF_CHECKIN_PARAM(in_data, &p[i]));
    return err;
}

static RSRect Intersect(const RSRect& a, const RSRect& b)
{
    RSRect o = {std::max(a.l, b.l), std::max(a.t, b.t), std::min(a.r, b.r), std::min(a.b, b.b)};
    o.r = std::max(o.r, o.l);
    o.b = std::max(o.b, o.t);
    return o;
}

static PF_Err PreRender(PF_InData* in_data, PF_OutData* out_data, PF_PreRenderExtra* extra)
{
    PF_Err err = PF_Err_NONE;
    PreRenderData* prd = new PreRenderData();
    err = ReadParams(in_data, prd->geo);
    if (err)
    {
        delete prd;
        return err;
    }
    const Geo& g = prd->geo;
    const A_long t = in_data->current_time, ts = in_data->time_step;
    const A_u_long tsc = in_data->time_scale;

    // the whole layer: any output pixel may come from anywhere in it
    PF_RenderRequest req = extra->input->output_request;
    if (!g.Identity())
    {
        req.rect.left = req.rect.top = -30000;
        req.rect.right = req.rect.bottom = 30000;
    }
    req.channel_mask = PF_ChannelMask_ARGB;
    req.preserve_rgb_of_zero_alpha = FALSE;

    PF_CheckoutResult inRes;
    AEFX_CLR_STRUCT(inRes);
    ERR(extra->cb->checkout_layer(in_data->effect_ref, RS_INPUT, CHECKOUT_INPUT, &req, t, ts, tsc, &inRes));
    if (err)
    {
        delete prd;
        return err;
    }
    auto toRect = [](const PF_LRect& r) { return RSRect{(int)r.left, (int)r.top, (int)r.right, (int)r.bottom}; };
    const PF_LRect want = extra->input->output_request.rect;
    const RSRect maxR = g.Identity() ? toRect(inRes.max_result_rect) : g.FwdRect(toRect(inRes.max_result_rect));
    const RSRect resR = g.Identity() ? toRect(inRes.result_rect) : g.FwdRect(toRect(inRes.result_rect));
    prd->out = Intersect(resR, toRect(want));

    extra->output->result_rect = PF_LRect{prd->out.l, prd->out.t, prd->out.r, prd->out.b};
    extra->output->max_result_rect = PF_LRect{maxR.l, maxR.t, maxR.r, maxR.b};
    extra->output->solid = FALSE;
    extra->output->pre_render_data = prd;
    extra->output->delete_pre_render_data_func = DeletePreRenderData;
    return err;
}

static PF_Err SmartRender(PF_InData* in_data, PF_OutData* out_data, PF_SmartRenderExtra* extra)
{
    PF_Err err = PF_Err_NONE;
    const PreRenderData* prd = reinterpret_cast<const PreRenderData*>(extra->input->pre_render_data);
    PF_EffectWorld *input = NULL, *output = NULL;
    ERR(extra->cb->checkout_layer_pixels(in_data->effect_ref, CHECKOUT_INPUT, &input));
    ERR(extra->cb->checkout_output(in_data->effect_ref, &output));
    if (err || !prd || !output || output->width <= 0 || output->height <= 0)
        return err;
    try
    {
        // the output world covers the result rect set in PreRender
        if (extra->input->bitdepth == 32)
            Render<PF_PixelFloat>(prd, input, output);
        else if (extra->input->bitdepth == 16)
            Render<PF_Pixel16>(prd, input, output);
        else
            Render<PF_Pixel8>(prd, input, output);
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
            err = SmartRender(in_data, out_data, (PF_SmartRenderExtra*)extra);
            break;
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

/*
    Luma Flicker

    Every pixel (or cell of pixels) blinks on its own clock. The clock has a
    frequency, an on time (duty), a phase, an attack and a release; the
    brightness of the pixel and a per-cell random value shift those.

      * cycle position p = frac(f * t + phase), on while p < on time
      * attack eats into the on time, release into the off time (smoothstep)
      * Loop Duration > 0 rounds every frequency to whole cycles per loop,
        so the pattern repeats exactly
      * premultiplied float RGBA; 8/16/32 bpc; CPU only (multithreaded)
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
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#define NAME "Luma Flicker"
#define MATCH_NAME "GV Luma Flicker"
#define CATEGORY "Stylize"

#define MAJOR_VERSION 0
#define MINOR_VERSION 1
#define BUG_VERSION 0
#define STAGE_VERSION PF_Stage_DEVELOP
#define BUILD_VERSION 1

enum
{
    LF_INPUT = 0,
    LF_FREQ,
    LF_DUTY,
    LF_PHASE,
    LF_ATTACK,
    LF_RELEASE,
    LF_OFF_LEVEL,
    LF_LUMA_TOPIC,
    LF_LUMA_FREQ,
    LF_LUMA_DUTY,
    LF_LUMA_PHASE,
    LF_LUMA_TOPIC_END,
    LF_RAND_TOPIC,
    LF_RAND_FREQ,
    LF_RAND_DUTY,
    LF_RAND_PHASE,
    LF_SEED,
    LF_RAND_TOPIC_END,
    LF_CELL,
    LF_LOOP,
    LF_OUTPUT,
    LF_MIX,
    LF_NUM_PARAMS
};

// disk ids: never reuse or renumber
enum
{
    FREQ_DISK_ID = 1,
    DUTY_DISK_ID,
    PHASE_DISK_ID,
    ATTACK_DISK_ID,
    RELEASE_DISK_ID,
    OFF_LEVEL_DISK_ID,
    LUMA_TOPIC_DISK_ID,
    LUMA_FREQ_DISK_ID,
    LUMA_DUTY_DISK_ID,
    LUMA_PHASE_DISK_ID,
    LUMA_TOPIC_END_DISK_ID,
    RAND_TOPIC_DISK_ID,
    RAND_FREQ_DISK_ID,
    RAND_DUTY_DISK_ID,
    RAND_PHASE_DISK_ID,
    SEED_DISK_ID,
    RAND_TOPIC_END_DISK_ID,
    CELL_DISK_ID,
    LOOP_DISK_ID,
    OUTPUT_DISK_ID,
    MIX_DISK_ID
};

enum
{
    OUT_MULTIPLY = 1,
    OUT_ALPHA,
    OUT_MASK,
    OUT_COUNT = OUT_MASK
};
#define OUT_NAMES "Multiply Color|Multiply Alpha|Mask (Grayscale)"

enum
{
    CHECKOUT_INPUT = 0
};

struct LFRect
{
    int l, t, r, b;
    int W() const { return r - l; }
    int H() const { return b - t; }
    bool Empty() const { return r <= l || b <= t; }
};

struct Params
{
    double freq = 2, duty = 0.5, phase = 0, attack = 0.1, release = 0.3, offLevel = 0;
    double lumaFreq = 0, lumaDuty = 0, lumaPhase = 1;
    double randFreq = 0, randDuty = 0, randPhase = 0;
    uint32_t seed = 0;
    double cell = 1;  // full-res px
    double loop = 0;  // seconds, 0 = off
    int output = OUT_MULTIPLY;
    double mix = 1;
    double time = 0;     // layer time, s
    double cellPx = 1;   // cell size at the current resolution
};

struct PreRenderData
{
    LFRect out;
    Params p;
};

static void DeletePreRenderData(void* p)
{
    delete reinterpret_cast<PreRenderData*>(p);
}

// ---------------------------------------------------------------------------
// the clock

static inline uint32_t Hash(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

static inline double Rand01(int ix, int iy, uint32_t seed, uint32_t salt)
{
    const uint32_t h = Hash((uint32_t)ix * 0x9E3779B1U ^ Hash((uint32_t)iy * 0x85EBCA77U ^ Hash(seed * 0xC2B2AE3DU + salt)));
    return (h >> 8) * (1.0 / 16777216.0);
}

static inline double Smooth(double x)
{
    x = std::min(std::max(x, 0.0), 1.0);
    return x * x * (3 - 2 * x);
}

// brightness 0..1 of one cell at time t; luma 0..1, ix/iy = cell index
static inline double Level(const Params& P, double luma, int ix, int iy)
{
    const double r1 = Rand01(ix, iy, P.seed, 1) * 2 - 1;
    const double r2 = Rand01(ix, iy, P.seed, 2) * 2 - 1;
    const double r3 = Rand01(ix, iy, P.seed, 3);
    const double lc = luma - 0.5; // centred, so luma shifts both ways

    double f = P.freq * std::max(0.0, 1 + P.lumaFreq * 2 * lc) * std::max(0.0, 1 + P.randFreq * r1);
    if (P.loop > 0)
        f = std::round(f * P.loop) / P.loop;
    const double d = std::min(std::max(P.duty + P.lumaDuty * lc + P.randDuty * 0.5 * r2, 0.0), 1.0);
    const double ph = P.phase + P.lumaPhase * luma + P.randPhase * r3;

    double x = f * P.time + ph;
    x -= std::floor(x);

    double env;
    if (d >= 1)
        env = 1;
    else if (d <= 0)
        env = 0;
    else if (x < d)
    {
        const double a = P.attack * d;
        env = a > 1e-9 ? Smooth(x / a) : 1;
    }
    else
    {
        const double r = P.release * (1 - d);
        env = r > 1e-9 ? 1 - Smooth((x - d) / r) : 0;
    }
    return P.offLevel + (1 - P.offLevel) * env;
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

template <typename P> static inline const P* PixAt(const PF_EffectWorld* w, int x, int y)
{
    return reinterpret_cast<const P*>(reinterpret_cast<const char*>(w->data) + (size_t)y * w->rowbytes) + x;
}

// Rec.709 luma of straight colour, clamped to 0..1
template <typename P> static inline float Luma(const P* p)
{
    const float sc = PixTraits<P>::Scale();
    const float l = (0.2126f * p->red + 0.7152f * p->green + 0.0722f * p->blue) * sc;
    return std::min(std::max(l, 0.0f), 1.0f);
}

template <typename P> static void Render(const PreRenderData* prd, const PF_EffectWorld* input, PF_EffectWorld* output)
{
    const Params& Pm = prd->p;
    const int W = output->width, H = output->height;
    const int ox = prd->out.l, oy = prd->out.t; // layer px of output (0,0)
    const bool hasInput = input && input->width > 0 && input->height > 0;
    const int iox = hasInput ? input->origin_x : 0, ioy = hasInput ? input->origin_y : 0;
    const float sc = PixTraits<P>::Scale();
    const double cp = std::max(Pm.cellPx, 1e-3);

    auto cellIx = [&](int lx) { return (int)std::floor((lx + 0.5) / cp); };

    // per-cell luma (alpha-weighted mean over the whole cell, read from the input)
    const bool cells = Pm.cellPx > 1.0001;
    const int cx0 = cellIx(ox), cy0 = cellIx(oy);
    const int cx1 = cellIx(ox + W - 1), cy1 = cellIx(oy + H - 1);
    const int CW = cx1 - cx0 + 1, CH = cy1 - cy0 + 1;
    std::vector<float> cellLuma;
    if (cells && hasInput)
    {
        cellLuma.assign((size_t)CW * CH, 0.0f);
        ParallelFor(CH, [&](int j) {
            const int cy = cy0 + j;
            const int ly0 = std::max((int)std::ceil(cy * cp - 0.5), ioy), ly1 = std::min((int)std::ceil((cy + 1) * cp - 0.5), ioy + input->height);
            for (int i = 0; i < CW; ++i)
            {
                const int cx = cx0 + i;
                const int lx0 = std::max((int)std::ceil(cx * cp - 0.5), iox), lx1 = std::min((int)std::ceil((cx + 1) * cp - 0.5), iox + input->width);
                double s = 0, wa = 0;
                for (int ly = ly0; ly < ly1; ++ly)
                    for (int lx = lx0; lx < lx1; ++lx)
                    {
                        const P* p = PixAt<P>(input, lx - iox, ly - ioy);
                        const float a = std::min(std::max(p->alpha * sc, 0.0f), 1.0f);
                        s += Luma(p) * a;
                        wa += a;
                    }
                cellLuma[(size_t)j * CW + i] = wa > 1e-9 ? (float)(s / wa) : 0.0f;
            }
        });
    }

    ParallelFor(H, [&](int y) {
        P* o = reinterpret_cast<P*>(reinterpret_cast<char*>(output->data) + (size_t)y * output->rowbytes);
        const int ly = oy + y;
        for (int x = 0; x < W; ++x, ++o)
        {
            const int lx = ox + x;
            const int sx = lx - iox, sy = ly - ioy;
            if (!hasInput || sx < 0 || sy < 0 || sx >= input->width || sy >= input->height)
            {
                o->red = o->green = o->blue = o->alpha = PixTraits<P>::Out(0);
                continue;
            }
            const P* p = PixAt<P>(input, sx, sy);
            const float r = p->red * sc, g = p->green * sc, b = p->blue * sc, a = p->alpha * sc;
            const int ix = cellIx(lx), iy = cellIx(ly);
            const float l = cells ? cellLuma[(size_t)(iy - cy0) * CW + (ix - cx0)] : Luma(p);
            const float lev = (float)Level(Pm, l, ix, iy);
            const float m = (float)Pm.mix;

            float nr = r, ng = g, nb = b, na = a;
            switch (Pm.output)
            {
            case OUT_ALPHA:
                na = a * lev;
                break;
            case OUT_MASK:
                nr = ng = nb = lev;
                break;
            default:
                nr = r * lev;
                ng = g * lev;
                nb = b * lev;
                break;
            }
            o->red = PixTraits<P>::Out(r + (nr - r) * m);
            o->green = PixTraits<P>::Out(g + (ng - g) * m);
            o->blue = PixTraits<P>::Out(b + (nb - b) * m);
            o->alpha = PixTraits<P>::Out(a + (na - a) * m);
        }
    });
}

// ---------------------------------------------------------------------------

static PF_Err About(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    PF_SPRINTF(out_data->return_msg,
               "%s v%d.%d\rEvery pixel blinks on its own clock.\rIts brightness and a random value shift frequency, on time and phase.",
               NAME,
               MAJOR_VERSION,
               MINOR_VERSION);
    return PF_Err_NONE;
}

static PF_Err GlobalSetup(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    out_data->my_version = PF_VERSION(MAJOR_VERSION, MINOR_VERSION, BUG_VERSION, STAGE_VERSION, BUILD_VERSION);
    // NON_PARAM_VARY: the picture changes with time even with no keys
    out_data->out_flags = PF_OutFlag_DEEP_COLOR_AWARE | PF_OutFlag_NON_PARAM_VARY;
    out_data->out_flags2 = PF_OutFlag2_SUPPORTS_SMART_RENDER | PF_OutFlag2_FLOAT_COLOR_AWARE |
                           PF_OutFlag2_SUPPORTS_THREADED_RENDERING;
    return PF_Err_NONE;
}

#define PCT PF_ValueDisplayFlag_PERCENT

static PF_Err ParamsSetup(PF_InData* in_data, PF_OutData* out_data, PF_ParamDef* params[], PF_LayerDef* output)
{
    PF_Err err = PF_Err_NONE;
    PF_ParamDef def;

    // blinks per second
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Frequency (Hz)", 0, 240, 0, 20, 2, PF_Precision_HUNDREDTHS, 0, 0, FREQ_DISK_ID);
    // share of the cycle the pixel is on
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("On Time", 0, 100, 0, 100, 50, PF_Precision_TENTHS, PCT, 0, DUTY_DISK_ID);
    // 360 = one whole cycle
    AEFX_CLR_STRUCT(def);
    PF_ADD_ANGLE("Phase Offset", 0, PHASE_DISK_ID);
    // fade in, share of the on time
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Attack", 0, 100, 0, 100, 10, PF_Precision_TENTHS, PCT, 0, ATTACK_DISK_ID);
    // fade out, share of the off time
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Release", 0, 100, 0, 100, 30, PF_Precision_TENTHS, PCT, 0, RELEASE_DISK_ID);
    // how bright an "off" pixel stays
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Off Level", 0, 100, 0, 100, 0, PF_Precision_TENTHS, PCT, 0, OFF_LEVEL_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_TOPIC("Luma", LUMA_TOPIC_DISK_ID);
    // +100%: white blinks twice as fast as the base, black stops; negative = the other way
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Luma > Frequency", -100, 100, -100, 100, 0, PF_Precision_TENTHS, PCT, 0, LUMA_FREQ_DISK_ID);
    // +100%: white is on 50 points longer, black 50 points shorter
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Luma > On Time", -100, 100, -100, 100, 0, PF_Precision_TENTHS, PCT, 0, LUMA_DUTY_DISK_ID);
    // 100% = black to white spans one whole cycle (a wave through the gradient)
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Luma > Phase", -1000, 1000, -200, 200, 100, PF_Precision_TENTHS, PCT, 0, LUMA_PHASE_DISK_ID);
    AEFX_CLR_STRUCT(def);
    PF_END_TOPIC(LUMA_TOPIC_END_DISK_ID);

    AEFX_CLR_STRUCT(def);
    PF_ADD_TOPIC("Random", RAND_TOPIC_DISK_ID);
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Random Frequency", 0, 100, 0, 100, 0, PF_Precision_TENTHS, PCT, 0, RAND_FREQ_DISK_ID);
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Random On Time", 0, 100, 0, 100, 0, PF_Precision_TENTHS, PCT, 0, RAND_DUTY_DISK_ID);
    // 100% = phase spread over a whole cycle
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Random Phase", 0, 100, 0, 100, 0, PF_Precision_TENTHS, PCT, 0, RAND_PHASE_DISK_ID);
    AEFX_CLR_STRUCT(def);
    PF_ADD_SLIDER("Seed", 0, 10000, 0, 100, 0, SEED_DISK_ID);
    AEFX_CLR_STRUCT(def);
    PF_END_TOPIC(RAND_TOPIC_END_DISK_ID);

    // pixels blink in square blocks of this size
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Cell Size", 1, 2000, 1, 100, 1, PF_Precision_TENTHS, 0, 0, CELL_DISK_ID);
    // > 0: every frequency rounded to whole cycles in this many seconds
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Loop Duration (s)", 0, 3600, 0, 30, 0, PF_Precision_HUNDREDTHS, 0, 0, LOOP_DISK_ID);
    AEFX_CLR_STRUCT(def);
    PF_ADD_POPUPX("Output", OUT_COUNT, OUT_MULTIPLY, OUT_NAMES, 0, OUTPUT_DISK_ID);
    AEFX_CLR_STRUCT(def);
    PF_ADD_FLOAT_SLIDERX("Mix", 0, 100, 0, 100, 100, PF_Precision_TENTHS, PCT, 0, MIX_DISK_ID);

    out_data->num_params = LF_NUM_PARAMS;
    return err;
}

static PF_Err ReadParams(PF_InData* in_data, Params& P)
{
    PF_Err err = PF_Err_NONE, err2 = PF_Err_NONE;
    const A_long t = in_data->current_time, ts = in_data->time_step;
    const A_u_long tsc = in_data->time_scale;
    const int ids[] = {LF_FREQ,      LF_DUTY,      LF_PHASE,     LF_ATTACK,     LF_RELEASE, LF_OFF_LEVEL,
                       LF_LUMA_FREQ, LF_LUMA_DUTY, LF_LUMA_PHASE, LF_RAND_FREQ, LF_RAND_DUTY, LF_RAND_PHASE,
                       LF_SEED,      LF_CELL,      LF_LOOP,      LF_OUTPUT,     LF_MIX};
    const int n = sizeof(ids) / sizeof(ids[0]);
    PF_ParamDef p[n];
    for (int i = 0; i < n; ++i)
    {
        AEFX_CLR_STRUCT(p[i]);
        ERR(PF_CHECKOUT_PARAM(in_data, ids[i], t, ts, tsc, &p[i]));
    }
    if (!err)
    {
        P.freq = std::max(p[0].u.fs_d.value, 0.0);
        P.duty = p[1].u.fs_d.value / 100;
        P.phase = (p[2].u.ad.value / 65536.0) / 360.0;
        P.attack = p[3].u.fs_d.value / 100;
        P.release = p[4].u.fs_d.value / 100;
        P.offLevel = p[5].u.fs_d.value / 100;
        P.lumaFreq = p[6].u.fs_d.value / 100;
        P.lumaDuty = p[7].u.fs_d.value / 100;
        P.lumaPhase = p[8].u.fs_d.value / 100;
        P.randFreq = p[9].u.fs_d.value / 100;
        P.randDuty = p[10].u.fs_d.value / 100;
        P.randPhase = p[11].u.fs_d.value / 100;
        P.seed = (uint32_t)p[12].u.sd.value;
        P.cell = std::max(p[13].u.fs_d.value, 1.0);
        P.loop = std::max(p[14].u.fs_d.value, 0.0);
        P.output = p[15].u.pd.value;
        P.mix = p[16].u.fs_d.value / 100;
        P.time = tsc ? (double)t / tsc : 0;
        const double ds = in_data->downsample_x.den ? (double)in_data->downsample_x.num / in_data->downsample_x.den : 1;
        P.cellPx = P.cell * ds;
    }
    for (int i = 0; i < n; ++i)
        ERR2(PF_CHECKIN_PARAM(in_data, &p[i]));
    return err;
}

static PF_Err PreRender(PF_InData* in_data, PF_OutData* out_data, PF_PreRenderExtra* extra)
{
    PF_Err err = PF_Err_NONE;
    PreRenderData* prd = new PreRenderData();
    err = ReadParams(in_data, prd->p);
    if (err)
    {
        delete prd;
        return err;
    }
    const A_long t = in_data->current_time, ts = in_data->time_step;
    const A_u_long tsc = in_data->time_scale;

    // edge cells need all their pixels for the mean luma: grow the request to whole cells
    PF_RenderRequest req = extra->input->output_request;
    if (prd->p.cellPx > 1.0001)
    {
        const double cp = prd->p.cellPx;
        req.rect.left = (A_long)std::floor(std::floor((req.rect.left + 0.5) / cp) * cp) - 1;
        req.rect.top = (A_long)std::floor(std::floor((req.rect.top + 0.5) / cp) * cp) - 1;
        req.rect.right = (A_long)std::ceil((std::floor((req.rect.right - 0.5) / cp) + 1) * cp) + 1;
        req.rect.bottom = (A_long)std::ceil((std::floor((req.rect.bottom - 0.5) / cp) + 1) * cp) + 1;
    }
    req.channel_mask = PF_ChannelMask_ARGB;
    req.preserve_rgb_of_zero_alpha = FALSE;

    PF_CheckoutResult inRes;
    AEFX_CLR_STRUCT(inRes);
    ERR(extra->cb->checkout_layer(in_data->effect_ref, LF_INPUT, CHECKOUT_INPUT, &req, t, ts, tsc, &inRes));
    if (err)
    {
        delete prd;
        return err;
    }
    const PF_LRect want = extra->input->output_request.rect;
    const PF_LRect& rr = inRes.result_rect;
    prd->out = LFRect{(int)std::max(rr.left, want.left), (int)std::max(rr.top, want.top), (int)std::min(rr.right, want.right),
                      (int)std::min(rr.bottom, want.bottom)};
    prd->out.r = std::max(prd->out.r, prd->out.l);
    prd->out.b = std::max(prd->out.b, prd->out.t);

    extra->output->result_rect = PF_LRect{prd->out.l, prd->out.t, prd->out.r, prd->out.b};
    extra->output->max_result_rect = inRes.max_result_rect;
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

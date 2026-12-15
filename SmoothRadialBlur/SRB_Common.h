// Shared between the CPU (SmoothRadialBlur.cpp) and Metal (SmoothRadialBlur_Metal.mm) paths.
#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

/*
    Zoom blur = average of the image over scale s in [1 - b, 1 + b] around the
    centre, b = Amount / 400 (measured on Adobe Radial Blur, AE 2026).
    Outward / Inward scale the two sides: s in [1 - b * outward, 1 + b * inward].
    s < 1 pulls pixels from nearer the centre, i.e. draws streaks away from it.

    In u = ln(s) the taps of a uniform comb are sums of taps of smaller combs, so
    n0 * n1 * n2 samples per pixel cost only n0 + n1 + n2 reads in 3 passes. The
    weight that makes the result uniform in s (not in u) is s itself, and
    s = s0 * s1 * s2, so it splits into per-pass weights as well.
    Taps are dense enough (about 1 px apart at the farthest pixel) that nothing
    has to be randomised: no noise, no ghosting.
*/

struct SRB_Pass
{
    int n;    // taps
    float d;  // tap spacing in u
    float u0; // centre of the comb in u
    float reach; // how far (in u) the passes AFTER this one look: its output must cover that
};

struct SRB_Rect
{
    int l, t, r, b;
    int W() const { return std::max(r - l, 0); }
    int H() const { return std::max(b - t, 0); }
};

// Scale range of the blur; lo < 0 = the image comes out mirrored through the centre.
struct SRB_Range
{
    double lo, hi;
    bool Empty() const { return hi - lo < 1e-6; }
};

/*
    Fade along the streak. x = 0 at the source (s = 1), 1 at the tip (s = lo or
    s = hi), linear in s, so Outward and Inward streaks fade the same way.
    start / end = share of the streak taken by each ramp, gamma = ramp shape.
    Weights are renormalised: opaque areas stay opaque.
*/
struct SRB_Fade
{
    double start, end, gamma;
    bool Empty() const { return start <= 0 && end <= 0; }
};

// curve -100..100: 0 linear, plus = softer (slow in), minus = sharper
inline SRB_Fade SRB_MakeFade(double startPct, double endPct, double curve)
{
    auto unit = [](double v) { return std::min(std::max(v / 100.0, 0.0), 1.0); };
    return SRB_Fade{unit(startPct), unit(endPct), std::pow(4.0, std::min(std::max(curve / 100.0, -1.0), 1.0))};
}

inline double SRB_FadeAt(const SRB_Fade& f, const SRB_Range& g, double s)
{
    const double len = s < 1 ? 1.0 - g.lo : g.hi - 1.0;
    const double x = len > 1e-9 ? std::min(std::fabs(s - 1.0) / len, 1.0) : 0.0;
    double w = 1;
    if (f.start > 0 && x < f.start)
    {
        w *= std::pow(x / f.start, f.gamma);
    }
    if (f.end > 0 && 1 - x < f.end)
    {
        w *= std::pow((1 - x) / f.end, f.gamma);
    }
    return w;
}

// One blur run; mirror = the s < 0 part of the range.
struct SRB_Run
{
    std::vector<SRB_Pass> passes;
    float weight;
    bool mirror;
    std::vector<float> w0; // first-pass tap weights when there is a fade
};

inline const double SRB_AMOUNT_TO_B = 1.0 / 400.0;

inline double SRB_MaxRadius(const SRB_Rect& r, double cx, double cy)
{
    const double dx = std::max(std::fabs(r.l - cx), std::fabs(r.r - cx));
    const double dy = std::max(std::fabs(r.t - cy), std::fabs(r.b - cy));
    return std::sqrt(dx * dx + dy * dy);
}

inline std::vector<SRB_Pass> SRB_BuildPasses(double lo, double hi, double rmax, bool fade)
{
    lo = std::max(lo, 0.004 * hi); // the skipped part carries < 0.4% of the weight
    const double L = std::log(hi / lo);
    const double T = std::max(1.0, std::ceil(rmax * hi * L));
    // A fade is not separable, so it lives in the first pass alone: that pass gets
    // enough taps for the steps between them to be invisible.
    const int n0 = fade ? (int)std::min(T, std::min(std::max(std::ceil(L / 0.02), 64.0), 256.0)) : 0;
    const double rest = fade ? std::ceil(T / n0) : T;
    int k = 1;
    double best = 1e30;
    for (int i = 1; i <= 4; ++i)
    {
        const double cost = i * std::ceil(std::pow(rest, 1.0 / i) - 1e-9) + 16.0 * (i - 1); // a pass costs about as much as 16 reads
        if (cost < best)
        {
            best = cost;
            k = i;
        }
    }
    const int n = std::max(1, (int)std::ceil(std::pow(rest, 1.0 / k) - 1e-9));
    std::vector<int> ns(k, n);
    if (fade)
    {
        if (rest <= 1)
        {
            ns.clear();
        }
        ns.insert(ns.begin(), n0);
        k = (int)ns.size();
    }
    std::vector<SRB_Pass> p(k);
    double d = L;
    for (int i = 0; i < k; ++i)
    {
        d /= ns[i];
        p[i].n = ns[i];
        p[i].d = (float)d;
        p[i].u0 = i == 0 ? (float)(0.5 * (std::log(lo) + std::log(hi))) : 0.0f;
    }
    double reach = 0;
    for (int i = k - 1; i >= 0; --i)
    {
        p[i].reach = (float)reach;
        reach += 0.5 * (ns[i] - 1) * p[i].d;
    }
    return p;
}

inline SRB_Range SRB_MakeRange(double amount, double outwardPct, double inwardPct)
{
    const double b = std::max(amount, 0.0) * SRB_AMOUNT_TO_B;
    return SRB_Range{1.0 - b * std::max(outwardPct, 0.0) / 100.0, 1.0 + b * std::max(inwardPct, 0.0) / 100.0};
}

// Average fade over each first-pass cell; returns the integral over s.
inline double SRB_FadeWeights(SRB_Run& run, const SRB_Range& g, const SRB_Fade& f)
{
    const SRB_Pass& p = run.passes[0];
    run.w0.resize(p.n);
    double sum = 0;
    for (int i = 0; i < p.n; ++i)
    {
        const double u = p.u0 + (i - 0.5 * (p.n - 1)) * (double)p.d;
        const double sa = std::exp(u - 0.5 * p.d), sb = std::exp(u + 0.5 * p.d);
        double m = 0;
        for (int j = 0; j < 16; ++j)
        {
            const double s = sa + (sb - sa) * (j + 0.5) / 16;
            m += SRB_FadeAt(f, g, run.mirror ? -s : s);
        }
        m *= (sb - sa) / 16;
        run.w0[i] = (float)m;
        sum += m;
    }
    for (auto& w : run.w0)
    {
        w = sum > 0 ? (float)(w / sum) : 0.0f;
    }
    return sum;
}

inline std::vector<SRB_Run> SRB_BuildRuns(const SRB_Range& g, const SRB_Fade& f, double rmax)
{
    const bool fade = !f.Empty();
    const double len = g.hi - g.lo;
    std::vector<SRB_Run> runs;
    if (g.Empty())
    {
        SRB_Run id;
        id.passes.push_back(SRB_Pass{1, 0.0f, 0.0f, 0.0f});
        id.weight = 1;
        id.mirror = false;
        runs.push_back(id);
        return runs;
    }
    SRB_Run a;
    a.passes = SRB_BuildPasses(std::max(g.lo, 0.0), g.hi, rmax, fade);
    a.weight = g.lo < 0 ? (float)(g.hi / len) : 1.0f;
    a.mirror = false;
    runs.push_back(a);
    if (g.lo < -1e-4)
    {
        SRB_Run m;
        m.passes = SRB_BuildPasses(0.0, -g.lo, rmax, fade);
        m.weight = (float)(-g.lo / len);
        m.mirror = true;
        runs.push_back(m);
    }
    if (fade)
    {
        double total = 0;
        std::vector<double> part;
        for (auto& r : runs)
        {
            part.push_back(SRB_FadeWeights(r, g, f));
            total += part.back();
        }
        for (size_t i = 0; i < runs.size(); ++i)
        {
            runs[i].weight = total > 0 ? (float)(part[i] / total) : 0.0f;
        }
    }
    return runs;
}

// Tap scales and normalised weights of pass i.
inline void SRB_Taps(const SRB_Run& run, size_t pass, std::vector<float>& s, std::vector<float>& w)
{
    const SRB_Pass& p = run.passes[pass];
    const bool mirror = run.mirror && pass == 0;
    s.resize(p.n);
    w.resize(p.n);
    double sum = 0;
    for (int i = 0; i < p.n; ++i)
    {
        const double v = std::exp((double)p.u0 + (i - 0.5 * (p.n - 1)) * p.d);
        s[i] = (float)(mirror ? -v : v);
        sum += v;
    }
    for (int i = 0; i < p.n; ++i)
    {
        w[i] = (float)(std::fabs(s[i]) / sum);
    }
    if (pass == 0 && !run.w0.empty())
    {
        w = run.w0;
    }
}

// Hull of r scaled by [s0, s1] around the centre, rounded outwards + margin.
inline SRB_Rect SRB_ScaleRect(const SRB_Rect& r, double cx, double cy, double s0, double s1, int margin)
{
    const double xs[4] = {cx + (r.l - cx) * s0, cx + (r.r - cx) * s0, cx + (r.l - cx) * s1, cx + (r.r - cx) * s1};
    const double ys[4] = {cy + (r.t - cy) * s0, cy + (r.b - cy) * s0, cy + (r.t - cy) * s1, cy + (r.b - cy) * s1};
    auto lim = [](double v) { return (int)std::min(std::max(v, -1.0e6), 1.0e6); };
    SRB_Rect o;
    o.l = lim(std::floor(*std::min_element(xs, xs + 4))) - margin;
    o.r = lim(std::ceil(*std::max_element(xs, xs + 4))) + margin;
    o.t = lim(std::floor(*std::min_element(ys, ys + 4))) - margin;
    o.b = lim(std::ceil(*std::max_element(ys, ys + 4))) + margin;
    return o;
}

// Where the output of a pass has to exist, given the final output rect.
inline SRB_Rect SRB_PassRect(const SRB_Rect& out, double cx, double cy, float reach)
{
    return reach > 0 ? SRB_ScaleRect(out, cx, cy, std::exp(-(double)reach), std::exp((double)reach), 2) : out;
}

// Everything the Metal path needs for one frame. Buffers are id<MTLBuffer>
// passed as void* so the .cpp side stays plain C++. Coordinates: layer pixels.
struct SRB_GPUJob
{
    void* device;
    void* queue;
    void* inMem;
    int inW, inH, inPitch; // pitch in pixels
    int inL, inT;          // layer coords of input pixel (0, 0)
    bool hasInput;
    void* outMem;
    int outPitch;
    SRB_Rect out;
    float cx, cy; // centre, pixel-edge coords (pixel 0 covers 0..1)
    SRB_Range range;
    SRB_Fade fade;
    bool repeatEdge;
};

void* SRB_MetalSetup(void* device);
void SRB_MetalSetdown(void* ctx);
bool SRB_MetalRender(void* ctx, const SRB_GPUJob& job);

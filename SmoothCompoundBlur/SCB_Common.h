// Shared between the CPU (SmoothCompoundBlur.cpp) and Metal (SmoothCompoundBlur_Metal.mm) paths.
#pragma once

#include <algorithm>
#include <cmath>
#include <vector>

enum
{
    QUALITY_DRAFT = 1,
    QUALITY_NORMAL,
    QUALITY_HIGH
};

// Sigma ladder 0, 0.5, 0.5*r, 0.5*r^2, ... maxSigma. Pixels blend the two
// neighbouring levels, so a smaller ratio means a closer-to-exact Gaussian.
inline std::vector<float> SCB_BuildLevels(float maxSigma, int quality)
{
    const float ratio = quality == QUALITY_DRAFT ? 2.0f : (quality == QUALITY_HIGH ? 1.18921f : 1.41421f);
    std::vector<float> levels(1, 0.0f);
    if (maxSigma > 0)
    {
        float s = maxSigma < 0.5f ? maxSigma : 0.5f;
        while (s < maxSigma * 0.999f)
        {
            levels.push_back(s);
            s *= ratio;
        }
        levels.push_back(maxSigma);
    }
    return levels;
}

// A Gaussian level of the ladder and where it is computed:
//   sigma < 3  -> FIR at full resolution
//   sigma >= 3 -> FIR on the box-downsampled pyramid at factor f = 2^k with
//                 sigma / f in [3, 6), compensated for the box-downsample
//                 ((f^2-1)/12) and average bilinear-upsample (f^2/6) variance.
// Large blurs therefore cost the same as small ones. Shared by CPU and GPU so
// both paths produce the same image.
struct SCB_Level
{
    float sigma;
    int f;        // pyramid factor
    int pyr;      // pyramid index, f == 1 << pyr
    float sigmaL; // FIR sigma at that resolution
};

inline SCB_Level SCB_MakeLevel(float sigma)
{
    SCB_Level l;
    l.sigma = sigma;
    l.f = 1;
    l.pyr = 0;
    l.sigmaL = sigma;
    if (sigma >= 3.0f)
    {
        l.pyr = (int)std::floor(std::log2(sigma / 3.0f));
        l.f = 1 << l.pyr;
        const double f = l.f;
        const double v = (double)sigma * sigma - (f * f - 1.0) / 12.0 - f * f / 6.0;
        l.sigmaL = (float)(std::sqrt(std::max(v, 0.25 * f * f)) / f);
    }
    return l;
}

// Normalized Gaussian taps, radius ceil(3 sigma).
inline std::vector<float> SCB_Kernel(float sigma)
{
    const int r = std::max(1, (int)std::ceil(sigma * 3.0f));
    std::vector<float> k(2 * r + 1);
    double sum = 0;
    for (int i = -r; i <= r; ++i)
    {
        sum += k[i + r] = (float)std::exp(-0.5 * i * i / ((double)sigma * sigma));
    }
    for (auto& v : k)
    {
        v = (float)(v / sum);
    }
    return k;
}

// Everything the Metal path needs for one frame. Buffers are id<MTLBuffer>
// passed as void* so the .cpp side stays plain C++.
struct SCB_GPUJob
{
    void* device;
    void* queue;

    void* inMem;
    int inW, inH, inPitch; // pitch in pixels
    int inOffX, inOffY;    // buffer pixel (0,0) -> input pixel (inOffX, inOffY)
    bool hasInput;

    void* mapMem; // may be null
    int mapW, mapH, mapPitch;
    float mapAx, mapBx, mapAy, mapBy; // output pixel -> map pixel: m = a * x + b

    void* outMem;
    int outW, outH, outPitch;

    int pad;
    float maxSigma;
    int quality;
    bool mapUseAlpha; // false: luma * alpha
    bool invert;
    bool repeatEdge;
};

void* SCB_MetalSetup(void* device);
void SCB_MetalSetdown(void* ctx);
bool SCB_MetalRender(void* ctx, const SCB_GPUJob& job);

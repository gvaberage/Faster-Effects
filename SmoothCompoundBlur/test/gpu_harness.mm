// Offline check: Metal path vs CPU path on identical input.
// Last argument 1 = alpha map (black layer, ramp in alpha); the result must also
// match a luma render of the same ramp.
#import <Metal/Metal.h>
#define EffectMain EffectMain_unused
#define PluginDataEntryFunction2 PluginDataEntryFunction2_unused
#include "../SmoothCompoundBlur.cpp"
#include <chrono>
#include <cstdio>

static void WritePPM(const char* path, const float* bgra, int W, int H)
{
    FILE* f = fopen(path, "wb");
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (int i = 0; i < W * H; ++i)
    {
        const float* p = bgra + i * 4;
        float a = p[3];
        unsigned char c[3];
        for (int k = 0; k < 3; ++k)
        {
            float v = p[2 - k] * a + 0.5f * (1 - a);
            c[k] = (unsigned char)std::min(std::max(v * 255.f + 0.5f, 0.f), 255.f);
        }
        fwrite(c, 1, 3, f);
    }
    fclose(f);
}

int main(int argc, char** argv)
{
    const int W = argc > 1 ? atoi(argv[1]) : 960, H = argc > 2 ? atoi(argv[2]) : 540;
    const double radius = argc > 3 ? atof(argv[3]) : 30;
    const int quality = argc > 4 ? atoi(argv[4]) : QUALITY_NORMAL;
    const bool edge = argc > 5 ? atoi(argv[5]) : 0;
    const int chan = argc > 6 && atoi(argv[6]) ? MAP_ALPHA : MAP_LUMA;

    // input: checker + dots + transparent hole (alpha test); map: horizontal ramp
    std::vector<PF_PixelFloat> in(W * H), mapv(W * H), lumaRamp(W * H), cpuOut(W * H), refOut(W * H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
        {
            bool chk = ((x / 24) + (y / 24)) & 1;
            float v = chk ? 0.9f : 0.1f;
            PF_PixelFloat p = {1.0f, v, v * 0.5f, 1.0f - v};
            if ((x % 80) < 3 && (y % 80) < 3) p = PF_PixelFloat{1, 1, 1, 1};
            float dx = x - W * 0.75f, dy = y - H * 0.5f;
            if (dx * dx + dy * dy < 60 * 60) p = PF_PixelFloat{0, 0, 0, 0};
            in[y * W + x] = p;
            float m = (float)x / (W - 1);
            lumaRamp[y * W + x] = PF_PixelFloat{1, m, m, m};
            mapv[y * W + x] = chan == MAP_ALPHA ? PF_PixelFloat{m, 0, 0, 0} : lumaRamp[y * W + x];
        }

    auto world = [](std::vector<PF_PixelFloat>& v, int w, int h) {
        PF_EffectWorld wd;
        memset(&wd, 0, sizeof(wd));
        wd.width = w; wd.height = h; wd.rowbytes = w * sizeof(PF_PixelFloat); wd.data = (PF_PixelPtr)v.data();
        return wd;
    };
    PF_EffectWorld inW = world(in, W, H), mapW = world(mapv, W, H), outW = world(cpuOut, W, H);
    PF_EffectWorld rampW = world(lumaRamp, W, H), refW = world(refOut, W, H);

    PF_InData ind;
    memset(&ind, 0, sizeof(ind));
    ind.downsample_x.num = ind.downsample_x.den = ind.downsample_y.num = ind.downsample_y.den = 1;
    PreRenderData prd;
    prd.outRect = PF_LRect{0, 0, W, H};
    prd.inRefW = prd.mapRefW = W;
    prd.inRefH = prd.mapRefH = H;
    prd.hasMap = true;

    auto t0 = std::chrono::steady_clock::now();
    Render<PF_PixelFloat>(&ind, &prd, &inW, &mapW, &outW, chan, radius, SIZES_STRETCH, false, quality, edge);
    double cpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    Render<PF_PixelFloat>(&ind, &prd, &inW, &rampW, &refW, MAP_LUMA, radius, SIZES_STRETCH, false, quality, edge);
    double refd = 0;
    for (int i = 0; i < W * H; ++i)
    {
        refd = std::max(refd, (double)fabs(cpuOut[i].red * cpuOut[i].alpha - refOut[i].red * refOut[i].alpha));
        refd = std::max(refd, (double)fabs(cpuOut[i].alpha - refOut[i].alpha));
    }
    printf("map=%s  CPU vs luma ramp: max %.5f\n", chan == MAP_ALPHA ? "alpha" : "luma", refd);

    // GPU: BGRA float buffers
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> q = [dev newCommandQueue];
    std::vector<float> inB(W * H * 4), mapB(W * H * 4);
    for (int i = 0; i < W * H; ++i)
    {
        inB[i * 4 + 0] = in[i].blue; inB[i * 4 + 1] = in[i].green; inB[i * 4 + 2] = in[i].red; inB[i * 4 + 3] = in[i].alpha;
        mapB[i * 4 + 0] = mapv[i].blue; mapB[i * 4 + 1] = mapv[i].green; mapB[i * 4 + 2] = mapv[i].red; mapB[i * 4 + 3] = mapv[i].alpha;
    }
    id<MTLBuffer> bin = [dev newBufferWithBytes:inB.data() length:inB.size() * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> bmap = [dev newBufferWithBytes:mapB.data() length:mapB.size() * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> bout = [dev newBufferWithLength:W * H * 16 options:MTLResourceStorageModeShared];

    void* ctx = SCB_MetalSetup(dev);
    if (!ctx) { printf("setup failed\n"); return 1; }

    SCB_GPUJob job;
    memset(&job, 0, sizeof(job));
    job.device = dev; job.queue = q;
    job.maxSigma = (float)(radius * kSigmaPerRadius);
    job.pad = PadFor(job.maxSigma);
    job.quality = quality; job.repeatEdge = edge; job.mapUseAlpha = chan == MAP_ALPHA;
    job.inMem = bin; job.inW = W; job.inH = H; job.inPitch = W; job.inOffX = -job.pad; job.inOffY = -job.pad; job.hasInput = true;
    double ax, bx, ay, by;
    MapTransform(&ind, &prd, &mapW, SIZES_STRETCH, ax, bx, ay, by);
    job.mapMem = bmap; job.mapW = W; job.mapH = H; job.mapPitch = W;
    job.mapAx = ax; job.mapBx = bx; job.mapAy = ay; job.mapBy = by;
    job.outMem = bout; job.outW = W; job.outH = H; job.outPitch = W;

    double gpuMs = 0;
    for (int run = 0; run < 3; ++run) // first run includes warm-up
    {
        t0 = std::chrono::steady_clock::now();
        if (!SCB_MetalRender(ctx, job)) { printf("render failed\n"); return 1; }
        id<MTLCommandBuffer> fence = [q commandBuffer];
        [fence commit];
        [fence waitUntilCompleted];
        gpuMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }

    const float* g = (const float*)bout.contents;
    double maxd = 0, sumd = 0;
    std::vector<float> cpuB(W * H * 4);
    for (int i = 0; i < W * H; ++i)
    {
        const PF_PixelFloat& c = cpuOut[i];
        float cv[4] = {c.blue * c.alpha, c.green * c.alpha, c.red * c.alpha, c.alpha};
        float gv[4] = {g[i * 4] * g[i * 4 + 3], g[i * 4 + 1] * g[i * 4 + 3], g[i * 4 + 2] * g[i * 4 + 3], g[i * 4 + 3]};
        for (int k = 0; k < 4; ++k)
        {
            double d = fabs(cv[k] - gv[k]);
            maxd = std::max(maxd, d);
            sumd += d;
        }
        cpuB[i * 4 + 0] = c.blue; cpuB[i * 4 + 1] = c.green; cpuB[i * 4 + 2] = c.red; cpuB[i * 4 + 3] = c.alpha;
    }
    printf("%dx%d r=%.0f q=%d edge=%d  CPU %.1f ms  GPU %.1f ms  |premult diff| max %.4f mean %.5f\n", W, H, radius, quality,
           edge, cpuMs, gpuMs, maxd, sumd / (W * H * 4));
    WritePPM("gpu.ppm", g, W, H);
    WritePPM("cpu.ppm", cpuB.data(), W, H);
    return 0;
}

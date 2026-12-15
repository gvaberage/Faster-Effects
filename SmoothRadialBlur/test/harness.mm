// Offline check: CPU and Metal paths vs a brute-force zoom blur (uniform in s).
#import <Metal/Metal.h>
#define EffectMain EffectMain_unused
#define PluginDataEntryFunction2 PluginDataEntryFunction2_unused
#include "../SmoothRadialBlur.cpp"
#include <chrono>
#include <cstdio>

typedef std::vector<PF_PixelFloat> Img;
static PF_EffectWorld World(Img& v, int w, int h)
{
    PF_EffectWorld wd;
    memset(&wd, 0, sizeof(wd));
    wd.width = w; wd.height = h; wd.rowbytes = w * sizeof(PF_PixelFloat); wd.data = (PF_PixelPtr)v.data();
    return wd;
}
static double Now() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
static void Cmp(const char* n, const Img& a, const Img& b)
{
    double mx = 0, sq = 0;
    for (size_t i = 0; i < a.size(); ++i)
    {
        const float p[4] = {a[i].red * a[i].alpha, a[i].green * a[i].alpha, a[i].blue * a[i].alpha, a[i].alpha};
        const float q[4] = {b[i].red * b[i].alpha, b[i].green * b[i].alpha, b[i].blue * b[i].alpha, b[i].alpha};
        for (int k = 0; k < 4; ++k) { double d = fabs(p[k] - q[k]); mx = std::max(mx, d); sq += d * d; }
    }
    printf("   %-12s max %.4f rms %.5f\n", n, mx, sqrt(sq / a.size() / 4));
}
static void Save(const char* path, const Img& v, int W, int H)
{
    FILE* f = fopen(path, "wb");
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (auto& p : v)
    {
        unsigned char c[3] = {PixTraits<PF_Pixel8>::Out(p.red * p.alpha), PixTraits<PF_Pixel8>::Out(p.green * p.alpha), PixTraits<PF_Pixel8>::Out(p.blue * p.alpha)};
        fwrite(c, 1, 3, f);
    }
    fclose(f);
}

int main(int argc, char** argv)
{
    // args: in.ppm amount cx cy edge brute outprefix outward% inward% fadeStart% fadeEnd% curve
    FILE* f = fopen(argv[1], "rb");
    int W, H;
    if (!f || fscanf(f, "P6 %d %d 255", &W, &H) != 2) return 1;
    fgetc(f);
    std::vector<unsigned char> raw(W * H * 3);
    fread(raw.data(), 1, raw.size(), f);
    Img in(W * H), cpu(W * H), gpu(W * H), ref(W * H);
    for (int i = 0; i < W * H; ++i) in[i] = PF_PixelFloat{1, raw[i * 3] / 255.f, raw[i * 3 + 1] / 255.f, raw[i * 3 + 2] / 255.f};
    const double amount = atof(argv[2]), cx = atof(argv[3]) * W, cy = atof(argv[4]) * H;
    const bool edge = atoi(argv[5]), brute = atoi(argv[6]);

    const SRB_Range range = SRB_MakeRange(amount, argc > 8 ? atof(argv[8]) : 100, argc > 9 ? atof(argv[9]) : 100);
    const SRB_Fade fade = SRB_MakeFade(argc > 10 ? atof(argv[10]) : 0, argc > 11 ? atof(argv[11]) : 0, argc > 12 ? atof(argv[12]) : 0);
    PreRenderData prd = {SRB_Rect{0, 0, W, H}, range, fade, cx, cy, edge};
    PF_EffectWorld wi = World(in, W, H), wo = World(cpu, W, H);
    int reads = 0, np = 0; double eff = 0;
    for (auto& r : SRB_BuildRuns(range, fade, SRB_MaxRadius(prd.out, cx, cy))) { double e = 1; for (auto& p : r.passes) { reads += p.n; e *= p.n; ++np; } eff += e; }
    Render<PF_PixelFloat>(&prd, &wi, &wo);
    double t0 = Now();
    Render<PF_PixelFloat>(&prd, &wi, &wo);
    const double cpuMs = Now() - t0;

    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> q = [dev newCommandQueue];
    std::vector<float> bgra(W * H * 4);
    for (int i = 0; i < W * H; ++i) { bgra[i*4] = in[i].blue; bgra[i*4+1] = in[i].green; bgra[i*4+2] = in[i].red; bgra[i*4+3] = in[i].alpha; }
    id<MTLBuffer> bin = [dev newBufferWithBytes:bgra.data() length:bgra.size() * 4 options:MTLResourceStorageModeShared];
    id<MTLBuffer> bout = [dev newBufferWithLength:bgra.size() * 4 options:MTLResourceStorageModeShared];
    void* ctx = SRB_MetalSetup(dev);
    SRB_GPUJob job;
    memset(&job, 0, sizeof(job));
    job.device = dev; job.queue = q; job.inMem = bin; job.inW = W; job.inH = H; job.inPitch = W; job.hasInput = true;
    job.outMem = bout; job.outPitch = W; job.out = prd.out; job.cx = cx; job.cy = cy; job.range = range; job.fade = fade; job.repeatEdge = edge;
    double gpuMs = 1e9;
    for (int i = 0; i < 6; ++i)
    {
        t0 = Now();
        if (!ctx || !SRB_MetalRender(ctx, job)) { printf("gpu failed\n"); return 1; }
        id<MTLCommandBuffer> fence = [q commandBuffer];
        [fence commit]; [fence waitUntilCompleted];
        gpuMs = std::min(gpuMs, Now() - t0);
    }
    const float* g = (const float*)bout.contents;
    for (int i = 0; i < W * H; ++i) gpu[i] = PF_PixelFloat{g[i*4+3], g[i*4+2], g[i*4+1], g[i*4]};
    printf("%dx%d A=%.0f edge=%d  passes %d reads/px %d effective %.0f  CPU %.1f ms  GPU %.1f ms\n", W, H, amount, edge, np, reads, eff, cpuMs, gpuMs);
    Cmp("cpu-gpu", cpu, gpu);
    if (brute)
    {
        const int N = std::max(64, (int)(SRB_MaxRadius(prd.out, cx, cy) * (range.hi - range.lo) * 1.5));
        std::vector<float> s(N), w(N, 1.0f / N);
        for (int i = 0; i < N; ++i) s[i] = range.lo + (range.hi - range.lo) * (i + 0.5) / N;
        double ws = 0;
        for (int i = 0; i < N; ++i) ws += w[i] = (float)SRB_FadeAt(fade, range, s[i]);
        for (auto& v : w) v = (float)(v / ws);
        Plane pi, po;
        LoadPremult<PF_PixelFloat>(&wi, pi);
        po.r = prd.out;
        RunPass(pi, po, cx, cy, s, w, edge);
        PF_EffectWorld wr = World(ref, W, H);
        StoreUnpremult<PF_PixelFloat>(po.px.data(), &wr);
        Cmp("gpu-brute", gpu, ref);
    }
    if (argc > 7) { std::string p = argv[7]; Save((p + "_gpu.ppm").c_str(), gpu, W, H); Save((p + "_cpu.ppm").c_str(), cpu, W, H); if (brute) Save((p + "_ref.ppm").c_str(), ref, W, H); }
    return 0;
}

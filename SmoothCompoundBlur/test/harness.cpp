// Offline harness: runs Render<> on synthetic images, writes PPMs.
#define EffectMain EffectMain_unused
#define PluginDataEntryFunction2 PluginDataEntryFunction2_unused
#include "../SmoothCompoundBlur.cpp"
#include <cstdio>
#include <chrono>

static PF_EffectWorld MakeWorld(int w, int h, std::vector<PF_Pixel8>& store)
{
    store.assign((size_t)w * h, PF_Pixel8{0, 0, 0, 0});
    PF_EffectWorld wd;
    memset(&wd, 0, sizeof(wd));
    wd.width = w; wd.height = h; wd.rowbytes = w * sizeof(PF_Pixel8); wd.data = (PF_PixelPtr)store.data();
    return wd;
}

static void WritePPM(const char* path, const PF_EffectWorld& w)
{
    FILE* f = fopen(path, "wb");
    fprintf(f, "P6\n%d %d\n255\n", w.width, w.height);
    for (int y = 0; y < w.height; ++y)
        for (int x = 0; x < w.width; ++x)
        {
            const PF_Pixel8* p = PixelAt<PF_Pixel8>(&w, x, y);
            // composite over mid grey to show alpha
            float a = p->alpha / 255.f;
            unsigned char c[3] = {(unsigned char)(p->red * a + 128 * (1 - a)), (unsigned char)(p->green * a + 128 * (1 - a)),
                                  (unsigned char)(p->blue * a + 128 * (1 - a))};
            fwrite(c, 1, 3, f);
        }
    fclose(f);
}

int main(int argc, char** argv)
{
    const int W = argc > 1 ? atoi(argv[1]) : 960, H = argc > 2 ? atoi(argv[2]) : 540;
    const double radius = argc > 3 ? atof(argv[3]) : 60;
    std::vector<PF_Pixel8> inS, mapS, outS;
    PF_EffectWorld in = MakeWorld(W, H, inS), map = MakeWorld(W, H, mapS);
    // input: fine checker + white dots + thin lines (makes blocky artifacts obvious)
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
        {
            PF_Pixel8& p = inS[(size_t)y * W + x];
            bool chk = ((x / 16) + (y / 16)) & 1;
            unsigned char v = chk ? 220 : 30;
            p = PF_Pixel8{255, v, (unsigned char)(v / 2), (unsigned char)(255 - v)};
            if ((x % 80) < 3 && (y % 80) < 3) p = PF_Pixel8{255, 255, 255, 255};
            if (y % 60 == 0) p = PF_Pixel8{255, 255, 255, 0};
        }
    // map: horizontal linear gradient black -> white
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
        {
            unsigned char v = (unsigned char)(255.0 * x / (W - 1) + 0.5);
            mapS[(size_t)y * W + x] = PF_Pixel8{255, v, v, v};
        }

    PF_InData id;
    memset(&id, 0, sizeof(id));
    id.downsample_x.num = id.downsample_x.den = 1;
    id.downsample_y.num = id.downsample_y.den = 1;

    PreRenderData prd;
    prd.outRect = PF_LRect{0, 0, W, H};
    prd.inRefW = prd.mapRefW = W;
    prd.inRefH = prd.mapRefH = H;
    prd.hasMap = true;

    PF_EffectWorld out = MakeWorld(W, H, outS);
    WritePPM("in.ppm", in);
    for (int q = QUALITY_DRAFT; q <= QUALITY_HIGH; ++q)
    {
        auto t0 = std::chrono::steady_clock::now();
        Render<PF_Pixel8>(&id, &prd, &in, &map, &out, MAP_LUMA, radius, SIZES_STRETCH, false, q, true);
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        char name[64];
        snprintf(name, sizeof(name), "out_q%d.ppm", q);
        WritePPM(name, out);
        printf("quality %d: %.1f ms (%dx%d, radius %.0f)\n", q, ms, W, H, radius);
    }
    return 0;
}

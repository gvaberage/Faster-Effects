// Offline check: a black-to-white gradient through Luma Flicker at many times, one row strip per frame -> PPM.
#include "../LumaFlicker.cpp"
#include <cstdio>
static void Run(const char* name, Params P, int frames, double fps)
{
    const int W = 512, H = 12;
    std::vector<PF_Pixel8> src(W * H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
        {
            A_u_char v = (A_u_char)(x * 255 / (W - 1));
            src[y * W + x] = PF_Pixel8{255, v, v, v};
        }
    PF_EffectWorld in{};
    in.data = (PF_PixelPtr)src.data(); in.width = W; in.height = H; in.rowbytes = W * 4;
    std::vector<PF_Pixel8> dst(W * H);
    PF_EffectWorld o{};
    o.data = (PF_PixelPtr)dst.data(); o.width = W; o.height = H; o.rowbytes = W * 4;
    FILE* f = fopen(name, "wb");
    fprintf(f, "P6 %d %d 255\n", W, H * frames);
    PreRenderData prd; prd.out = LFRect{0, 0, W, H};
    for (int k = 0; k < frames; ++k)
    {
        P.time = k / fps; prd.p = P;
        Render<PF_Pixel8>(&prd, &in, &o);
        P.mix = P.mix; // keep
        for (auto& p : dst) { unsigned char c[3] = {p.red, p.green, p.blue}; fwrite(c, 1, 3, f); }
    }
    fclose(f);
}
int main()
{
    Params P; P.output = OUT_MASK; // show the level itself
    Run("wave.ppm", P, 50, 25);                     // default: luma > phase 100%
    Params Q = P; Q.attack = 1; Q.release = 1; Run("soft.ppm", Q, 50, 25);
    Params R = P; R.lumaPhase = 0; R.randPhase = 1; R.cell = R.cellPx = 16; Run("cells.ppm", R, 50, 25);
    Params S = P; S.lumaPhase = 0; S.lumaFreq = 1; S.duty = 0.2; Run("lfreq.ppm", S, 50, 25);
    Params L = S; L.loop = 1; L.randFreq = 0.5; L.randPhase = 1; Run("loop.ppm", L, 51, 25);
}

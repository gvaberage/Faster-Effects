// Offline check: render a checkerboard through Ray Stretch and write PPMs.
#include "../RayStretch.cpp"
#include <cstdio>
static void Run(const char* name, double ws, int wcurve, double hs, int hcurve)
{
    const int W = 400, H = 400;
    std::vector<PF_Pixel8> src(W * H);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
        {
            bool c = ((x / 20) + (y / 20)) & 1;
            src[y * W + x] = PF_Pixel8{255, (A_u_char)(c ? 240 : 30), (A_u_char)(c ? 240 : 30), (A_u_char)(x == 200 ? 0 : 255)};
            if (c) src[y * W + x].blue = 40;
        }
    PF_EffectWorld in{};
    in.data = (PF_PixelPtr)src.data(); in.width = W; in.height = H; in.rowbytes = W * 4;
    PreRenderData prd;
    Geo& g = prd.geo;
    g.sx = 200; g.sy = 380; double ex = 200, ey = 20;
    g.L = std::hypot(ex - g.sx, ey - g.sy); g.dx = (ex - g.sx) / g.L; g.dy = (ey - g.sy) / g.L; g.nx = -g.dy; g.ny = g.dx;
    g.wScale = ws; g.wc.shape = wcurve; g.hScale = hs; g.hc.shape = hcurve; g.Build();
    RSRect out = g.FwdRect(RSRect{0, 0, W, H});
    printf("%s out rect %d %d %d %d\n", name, out.l, out.t, out.r, out.b);
    prd.out = out;
    std::vector<PF_Pixel8> dst(out.W() * out.H());
    PF_EffectWorld o{};
    o.data = (PF_PixelPtr)dst.data(); o.width = out.W(); o.height = out.H(); o.rowbytes = out.W() * 4;
    Render<PF_Pixel8>(&prd, &in, &o);
    FILE* f = fopen(name, "wb");
    fprintf(f, "P6 %d %d 255\n", o.width, o.height);
    for (auto& p : dst) { unsigned char a = p.alpha; unsigned char c[3] = {(unsigned char)(p.red * a / 255), (unsigned char)(p.green * a / 255), (unsigned char)(p.blue * a / 255)}; fwrite(c, 1, 3, f); }
    fclose(f);
}
int main()
{
    Run("w250_lin.ppm", 2.5, CURVE_LINEAR, 1, CURVE_LINEAR);
    Run("w250_easein_h40.ppm", 2.5, CURVE_EASE_IN, 0.4, CURVE_EASE_IN);
    Run("w30_lin.ppm", 0.3, CURVE_LINEAR, 1, CURVE_LINEAR);
}

// compare a.ppm b.ppm: prints max / mean channel difference; fails if max > 3.
#include <cstdio>
#include <cstdlib>
#include <vector>

static bool Load(const char* path, int& w, int& h, std::vector<unsigned char>& px)
{
    FILE* f = fopen(path, "rb");
    if (!f)
    {
        return false;
    }
    int maxv = 0;
    bool ok = fscanf(f, "P6 %d %d %d", &w, &h, &maxv) == 3 && fgetc(f) != EOF;
    if (ok)
    {
        px.resize((size_t)w * h * 3);
        ok = fread(px.data(), 1, px.size(), f) == px.size();
    }
    fclose(f);
    return ok;
}

int main(int argc, char** argv)
{
    int wa, ha, wb, hb;
    std::vector<unsigned char> a, b;
    if (argc < 3 || !Load(argv[1], wa, ha, a) || !Load(argv[2], wb, hb, b) || wa != wb || ha != hb)
    {
        printf("compare: cannot load or size mismatch\n");
        return 1;
    }
    int maxd = 0;
    double sum = 0;
    for (size_t i = 0; i < a.size(); ++i)
    {
        const int d = abs((int)a[i] - (int)b[i]);
        maxd = d > maxd ? d : maxd;
        sum += d;
    }
    printf("%s: max diff %d, mean %.4f -> %s\n", argv[1], maxd, sum / a.size(), maxd <= 3 ? "OK" : "FAIL");
    return maxd <= 3 ? 0 : 1;
}

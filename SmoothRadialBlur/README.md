# Smooth Radial Blur
Noise-free zoom blur for After Effects (Mac, Metal + CPU). Same geometry as Adobe Radial Blur > Zoom.
- Amount: same values as Adobe (scale range 1 ± Amount/400, above 400 mirrors through the centre).
- Outward / Inward %: streaks away from / towards the centre. Inward 0 = light rays.
- Repeat Edge Pixels: on = like Adobe, layer bounds stay; off = transparent outside, blur grows past the layer.
- Build + install: `./build.sh`, then restart AE. Algorithm: SRB_Common.h. Offline check vs brute force: test/harness.mm.

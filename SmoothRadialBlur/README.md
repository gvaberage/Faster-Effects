# Smooth Radial Blur: notes for developers
Noise-free zoom blur (Mac, Metal + CPU). Same geometry as Adobe Radial Blur > Zoom: scale range 1 +/- Amount/400, above 400 it mirrors through the centre.
- Algorithm: `SRB_Common.h`. A regular comb in ln(scale), split into 2-4 passes, so a few dozen reads act as hundreds or thousands; no randomness.
- Fade: position along the streak is linear in scale, weights are renormalised (opaque stays opaque), so a fade makes the rest of the streak brighter. Curve gamma = 4^(c/100). It sits in the first pass (64-256 taps).
- `test/harness.mm`: offline check of the CPU and Metal paths against a brute-force blur.
- `build.sh` also makes `SmoothRadialBlurFade.plugin`: the same code under the match name of a former separate "Fade" variant, hidden from the menu. Only needed for projects that used it.
- 1.1: Fade is part of the effect. With Fade at 0 the picture is identical to 1.0.

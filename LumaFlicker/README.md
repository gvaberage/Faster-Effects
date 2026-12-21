# Luma Flicker: notes for developers
Every pixel (or cell) blinks on its own clock (Mac, CPU only for now). Effect > Stylize, match name `GV Luma Flicker`.
- Cycle position `p = frac(f * t + phase)`, `t` = layer time in seconds. On while `p < On Time`.
- Attack = share of the on time spent fading in, Release = share of the off time spent fading out (smoothstep). Level = Off Level + (1 - Off Level) * envelope.
- Luma (Rec.709, straight colour, clamped 0..1) shifts the clock: Frequency × (1 + k·2·(L − 0.5)), On Time + k·(L − 0.5), Phase + k·L (100% = black to white spans one cycle).
- Random: per-cell hash of (cell x, cell y, Seed); Frequency × (1 ± k), On Time ± k/2, Phase + k·[0..1).
- Cell Size: cells on a grid from the layer origin, in full-res px (scaled by downsampling); a cell uses the alpha-weighted mean luma of all its pixels, so PreRender grows the input request to whole cells.
- Loop Duration > 0 rounds every frequency to whole cycles per loop: the frame at t and t + loop are identical.
- Output: Multiply Color, Multiply Alpha, Mask (Grayscale, alpha kept). Mix blends with the input.
- `PF_OutFlag_NON_PARAM_VARY`: the output changes with time without keys.
- Known: animating Frequency makes the phase jump (f·t); animate Phase Offset for smooth speed changes.
- `test/harness.cpp`: offline gradient through the effect at many times → PPM strips (x = luma, y = time).

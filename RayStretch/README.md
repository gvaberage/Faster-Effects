# Ray Stretch: notes for developers
Distortion along a ray (Mac, CPU only for now). Start and End define the ray; every row across it (a line perpendicular to the ray) is scaled sideways around the ray.
- Width: row scale = 1 + (Width Scale - 1) * curve(p), p = 0 at Start, 1 at End. Before Start nothing changes, past End the End value holds.
- Height: rows also get thinner/thicker along the ray, like the squeeze of a page turn. The picture is pinned at Start. A table of the accumulated row height (2049 steps, Simpson) maps source distance along the ray to output distance; it is inverted by binary search.
- Rows keep their own width scale: the sideways offset is divided by the width scale of the *source* row.
- Curves: Linear, Ease In/Out/In-Out (Power: 2 = quadratic, 3 = cubic), Custom = Catmull-Rom through 0, 25%, 50%, 75%, 100% (animatable).
- Sampling: bilinear, premultiplied; up to 4x4 subsamples where the picture is squeezed. Transparent outside the layer; the output grows past the layer bounds (forward-mapped border of the input rect).
- Points are in layer pixels; AE scales point params for downsampling itself.
- `test/harness.cpp`: offline render of a checkerboard to PPM.

## Ideas (not built)
- **Drawable curve**: a custom UI to draw the Width/Height curve instead of the presets and the 25/50/75 points.
- **GPU (Metal)** path.
- **Map mode** (driven by the luma or alpha of another layer), considered 2026-12, parked because the ray version does the job:
  1. *Map instead of the curve*, ray kept: scale at each point comes from the map. Simple, but a row is no longer scaled as a whole: brightness varies along the row, so you get local bulges.
  2. *The map pushes things apart* (closest to the idea): Start/End give the anchor line and the direction. Each row runs from the anchor outwards and every pixel gets wider by the map value under it, `x_out = ∫ (1 + amount * map) dx`. The width accumulates, so a bright patch grows and pushes everything beyond it away from the anchor, like rubber: no tearing, no overlap, and black in the map changes nothing. Height = a second pass along the other axis. Map Channel (Luma/Alpha) and "If Layer Sizes Differ" as in Smooth Compound Blur.
  3. *Direction from the map itself*: pixels move from bright to dark, across the contours (gradient) = a smooth Bulge shaped by the map. Close to Displacement Map; hard to control the direction.

# Faster Effects

Fast, clean replacements for a few slow or noisy After Effects effects.

| Effect | Replaces | Mac | Windows |
| --- | --- | --- | --- |
| **Smooth Radial Blur** | Radial Blur (Zoom) | yes, Metal GPU + CPU | not yet |
| **Smooth Compound Blur** | Compound Blur | yes, Metal GPU + CPU | yes, CPU only |
| **Ray Stretch** (0.1, new) | – (a distortion of its own) | yes, CPU only | not yet |

**For now these are Mac plugins first. Smooth Radial Blur is Mac only.**

## Download
Ready-to-use builds are on the [Releases page](https://github.com/gvaberage/Faster-Effects/releases/latest). You don't need to build anything.

## Install on Mac
1. Quit After Effects and unzip the download.
2. Copy the `.plugin` to `/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/`.
3. The plugins are not notarized by Apple, so macOS may block them after a download. If it does, run this in Terminal (with the name of the plugin you installed):
   ```
   sudo xattr -dr com.apple.quarantine "/Library/Application Support/Adobe/Common/Plug-ins/7.0/MediaCore/SmoothRadialBlur.plugin"
   ```
4. Start After Effects. The blurs are in **Effect > Blur & Sharpen**, Ray Stretch is in **Effect > Distort**.

The builds run on Apple Silicon and Intel, macOS 11 or later. Tested on After Effects 2026 on Apple Silicon.

## Install on Windows (Smooth Compound Blur only)
Copy `SmoothCompoundBlur.aex` to `C:\Program Files\Adobe\Common\Plug-ins\7.0\MediaCore\` and restart After Effects.

## Smooth Radial Blur
A zoom blur without the grain of the original. It also works as light rays.

![Smooth Radial Blur on a checkerboard, compared with Adobe Radial Blur](docs/images/radial-checkerboard.png)

![Light rays made with Smooth Radial Blur](docs/images/radial-rays.png)

- **Amount**: same values as Adobe's Radial Blur.
- **Outward / Inward**: length of the streaks away from and towards the centre. Set Inward to 0 for light rays.
- **Fade Start / Fade End / Fade Curve**: fade the streaks in and out, with an adjustable curve.
- **Repeat Edge Pixels**: on = like Adobe, the layer keeps its bounds. Off = transparent outside, the blur grows past the layer.

There is no Spin mode.

## Smooth Compound Blur
Blur driven by the brightness or the alpha of another layer, without the square blocks of the original.

![Smooth Compound Blur on a checkerboard, compared with Adobe Compound Blur](docs/images/compound-checkerboard.png)

![Tilt-shift made with Smooth Compound Blur](docs/images/compound-tilt-shift.png)

- **Map Channel** (1.1): Luma = brightness of the Blur Layer (transparent areas count as black). Alpha = its transparency only, colour is ignored.
- **Blur Layer**, **Maximum Blur**, **If Layer Sizes Differ**, **Invert Blur**: as in Adobe's Compound Blur.
- **Quality**: Draft, Normal, High.
- **Repeat Edge Pixels**: stops the edges of the layer from turning transparent.

## Ray Stretch
Stretches the picture sideways from a ray, more and more from Start to End. Like a page turn, but the rows get wider instead of only thinner.

![How Ray Stretch works on a checkerboard](docs/images/raystretch-checkerboard.png)

![Ray Stretch on straight bars](docs/images/raystretch-bars.png)

- **Start / End**: the ray. Before Start nothing changes; past End the End values hold.
- **Width Scale**: how wide the rows are at End. 100% = unchanged, more = wider, less = narrower.
- **Width Curve**: how the scale grows from Start to End: Linear, Ease In, Ease Out, Ease In-Out, or Custom. **Width Power** shapes the Ease curves (2 = quadratic, 3 = cubic). **Custom at 25/50/75%**: the curve's value at those points, animatable.
- **Height** (same controls): squeezes or stretches the rows along the ray, like a page turn. The picture stays pinned at Start.
- Transparent outside the layer; the result can grow past the layer bounds.

## Build from source (Mac)
You need the Command Line Tools (no Xcode) and the [After Effects SDK](https://developer.adobe.com/after-effects/).
```
AE_SDK=/path/to/AfterEffectsSDK/Examples ./SmoothRadialBlur/build.sh
AE_SDK=/path/to/AfterEffectsSDK/Examples ./SmoothCompoundBlur/build.sh
AE_SDK=/path/to/AfterEffectsSDK/Examples ./RayStretch/build.sh
```

## Build from source (Windows, Smooth Compound Blur)
You need "Build Tools for Visual Studio 2022" with the "Desktop development with C++" workload, and the After Effects SDK.
```
set AE_SDK=C:\path\to\AfterEffectsSDK\Examples
SmoothCompoundBlur\build.bat test
SmoothCompoundBlur\build.bat install
```
`test` also runs a CPU test render. `install` copies the plugin into After Effects' plug-in folder (run as Administrator).

## License
[MIT](LICENSE)

# SuperCCD S3/S5 RAF to DNG

Desktop application for converting Fujifilm FinePix `S3 Pro` and `S5 Pro` `.RAF` files into editable `DNG` files, with a focus on the Super CCD SR II sensor's separate `S` and `R` responses. The development work was centered on `S3 Pro` files, but `S5 Pro` files are also supported. Since version 2.1 it also opens the RAW files of the FinePix `F200EXR` (experimental, see [below](#finepix-f200exr-raw-files-experimental)).

![SuperCCD v2.1.0 screenshot](docs/img/superccd_v2.1.0.jpg)

## Project Status

This repository is currently centered on one supported output path:

- `6MP Raw CFA DNG`

That path is the stable result of the current work and is the main archival and editing output.

The application also has a strong preview export path for rendered output review:

- `JPEG` preview export at `12MP` or `6MP`
- `16-bit TIFF` preview export at `12MP` or `6MP`

Those preview exports are derived from the app's high-quality internal preview pipeline and can produce very usable final-looking images, even though they are not the raw-preserving workflow.

## AI-Origin Statement

This project was developed **100% with AI, with no manual intervention in the implementation**.

- Human author and maintainer: `Eduardo Anibarro`
- Code, refactors, UI changes, reverse-engineering iterations, and documentation were generated through AI-assisted sessions

That statement is included here deliberately so contributors understand the origin of the codebase before working on it.

## What The Application Does

- Loads one or more Fujifilm `S3 Pro` or `S5 Pro` `RAF` files
- Extracts separate `S` and `R` shot data
- Merges both responses into a `6MP` CFA DNG that keeps the full `S + R` range and opens at the exposure as shot
- Preserves the original embedded RAF preview for the GUI file list and DNG preview embedding
- Provides a preview workflow for tuning the `S/R` highlight handoff before export
- Exports the adjusted preview as `JPEG` or lossless `16-bit TIFF`
- Opens FinePix `F200EXR` RAW files, combines its two EXR pixel sets, and exports them as DNG or as a RAF in the FinePix `S200EXR` format

## Current Scope

Supported and intended:

- Fujifilm FinePix `S3 Pro` and `S5 Pro` RAF files
- Fujifilm FinePix `F200EXR` RAW files from a patched firmware (experimental)
- Windows
- macOS
- Raspberry Pi OS on ARM64 Raspberry Pi devices
- Qt 6 desktop GUI
- `6MP Raw CFA DNG` export
- high-quality preview export as `JPEG` or `16-bit TIFF` at `12MP` or `6MP`

Present in source but not a supported workflow:

- legacy experimental `12MP` linear export code, exposed as `ExportMode::Linear12MPExperimental` and the CLI flag `--12mp-linear`
- older diagnostic and reverse-engineering helpers inside `SuperCCDProcessor.cpp`, including detailed processing logging, `exiftool` thumbnail fallback code, and FujiCurve export helpers

Those paths remain in the repository as research and troubleshooting history. They are not the recommended path for normal use. This does not apply to the supported preview export feature, which can export rendered previews at `12MP` or `6MP`.

## FinePix F200EXR RAW Files (Experimental)

The FinePix F200EXR never offered RAW. With a patched firmware it writes the sensor readout as `DSCFnnnn.RAW` next to the usual JPEG, which takes the next sequence number. These files have no header and no EXIF, so the app takes the missing information from that JPEG.

- **Opening:** add the `.RAW` files like RAF files. The JPEG of the same shot is found automatically: the next file number, in the same folder or in the next `NNN_FUJI` folder after a roll-over.
- **What comes from the JPEG:** date, exposure, ISO, focal length and orientation; the as-shot white balance, measured on areas the camera rendered as neutral; and the exposure the camera rendered, so DR200 and DR400 shots (raw exposed 1 or 2 stops under) open at the brightness of the camera JPEG. Under warm artificial light the camera keeps a strong cast and renders nothing neutral (the whitest surfaces of a kitchen under LED light came out 0.84 / 0.65 / 0.42); then the least colored flat areas of the JPEG are taken back through the app's own rendering (its tone curve on each channel and its chroma boost) and the white balance and exposure are fitted to them. On four EXR DR shots under LED light this took the error against the JPEG from 1.7-2.0 to 0.1-0.5 in log blue/green and from up to 1.2 EV to 0.15 EV in brightness.
- **File list:** besides the exposure, each row shows the shooting mode and the film simulation (Provia, Velvia, Astia, B&W...). EXR DR shots also show their DR setting (DR100, DR200, DR400 or DR800, marked `(auto)` when the camera chose it) next to the ISO, since the two together decide how far the shot was underexposed to hold the highlights. In other modes the DR setting is shown when it is above DR100.
- **Black level** is measured per file and per channel from the masked sensor columns.
- **Colour** uses the FinePix S200EXR matrix. The S200EXR has the same sensor readout and is the officially RAW-capable sibling.
- **Second pixel set (`.AM`):** firmware v5 also saves the EXR sensor's other pixel set as `DSCFn.AM`, one number before the `.RAW` (`n.AM`, `n+1.RAW`, `n+2.JPG`), and the app finds it automatically. Each `.AM` photosite sits half a pixel down and right of the `.RAW` photosite with the same index. How the two are combined depends on the shot, decided from the measured exposure ratio between the sets (the JPEG's `EXRMode` tag is logged as well):
  - **Same exposure** (M, P, Auto, scene modes, EXR HR): a joint demosaic on the 45-degree lattice the two sets form together. Every photosite of both sets becomes a luminance sample, and colour comes from smoothed colour differences, giving a 3989 x 3008 image. The final resampling to that grid uses a band-limited filter on the image's own rows and columns (Lanczos-6, rolling off from 0.85 of the pixel limit): the two-set lattice records finer row and column detail than a 12 MP grid can hold, and passing it through, or keeping everything at full strength up to the pixel limit, showed as stair-stepped edges and a fine square texture in the grain. On a synthetic test pattern finer than one set can hold, the remaining error is about 13% of the pattern's strength, against 33% when each set is demosaiced alone and then merged; one set alone cannot resolve it at all.
  - **EXR DR:** the `.AM` set is exposed about 1.9 EV shorter. As with the S3 Pro S and R sets, it is projected onto the `.RAW` photosites (taking the half-pixel offset into account) and blended in towards clipping, using the Transition Settings sliders. The result stays at 2822 x 2128 and extends the highlights by up to about 2 EV.
  - **Matching photosites:** the 12 MP merge uses every photosite of both sets as a luminance sample, so a small level error that belongs to one kind of photosite (one of the two sets times four CFA positions) repeats regularly and shows as a fine square pattern in pushed shadows. The camera has several such errors: the masked sensor columns misreport the image-area black in opposite column phases in `.RAW` and `.AM` (6-9 ADU), and the two greens of each set differ by a few ADU in a way that changes with brightness and colour (crosstalk). They are handled in three steps: `.AM` is fitted to `.RAW` from the image (gain and offset per CFA position, each photosite compared with the other set interpolated at the same point, so scene gradients do not bias the fit), the two greens of each set are equilibrated locally before demosaicing, and the luminance samples of the eight photosite kinds are equilibrated locally before resampling. Each local step corrects only small differences between neighbourhood averages, never detail. Brightness at a red or blue photosite is its value plus a smoothed colour difference; that smoothing stops at colour edges (an edge-stopping filter set from the image's noise level), since averaging across a red roof and blue sky made those photosites wrong and stepped the edge in lattice-sized squares. The noise level used there is measured on the colour differences of each shot, which the demosaic has already smoothed to a quarter or less of the raw noise: judged by the raw noise, a thin orange crane against foliage passed for the same colour, and its red photosites came out 7% too bright, a dotted grid along the beams that sharpening made plain. Red and blue photosites are also brought to the grain of the green ones where they differ only by noise, because after white balance they are about twice as noisy and the alternation showed as a fine pattern in the shadows. Colour is taken from each set's colour differences interpolated on its own grid and averaged, never alternately from the two sets, which would turn a small colour difference between them into a pattern. The corrected `.AM` black levels are also what an exported RAF records.
  - **Colour:** demosaicing and merging run on white-balanced data (the as-shot balance is divided back out afterwards), as RawTherapee does. In camera RGB a neutral grey has red and blue at about half of green, and the demosaic then turns thin neutral detail such as lamp posts and antennas cyan and yellow. Clipped photosites are capped at green's clip level so clipped highlights stay white, and the joint merge leaves green-clipped photosites out when it smooths colour, so they leave no purple rim. Nothing is blurred: measured detail and colour accuracy are unchanged.
  - **EXR SN** writes only a `.AM` file (12,637,440 bytes, 22 rows longer). The camera has already averaged each pair of same-colour photosites into one value, so it is a single, less noisy set laid out like a `.RAW`. Add the `.AM` itself to the list: it opens as a one-set shot (2822 x 2128) with its JPEG (the next number), and converts and exports to RAF like a `.RAW`.
- **Convert** writes a Bayer DNG of the `.RAW` set (for EXR DR, of the highlight-merged data, like the S3 Pro S+R DNG). The 12 MP joint merge cannot be stored as a CFA DNG, so it is exported with Export Preview. The DNG (2822 x 2128) keeps the F200EXR name and includes the S200EXR matrix, the as-shot white balance and a `BaselineExposure`.
- **Opening exported RAFs:** a RAF written by Export RAF opens again in the app as the shot it came from: both pixel sets, the merge for its mode, the white balance and exposure from the embedded camera JPEG, and the F200EXR name (read back from the EXIF `Software` tag). Black levels are re-measured from the masked sensor columns the RAF keeps, so the result matches opening the `.RAW` + `.AM` files; the only difference is the last image row, which the S200EXR frame does not hold. Camera S200EXR RAFs open the same way.
- **Dead pixels:** hot and dead photosites are replaced from their same-colour neighbours before demosaicing (**Remove dead pixels**, on by default). Each camera body (identified by the serial number in the JPEG maker note) gets a saved map of its sensor defects, filled by **Find in listed files** (photosites that read high in several shots: defects stay in place, detail does not) or by clicking a dot with **Mark dead pixel**; clear cases are also found on each shot. Measured on 250 dumps of the test camera: 13 photosites read high in more than half of the shots and 21 in more than a fifth, all bright. On a single shot the detector requires a photosite to exceed all same-colour neighbours by 8 noise deviations and their median by 5 times their spread, with no bump in the surrounding photosites of other colours (the lens spreads real points of light). Every recurring defect clears that by at least 5.7x, while glints on sunlit leaves at ISO 100 mostly do not; a few sunny or ISO 1600 frames still get 50-140 single-photosite repairs, which do not show. On a synthetic chart full of fine detail it finds 39 of 40 injected hot photosites (the miss sits on a hard edge) with no false finds, and a repaired one leaves an error of 0.1% of white against 11% unrepaired.
- **Export RAF / Export All RAF** write a RAF in the FinePix S200EXR format, so any raw developer that supports the S200EXR can open it. The `.AM` set goes in the first CFA slot and the `.RAW` set in the second, matching the order of real S200EXR files. Lightroom interleaves the two slots into the full EXR lattice. EXR DR RAFs keep both exposures in the same order. RawTherapee and superccd open them; Lightroom does not know the exposure split from the S200EXR header and weaves the two sets together as if they were exposed alike, which gives a crosshatch pattern. The camera JPEG is embedded as the preview and carries the EXIF. Its `Model` tag is changed to `FinePix S200EXR` because converters take the camera model from it, while `Software` still names the F200EXR. The white balance and black levels of the shot are written into the RAF.

Limitations: without a `.AM` file only one of the two EXR pixel sets is available (about 6 MP). The DNG always holds the `.RAW` set only, because a standard CFA DNG cannot describe the 45-degree two-set lattice. The S/R transition controls do not apply. The RAF carries no exposure offset, so DR200/DR400 shots open 1-2 stops darker in other developers than in the app or the DNG. The RAF uses the complete CFA header and block layout of an S200EXR camera file (Lightroom rejects a RAF with only the tags LibRaw reads); it opens in Adobe Lightroom and LibRaw.

## Preview Export Quality

Preview export is not just a debugging feature. The application develops the image from a linear floating-point scene that holds the full `S + R` range, and the exported preview can produce surprisingly strong image quality for practical use.

- `16-bit TIFF` preview export preserves the rendered 16-bit RGB result without JPEG compression
- preview exports include the current live adjustments, including every Tone, Color and Detail control
- exports are available at `6MP` and `12MP`
- this is a good path when you want a strong rendered image directly from the app instead of a raw-editing workflow in RawTherapee

## Noise Reduction

**Noise (luma)** and **Noise (color)** (Detail group, 0-100, default 50) filter the
developed linear scene before it is rendered, for every camera and both preview
methods. The DNG is not touched. Code: [src/SceneDenoise.cpp](src/SceneDenoise.cpp).

How it works:

- The scene is split into luminance `(R + 2G + B) / 4` and two color differences
  `R - G`, `B - G`, white balanced.
- Each is filtered with an 8x8 sliding DCT: a hard-threshold pass, then an empirical
  Wiener pass that uses the first result as its pilot (the classic BM3D-style
  two-step shrinkage, without block matching). Blocks sit on a staggered 2-pixel
  lattice: on a plain grid every pixel row would sit at the same position in all
  its blocks, and a slightly flattened gradient came out as an even/odd row pattern.
- A small pyramid (two levels for luminance, three for color) reaches grain and
  color blotches larger than a block: each coarser result replaces the low
  frequencies of the finer one. After the demosaic, color noise sits almost
  entirely at blotch scale, so full-size color uses a sparser lattice.
- **Strength follows the real noise.** The scene's noise model gives how the noise
  changes with brightness and ISO. How much of it is left per DCT frequency after the
  demosaic and resampling is measured on the image itself: on the flattest blocks,
  each frequency chosen by its energy in the other frequencies, so the choice does
  not bias the measurement. Blocks near black are left out, because clipping lowers
  their noise. So a setting means the same on every pipeline without tuning per
  camera: on one F200EXR set and on the 12 MP two-set merge, at every push tried,
  the best setting came out at 50-60. The S3/S5 Pro AMaZE scene is measured the
  same way (checked on real frames only, as there is no synthetic S3 develop).
- **Below 50, luminance keeps the camera's own grain.** Filtering for less noise
  than there is would keep the noise peaks that happen to pass for structure, and
  on smooth skies they came out as worm-like patterns. So luminance is always
  filtered at the best strength and part of the removed grain is put back, finest
  first: the grain also has a 2-4 pixel part that on its own forms a labyrinth
  pattern, and only a quarter of that is put back. At 30 the grain left in a sky is
  about the same as before, but even, and edges and fine texture are unchanged,
  since in detailed areas the filter removes little to begin with.
- **Colour is never filtered below 75.** At the best strength, colour noise peaks
  that pass for structure survive as a woven pattern of short horizontal and
  vertical streaks on flat areas (a dusk sea at ISO 400 shows it plainly). Lower
  settings filter at 75 and put part of the removed colour noise back as fine grain.
- **Rebuilt highlights are not measured.** Highlights rebuilt from other channels
  are smooth and would pass for the flattest blocks of all, making the whole
  picture read clean, so they are left out of the measurement.

Measured on synthetic shots: the clean ISO 100 F200EXR frame DSCF4163 goes through
the real F200EXR develop with and without raw noise (the camera's ISO 400 read and
shot noise), pushed 0-3 EV, and the filtered result is compared with the noise-free
develop. Display-referred PSNR (gamma 2.2), whole image, at 50/50:

| Synthetic case | Luminance | Color |
| --- | --- | --- |
| 12 MP merge, ISO 400 | 43.2 -> 47.3 dB (+4.1) | 51.8 -> 54.3 dB (+2.5) |
| 12 MP merge, ISO 400 +2 EV | 36.5 -> 43.6 dB (+7.1) | 44.5 -> 50.2 dB (+5.7) |
| 12 MP merge, ISO 400 +3 EV | 32.9 -> 40.6 dB (+7.7) | 40.6 -> 47.5 dB (+6.9) |
| one set (6 MP), ISO 400 +2 EV | 33.9 -> 41.7 dB (+7.7) | 38.6 -> 46.1 dB (+7.5) |

The best strength on all four was 50-60. On a synthetic chart: stripes at 0.38 cycles per pixel, which only the
two-set merge can hold, keep 97% of their contrast, and faint 12% contrast
texture keeps 93%. There is no block grid or two-pixel pattern in the remaining
error (strongest peak 1.1x its surroundings, the same as plain noise), and color
noise in the shadows drops to 0.24x. The previous chroma filter reached +0.7 dB
color at full strength where this one gains +5.7 dB at 50.

On real shots (flat patches; grain = high-pass luminance, blotches = smoothed color
variation, both relative to the level):

| Real shot | Grain | Color blotches |
| --- | --- | --- |
| F200EXR ISO 400 +2 EV (DSCF4169), sky | 1.93% -> 0.25% | 1.17% -> 0.23% |
| same, dark railing | 29.7% -> 6.3% | 20.1% -> 6.1% |
| S3 Pro ISO 1600 (DSCF0414), sky (`R` highlights) | 5.2% -> 2.1% | 3.9% -> 1.6% |

Time on a 12-thread PC: 2.0 s for a 12 MP F200EXR scene (luminance and color),
1.0 s for 6 MP. A slider change reuses the develop (the scene before noise
reduction is cached), so it costs that plus about 0.2 s.

A small neural denoiser was tried as well: a 6-layer, 32-channel CNN at half
resolution (about 10k multiply-adds per pixel, 1.2 s for 12 MP in PyTorch),
trained on F200EXR pairs made as above from a different frame (DSCF4158). On the
synthetic tests it was 0.2-1.3 dB better in luminance. On the real ISO 400 shot,
even with its input scaled by the noise measured on the image, it smoothed
foliage visibly more and left more grain in the sky (high-pass deviation 0.0037
against 0.0026), though less on the dark railing (0.0007 against 0.0009). Real
noise differs from the synthetic training noise, and the network cannot measure
it. It would also need training per demosaic pipeline and an inference runtime
(ONNX Runtime or hand-written convolutions), so the app uses the classical
filter, which measures each image, and has no optional neural build.

## Why The Output Is A CFA DNG

The stable workflow keeps the merged data as a CFA DNG because:

- it preserves more editability than a baked RGB render
- RawTherapee currently gives better detail than the app's abandoned linear-DNG experiments
- the merged CFA path is the most reliable result reached so far

The intended post-processing workflow is:

1. Convert RAF to `6MP Raw CFA DNG`
2. Open the DNG in RawTherapee
3. Apply the included RawTherapee profile from `RawTherapee profile\s3pro_dng.pp3`
4. Demosaic and finish the image there

Important:

- the generated DNG is currently a rotated output
- final orientation and framing are expected to be corrected in RawTherapee

## Included RawTherapee Profile

This repository includes a starter RawTherapee processing profile:

- `RawTherapee profile\s3pro_dng.pp3`

It is meant as a basic correction preset for the generated S3 Pro DNG files. The profile applies a starting point for:

- exposure compensation and highlight compression
- white balance based on camera metadata
- tone equalizer adjustments
- a default crop and rotation
- AMaZE demosaicing
- post-demosaic sharpening

Use it as a baseline, not as a finished look. You should still expect to fine-tune exposure, crop, color, and sharpening per image.
The included crop and rotation are already part of the profile.

### Using The Profile Manually

1. Open a converted `*_sr_merged.dng` in RawTherapee.
2. Load `RawTherapee profile\s3pro_dng.pp3` as a processing profile.
3. Adjust the result as needed for the specific image.

### Setting Up A Dynamic Default Profile In RawTherapee

If you want RawTherapee to apply this profile automatically to these DNG files:

1. Make the profile available to RawTherapee.
2. In RawTherapee, open `Preferences`.
3. Set the default processing profile for raw files to `(Dynamic)`.
4. Open the `Dynamic Profile Rules` section.
5. Add a rule for the Fujifilm S3 Pro DNG workflow.
6. Set the `Camera` condition to match the camera metadata shown by RawTherapee for these files.
7. Attach `s3pro_dng.pp3` to that rule.
8. Keep the rule near the end of the rule list if you want it to override more general raw defaults.
9. For files already visible in the file browser, use `Processing Profile Operations > Reset to Default` so the dynamic chain is applied again.

RawPedia notes that dynamic rules are combined in list order, and later matching rules can override earlier ones. See: https://rawpedia.rawtherapee.com/Dynamic_processing_profiles

## Key Limitations

- The project is specialized for the Fujifilm Super CCD SR II workflow and was developed primarily around `S3 Pro` files, although `S5 Pro` files are also supported
- The DNG relies on the `BaselineExposure` tag to open at the exposure as shot, so a raw editor that ignores the tag shows it darker
- Some experimental code remains in the repository and should not be treated as stable API
- The codebase is usable, but it is still research-driven rather than polished as a general-purpose photo product
- FinePix `F200EXR` support is experimental and depends on RAW files written by a patched camera firmware

## GUI Features

- RAF file list with embedded thumbnails, turned upright for portrait photos, and the F200EXR film simulation, DR setting and ISO
- independently resizable preview window for the currently selected RAF file
- draggable and zoomable preview
- photos open at the exposure as shot, matched to the camera's own rendering
- Camera Raw style controls: Exposure, Contrast, Highlights, Shadows, Whites, Blacks, Gamma, Temperature, Tint, Vibrance and Saturation
- highlight recovery from the `R` data, and adjustable reconstruction where even `R` saturated
- luminance sharpening that eases off in deep shadows and `R` highlights
- luminance and color noise reduction driven by the noise measured on each shot
- F200EXR: RAF export in the S200EXR format, and dead pixel removal with a saved map per camera body
- preview rotation set from the camera orientation, with manual override
- preview export as `JPEG` or lossless `16-bit TIFF`
- preview export at `6MP` or `12MP`
- exposure tools window with **Histogram** and **Waveform** overlays for the live preview
- adjustable `S -> R` highlight handoff parameters
- optional export of individual S and R plane images
- convert current previewed RAF
- convert all listed RAF files
- drag-and-drop support for adding RAF files
- save and restore default parameter values

`Highlights` and `Shadows` work by area rather than by single pixel, so texture
keeps its contrast as tones are brought down or lifted, and `Highlights` reveals
the `R` detail above `S` white. Like the other develop controls they apply to the
live preview and JPEG/TIFF preview exports, not the DNG. See the [preview
controls section in the manual](docs/MANUAL.md#preview-controls) for parameter
behavior and defaults.

Performance note:

- the first preview or conversion of a RAF file is slower because the app must decode and cache the raw data
- CPU-heavy cache, merge, alignment, demosaic, and preview cleanup stages use the available CPU cores
- the independent `S` and `R` RAF shots are decoded concurrently
- an individual LibRaw decode can still contain a short single-core phase
- repeated previews on the same file are faster

## Command Line

Convert a RAF file:

```powershell
superccd2dng.exe input.raf output.dng --6mp-cfa
```

Display the installed version without opening the GUI:

```powershell
superccd2dng.exe --version
```

The short version option is `-v`.

## Build Requirements

- CMake `3.16+`
- Qt `6` with `Widgets`
- LibRaw
- LibTIFF
- a supported platform toolchain:
  - Visual Studio C++ on Windows
  - Xcode command line tools / Clang on macOS
  - GCC or Clang on Raspberry Pi OS ARM64


## Build

This repository includes platform-specific build entrypoints:

- Windows: `build_windows.cmd`
- macOS: `build_macos.sh`
- Raspberry Pi: `build_rpi.sh`

Typical build commands:

Windows:

```powershell
cmd /c build_windows.cmd build
```

macOS:

```bash
chmod +x build_macos.sh
./build_macos.sh build
```

Raspberry Pi:

```bash
chmod +x build_rpi.sh
./build_rpi.sh build
```

Release packaging:

Windows:

```powershell
cmd /c build_windows.cmd package
```

macOS:

```bash
./build_macos.sh package
```

Raspberry Pi:

```bash
./build_rpi.sh package
```

The Windows package creates a zip in `dist\` with a default name like `superccd2dng-windows-x64-1.3.1.zip`.
You can override the Windows package name:

```powershell
cmd /c build_windows.cmd package superccd2dng-windows-x64-v0.1.0
```

Platform-specific build guides:

- [docs/MACOS_BUILD.md](docs/MACOS_BUILD.md)
- [docs/RASPBERRYPI_BUILD.md](docs/RASPBERRYPI_BUILD.md)

If you need to configure from scratch manually, the important CMake inputs are:

- `Qt6_DIR`
- `LIBRAW_ROOT`
- optionally `TIFF_ROOT`

Example:

```powershell
cmake -S . -B build ^
  -G "Visual Studio 18 2026" -A x64 ^
  -DQt6_DIR="X:/path/to/Qt/lib/cmake/Qt6" ^
  -DLIBRAW_ROOT="X:/path/to/libraw" ^
  -DTIFF_ROOT="X:/path/to/libtiff"
cmake --build build --config Release
```

## Command-Line Usage

Minimal usage:

```powershell
build\superccd2dng.exe input.raf output.dng --6mp-cfa
```

Important behavior:

- the app writes three files from that base output name:
  - `_s_pixels.dng`
  - `_r_pixels.dng`
  - `_sr_merged.dng`
- the merged file is the main result

Example:

```powershell
build\superccd2dng.exe samples\DSCF0125.RAF tests\DSCF0125.dng --6mp-cfa
```
## Repository Structure

- [src](src)
  - application code
- [resources](resources)
  - icons and Qt resources
- [docs/MANUAL.md](docs/MANUAL.md)
  - end-user application manual
- [CONTRIBUTING.md](CONTRIBUTING.md)
  - contributor notes
- [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)
  - dependency and attribution notes

## Contributor Expectations

If you want to contribute, read:

- [docs/MANUAL.md](docs/MANUAL.md)
- [CONTRIBUTING.md](CONTRIBUTING.md)

In practice:

- do not change the stable `6MP` merge behavior casually
- treat highlight recovery regressions as critical
- test against real RAF files, not only synthetic examples

## License

This repository is licensed under the MIT License.

See [LICENSE](LICENSE).

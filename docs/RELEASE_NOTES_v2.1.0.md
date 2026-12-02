# Release Notes v2.1.0

Release date: 2026-12-02

This release adds experimental support for the FinePix F200EXR, a new noise reduction
for every camera, and more shooting information in the file list.

## Highlights

### FinePix F200EXR RAW Files (Experimental)

- Opens the `.RAW` files written by the F200EXR with a patched firmware. The camera JPEG
  of the same shot is found automatically and supplies the EXIF, the as-shot white
  balance and the exposure the camera rendered, so DR200 and DR400 shots open at the
  brightness of the camera JPEG.
- With the second pixel set (`.AM`, firmware v5) the two EXR sets are combined
  according to the shot:
  - **Same exposure** (M, P, Auto, scene modes, EXR HR): a joint demosaic on the lattice
    of both sets, giving a 12 MP image with detail one set cannot record.
  - **EXR DR:** the shorter `.AM` exposure is blended into the highlights, for up to about
    2 EV more highlight range, using the Transition Settings sliders.
  - **EXR SN:** the `.AM` file opens on its own as a single, cleaner pixel set.
- **Convert** writes a Bayer DNG with the S200EXR color matrix, the as-shot white balance
  and `BaselineExposure`.
- New **Export RAF** and **Export All RAF** write a RAF in the FinePix S200EXR format, with
  the camera JPEG as preview, which Lightroom, RawTherapee and this app open. Exported
  RAFs and S200EXR camera RAFs open in the app as the shot they came from.
- New **Remove dead pixels** repairs hot and dead photosites before demosaicing, from a
  saved map per camera body. **Find in listed files** builds the map from the listed
  shots, **Mark dead pixel** adds one by clicking it in the preview, and **Clear map**
  removes it.

### Noise Reduction

- New **Noise (luma)** and **Noise (color)** in the Detail group, for S3 Pro, S5 Pro and
  F200EXR files and both preview methods. They replace Chroma noise reduction, which
  only worked with Amaze debayer.
- The strength follows the noise measured on each shot, so the same value suits every
  ISO and exposure push. 50 is the statistically best setting and 100 filters twice as
  hard.
- Below 50, **Noise (luma)** leaves a weaker copy of the camera's own fine grain, so
  smooth skies stay even instead of showing worm-like patterns.
- Changing them reuses the develop, so only the filter runs again.

### File List

- F200EXR rows show the film simulation (Provia, Velvia, Astia, B&W...) and the shooting
  mode. EXR DR shots also show their DR setting (100, 200, 400 or 800, marked `auto` when
  the camera chose it) together with the ISO.
- Portrait photos now show upright thumbnails, matching the preview.

## Fixes

- Choosing or resetting a preset now updates the preview right away. Before, its noise
  reduction and merge settings only showed after another control was changed.
- F200EXR 12 MP: thin, saturated subjects against a different color, such as an orange
  crane against foliage, no longer show a dotted grid along their edges at high
  sharpening.
- F200EXR: shots where the camera chose the DR setting itself open at the right
  brightness even when their JPEG cannot be matched.
- Controls that do nothing for the selected file, such as the S/R transition for an
  F200EXR shot taken in a mode other than EXR DR, are now disabled.

## Notes

- Images saved with **Chroma noise reduction** in 2.0 open with the same value in
  **Noise (color)**, which uses the new filter and looks different.
- The F200EXR support is experimental. A plain DNG holds only the `.RAW` set, because a
  standard CFA DNG cannot describe the two-set lattice; the 12 MP result is exported
  with Export Preview.

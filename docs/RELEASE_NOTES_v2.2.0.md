# Release Notes v2.2.0

Release date: 2026-12-04

This release improves F200EXR highlights and noise reduction, and adds a few
conveniences to the preview and the file list.

## Highlights

### F200EXR Highlight Reconstruction

- Clipped highlights are now rebuilt from the raw photosites, before the demosaic.
  Each clipped photosite takes the shape of a colour that did not clip, at the
  colour measured just under the clip around it. A sunset that clipped red and
  green keeps the clouds that blue recorded, in the colour of the sky around them,
  instead of going flat and grey or green.
- Rebuilt channels go at most 2 EV over their clip, and their noise is scaled down
  so they are not noisier than the rest of the picture.
- Photosites that read just under the clip inside a clipped area are rebuilt with
  it, so they no longer show as specks.
- The renderer's own highlight reconstruction (`Rebuild saturated highlights`,
  `Threshold`, `Neutralize`) is disabled for F200EXR files, as it has nothing left
  to do.

### Noise Reduction

- **Noise (luma)** and **Noise (color)** now default to 50, the statistically best
  setting.
- **Noise (color)** no longer leaves a woven pattern of short horizontal and
  vertical streaks on flat areas, such as a dusk sea at ISO 400. Colour is never
  filtered below 75; lower settings put part of the removed colour noise back as
  fine grain, as **Noise (luma)** does below 50.
- Rebuilt highlights are left out of the noise measurement, so pictures with large
  clipped areas are no longer under-filtered.

### Preview and File List

- Double-click the preview to switch between fitting the window and 100%. Zooming
  in keeps the clicked point under the pointer.
- New **Remove All** button next to **Remove Selected**.

## Notes

- Images and presets saved with earlier versions keep their noise settings; only
  new images and the Default preset start at 50.
- Noise reduction applies to the preview and preview exports, not to the DNG.

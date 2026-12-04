#ifndef SCENEDENOISE_H
#define SCENEDENOISE_H

#include "SceneRender.h"

#include <array>

// Noise reduction of a linear scene.
//
// The scene is split into luminance and two color differences (white balance
// applied). Each is filtered with a sliding 8x8 DCT, first by hard thresholding
// and then by an empirical Wiener step that uses the first result as its pilot,
// over a small pyramid so that coarse grain and color blotches are reached too.
//
// How strong the noise is comes from the scene's noise model, which says how it
// varies with brightness and ISO. What the demosaic and the resampling have made
// of it (grain size, how much sits in color) is measured on the image itself:
// the noise in every DCT frequency, on the flattest blocks of the picture. So
// the same strength setting means the same thing for every camera and pipeline.
namespace superccd {

struct NoiseReductionReport {
    // Measured noise relative to the model, per channel (Y, color 1, color 2),
    // averaged over the DCT frequencies of the finest level.
    std::array<float, 3> measuredToModel = {0.0f, 0.0f, 0.0f};
    double milliseconds = 0.0;
};

// luminance and chroma are 0..1 (0 leaves that part untouched, 0.5 is the
// statistically best setting, 1.0 filters twice as hard). Below 0.5 for
// luminance, and below 0.75 for colour, the filter runs at that floor and puts
// part of the removed noise back as fine grain, so low settings never leave the
// worm-like patterns of a filter that is too weak.
void reduceSceneNoise(SceneImage &scene,
                      double luminance,
                      double chroma,
                      NoiseReductionReport *report = nullptr);

} // namespace superccd

#endif // SCENEDENOISE_H

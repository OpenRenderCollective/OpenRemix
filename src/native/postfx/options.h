#pragma once
#include <cstdint>
#include <string>

namespace remix::postfx {
  // Convolution bloom (postfx/convolution.h): glare from the diffraction
  // pattern of an aperture, convolved over the whole frame.
  struct ConvolutionOptions {
    // The fraction of each pixel's spreading light (glare.glsl) that the
    // kernel moves; 1: all of it.
    float blend = .1f;
    // What spreads: luminance above threshold, softened over knee (a fraction
    // of it), each pixel capped at limit (0: no cap).
    float threshold = 0, knee = .5f, limit = 0;
    // The pattern's scale (1: the core about 1% of the frame's width) and the
    // exponent on its falloff (below 1: brighter rays and rings).
    float size = 1, contrast = 1;
    uint32_t quality = 0; // the grid: 0 512, 1 1024, 2 2048 texels square
    // The aperture: blades (below 3: a circle), their bow toward the circle
    // (0 straight, 1 round) and rotation in degrees; vanes across it (count,
    // width as a fraction of the diameter); dust specks (0..1) and their seed.
    uint32_t blades = 6;
    float roundness = .1f, rotation = 15;
    uint32_t vanes = 0;
    float vaneWidth = .02f, dust = 0;
    uint32_t seed = 1;
    // Each wavelength's pattern scaled by (wavelength / 550 nm)^dispersion (1
    // physical, 0 none), summed over `steps` wavelengths.
    float dispersion = 1;
    uint32_t steps = 32;
    // An image in place of the procedural aperture (kernelIsAperture), or of
    // the whole kernel (centred, scaled by size). Empty: procedural.
    std::string kernelPath;
    bool kernelIsAperture = true;
    // The sky (where the camera ray missed) neither spreads nor loses light,
    // except the sun's disc; with the renderer's SkyMask (the NUMOS sky).
    bool skyMask = false;
  };

  // Renderer-neutral inputs to the shared exposure/bloom/display preparation.
  // Meter inputs and their interpretation remain explicit at initialization.
  struct Options {
    bool autoExposure = false, bloom = false, contrast = false, chromaticAberration = false;
    float exposure = 1, autoExposureTarget = .18f, autoExposureSpeed = 2;
    float autoExposureCentre = .75f, autoExposureMinEv = -8, autoExposureMaxEv = 4;
    // How many stops darker than autoExposureTarget a night is shown (negative:
    // darker; meter.h nightShare), and how much a sky pixel counts against one
    // of the scene (0..1).
    float autoExposureNightStops = 0, autoExposureSky = 1;
    // Either set: the meter also weighs a dark sky less and waits while little
    // scene is in view (meter.h). At the defaults it is as it was.
    bool sceneRules() const { return autoExposureNightStops != 0 || autoExposureSky != 1; }
    float bloomIntensity = .01f, bloomRadius = .85f, contrastAmount = 1.15f;
    // Lens chromatic aberration: the red and blue channels' displacement from
    // the green at the left and right edges of the image, a fraction of its
    // width, growing from none at the centre.
    float chromaticAberrationAmount = .002f;
    bool convolutionBloom = false;
    ConvolutionOptions convolution;
  };
  // Both renderer option types use this mapping. Effects without renderer
  // controls stay disabled, rather than inheriting another renderer's defaults.
  template <class Source> Options settings(const Source &source) {
    Options result;
    result.autoExposure = source.autoExposure;
    result.exposure = source.exposure;
    result.autoExposureTarget = source.autoExposureTarget;
    result.autoExposureSpeed = source.autoExposureSpeed;
    result.autoExposureCentre = source.autoExposureCentre;
    result.autoExposureMinEv = source.autoExposureMinEv;
    result.autoExposureMaxEv = source.autoExposureMaxEv;
    if constexpr (requires {
                    source.autoExposureNightStops;
                    source.autoExposureSky;
                  }) {
      result.autoExposureNightStops = source.autoExposureNightStops;
      result.autoExposureSky = source.autoExposureSky;
    }
    if constexpr (requires { source.bloom; source.bloomIntensity; source.bloomRadius; }) {
      result.bloom = source.bloom;
      result.bloomIntensity = source.bloomIntensity;
      result.bloomRadius = source.bloomRadius;
    }
    if constexpr (requires { source.contrast; source.contrastAmount; }) {
      result.contrast = source.contrast;
      result.contrastAmount = source.contrastAmount;
    }
    if constexpr (requires { source.chromaticAberration; source.chromaticAberrationAmount; }) {
      result.chromaticAberration = source.chromaticAberration;
      result.chromaticAberrationAmount = source.chromaticAberrationAmount;
    }
    if constexpr (requires { source.convolutionBloom; }) {
      result.convolutionBloom = source.convolutionBloom;
      auto &c = result.convolution;
      c.blend = source.convolutionBlend;
      c.threshold = source.convolutionThreshold;
      c.knee = source.convolutionKnee;
      c.limit = source.convolutionLimit;
      c.size = source.convolutionSize;
      c.contrast = source.convolutionContrast;
      c.quality = source.convolutionQuality;
      c.blades = source.convolutionBlades;
      c.roundness = source.convolutionRoundness;
      c.rotation = source.convolutionRotation;
      c.vanes = source.convolutionVanes;
      c.vaneWidth = source.convolutionVaneWidth;
      c.dust = source.convolutionDust;
      c.seed = source.convolutionSeed;
      c.dispersion = source.convolutionDispersion;
      c.steps = source.convolutionSteps;
      c.kernelPath = source.convolutionKernelPath;
      c.kernelIsAperture = source.convolutionKernelIsAperture;
      c.skyMask = source.convolutionSkyMask;
    }
    return result;
  }
}

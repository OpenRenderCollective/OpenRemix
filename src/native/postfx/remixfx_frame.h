#pragma once
#include "scene/types.h"
#include <cstddef>
#include <cstdint>

// The values every RemixFX shader reads, laid out as remixfx_bindings.slangh
// declares them. No Vulkan.
namespace remix::postfx::remixfx {
  // availableInputs: which scene inputs hold this frame's data. A shader asks
  // before it reads one; the others are bound to an empty image.
  enum Input : uint32_t {
    InputLinearDepth = 1 << 0,
    InputMotion = 1 << 1,
    InputWorldNormal = 1 << 2,
    InputAlbedo = 1 << 3,
    InputRoughness = 1 << 4,
    InputSurfaceFlags = 1 << 5,
    InputObjectPicking = 1 << 6,
    InputConeRadius = 1 << 7,
    InputBlueNoise = 1 << 8,
    InputExposure = 1 << 9,
    InputFocusState = 1 << 10,
    InputProjectedDepth = 1 << 11,
    InputDistortionVolumes = 1 << 12,
  };

  struct Push {
    uint32_t imageSize[2];
    float invImageSize[2];
    uint32_t dispatchSize[2]; // the extent this pass covers
    float timeSeconds;
    uint32_t frameIndex;
    uint32_t passIndex;
    uint32_t padding;
  };
  static_assert(sizeof(Push) == 40);

  struct ParameterData {
    float values[1024];
    uint32_t valueCount;
    uint32_t padding[3];
  };
  static_assert(sizeof(ParameterData) == 4112);

  // Column-major, used as matrix * column vector.
  struct FrameData {
    scene::Matrix worldToView, viewToWorld, viewToProjection, projectionToView;
    scene::Matrix viewToProjectionJittered, projectionToViewJittered;
    scene::Matrix worldToProjectionJittered, projectionToWorldJittered;
    scene::Matrix translatedWorldToView, translatedWorldToProjectionJittered, projectionToTranslatedWorld;
    scene::Matrix previousWorldToView, previousViewToWorld;
    scene::Matrix previousWorldToProjection, previousWorldToProjectionJittered;
    scene::Matrix previousProjectionToView, previousProjectionToViewJittered;
    scene::Matrix previousTranslatedWorldToView, previousTranslatedWorldToProjection;
    scene::Matrix projectionToPreviousProjectionJittered;
    uint32_t outputSize[2];
    uint32_t renderSize[2];
    float invRenderSize[2];
    float nearPlane;
    float meterToWorldScale;
    uint32_t cameraFlags; // bit 0: right-handed
    uint32_t availableInputs;
    float linearDepthMissValue;
    float deltaTimeSeconds;
    float manualFocusDistance;
    float autoFocusOffset;
    uint32_t autoFocusEnabled;
    uint32_t historyInvalid;
    uint32_t cameraCut;
    float preExposure;
    float preExposureHistoryRatio;
    uint32_t distortionVolumeCount;
  };
  static_assert(sizeof(FrameData) == 1360 && offsetof(FrameData, outputSize) == 1280);

  // The renderer's cameras: projections for Vulkan (y down), views as the game
  // gave them. Jitter in render pixels, the offset of the traced ray from the
  // pixel's centre, y down.
  struct Camera {
    scene::Matrix view = scene::identity(), projection = scene::identity();
    scene::Matrix previousView = scene::identity(), previousProjection = scene::identity();
    float jitter[2] = {}, previousJitter[2] = {};
    uint32_t renderSize[2] = {1, 1};
  };
  // Fills the matrices, the render size, the near plane and cameraFlags. The
  // effects get a projection with y up, as in Remix Plus, and a view whose z
  // grows forward: the sign of the linear depth image, whichever way the
  // game's own view points. False (and an identity camera) for a matrix that
  // cannot be inverted.
  bool fillCamera(FrameData &data, const Camera &camera);
} // namespace remix::postfx::remixfx

#pragma once
#include "postfx/remixfx_manifest.h"
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

// What the renderer has to know of an effect's compiled shader, and the check
// of a shader against the passes its header declares. Follows Remix Plus
// (rtx_external_effects.cpp), so an effect that loads there loads here. No
// Vulkan: the test runs it over effect files on any machine.
namespace remix::postfx {
  // The binding numbers of remixfx_bindings.slangh, all in descriptor set 0.
  namespace remixfx {
    enum Binding : uint32_t {
      InputColor = 0,
      OutputColor = 1,
      LinearDepth = 2,
      Motion = 3,
      WorldNormal = 4,
      Albedo = 5,
      Roughness = 6,
      SurfaceFlags = 7,
      ObjectPicking = 8,
      ConeRadius = 9,
      BlueNoise = 10,
      Exposure = 11,
      SceneSampler = 12,
      FrameValues = 13,
      SceneLinearSampler = 14,
      FocusState = 15,
      ProjectedDepth = 16,
      DistortionVolumes = 17,
      ParameterValues = 18,
      UserRead = 32,
      UserWrite = 48,
      BindingEnd = UserWrite + kMaxRtxExternalEffectTextures
    };
    // The bytes of the push constants every shader may read (Push, remixfx_frame.h).
    constexpr uint32_t pushBytes = 40;
  } // namespace remixfx

  enum class RemixFxDescriptor {
    Unknown,
    Sampler,
    SampledImage,
    CombinedImageSampler,
    StorageImage,
    UniformBuffer,
    StorageBuffer,
  };

  struct RemixFxModule {
    uint32_t version = 0; // SPIR-V, major << 16 | minor << 8
    uint32_t localSize[3] = {};
    std::string entryPoint; // slangc renames it to "main"
    std::vector<uint32_t> capabilities;
    std::vector<uint32_t> bindings; // sorted, each once
    // By binding number. A type the renderer does not hand out is absent.
    std::unordered_map<uint32_t, RemixFxDescriptor> types;
  };

  // Reads a compute shader's workgroup size and bindings. False with a reason
  // for anything that is not one entry point with its resources in set 0.
  bool reflectRemixFxModule(std::span<const uint32_t> code, RemixFxModule &module, std::string &error);

  struct RemixFxSlot {
    uint32_t binding = 0;
    RemixFxDescriptor type = RemixFxDescriptor::Unknown;
  };
  // Checks the shader against the pass's read and write lists, both ways, and
  // returns the bindings the shader uses with the descriptor each one gets.
  bool checkRemixFxPass(const RtxExternalEffectManifest &manifest, const RtxExternalEffectPass &pass,
                        const RemixFxModule &module, std::vector<RemixFxSlot> &slots, std::string &error);

  // "bloom" of "bloom.remixfx.slang": the default id, and what the compiled
  // shaders beside the file are named after. Empty for another kind of file.
  std::string remixFxFileId(const std::string &fileName);
  // "bloom.remixfx.<entry point>.spv".
  std::string remixFxShaderFileName(const std::string &fileId, const std::string &entryPoint);

  // The options that hold several values as text: "key=value;key=value".
  using RemixFxAssignments = std::vector<std::pair<std::string, std::string>>;
  RemixFxAssignments parseRemixFxAssignments(const std::string &text);
  // `stored` with the entries of `update` replaced or added; the others stay.
  std::string mergeRemixFxAssignments(const std::string &stored, const std::string &update);
  const std::string *findRemixFxAssignment(const RemixFxAssignments &assignments, const std::string &key);
  // Whether the effect runs: its entry ("1" is on), else its header's default.
  bool remixFxEnabled(const RtxExternalEffectManifest &manifest, const RemixFxAssignments &states);
  // The header's defaults with the entries "effect/parameter=1 2 3" over them,
  // inside each parameter's range. An entry with a wrong number of values or
  // one that is not finite is ignored.
  std::vector<float> remixFxParameterValues(const RtxExternalEffectManifest &manifest,
                                            const RemixFxAssignments &values);
} // namespace remix::postfx

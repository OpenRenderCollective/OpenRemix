#pragma once
#include "pathtrace/options.h"
#include "forward/presets.h"
#include "runtime/backend.h"
#include <array>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace remix::config {
  // NUMOS sky, atmosphere and clouds (the Sky tab). Off by default.
  struct SkySettings {
    bool enabled = false;
    // The game's sky geometry: hidden so that NUMOS draws in its place, drawn
    // under NUMOS's clouds and air, or drawn over the whole sky.
    enum class GameSky : uint32_t { Hide, Under, Over };
    GameSky gameSky = GameSky::Hide;
    // Scale from NUMOS radiance to the renderer's linear scene radiance.
    float radianceScale = 1;
    // Exposure of the sky in the raster backend, which has no tonemapper.
    float rasterExposure = 1;
    // The Sky tab's time and weather win over the game's API calls.
    bool ignoreGameControl = false;
    // NUMOS settings (rtx.atmosphere.*) the profile sets, by key. Values are
    // normalised by NUMOS when the runtime is built with it.
    std::map<std::string, std::string> atmosphere;
    bool operator==(const SkySettings &) const = default;
  };
  // Particle emitters (remix_particles_ext.h) and the Sky tab's test
  // emitters. Particles exist only where the API or these settings ask.
  struct ParticleSettings {
    bool enabled = true;
    uint32_t budget = 65536;     // live particles of all emitters
    uint32_t spawnBudget = 8192; // spawns a frame
    // FOLLOW_WEATHER's scale of the spawn rate, 0..1, while the NUMOS sky
    // does not run (its weather's precipitation applies when it does).
    float precipitation = 1;
    // The test emitters: a rain and a snow camera volume, at a share of
    // their presets' rates, kept out from under cover (path tracer).
    bool rain = false, snow = false, shelter = true, followWeather = false;
    float intensity = .5f;
    // Particle systems attached to instances (remixapi_InstanceInfoParticleSystemEXT,
    // particles/systems.h): off, their emitters draw as plain instances.
    bool systems = false;
    // A particle's picture in the mean light around it (docs/features/particles.md,
    // "Light"). 1: in light from everywhere. Lit from one side: 4 facing it, 2 on
    // the average of all directions.
    float systemLightScale = 2;
    uint32_t systemLightInterval = 4; // frames in which each cell of that light is traced once
    bool systemLightSparse = true;    // that light kept fresh around particles alone; off: everywhere
    bool reflections = false;         // systems' particles in shiny surfaces
    float timeScale = 1;              // of the systems' motion
    bool operator==(const ParticleSettings &) const = default;
  };
  // OpenXR stereo (runtime/xr_session.h, scene/stereo.h). The world is traced
  // once as a center view covering both eyes; each eye is resolved from it by
  // depth-tested reprojection. `enable` applies at startup (the XR runtime
  // picks the Vulkan device); REMIX_XR=1 also enables it.
  struct XrSettings {
    bool enable = false;
    // Compose the headset's pose onto the host's camera, recentred where the
    // user faced when the session started (seated play in any game). A driver
    // (remixapi_XrBeginFrameEXT) that places the host's camera at the head
    // itself turns it off for its frames.
    bool headLook = true;
    float unitsPerMeter = 39.37f; // Source: inches
    // Added to each side of the center view's horizontal field of view
    // (tangent): what an eye sees beside near objects.
    float parallaxMargin = .08f;
    // The eyes' images, as a fraction of the runtime's recommended size.
    float renderScale = 1;
    // The traced center view's size, as a fraction of the eyes' pixel density
    // over the union of their fields of view (runtime/xr_target.cpp); the
    // desktop window shows it fitted. 0: the window's own size.
    float resolution = 1;
    // Depth-test tolerance of the reprojection, relative to the distance.
    float depthTolerance = .03f;
    // Trace each eye's own camera rays (path tracing with the radiance
    // cache): its disocclusions show the surface the eye sees, lit from the
    // cache, rather than the background stretched beside the occluder.
    bool eyeTrace = true;
    // Forward+: each eye rendered on its own, with its own camera, instead of
    // reprojected from a center view (forward/renderer.h selectView).
    bool forwardStereo = true;
    // Diagnostic: the desktop window shows the resolved eyes side by side;
    // 2 also tints the disoccluded (filled) pixels.
    uint32_t mirror = 0;
    bool operator==(const XrSettings &) const = default;
  };
  struct Settings {
    TraceOptions trace;
    forward::Options forward = forward::presets::source2();
    uint32_t backend = Backend::PathTrace;
    bool vsync = false;
    // HDR10 output (runtime/hdr_output.h): BT.2020 ST.2084 PQ while Windows
    // has HDR on for the window's display, SDR otherwise. The scene is tone
    // mapped towards hdrPeakNits with its white at hdrPaperWhiteNits; the HUD
    // and the developer UI are shown with their white at hdrUiNits.
    bool hdr = true;
    float hdrPeakNits = 1000, hdrPaperWhiteNits = 203, hdrUiNits = 203;
    // Screenshots (the screenshot shortcut, the post-processing tab): an SDR
    // PNG always; while HDR10 output is active also these HDR files.
    bool screenshotHdrPng = true, screenshotJxr = true, screenshotExr = true;
    std::array<float, 4> clearColor = {0.025f, 0.035f, 0.055f, 1.f};
    // Upload BC textures as GPU BC images instead of decoding them on the CPU.
    // Applies to textures created after the change; no restart needed.
    bool compressedTextures = true;
    // USD captures: keep BC texture blocks on the CPU after upload so a
    // capture can write them (scene::retainCompressedUploads). Costs about the
    // textures' GPU size in memory (15 GiB with a large replacement mod);
    // applies to textures uploaded afterwards. Off by default, so it has to
    // be turned on before the level to capture loads. Ignored without USD
    // support.
    bool captureRetainTextureData = false;
    // RTX Remix's rtx.zUp: the game's world is Z-up. USD captures declare it
    // and mods are converted to it, unless the host configures its own axis
    // (remixapi_ConfigureUSDModsEXT).
    bool zUp = false;
    // Fill GetVramStats from OpenRemix's allocations and the driver budget.
    bool vramStatistics = false;
    // Honour remixapi_MeshInfoDeformEXT: a deformed mesh keeps its update
    // lineage, so the tracer refits its BLAS instead of rebuilding.
    bool refreshGeometry = true;
    // Render the 3D scene (path tracer / Forward+ / raster world). When false,
    // only the clear color, 2D UI layer, and host passes are rendered.
    bool sceneEnabled = true;
    // Blended draws of cutout textures are drawn alpha-tested (NativeResources::buildDraws).
    bool blendedCutouts = true;
    // Trace retained static instances from the path tracer's own copy of
    // them, updated only where they change, instead of rebuilding their
    // frame tables every frame. Output-identical.
    bool persistentStatic = true;
    // The raster backend leaves out scene instances the camera's cluster of
    // the host's visibility partition cannot see
    // (NativeResources::setRetainedVisibilityCull).
    bool rasterVisibilityCulling = true;
    // Diagnostic: rebuild the kept static tables every frame and compare;
    // the first difference is logged and shown in Diagnostics.
    bool persistentStaticValidation = false;
    // Asynchronous presentation: Present captures the frame and returns; a
    // dedicated render thread prepares, records, submits and presents it while
    // the host continues. Toggling drains the render thread and applies at
    // the next Present.
    bool asyncPresent = true;
    // Frame generation: one generated frame between each pair of rendered
    // frames, presented half a frame ahead of the rendered one. Needs the path
    // tracer and an upscaler (its depth and motion vectors), and for DLSS
    // Frame Generation an RTX GPU the feature supports. Adds half a frame of
    // latency. Off by default.
    bool frameGeneration = false;
    // Which feature generates: DLSS Frame Generation, FSR 3.1 frame generation
    // (any GPU, one generated frame), or DLSS where available and FSR
    // otherwise.
    upscale::FrameGenerationMode frameGenerationBackend = upscale::FrameGenerationMode::Fsr31;
    // NVIDIA Reflex (VK_NV_low_latency2) or AMD Anti-Lag (VK_AMD_anti_lag):
    // the driver paces the host so that frames are not queued ahead of the
    // GPU. Always on with frame generation.
    bool lowLatency = true;
    // Generated frames per rendered frame: 1 (2x) to 3 (4x), as far as the
    // GPU's feature goes (DLSS 4 multi frame generation). FSR generates one.
    uint32_t frameGenerationFrames = 1;
    // Diagnostic: timestamp every GPU pass of a frame and show the costs in
    // Diagnostics (and GetGpuPassTimingsEXT). Off by default; off records no
    // additional queries.
    bool gpuPassTimers = false;
    // The host's screen-space passes with its own shaders
    // (remixapi_SubmitHostPassesEXT): off, submissions are dropped and the
    // frame is composed as without them. Experimental, so off by default.
    bool hostPasses = false;
    // The boundaries of the host's depth-tested draws on the frame (an
    // addon's water against the scene) anti-aliased after they are replayed:
    // they are tested against one depth sample per pixel, the frame under
    // them is not.
    bool hostPassEdges = true;
    SkySettings sky;
    ParticleSettings particles;
    XrSettings xr;
    // Hidden textures
    std::vector<uint64_t> hideTextures;
    bool operator==(const Settings &) const = default;
  };
  using UnknownSettings = std::map<std::string, std::string>;
  enum class SetResult { Success, Unknown, Invalid };
  SetResult set(Settings &settings, std::string_view key, std::string_view value);
  // A NUMOS setting key (rtx.atmosphere.*).
  bool isAtmosphereKey(std::string_view key);
  bool validate(const Settings &settings, std::string &error);
  std::string serialize(const Settings &settings, const UnknownSettings &unknown = {});
  // Transactional: all output arguments stay untouched on failure.
  bool parse(std::string_view text, Settings &settings, UnknownSettings &unknown, std::vector<std::string> &warnings,
             std::string &error);
} // namespace remix::config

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
    bool operator==(const ParticleSettings &) const = default;
  };
  // Physics effects (remix_physics_ext.h, runtime/physics.cpp): NVIDIA Flow's
  // fire and smoke for explosions. The simulation's lengths are metres
  // (through rtx.native.pathtrace.sceneScale); its temperature and densities
  // are Flow's own units.
  struct PhysicsSettings {
    // FreeFlow as a whole: these, and the tracer's waves and blood (appliedTrace).
    bool flowEnabled = true;
    // How fine and how often: sets the cells, blocks, steps and samples below
    // (withQuality) but for Custom, which takes them as they are. A profile
    // holds every one of them, saved with whatever the defaults were then.
    enum Quality : uint32_t { Low, Medium, High, Custom };
    uint32_t quality = Medium;
    uint32_t maxExplosions = 8;
    float linger = 8;          // seconds an explosion stays after its source stops
    float cellSize = .04f;     // metres
    uint32_t maxBlocks = 1536; // Flow's sparse blocks at most (0.41 MB of video memory each, taken as needed)
    // Make the simulations ready when a host asks for physics effects, not at
    // the first explosion or fire (which would wait a third of a second).
    bool warmStart = true;
    bool sharedMemory = true;  // Flow writes its smoke into the renderer's memory, not through the CPU
    bool computeQueue = false; // Flow on a queue of its own, beside the renderer's work
    // Simulation steps a second: the volume changes at most this often (a
    // game at 120 fps shows smoother smoke at 120, for twice Flow's GPU time).
    float stepsPerSecond = 60;
    float calmStepsPerSecond = 30; // while all it shows is old, out of sight or farther than
    float calmDistance = 30;       // metres
    float smokeFade = .25f, coolingRate = 20, buoyancy = 2, vorticity = 5;
    float turbulence = 10;     // curl noise stirring the fire and the smoke, m/s^2
    float fuelDarkening = .5f; // how much less gas that has yet to burn glows (e^-x per unit of fuel)
    float expansion = 6, smokePerBurn = 3, sourceScale = .4f;
    // The explosion's shape (physics/flow_simulation.h FlowSettings): the
    // dust's weight (it settles and spreads), how fast the fuel burns and the
    // heat it gives, the ground ring's outward and the column's upward speed.
    float dustWeight = .5f, burnRate = 1.2f, heatPerBurn = 2.18f, dustSpread = 1, columnRise = 1;
    // Volume sources (the game's sprites, remixapi_EmitVolumeSourcesEXT): at
    // most this many a frame; each one's sphere per sprite half-size, and its
    // heat and smoke at density 1.
    uint32_t maxSources = 1024;
    float spriteScale = .39f, spriteHeat = 4, spriteSmoke = 4;
    // Keep the smoke out of the scene's geometry near each explosion.
    bool collision = true;
    // Tracing: extinction per metre at smoke density 1, the smoke's albedo
    // (linear RGB), and the most march steps along a camera ray through a box
    // (one a cell, up to these).
    float smokeDensity = 3.5f;
    float smokeColor[3] = {.15f, .15f, .15f};
    uint32_t marchSteps = 128;
    // Emission: Flow temperature to blackbody (see scene::FlowEmission).
    float temperatureMax = 2, ignition = .1f, kelvinMin = 1000, kelvinMax = 2600, emissionScale = 40;
    // The explosion's sphere light: its power over the volume's emitted power.
    float lightScale = 1;
    // Fires that go on burning (remixapi_VolumeSourceEXT FLAME): a second
    // simulation, with a steady flame's own numbers (the explosions' are a
    // blast's: they cool at once and smoke heavily).
    struct Fire {
      bool enabled = true;
      float cellSize = .02f;     // metres
      uint32_t maxBlocks = 1024; // Flow's sparse blocks
      float coolingRate = 3, buoyancy = 13, vorticity = 5, turbulence = 9, fuelDarkening = .8f;
      float burnRate = 1, heatPerBurn = 2, smokePerBurn = .4f, smokeFade = .6f;
      float heat = 1, fuel = 2;               // a source's of density 1
      float sourceScale = .7f, flicker = .7f; // a source's sphere over its radius; how unevenly it burns
      // Its temperatures on the emission's scale (colour and brightness), and
      // how much the hottest gas stands out.
      float glow = 1.15f, contrast = 2.2f;
      // How much of what burns behind them a large fire's flames hide, per
      // metre at their hottest (a fire that burns in cells of cellSize: none).
      float soot = 18;
      bool operator==(const Fire &) const = default;
    } fire;
    // Steam, mist and thin light smoke (VAPOUR): a third simulation, made when
    // the first comes.
    struct Vapour {
      bool enabled = true;
      float cellSize = .0625f;  // metres
      uint32_t maxBlocks = 1024; // Flow's sparse blocks
      float coolingRate = .8f, buoyancy = 2.2f, vorticity = 4, turbulence = 7, fade = .75f;
      float smoke = 1.8f, density = 3; // a source's, of density 1; extinction per metre
      float color[3] = {.86f, .88f, .9f};
      bool operator==(const Vapour &) const = default;
    } vapour;
    // What moves through smoke and fire pushes it: the scene's things, the
    // player, new explosions. 0: nothing does.
    float push = 1;
    // Explosions under water throw up a plume; fire that meets it goes out in steam.
    bool waterSteam = true;
    bool operator==(const PhysicsSettings &) const = default;
  };
  // The settings with what their quality stands for.
  PhysicsSettings withQuality(PhysicsSettings settings);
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
    // A mod's textures leave video memory (all but their low levels) once
    // nothing has drawn them for this long. 0: only when memory is short.
    uint32_t modTextureIdleSeconds = 0;
    // RTX Remix's rtx.enableReplacementAssets: what the mods replace and add
    // (meshes, materials, textures, lights) draws. Off, the game's own does, and
    // the mods stay loaded (usd::setModsEnabled).
    bool replacementAssets = true;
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
    PhysicsSettings physics;
    XrSettings xr;
    // Hidden textures
    std::vector<uint64_t> hideTextures;
    bool operator==(const Settings &) const = default;
  };
  using UnknownSettings = std::map<std::string, std::string>;
  // The tracer's options as they apply: no waves nor blood while FreeFlow
  // (PhysicsSettings::flowEnabled) is off.
  TraceOptions appliedTrace(const Settings &settings);
  enum class SetResult { Success, Unknown, Invalid };
  SetResult set(Settings &settings, std::string_view key, std::string_view value);
  // A NUMOS setting key (rtx.atmosphere.*).
  bool isAtmosphereKey(std::string_view key);
  // Whether a setting of this name exists (NUMOS's included).
  bool known(std::string_view key);
  bool validate(const Settings &settings, std::string &error);
  std::string serialize(const Settings &settings, const UnknownSettings &unknown = {});
  // Transactional: all output arguments stay untouched on failure.
  bool parse(std::string_view text, Settings &settings, UnknownSettings &unknown, std::vector<std::string> &warnings,
             std::string &error);
} // namespace remix::config

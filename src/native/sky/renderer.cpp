#include "sky/renderer.h"
#if defined(REMIX_METAL)
#include "metal/sky_bridge.h"
#else
#include "sky/bridge.h"
#endif
#include "runtime/sky_defaults.h"
#include "sky/passes.h"
#include "upscale/camera.h"
#include <numos/renderer.h>
#include <numos/settings.h>
#include <numos/shaders.h>
#include <numos/weather.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <iterator>
#include <string_view>
#include <utility>

namespace remix::sky {
  namespace {
    // The adapters' binding table (scripts/shaders/sky.py), one entry per Stage.
    const numos::PassBindingInfo adapterBindings[] = {
#define NUMOS_PASS_BINDING(slot, set, kind, dim, format, variable)                                                     \
  {slot, set, numos::BindingKind::kind, numos::BindingDim::dim, format, variable},
#include "sky/shaders/adapter_passes.inc"
    };
    const numos::PassInfo adapterPasses[] = {
#define NUMOS_PASS(name, file, hash, x, y, z, push, first, count)                                                      \
  {#name, file, hash, {x, y, z}, push, adapterBindings + first, count},
#include "sky/shaders/adapter_passes.inc"
    };
    static_assert(std::size(adapterPasses) == size_t(Stage::Count));

    constexpr uint32_t environmentWidth = 512, environmentHeight = 256;
    // A linear view depth at or beyond this is sky.
    constexpr float missDepth = 1e10f;

    struct EnvironmentPush {
      float localToWorld[3][4];
      uint32_t width, height, frameIndex, zUp;
    };
    struct CompositePush {
      uint32_t width, height, frameIndex, zUp;
      float missDepth, scale;
      uint32_t gameSky, flags; // flags bit 0: the frame's layers are bound (CompositeLayers)
    };
    // The cloud shadow box around the camera: 4 km across in 8 m texels, and
    // 512 m high in slices 1/3 of that apart (shadows change slowly with
    // height below the clouds).
    constexpr uint32_t cloudShadowSize = 512;
    constexpr float cloudShadowWidthMeters = 4096, cloudShadowHeightMeters = 512;
    struct CloudShadowPush {
      float origin[4], axisU[4], axisV[4], axisSlice[4];
      uint32_t size, slices, zUp, reserved;
    };
    struct RasterDepthPush {
      float inverseZ[4], inverseW[4];
      uint32_t width, height;
      float clearDepth, missDepth;
    };
    struct RasterCompositePush {
      uint32_t width, height, frameIndex, zUp;
      float missDepth, exposure;
      uint32_t gameSky, flags;
    };

    std::vector<Bridge::HostPass> hostPasses() {
      std::vector<Bridge::HostPass> passes;
      for (uint32_t i = 0; i < uint32_t(Stage::Count); ++i)
        passes.push_back({adapterPasses[i], shader(Stage(i))});
      return passes;
    }

    numos::Vector3 vector(const float *v) { return {v[0], v[1], v[2]}; }
    numos::vec3 shaderVector(const numos::Vector3 &v) { return {v.x, v.y, v.z}; }

    static_assert(config::skyLensCount == numos::kMaxLenses);

    numos::LensGeometry lensGeometry(const config::SkyLens &lens) {
      numos::LensGeometry geometry;
      geometry.eyepieceCenter = vector(lens.eyepieceCenter);
      geometry.eyepieceRadius = lens.eyepieceRadius;
      geometry.apertureAspect = lens.apertureAspect;
      geometry.axis = vector(lens.axis);
      geometry.right = vector(lens.right);
      geometry.up = vector(lens.up);
      geometry.objectiveCenter = vector(lens.objectiveCenter);
      geometry.magnification = lens.magnification;
      return geometry;
    }

    // The adapters that hold the haze: the legacy one, v3, v3 with its tables
    // bound and, where it lays clouds, with those and the cloud fog shortcut.
    // Any of v3's draws v3 with any settings; the richer ones are slower to
    // compile and quicker with the settings they are for.
    using HazeStages = std::array<Stage, 4>;
    constexpr HazeStages environmentStages = {Stage::environment, Stage::environment_v3, Stage::environment_v3_tables,
                                              Stage::environment_v3_tables};
    constexpr HazeStages compositeStages = {Stage::composite, Stage::composite_v3, Stage::composite_v3_tables,
                                            Stage::composite_v3_cloud_fog};
    constexpr HazeStages rasterCompositeStages = {Stage::raster_composite, Stage::raster_composite_v3,
                                                  Stage::raster_composite_v3_tables,
                                                  Stage::raster_composite_v3_cloud_fog};
    // The stage to draw with for haze variant `wanted` (passes.h hazeVariant):
    // its own, or another of the same haze that is `ready`. Count: none.
    template <typename Ready> Stage hazeStage(const HazeStages &stages, uint32_t wanted, Ready &&ready) {
      if (ready(stages[wanted]))
        return stages[wanted];
      for (uint32_t i = 1; wanted && i < stages.size(); ++i)
        if (ready(stages[i]))
          return stages[i];
      return Stage::Count;
    }
    uint32_t hostPass(Stage stage) { return numos::passCount() + uint32_t(stage); }

    // A world direction as NUMOS's elevation and azimuth (degrees): its Y-up
    // frame, as NUMOS turns its own lights back into the world, inverted.
    void skyAngles(const float *direction, bool zUp, bool flipUp, float &elevation, float &azimuth) {
      const float x = direction[0], z = zUp ? direction[1] : direction[2];
      const float y = (zUp ? direction[2] : direction[1]) * (flipUp ? -1.f : 1.f);
      const float length = std::max(std::sqrt(x * x + y * y + z * z), 1e-12f);
      constexpr float degrees = 57.29577951f;
      elevation = std::asin(std::clamp(y / length, -1.f, 1.f)) * degrees;
      azimuth = std::atan2(x, z) * degrees;
    }
  } // namespace

  struct Renderer::State {
    Bridge bridge;
    numos::Renderer numos;
    std::map<std::string, std::string> atmosphere;
    bool configured = false;
    // The game's control (remix_sky_ext.h) and what of it is applied.
    config::SkyControl control;
    bool game = true, timeOverride = false;
    std::vector<numos::FogVolume> volumes; // FrameInputs::fogVolumes
    uint64_t worldGeneration = 0;
    // The profile's settings with the game's time; the game's sun and moon go
    // over them for the world's up axis (lightsZUp) in `wanted`. NUMOS gets
    // what of it is compiled (drawableSettings).
    numos::Settings values, wanted;
    // The game's fog as the haze has it, eased over half a second.
    float fogExtinction = 0, fogColor[3] = {1, 1, 1};
    bool lightsOverride = false, lightsZUp = true;
    uint64_t lightsGeneration = 0;

    void applySettings() {
      auto applied = values;
      if (lightsOverride && control.sun) {
        // The game places the sun; the clock still turns the stars.
        applied.timeCycleEnable = false;
        skyAngles(control.sunDirection, zUp, applied.flipUpAxis, applied.sunElevation, applied.sunRotation);
      }
      if (lightsOverride && control.moon) {
        applied.realMoonEnabled = false;
        auto &moon = applied.moons[0];
        moon.enabled = true;
        moon.phase = control.moonPhase;
        skyAngles(control.moonDirection, zUp, applied.flipUpAxis, moon.elevation, moon.rotation);
      }
#if defined(REMIX_METAL)
      // The Metal tracer takes neither its fog nor its sunlight from the v3 haze.
      applied.hazeMode = 0;
#endif
      // Without what the device's limits do not hold.
      if (!drawableSettings(
              applied, [&](uint32_t pass) { return !runs(pass) || bridge.fits(pass); },
              [&](bool v3) {
                const uint32_t variant = v3 ? std::max(hazeVariant(applied), 1u) : 0;
                return bridge.fits(hostPass(environmentStages[variant])) &&
                       bridge.fits(hostPass(compositeStages[variant]));
              },
              wanted))
        wanted = applied;
      if (values.hazeMode == 1 && wanted.hazeMode == 0)
        config::dropHazeDefaults(atmosphere, wanted);
      lightsZUp = zUp;
    }
    uint64_t timeGeneration = 0, weatherGeneration = 0, lightningGeneration = 0;
    numos::WeatherBlender weather;
    bool weatherActive = false, weatherWanted = false;
    float weatherElapsed = 0, weatherDuration = 0;
    config::SkyState state;
    numos::GpuHandle environment = 0, environmentFog = 0, cloudShadow = 0, missDepth = 0, depthImport = 0,
                     sceneImport = 0;
    // The raster renderer's linear depth and composite images.
    numos::GpuHandle rasterDepth = 0, rasterAddition = 0, rasterTransmittance = 0;
    uint32_t rasterWidth = 0, rasterHeight = 0;
    ImageView depthView{};
    AccelerationStructure scene{};
    uint32_t renderWidth = 0, renderHeight = 0, missWidth = 0, missHeight = 0;
    uint32_t frameIndex = 0, lastCut = 0;
    numos::Camera camera{};
    bool zUp = true, clouds = false, rayQuery = true;
    bool v3 = false, submerged = false; // of the last recorded frame
    Stage composite = Stage::Count;     // and the adapter that composites it
    std::chrono::steady_clock::time_point last{};
    bool begun = false;
    // The magnifier lenses of the last recorded frame, by slot, and this
    // frame's as the composites read them (NUMOS's own table, its current half).
    struct Lens {
      bool active = false;
      uint64_t cutGeneration = 0;
      numos::LensGeometry geometry;
    } lenses[numos::kMaxLenses];
    numos::CloudLensArgs lensArgs{};
    State(PhysicalDevice physical, Device device) : bridge(physical, device, hostPasses()) {}

    // Without ray queries NUMOS runs none of its passes that trace.
    bool runs(uint32_t pass) const { return rayQuery || !tracesScene(pass); }

    // Dispatches an adapter, binding NUMOS outputs and the host's resources by
    // the shader variables' names.
    void dispatch(Stage stage, const std::map<std::string_view, numos::Binding> &named, const void *push,
                  uint32_t pushSize, uint32_t groupsX, uint32_t groupsY) {
      const auto &info = adapterPasses[size_t(stage)];
      std::vector<numos::Binding> bindings(info.bindingCount);
      for (uint32_t i = 0; i < info.bindingCount; ++i) {
        if (auto found = named.find(info.bindings[i].shaderVariable); found != named.end())
          bindings[i] = found->second;
        bindings[i].slot = info.bindings[i].slot;
        bindings[i].kind = info.bindings[i].kind;
      }
      bridge.dispatch({.pass = numos::passCount() + uint32_t(stage),
                       .bindings = bindings.data(),
                       .bindingCount = uint32_t(bindings.size()),
                       .pushConstants = push,
                       .pushConstantSize = pushSize,
                       .groupsX = groupsX,
                       .groupsY = groupsY});
    }

    std::map<std::string_view, numos::Binding> outputs() {
      const auto &out = numos.outputs();
      const auto texture = [](numos::GpuHandle handle) { return numos::Binding{.resource = handle}; };
      const auto args = bridge.uploadConstants(&out.args, sizeof(out.args));
      return {{"AtmosphereTransmittanceLut", texture(out.transmittanceLut)},
              {"AtmosphereMultiscatteringLut", texture(out.multiscatteringLut)},
              {"AtmosphereSkyViewLut", texture(out.skyViewLut)},
              {"AtmosphereSkyViewSampler", texture(out.skyViewSampler)},
              {"AtmosphereCloudSkyTransmittanceLut", texture(out.cloudSkyTransmittanceLut)},
              {"AtmosphereCloudShadowMap", texture(out.cloudShadowMap)},
              {"AtmosphereCloudNoise3DSampler", texture(out.cloudNoiseSampler)},
              {"AtmosphereCloudSecondaryLut", texture(out.cloudSecondaryLut)},
              {"NightSkyStarCells", texture(out.nightSkyStarCells)},
              {"NightSkyStars", texture(out.nightSkyStars)},
              {"NightSkyMilkyWay", texture(out.nightSkyMilkyWay)},
              {"NightSkyStarlightLow", texture(out.nightSkyStarlightLow)},
              {"NightSkyMoon", texture(out.nightSkyMoon)},
              {"atmosphereArgs", {.resource = args.buffer, .offset = args.offset, .size = args.size}}};
    }

    // What the v3 haze's composites read besides; a stand-in is bound where
    // NUMOS gives none this frame, whose settings then keep it unread.
    void addHaze(std::map<std::string_view, numos::Binding> &named) {
      if (!v3)
        return;
      const auto &out = numos.outputs();
      named["hazeReference"] = {.resource = out.hazeReference};
      named["hazeFarSun"] = {.resource = out.hazeFarSun};
      named["hazeShapingAtlas"] = {.resource = out.hazeShapingAtlas};
      named["hazeShapingSampler"] = {.resource = out.hazeShapingSampler};
      named["hazeVolumes"] = {.resource = out.hazeVolumes};
      named["hazeVolumeMask"] = {.resource = out.hazeVolumeMask};
      named["environmentFog"] = {.resource = environmentFog};
      named["AtmosphereFogLightTable"] = {.resource = out.hazeFogLightTable};
      named["AtmosphereHazeRollNoise"] = {.resource = out.hazeRollNoise};
      named["AtmosphereHazeSkyFogLut"] = {.resource = out.hazeSkyFogLut};
    }

    // The composites' lens table.
    numos::Binding lensBinding() {
      const auto region = bridge.uploadConstants(&lensArgs, sizeof(lensArgs));
      return {.resource = region.buffer, .offset = region.offset, .size = region.size};
    }
  };

  Renderer::Renderer(PhysicalDevice physical, Device device, bool rayQuery)
      : m(std::make_unique<State>(physical, device)) {
    m->rayQuery = rayQuery;
    // NUMOS copies the night sky and streams it to the GPU over the next frames.
    std::vector<uint8_t> data[4];
    for (size_t i = 0; i < std::size(data); ++i)
      data[i] = nightSkyAsset(i);
    m->numos.setNightSkyAssets({.stars = data[0].data(),
                                .starsSize = data[0].size(),
                                .milkyWay = data[1].data(),
                                .milkyWaySize = data[1].size(),
                                .starlightLow = data[2].data(),
                                .starlightLowSize = data[2].size(),
                                .moon = data[3].data(),
                                .moonSize = data[3].size()});
  }

  Renderer::~Renderer() {
    // The device is idle: NUMOS's resources go through the bridge's deferral
    // and are freed with it.
    m->numos.releaseGpuResources(m->bridge);
  }

  void Renderer::selectFrame(uint32_t slot) { m->bridge.selectFrame(slot); }

  void Renderer::setSettings(const config::SkySettings &settings, const config::SkyControl &control) {
    m->game = !settings.ignoreGameControl;
    m->control = control;
    // The game's time of day replaces the profile's; a new one moves the
    // running clock (timeCycleEnable) to it.
    const bool time = m->game && control.time;
    const bool lights = m->game && (control.sun || control.moon);
    if (m->configured && settings.atmosphere == m->atmosphere && time == m->timeOverride &&
        (!time || control.timeGeneration == m->timeGeneration) && lights == m->lightsOverride &&
        (!lights || control.lightsGeneration == m->lightsGeneration))
      return;
    m->atmosphere = settings.atmosphere;
    auto values = config::skyValues(m->atmosphere);
    if (time) {
      values.timeOfDayHours = std::clamp(control.timeOfDayHours, 0.f, 24.f);
      if (control.dayOfYear > 0)
        values.dayOfYear = std::clamp(control.dayOfYear, 1, 365);
      values.timeCycleEnable = control.dayLengthMinutes > 0;
      if (values.timeCycleEnable)
        values.dayLengthMinutes = std::max(control.dayLengthMinutes, .01f);
    }
    m->values = values;
    m->lightsOverride = lights;
    m->lightsGeneration = control.lightsGeneration;
    m->applySettings();
    m->timeOverride = time;
    m->timeGeneration = control.timeGeneration;
    m->configured = true;
  }

  bool Renderer::record(CommandBuffer command, const FrameDescription &frame) {
    m->begun = false;
    if (frame.upAxis > 2 || frame.upAxis == 0) {
      m_status = "The sky needs a Y-up or Z-up world (Lighting: volumetric up axis).";
      return false;
    }
    const bool zUp = frame.upAxis == 2;
    if (m->lightsOverride && zUp != m->lightsZUp) {
      m->zUp = zUp;
      m->applySettings();
    }
    // Only what the settings can dispatch is compiled: NUMOS's passes, and the
    // composite of the backend that draws.
    const auto &composites = frame.raster ? rasterCompositeStages : compositeStages;
    const uint32_t variant = hazeVariant(m->wanted);
    const auto needed = [&](uint32_t pass) {
      if (pass < numos::passCount())
        return m->runs(pass) && passNeeded(numos::PassId(pass), m->wanted);
      const auto stage = Stage(pass - numos::passCount());
      return stage == environmentStages[variant] || stage == composites[variant] || stage == Stage::cloud_shadow ||
             (stage == Stage::raster_depth && frame.raster);
    };
    const auto compiled = [&](Stage stage) { return m->bridge.compiled(hostPass(stage)); };
    uint32_t ready = 0, total = 0;
    m->bridge.preparePipelines(needed, ready, total);
    numos::Settings drawn;
    // The last answer below is for the haze that is drawn.
    Stage environment = Stage::Count;
    if (!compiled(Stage::cloud_shadow) || (frame.raster && !compiled(Stage::raster_depth)) ||
        !drawableSettings(
            m->wanted, [&](uint32_t pass) { return !m->runs(pass) || m->bridge.compiled(pass); },
            [&](bool v3) {
              const uint32_t wanted = v3 ? std::max(variant, 1u) : 0;
              environment = hazeStage(environmentStages, wanted, compiled);
              m->composite = hazeStage(composites, wanted, compiled);
              return environment != Stage::Count && m->composite != Stage::Count;
            },
            drawn)) {
      m_status = "Compiling sky shaders (" + std::to_string(ready) + " of " + std::to_string(total) + ")";
      return false;
    }
    if (m->wanted.hazeMode == 1 && drawn.hazeMode == 0)
      config::dropHazeDefaults(m->atmosphere, drawn);
    m->numos.setSettings(drawn);
    m->v3 = drawn.hazeMode != 0;
    m->submerged = frame.submerged;
    m_status.clear();
    const auto now = std::chrono::steady_clock::now();
    const float delta = m->frameIndex ? std::chrono::duration<float>(now - m->last).count() : 0.f;
    m->last = now;

    numos::FrameInputs inputs;
    inputs.frameIndex = ++m->frameIndex;
    inputs.deltaSeconds = std::clamp(delta, 0.f, .25f);
    inputs.cameraCut = frame.cameraCut || inputs.frameIndex == 1;
    if (inputs.cameraCut)
      m->lastCut = inputs.frameIndex;
    inputs.lastCameraCutFrame = m->lastCut;
    const auto range = upscale::depthRange(frame.projection);
    const bool rightHanded = frame.projection[11] < 0;
    const float width = float(std::max(frame.renderWidth, 1u)), height = float(std::max(frame.renderHeight, 1u));
    // NUMOS's clip space has +y up the screen (Remix's); the renderer's is Vulkan's, +y down.
    const auto flipY = [](scene::Matrix matrix) {
      for (int column = 0; column < 4; ++column)
        matrix[column * 4 + 1] = -matrix[column * 4 + 1];
      return matrix;
    };
    const auto projection = flipY(frame.projection), previousProjection = flipY(frame.previousProjection);
    // NUMOS's jitter is a clip-space translation after the projection, so a
    // pixel sees the direction projected to its centre minus the jitter. The
    // tracer's pixel samples its centre plus the jitter, y down.
    inputs.camera =
        numos::makeCamera(frame.view.data(), projection.data(), frame.previousView.data(), previousProjection.data(),
                          -2 * frame.jitter[0] / width, 2 * frame.jitter[1] / height, frame.renderWidth,
                          frame.renderHeight, range.nearPlane, rightHanded);
    const auto viewToWorld = scene::inverse(frame.view), projectionToView = scene::inverse(projection);
    std::copy_n(viewToWorld.data(), 16, inputs.viewToWorld);
    std::copy_n(projectionToView.data(), 16, inputs.projectionToView);
    inputs.cameraPosition = inputs.cameraPositionGame = vector(viewToWorld.data() + 12);
    // The view's forward axis in the world: +z for a left-handed view, -z for a right-handed one.
    const float sign = rightHanded ? -1.f : 1.f;
    numos::Vector3 forward{sign * viewToWorld[8], sign * viewToWorld[9], sign * viewToWorld[10]};
    const float length =
        std::max(std::sqrt(forward.x * forward.x + forward.y * forward.y + forward.z * forward.z), 1e-6f);
    inputs.cameraForward = {forward.x / length, forward.y / length, forward.z / length};
    inputs.zUp = zUp;
    inputs.hostUnitsPerMeter = 1.f / std::max(frame.metersPerUnit, 1e-6f);
    inputs.renderWidth = frame.renderWidth;
    inputs.renderHeight = frame.renderHeight;
    inputs.outputWidth = frame.outputWidth;
    inputs.outputHeight = frame.outputHeight;
    if (frame.scene != m->scene) {
      if (m->sceneImport)
        m->bridge.forget(m->sceneImport);
      m->sceneImport = frame.scene ? m->bridge.importAccelerationStructure(frame.scene) : 0;
      m->scene = frame.scene;
    }
    inputs.opaqueTlas = m->sceneImport;
    // Every shader here reads the haze volume through NUMOS's helpers.
    inputs.hostReadsSunLobe = true;
    {
      const float ease = inputs.cameraCut ? 1.f : 1 - std::exp(-inputs.deltaSeconds / .5f);
      const float target = std::isfinite(frame.fogExtinction) ? std::max(frame.fogExtinction, 0.f) : 0.f;
      // Fog that starts from nothing has its colour from the first frame.
      const float tint = m->fogExtinction > 0 ? ease : 1.f;
      for (int c = 0; target > 0 && c < 3; ++c)
        m->fogColor[c] += (std::clamp(frame.fogColor[c], 0.f, 1.f) - m->fogColor[c]) * tint;
      m->fogExtinction += (target - m->fogExtinction) * ease;
      // Gone once it is thinner than a visibility of 100 km.
      if (target == 0 && m->fogExtinction * inputs.hostUnitsPerMeter * 1e5f < 3.912f)
        m->fogExtinction = 0;
      if (m->fogExtinction > 0)
        inputs.hostFogVisibilityWorldUnits = 3.912f / m->fogExtinction; // 2 % contrast
      inputs.hostFogColor = vector(m->fogColor);
    }
    // Where the camera is, and the scene's own fog. (The blend of a volume has
    // NUMOS's order: add, subtract, replace.)
    inputs.interior = m->control.interior;
    inputs.sealed = m->control.sealed;
    inputs.worldChanged = std::exchange(m->worldGeneration, m->control.worldGeneration) != m->control.worldGeneration;
    m->volumes.clear();
    if (m->v3)
      for (const auto &set : m->control.fogVolumes) {
        // NUMOS scales the lamps by its pre-exposure itself but takes a
        // volume's own light as already scaled: by the last frame's.
        const float physical = m->numos.outputs().radianceScale / std::max(frame.radianceScale, 1e-30f);
        const auto light = [&](const float *v) {
          return numos::Vector3{v[0] * physical, v[1] * physical, v[2] * physical};
        };
        m->volumes.push_back({.center = vector(set.center),
                              .halfAxisX = vector(set.halfAxes[0]),
                              .halfAxisY = vector(set.halfAxes[1]),
                              .halfAxisZ = vector(set.halfAxes[2]),
                              .shape = set.ellipsoid ? numos::FogVolume::Ellipsoid : numos::FogVolume::Box,
                              .blend = set.blend,
                              .softness = set.softness,
                              .visibilityMeters = set.visibilityMeters,
                              .subtractShare = set.subtractShare,
                              .albedo = vector(set.albedo),
                              .anisotropy = set.anisotropy,
                              .emission = light(set.emission),
                              .ambient = light(set.ambient)});
      }
    inputs.fogVolumes = m->volumes.data();
    inputs.fogVolumeCount = uint32_t(m->volumes.size());

    // The game's weather eases in from the weather in force; cleared, it
    // eases back to the profile's and then lets go.
    const auto &control = m->control;
    const bool wantWeather = m->game && control.weather;
    if (wantWeather != m->weatherWanted || (wantWeather && control.weatherGeneration != m->weatherGeneration)) {
      const auto &base = m->numos.settings();
      auto target = numos::weatherFromSettings(base);
      numos::WeatherPreset preset;
      if (wantWeather && !control.preset.empty() && numos::weatherPresetFromName(control.preset.c_str(), preset))
        target = numos::weatherPreset(preset, base);
      size_t count = 0;
      const auto *fields = numos::weatherFields(count);
      for (size_t i = 0; wantWeather && i < count; ++i)
        if (const auto found = control.fields.find(fields[i].name); found != control.fields.end())
          target.*fields[i].member = found->second;
      if (!m->weatherActive)
        m->weather = numos::WeatherBlender(numos::weatherFromSettings(base));
      m->weather.setTarget(target, control.transitionSeconds);
      m->weatherActive = true;
      m->weatherWanted = wantWeather;
      m->weatherGeneration = control.weatherGeneration;
      m->weatherElapsed = 0;
      m->weatherDuration = std::max(control.transitionSeconds, 0.f);
    }
    if (m->weatherActive) {
      m->weather.update(inputs.deltaSeconds);
      m->weatherElapsed += inputs.deltaSeconds;
      inputs.weather = &m->weather.current();
      if (!m->weatherWanted && !m->weather.transitioning())
        m->weatherActive = false;
    }
    if (control.lightningGeneration != m->lightningGeneration) {
      m->lightningGeneration = control.lightningGeneration;
      inputs.lightningStrike = m->game;
      inputs.lightningStrikeAtPosition = control.lightningAtPosition;
      inputs.lightningStrikePosition = {control.lightningPosition[0], control.lightningPosition[1],
                                        control.lightningPosition[2]};
    }

    // The game's lenses. A slot keeps its history while the same lens stays
    // in it; a lens that left is still the previous frame's for this one.
    m->lensArgs = {};
    for (uint32_t slot = 0; slot < numos::kMaxLenses; ++slot) {
      const auto &set = control.lenses[slot];
      auto &lens = inputs.lenses[slot];
      auto &previous = m->lenses[slot];
      lens.active = set.active;
      lens.previousActive = previous.active;
      lens.previous = previous.geometry;
      if (set.active) {
        lens.current = lensGeometry(set);
        lens.historyValid = previous.active && previous.cutGeneration == set.cutGeneration;
        m->lensArgs.lensMask |= 1u << slot;
        auto &shader = m->lensArgs.lenses[slot];
        shader.eyepieceCenter = shaderVector(lens.current.eyepieceCenter);
        shader.eyepieceRadius = lens.current.eyepieceRadius;
        shader.axis = shaderVector(lens.current.axis);
        shader.magnification = lens.current.magnification;
        shader.right = shaderVector(lens.current.right);
        shader.apertureAspect = lens.current.apertureAspect;
        shader.up = shaderVector(lens.current.up);
        shader.objectiveCenter = shaderVector(lens.current.objectiveCenter);
      }
      previous = {set.active, set.cutGeneration, lens.current};
    }

    m->bridge.begin(command);
    m->numos.beginFrame(m->bridge, inputs);
    m->begun = true;
    m->clouds = false;
    m->camera = inputs.camera;
    m->zUp = zUp;
    m->renderWidth = frame.renderWidth;
    m->renderHeight = frame.renderHeight;
    if (!m->environment)
      m->environment = m->bridge.createTexture({.type = numos::TextureType::Tex2D,
                                                .format = numos::Format::RGBA16Float,
                                                .width = environmentWidth,
                                                .height = environmentHeight,
                                                .debugName = "NUMOS environment"});
    // The map's frame is Y up; a Z-up world maps (x, y, z) to (x, z, -y).
    const float zUpRows[3][3] = {{1, 0, 0}, {0, 0, 1}, {0, -1, 0}};
    const float yUpRows[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    const auto &rows = zUp ? zUpRows : yUpRows;
    EnvironmentPush push{
        .width = environmentWidth, .height = environmentHeight, .frameIndex = m->frameIndex, .zUp = zUp};
    for (int r = 0; r < 3; ++r)
      for (int c = 0; c < 3; ++c) {
        m_domeTransform[r][c] = rows[r][c];
        push.localToWorld[r][c] = rows[c][r];
      }
    if (m->v3 && !m->environmentFog)
      m->environmentFog = m->bridge.createTexture({.type = numos::TextureType::Tex2D,
                                                   .format = numos::Format::RGBA16Float,
                                                   .width = environmentWidth,
                                                   .height = environmentHeight,
                                                   .debugName = "NUMOS environment fog"});
    m->bridge.barrier();
    auto named = m->outputs();
    named["environment"] = {.resource = m->environment};
    named["environmentFog"] = {.resource = m->environmentFog};
    named["AtmosphereFogLightTable"] = {.resource = m->numos.outputs().hazeFogLightTable};
    m->dispatch(environment, named, &push, sizeof(push), (environmentWidth + 7) / 8, (environmentHeight + 7) / 8);

    if (!m->cloudShadow)
      m->cloudShadow = m->bridge.createTexture({.type = numos::TextureType::Tex2D,
                                                .format = numos::Format::R16Float,
                                                .width = cloudShadowSize * cloudShadowSlices,
                                                .height = cloudShadowSize,
                                                .debugName = "NUMOS cloud shadow"});
    // The box's horizontal axes and up axis in the world, its corner snapped
    // to whole texels so the shadows hold still as the camera moves.
    const float unitsPerMeter = inputs.hostUnitsPerMeter;
    const float boxWidth = cloudShadowWidthMeters * unitsPerMeter, boxHeight = cloudShadowHeightMeters * unitsPerMeter;
    const float texel = boxWidth / cloudShadowSize, step = boxHeight / (cloudShadowSlices - 1);
    const float axes[3][3] = {{1, 0, 0}, {0, float(zUp), float(!zUp)}, {0, float(!zUp), float(zUp)}};
    const float eye[3] = {inputs.cameraPosition.x, inputs.cameraPosition.y, inputs.cameraPosition.z};
    const auto along = [&](int axis) {
      return axes[axis][0] * eye[0] + axes[axis][1] * eye[1] + axes[axis][2] * eye[2];
    };
    const float corner[3] = {std::floor((along(0) - boxWidth / 2) / texel) * texel,
                             std::floor((along(1) - boxWidth / 2) / texel) * texel,
                             std::floor((along(2) - boxHeight / 2) / step) * step};
    const float extent[3] = {boxWidth, boxWidth, boxHeight};
    CloudShadowPush shadowPush{.size = cloudShadowSize, .slices = cloudShadowSlices, .zUp = zUp};
    float *pushAxes[3] = {shadowPush.axisU, shadowPush.axisV, shadowPush.axisSlice};
    for (int a = 0; a < 3; ++a) {
      for (int c = 0; c < 3; ++c) {
        shadowPush.origin[c] += axes[a][c] * corner[a];
        pushAxes[a][c] = axes[a][c] * extent[a];
        m_cloudShadowTransform[a][c] = axes[a][c] / extent[a];
      }
      m_cloudShadowTransform[a][3] = -corner[a] / extent[a];
    }
    named.erase("environment");
    named.erase("environmentFog");
    named["cloudShadow"] = {.resource = m->cloudShadow};
    m->dispatch(Stage::cloud_shadow, named, &shadowPush, sizeof(shadowPush),
                (cloudShadowSize * cloudShadowSlices + 7) / 8, (cloudShadowSize + 7) / 8);
    m->bridge.end();

    const auto &out = m->numos.outputs();
    const float scale = 1.f / std::max(out.radianceScale, 1e-30f);
    m_environmentScale = scale;
    // The scene has one distant light: the brightest of NUMOS's sun, moons and
    // lightning, by illuminance (radiance over the disc's solid angle). A
    // strike kilometres away lights the scene as a disc of its sphere's
    // radiance and angular size would.
    m_sun = {};
    float brightest = 0;
    uint32_t kind = 0;
    for (uint32_t index = 0; index < std::size(out.lights); ++index) {
      const auto &light = out.lights[index];
      if (!light.active)
        continue;
      Sun candidate{.active = true, .cloudShadowed = light.cloudShadowed};
      float halfAngle = light.halfAngle;
      numos::Vector3 direction = light.direction;
      if (light.type == numos::EmittedLight::Type::Sphere) {
        const numos::Vector3 offset{inputs.cameraPosition.x - light.position.x,
                                    inputs.cameraPosition.y - light.position.y,
                                    inputs.cameraPosition.z - light.position.z};
        const float distance = std::sqrt(offset.x * offset.x + offset.y * offset.y + offset.z * offset.z);
        if (distance <= light.radius)
          continue;
        direction = {offset.x / distance, offset.y / distance, offset.z / distance};
        halfAngle = std::asin(light.radius / distance);
      }
      candidate.direction[0] = direction.x;
      candidate.direction[1] = direction.y;
      candidate.direction[2] = direction.z;
      candidate.radiance[0] = light.radiance.x * scale;
      candidate.radiance[1] = light.radiance.y * scale;
      candidate.radiance[2] = light.radiance.z * scale;
      candidate.angularDiameterDegrees = halfAngle * 2 * 57.2957795f;
      const float sine = std::sin(halfAngle);
      const float illuminance =
          (.2126f * candidate.radiance[0] + .7152f * candidate.radiance[1] + .0722f * candidate.radiance[2]) * sine *
          sine;
      if (illuminance > brightest) {
        brightest = illuminance;
        m_sun = candidate;
        kind = index == numos::FrameOutputs::kSunLight ? 1 : index == numos::FrameOutputs::kLightningLight ? 3 : 2;
      }
    }

    auto &state = m->state;
    state.active = true;
    state.light = kind;
    std::copy_n(m_sun.direction, 3, state.lightDirection);
    state.timeOfDayHours = m->numos.simulationState().timeOfDayHours;
    state.weatherTransition =
        m->weatherActive && m->weatherDuration > 0 ? std::min(m->weatherElapsed / m->weatherDuration, 1.f) : 1.f;
    state.cloudCoverage = inputs.weather ? inputs.weather->cloudCoverageMean : m->numos.settings().cloudCoverageMean;
    state.preset = m->weatherWanted ? control.preset : std::string();
    // Rain falls from the stormy presets unless the game says otherwise.
    float precipitation = 0;
    if (m->weatherWanted && control.precipitation >= 0)
      precipitation = control.precipitation;
    else if (numos::WeatherPreset preset;
             m->weatherWanted && numos::weatherPresetFromName(control.preset.c_str(), preset))
      precipitation = preset == numos::WeatherPreset::Storm     ? 1.f
                      : preset == numos::WeatherPreset::Drizzle ? .35f
                                                                : 0.f;
    state.precipitation = precipitation;
    return true;
  }

  void Renderer::recordPostDepth(CommandBuffer command, Image depthImage, ImageView depthView) {
    if (!m->begun)
      return;
    m->begun = false;
    m->bridge.begin(command);
    if (depthView != m->depthView) {
      if (m->depthImport)
        m->bridge.forget(m->depthImport);
      m->depthImport =
          depthView ? m->bridge.importTexture(
                          depthImage, depthView,
                          {.format = numos::Format::R32Float, .width = m->renderWidth, .height = m->renderHeight})
                    : 0;
      m->depthView = depthView;
    }
    auto depth = m->depthImport;
    if (!depth) {
      // Without the tracer's depth every pixel is sky.
      if (m->missDepth && (m->missWidth != m->renderWidth || m->missHeight != m->renderHeight)) {
        m->bridge.destroy(m->missDepth);
        m->missDepth = 0;
      }
      if (!m->missDepth) {
        m->missDepth = m->bridge.createTexture(
            {.format = numos::Format::R32Float, .width = m->renderWidth, .height = m->renderHeight});
        const float sky[4] = {missDepth, missDepth, missDepth, missDepth};
        m->bridge.clearTexture(m->missDepth, sky);
        m->missWidth = m->renderWidth;
        m->missHeight = m->renderHeight;
      }
      depth = m->missDepth;
    }
    m->numos.dispatchPostDepth(m->bridge, depth, missDepth);
    m->bridge.end();
    m->clouds = true;
  }

  void Renderer::recordComposite(CommandBuffer command, Image colorImage, ImageView colorView, Image depthImage,
                                 ImageView depthView, float scale, config::SkySettings::GameSky gameSky,
                                 const CompositeLayers &layers) {
    if (!m->clouds || !colorView || !depthView)
      return;
    m->clouds = false;
    m->bridge.begin(command);
    const numos::TextureDesc colorDesc{
        .format = numos::Format::RGBA16Float, .width = m->renderWidth, .height = m->renderHeight};
    const auto color = m->bridge.importTexture(colorImage, colorView, colorDesc);
    // The sheets' transmittance and the sky they were composed over (both
    // the colour's format and size), or neither.
    const bool layered = layers.transmittanceView && layers.backgroundView;
    const auto transmittance =
        layered ? m->bridge.importTexture(layers.transmittanceImage, layers.transmittanceView, colorDesc) : 0;
    const auto background =
        layered ? m->bridge.importTexture(layers.backgroundImage, layers.backgroundView, colorDesc) : 0;
    const bool screenSky = layers.screenPositionView;
    const auto screenPosition =
        screenSky ? m->bridge.importTexture(
                        layers.screenPositionImage, layers.screenPositionView,
                        {.format = numos::Format::RGBA32Float, .width = m->renderWidth, .height = m->renderHeight})
                  : 0;
    const auto depth =
        m->depthView == depthView
            ? m->depthImport
            : m->bridge.importTexture(
                  depthImage, depthView,
                  {.format = numos::Format::R32Float, .width = m->renderWidth, .height = m->renderHeight});
    const auto &out = m->numos.outputs();
    auto named = m->outputs();
    const auto camera = m->bridge.uploadConstants(&m->camera, sizeof(m->camera));
    const auto texture = [](numos::GpuHandle handle) { return numos::Binding{.resource = handle}; };
    named["camera"] = {.resource = camera.buffer, .offset = camera.offset, .size = camera.size};
    named["cloudLens"] = m->lensBinding();
    named["cloudRender"] = texture(out.cloudRender);
    named["cloudDepth"] = texture(out.cloudDepth);
    named["apNearScatter"] = texture(out.apNearScatter);
    named["apTileDepth"] = texture(out.apTileDepth);
    named["apFarScatter"] = texture(out.apFarScatter);
    named["apFarTransmittance"] = texture(out.apFarTransmittance);
    named["apFroxelAux"] = texture(out.apFroxelAux);
    named["apLights"] = texture(out.apLights);
    named["apLightClusters"] = texture(out.apLightClusters);
    named["apSampler"] = texture(out.linearClampSampler);
    named["linearViewZ"] = texture(depth);
    named["color"] = texture(color);
    m->addHaze(named);
    named["screenPosition"] = texture(screenSky ? screenPosition : out.skyViewLut);
    if (layered) {
      named["sheetTransmittance"] = texture(transmittance);
      named["background"] = texture(background);
    }
    const CompositePush push{.width = m->renderWidth,
                             .height = m->renderHeight,
                             .frameIndex = m->frameIndex,
                             .zUp = m->zUp,
                             .missDepth = missDepth,
                             .scale = scale,
                             .gameSky = uint32_t(gameSky),
                             .flags = (layered ? 1u : 0u) | (screenSky ? 2u : 0u) | (m->submerged ? 4u : 0u)};
    m->dispatch(m->composite, named, &push, sizeof(push), (m->renderWidth + 7) / 8, (m->renderHeight + 7) / 8);
    m->bridge.end();
    m->bridge.forget(color);
    if (layered) {
      m->bridge.forget(transmittance);
      m->bridge.forget(background);
    }
    if (screenSky)
      m->bridge.forget(screenPosition);
    if (depth != m->depthImport)
      m->bridge.forget(depth);
  }

  const config::SkyState &Renderer::state() const { return m->state; }

  bool Renderer::hazeFillsAir() const {
    const auto &args = m->numos.outputs().args;
    return m->v3 && args.apHazeMode != 0 && args.apFroxelSizeX != 0;
  }

  FogShadow Renderer::sunFogShadow() const {
    return hazeFillsAir() && m_sun.active ? fogShadow(m->numos.outputs().args, m_sun.direction, m->zUp) : FogShadow{};
  }

  void Renderer::recordRasterPostDepth(CommandBuffer command, Image depthImage, ImageView depthView,
                                       const scene::Matrix &projection, float clearDepth) {
    if (!m->begun)
      return;
    m->begun = false;
    m->bridge.begin(command);
    if (m->rasterWidth != m->renderWidth || m->rasterHeight != m->renderHeight) {
      for (auto *texture : {&m->rasterDepth, &m->rasterAddition, &m->rasterTransmittance})
        if (*texture)
          m->bridge.destroy(std::exchange(*texture, 0));
      m->rasterWidth = m->renderWidth;
      m->rasterHeight = m->renderHeight;
    }
    const auto create = [&](numos::Format format, const char *name) {
      return m->bridge.createTexture(
          {.format = format, .width = m->renderWidth, .height = m->renderHeight, .debugName = name});
    };
    if (!m->rasterDepth) {
      m->rasterDepth = create(numos::Format::R32Float, "NUMOS raster depth");
      m->rasterAddition = create(numos::Format::RGBA16Float, "NUMOS raster addition");
      m->rasterTransmittance = create(numos::Format::RGBA16Float, "NUMOS raster transmittance");
    }
    const auto depth = m->bridge.importTexture(
        depthImage, depthView, {.format = numos::Format::R32Float, .width = m->renderWidth, .height = m->renderHeight});
    // The inverse projection's z and w rows (column-major).
    const auto inverse = scene::inverse(projection);
    RasterDepthPush push{
        .width = m->renderWidth, .height = m->renderHeight, .clearDepth = clearDepth, .missDepth = missDepth};
    for (int c = 0; c < 4; ++c) {
      push.inverseZ[c] = inverse[c * 4 + 2];
      push.inverseW[c] = inverse[c * 4 + 3];
    }
    m->dispatch(Stage::raster_depth, {{"depth", {.resource = depth}}, {"linearViewZ", {.resource = m->rasterDepth}}},
                &push, sizeof(push), (m->renderWidth + 7) / 8, (m->renderHeight + 7) / 8);
    m->bridge.barrier();
    m->numos.dispatchPostDepth(m->bridge, m->rasterDepth, missDepth);
    m->bridge.end();
    m->bridge.forget(depth);
    m->clouds = true;
  }

  bool Renderer::recordRasterComposite(CommandBuffer command, float exposure, config::SkySettings::GameSky gameSky) {
    if (!m->clouds || !m->rasterDepth)
      return false;
    m->clouds = false;
    m->bridge.begin(command);
    const auto &out = m->numos.outputs();
    auto named = m->outputs();
    const auto camera = m->bridge.uploadConstants(&m->camera, sizeof(m->camera));
    const auto texture = [](numos::GpuHandle handle) { return numos::Binding{.resource = handle}; };
    named["camera"] = {.resource = camera.buffer, .offset = camera.offset, .size = camera.size};
    named["cloudLens"] = m->lensBinding();
    named["cloudRender"] = texture(out.cloudRender);
    named["cloudDepth"] = texture(out.cloudDepth);
    named["apNearScatter"] = texture(out.apNearScatter);
    named["apTileDepth"] = texture(out.apTileDepth);
    named["apFarScatter"] = texture(out.apFarScatter);
    named["apFarTransmittance"] = texture(out.apFarTransmittance);
    named["apFroxelAux"] = texture(out.apFroxelAux);
    named["apLights"] = texture(out.apLights);
    named["apLightClusters"] = texture(out.apLightClusters);
    named["apSampler"] = texture(out.linearClampSampler);
    named["linearViewZ"] = texture(m->rasterDepth);
    named["addition"] = texture(m->rasterAddition);
    m->addHaze(named);
    named["transmittance"] = texture(m->rasterTransmittance);
    const RasterCompositePush push{.width = m->renderWidth,
                                   .height = m->renderHeight,
                                   .frameIndex = m->frameIndex,
                                   .zUp = m->zUp,
                                   .missDepth = missDepth,
                                   .exposure = exposure / std::max(out.radianceScale, 1e-30f),
                                   .gameSky = uint32_t(gameSky)};
    m->bridge.barrier();
    m->dispatch(m->composite, named, &push, sizeof(push), (m->renderWidth + 7) / 8, (m->renderHeight + 7) / 8);
    m->bridge.end();
    return true;
  }

  SampledImage Renderer::rasterAddition() const {
    if (!m->rasterAddition)
      return {};
    return sampledImage(m->bridge.sampler(m->numos.outputs().linearClampSampler),
                        m->bridge.sampledView(m->rasterAddition));
  }

  SampledImage Renderer::rasterTransmittance() const {
    if (!m->rasterTransmittance)
      return {};
    return sampledImage(m->bridge.sampler(m->numos.outputs().linearClampSampler),
                        m->bridge.sampledView(m->rasterTransmittance));
  }

  SampledImage Renderer::cloudShadow() const {
    if (!m->cloudShadow)
      return {};
    return sampledImage(m->bridge.sampler(m->numos.outputs().linearClampSampler),
                        m->bridge.sampledView(m->cloudShadow));
  }

  SampledImage Renderer::environment() const {
    if (!m->environment)
      return {};
    return sampledImage(m->bridge.sampler(m->numos.outputs().linearClampSampler),
                        m->bridge.sampledView(m->environment));
  }
} // namespace remix::sky

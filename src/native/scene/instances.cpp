#include <mutex>
#include <set>
#include "scene/images.h"
#include "scene/bake_material.h"
#include "scene/particle_systems.h"
#include "scene/resources.h"
#include "scene/validation.h"
#include <remix/remix_native_ext.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>

namespace remix {
  using namespace scene;
  using namespace scene::detail;

  void NativeResources::setupCamera(const remixapi_CameraInfo &info) {
    if (info.type < REMIXAPI_CAMERA_TYPE_WORLD || info.type > REMIXAPI_CAMERA_TYPE_VIEW_MODEL) {
      throw invalid;
    }
    Matrix view, projection;
    if (const auto *p = static_cast<const remixapi_CameraInfoParameterizedEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_CAMERA_INFO_PARAMETERIZED_EXT))) {
      const float vectors[] = {p->position.x, p->position.y, p->position.z, p->forward.x, p->forward.y, p->forward.z,
                               p->up.x,       p->up.y,       p->up.z,       p->right.x,   p->right.y,   p->right.z};
      finite(vectors, 12);
      if (!std::isfinite(p->aspect) || p->aspect <= 0 || !std::isfinite(p->nearPlane) || p->nearPlane <= 0 ||
          !std::isfinite(p->farPlane) || p->farPlane <= p->nearPlane || !std::isfinite(p->fovYInDegrees) ||
          p->fovYInDegrees <= 0 || p->fovYInDegrees >= 180) {
        throw invalid;
      }
      float basis[3][3] = {{p->right.x, p->right.y, p->right.z},
                           {p->up.x, p->up.y, p->up.z},
                           {p->forward.x, p->forward.y, p->forward.z}};
      for (auto &axis : basis) {
        const float norm = std::hypot(axis[0], axis[1], axis[2]);
        if (!std::isfinite(norm) || norm < 1e-6f) {
          throw invalid;
        }
        for (float &v : axis) {
          v /= norm;
        }
      }
      float inverse[3][3];
      for (int r = 0; r < 3; ++r) {
        const auto &a = basis[(r + 1) % 3], &b = basis[(r + 2) % 3];
        inverse[r][0] = a[1] * b[2] - a[2] * b[1];
        inverse[r][1] = a[2] * b[0] - a[0] * b[2];
        inverse[r][2] = a[0] * b[1] - a[1] * b[0];
      }
      const float det = basis[0][0] * inverse[0][0] + basis[0][1] * inverse[0][1] + basis[0][2] * inverse[0][2];
      if (std::abs(det) < 1e-5f) {
        throw invalid;
      }
      const float position[3] = {p->position.x, p->position.y, p->position.z};
      view = identity();
      for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
          view[c * 4 + r] = inverse[r][c] / det;
          view[12 + r] -= view[c * 4 + r] * position[c];
        }
      }
      const float y = 1 / std::tan(p->fovYInDegrees * 0.00872664625997165f);
      projection = {};
      projection[0] = y / p->aspect;
      projection[5] = y;
      projection[10] = p->farPlane / (p->farPlane - p->nearPlane);
      projection[11] = 1;
      projection[14] = -p->nearPlane * projection[10];
    } else {
      std::memcpy(view.data(), info.view, sizeof(view));
      std::memcpy(projection.data(), info.projection, sizeof(projection));
      finite(view.data(), 16);
      finite(projection.data(), 16);
    }
    auto camera = multiply(projection, view);
    for (int c = 0; c < 4; ++c) {
      camera[c * 4 + 1] = -camera[c * 4 + 1];
    } // Vulkan framebuffer Y.
    finite(camera.data(), 16);
    // Reverse clip depth before multiplying by the view matrix. Subtracting
    // already-rounded clip Z from W in the shader would retain the precision
    // loss that makes nearby layers (such as grass-side overlays) fight.
    std::array<float, 4> reverseDepth{};
    for (int c = 0; c < 4; ++c) {
      double value = 0;
      for (int k = 0; k < 4; ++k)
        value += (double(projection[k * 4 + 3]) - projection[k * 4 + 2]) * view[c * 4 + k];
      reverseDepth[c] = float(value);
    }
    finite(reverseDepth.data(), reverseDepth.size());
    // Validate every extension before committing any camera or world state.
    std::array<float, 3> sky = {};
    if (const auto *environment = static_cast<const remixapi_CameraEnvironmentEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_CAMERA_ENVIRONMENT_EXT))) {
      const auto &rgb = environment->radiance;
      sky = {rgb.x, rgb.y, rgb.z};
      finite(sky.data(), sky.size());
      if (environment->enabled > 1 || std::any_of(sky.begin(), sky.end(), [](float v) { return v < 0; }))
        throw invalid;
      if (!environment->enabled)
        sky = {};
    }
    std::array<float, 4> medium = {};
    if (const auto *inside = static_cast<const remixapi_CameraMediumEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_CAMERA_MEDIUM_EXT))) {
      const auto &c = inside->transmittanceColor;
      medium = {c.x, c.y, c.z, inside->transmittanceMeasurementDistance};
      finite(medium.data(), medium.size());
      if (inside->inside > 1 || std::any_of(medium.begin(), medium.end(), [](float v) { return v < 0; }))
        throw invalid;
      if (!inside->inside || medium[3] <= 0)
        medium = {};
    }
    // remixapi_CameraMediumFogEXT: the medium fades linearly over its fog end
    // (rendering.cpp: pathConfig.w bit 15), which takes the distance's place.
    bool mediumFog = false;
    if (const auto *fog = static_cast<const remixapi_CameraMediumFogEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_CAMERA_MEDIUM_FOG_EXT))) {
      finite(&fog->fogEnd, 1);
      if (!(fog->fogEnd > 0))
        throw invalid;
      if (medium[3] > 0) {
        medium[3] = fog->fogEnd;
        mediumFog = true;
      }
    }
    // remixapi_CameraScreensEXT: per slot, the position (w 1: set), then
    // right and up scaled to the image plane's half extents and forward.
    ScreenCameras screens = {};
    if (const auto *list = static_cast<const remixapi_CameraScreensEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_CAMERA_SCREENS_EXT))) {
      if (list->count && !list->cameras)
        throw invalid;
      for (uint32_t i = 0; i < list->count; ++i) {
        const auto &c = list->cameras[i];
        const float values[] = {c.position.x, c.position.y, c.position.z,  c.forward.x, c.forward.y,
                                c.forward.z,  c.up.x,       c.up.y,        c.up.z,      c.right.x,
                                c.right.y,    c.right.z,    c.fovYDegrees, c.aspect};
        finite(values, std::size(values));
        if (c.slot >= REMIXAPI_SCREEN_CAMERA_SLOTS_EXT || c.fovYDegrees <= 0 || c.fovYDegrees >= 180 || c.aspect <= 0)
          throw invalid;
        auto unit = [](const remixapi_Float3D &v, float out[3]) {
          const float length = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
          if (!(length > 0))
            throw invalid;
          out[0] = v.x / length, out[1] = v.y / length, out[2] = v.z / length;
        };
        float forward[3], up[3], right[3];
        unit(c.forward, forward);
        unit(c.up, up);
        unit(c.right, right);
        const float tanY = std::tan(c.fovYDegrees * 3.14159265f / 360), tanX = tanY * c.aspect;
        auto &out = screens[c.slot];
        out = {c.position.x, c.position.y, c.position.z, 1, right[0] * tanX, right[1] * tanX, right[2] * tanX, 0,
               up[0] * tanY, up[1] * tanY, up[2] * tanY, 0, forward[0],      forward[1],      forward[2],      0};
      }
    }
    if (info.type == REMIXAPI_CAMERA_TYPE_WORLD) {
      m_cameraMedium = medium;
      m_cameraMediumFog = mediumFog;
      m_screenCameras = screens;
      const auto *metadata = static_cast<const remixapi_CameraTemporalEXT *>(
          extension(info.pNext, REMIXAPI_STRUCT_TYPE_CAMERA_TEMPORAL_EXT));
      m_temporalEpoch = metadata ? TemporalEpoch{metadata->worldEpoch, metadata->historyResetEpoch} : TemporalEpoch{};
      m_skyRadiance = sky;
    }
    m_authoredCameras[info.type] = camera;
    m_authoredViews[info.type] = view;
    // Keep the submitted projection before view multiplication loses precision.
    // Recovering it from camera * inverse(view) can alternate between finite
    // and infinite far planes while moving, repeatedly rebuilding reconstruction.
    for (int c = 0; c < 4; ++c)
      projection[c * 4 + 1] = -projection[c * 4 + 1];
    m_projections[info.type] = projection;
    m_authoredProjections[info.type] = projection;
    m_authoredReverseDepth[info.type] = reverseDepth;
    m_cameraValid[info.type] = true;

    if (!m_freeCamActive || info.type != REMIXAPI_CAMERA_TYPE_WORLD) {
      m_cameras[info.type] = camera;
      m_views[info.type] = view;
      m_reverseDepth[info.type] = reverseDepth;
    }
  }

  void NativeResources::applyFreeCamera(const scene::FreeCameraState &freeCam) {
    if (!freeCam.enabled) {
      if (m_freeCamActive) {
        m_freeCamActive = false;
        m_cameras = m_authoredCameras;
        m_views = m_authoredViews;
        m_reverseDepth = m_authoredReverseDepth;
      }
      return;
    }
    if (!m_cameraValid[REMIXAPI_CAMERA_TYPE_WORLD]) {
      return;
    }
    m_freeCamActive = true;

    try {
      const auto &baseView = m_authoredViews[REMIXAPI_CAMERA_TYPE_WORLD];
      const auto &baseProjection = m_projections[REMIXAPI_CAMERA_TYPE_WORLD];

      Matrix viewToWorld = scene::inverse(baseView);
      const float upSign = viewToWorld[5] < 0.0f ? -1.0f : 1.0f;
      Matrix rot = getEulerRotationMatrix(upSign * freeCam.pitch, freeCam.yaw);

      Matrix viewToWorldRot = viewToWorld;
      viewToWorldRot[12] = 0.0f;
      viewToWorldRot[13] = 0.0f;
      viewToWorldRot[14] = 0.0f;
      viewToWorldRot[15] = 1.0f;

      Matrix freeCamRot = multiply(viewToWorldRot, rot);

      Matrix freeCamViewToWorld = freeCamRot;
      freeCamViewToWorld[12] = viewToWorld[12] + freeCam.positionOffset[0];
      freeCamViewToWorld[13] = viewToWorld[13] + freeCam.positionOffset[1];
      freeCamViewToWorld[14] = viewToWorld[14] + freeCam.positionOffset[2];
      freeCamViewToWorld[15] = 1.0f;

      Matrix freeCamView = scene::inverse(freeCamViewToWorld);

      Matrix unadjustedProj = baseProjection;
      for (int c = 0; c < 4; ++c) {
        unadjustedProj[c * 4 + 1] = -unadjustedProj[c * 4 + 1];
      }

      Matrix freeCamCamera = multiply(unadjustedProj, freeCamView);
      for (int c = 0; c < 4; ++c) {
        freeCamCamera[c * 4 + 1] = -freeCamCamera[c * 4 + 1];
      }

      std::array<float, 4> freeCamReverseDepth{};
      for (int c = 0; c < 4; ++c) {
        double value = 0;
        for (int k = 0; k < 4; ++k)
          value += (double(unadjustedProj[k * 4 + 3]) - unadjustedProj[k * 4 + 2]) * freeCamView[c * 4 + k];
        freeCamReverseDepth[c] = float(value);
      }

      m_views[REMIXAPI_CAMERA_TYPE_WORLD] = freeCamView;
      m_cameras[REMIXAPI_CAMERA_TYPE_WORLD] = freeCamCamera;
      m_reverseDepth[REMIXAPI_CAMERA_TYPE_WORLD] = freeCamReverseDepth;

      if (m_cameraValid[REMIXAPI_CAMERA_TYPE_SKY]) {
        Matrix skyViewToWorld = freeCamRot;
        Matrix skyView = scene::inverse(skyViewToWorld);
        Matrix skyProj = m_projections[REMIXAPI_CAMERA_TYPE_SKY];
        for (int c = 0; c < 4; ++c) {
          skyProj[c * 4 + 1] = -skyProj[c * 4 + 1];
        }
        Matrix skyCamera = multiply(skyProj, skyView);
        for (int c = 0; c < 4; ++c) {
          skyCamera[c * 4 + 1] = -skyCamera[c * 4 + 1];
        }
        m_views[REMIXAPI_CAMERA_TYPE_SKY] = skyView;
        m_cameras[REMIXAPI_CAMERA_TYPE_SKY] = skyCamera;
      }
    } catch (...) {
      m_cameras[REMIXAPI_CAMERA_TYPE_WORLD] = m_authoredCameras[REMIXAPI_CAMERA_TYPE_WORLD];
      m_views[REMIXAPI_CAMERA_TYPE_WORLD] = m_authoredViews[REMIXAPI_CAMERA_TYPE_WORLD];
      m_reverseDepth[REMIXAPI_CAMERA_TYPE_WORLD] = m_authoredReverseDepth[REMIXAPI_CAMERA_TYPE_WORLD];
    }
  }

  namespace {
    std::array<float, 4> stereoReverseDepth(const Matrix &projection, const Matrix &view) {
      std::array<float, 4> result{};
      for (int c = 0; c < 4; ++c) {
        double value = 0;
        for (int k = 0; k < 4; ++k)
          value += (double(projection[k * 4 + 3]) - projection[k * 4 + 2]) * view[c * 4 + k];
        result[c] = float(value);
      }
      return result;
    }
  } // namespace

  void NativeResources::selectStereoEye(int eye) {
    constexpr uint32_t world = REMIXAPI_CAMERA_TYPE_WORLD, sky = REMIXAPI_CAMERA_TYPE_SKY;
    if (!m_stereo.valid || eye < 0 || eye > 1 || eye == m_stereoEye)
      return;
    m_stereoEye = eye;
    const Matrix projection = stereoFlipY(m_stereo.eyeProjections[eye]);
    m_projections[world] = projection;
    m_views[world] = m_stereo.eyeViews[eye];
    m_cameras[world] = m_stereo.eyeCameras[eye];
    m_reverseDepth[world] = stereoReverseDepth(m_stereo.eyeProjections[eye], m_stereo.eyeViews[eye]);
    if (m_cameraValid[sky]) {
      // The sky's view turns with the head (applyStereoCamera); each eye has
      // its own field of view.
      const Matrix skyProjection =
          stereoProjection(m_stereo.eyeTangents[eye], stereoFlipY(m_authoredProjections[sky]));
      m_projections[sky] = stereoFlipY(skyProjection);
      m_cameras[sky] = stereoFlipY(multiply(skyProjection, m_views[sky]));
      m_reverseDepth[sky] = stereoReverseDepth(skyProjection, m_views[sky]);
    }
  }

  void NativeResources::applyStereoCamera(const scene::StereoInput &input) {
    constexpr uint32_t world = REMIXAPI_CAMERA_TYPE_WORLD, sky = REMIXAPI_CAMERA_TYPE_SKY;
    const auto reverseDepthOf = stereoReverseDepth;
    m_stereoEye = -1;
    if (!input.active || !m_cameraValid[world]) {
      if (m_stereo.valid) {
        // The host's own cameras again (a free camera rebuilds its own).
        m_stereo = {};
        for (uint32_t type : {world, sky}) {
          m_projections[type] = m_authoredProjections[type];
          if (!m_freeCamActive) {
            m_cameras[type] = m_authoredCameras[type];
            m_views[type] = m_authoredViews[type];
            m_reverseDepth[type] = m_authoredReverseDepth[type];
          }
        }
      }
      return;
    }
    // The free camera's view where it is active (rebuilt from the authored
    // one every frame), else the host's. The projection's x and y rows are
    // replaced and its depth rows kept, so applying it again is the same.
    const Matrix &baseView = m_freeCamActive ? m_views[world] : m_authoredViews[world];
    const Matrix hostProjection = stereoFlipY(m_projections[world]);
    try {
      const auto composed = stereoCompose(input, baseView, hostProjection);
      const Matrix projection = stereoFlipY(composed.centerProjection);
      m_projections[world] = projection;
      m_views[world] = composed.centerView;
      m_cameras[world] = stereoFlipY(multiply(composed.centerProjection, composed.centerView));
      m_reverseDepth[world] = reverseDepthOf(composed.centerProjection, composed.centerView);
      if (m_cameraValid[sky]) {
        // The 3D sky turns with the head; its scaled-down world does not move with it.
        Matrix rotation = composed.headDelta;
        rotation[12] = rotation[13] = rotation[14] = 0;
        const Matrix &skyBase = m_freeCamActive ? m_views[sky] : m_authoredViews[sky];
        const Matrix skyView = inverse(multiply(inverse(skyBase), rotation));
        const Matrix skyProjection =
            stereoProjection(composed.cameras.center, stereoFlipY(m_authoredProjections[sky]));
        m_projections[sky] = stereoFlipY(skyProjection);
        m_views[sky] = skyView;
        m_cameras[sky] = stereoFlipY(multiply(skyProjection, skyView));
        m_reverseDepth[sky] = reverseDepthOf(skyProjection, skyView);
      }
      m_stereo = composed.cameras;
      // Each eye drawn on its own: the frame's cameras are the first eye's.
      if (input.separateEyes)
        selectStereoEye(0);
    } catch (...) {
      m_stereo = {};
    }
  }

  void NativeResources::drawInstance(const remixapi_InstanceInfo &info, remixapi_MaterialHandle materialOverride) {
    auto mesh = m_meshes.find(key(info.mesh));
    if (mesh == m_meshes.end()) {
      throw invalid;
    }
    InstanceDescription description;
    describeInstance(info, description);
    if (description.hidden) {
      return;
    }
    if (description.traceIdentity && m_frameIds.count(description.instanceId))
      throw invalid;
    const uint32_t count = description.instanced ? description.instanceCount : 1;
    if (uint64_t(count) * mesh->second->surfaces.size() +
            (description.halo || description.maskSource ? 0 : pendingDrawCount()) >
        65536) {
      throw invalid;
    }
    // A USD mod's material wins over remixapi_InstanceInfoMaterialEXT.
    const auto override = materialOverride ? m_materials.at(key(materialOverride)) : overrideMaterial(description);
    m_modelScratch.resize(count);
    for (uint32_t i = 0; i < count; ++i) {
      m_modelScratch[i] = description.instanced ? multiply(description.model, transform(description.instanceValues[i]))
                                                : description.model;
      finite(m_modelScratch[i].data(), 16);
    }
    // An emitter (scene/particle_systems.h): its surfaces give off particles.
    if (const auto *system = static_cast<const remixapi_InstanceInfoParticleSystemEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_PARTICLE_SYSTEM_EXT));
        system && particleSystems().enabled()) {
      const bool additive = description.blend.enabled && description.blend.dst == 1;
      for (const auto &surface : mesh->second->surfaces) {
        const auto own = m_materials.find(key(surface->material));
        const auto material = override ? override : own != m_materials.end() ? own->second : defaultMaterial();
        for (uint32_t i = 0; i < count; ++i)
          particleSystems().submit(*system, m_modelScratch[i], surface, material, additive);
      }
      if (system->hideEmitter)
        return;
    }
    std::vector<Draw> pending;
    buildDraws(description, mesh->second, m_modelScratch.data(), count, override, true, pending, nullptr);
    if (!m_hiddenTextures.empty()) {
      for (auto &d : pending)
        applyDrawHidden(d);
    }
    if (description.halo) {
      // A halo source: validated like any instance, kept out of the scene.
      appendHalo(description.haloParameters, std::move(pending));
      return;
    }
    if (description.maskSource) {
      appendMask(description.maskParameters, std::move(pending));
      return;
    }
    if (m_draws.capacity() < m_draws.size() + pending.size())
      m_draws.reserve(std::max(m_draws.size() + pending.size(), m_draws.capacity() * 2));
    if (description.traceIdentity && !pending.empty())
      m_frameIds.insert(description.instanceId);
    noteCut(description, pending);
    m_draws.insert(m_draws.end(), std::make_move_iterator(pending.begin()), std::make_move_iterator(pending.end()));
  }

  // remixapi_InstanceInfoMaterialEXT, shared by DrawInstance and scene
  // instances: every surface is shaded with the
  // override; a null handle, or one that is not a live material, leaves the
  // mesh's own materials.
  std::shared_ptr<Material> NativeResources::overrideMaterial(const InstanceDescription &description) const {
    if (!description.materialOverride)
      return {};
    const auto it = m_materials.find(description.materialOverride);
    return it == m_materials.end() ? nullptr : it->second;
  }

  void NativeResources::drawVolumeShafts(const remixapi_VolumeShaftEXT *shafts, uint32_t count) {
    constexpr uint32_t maxShafts = 4096;
    if (count && !shafts)
      throw invalid;
    std::vector<VolumeShaft> accepted;
    accepted.reserve(std::min(count, maxShafts));
    auto dot = [](const float *a, const float *b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    for (uint32_t i = 0; i < count && accepted.size() < maxShafts; ++i) {
      const auto &in = shafts[i];
      if (in.sType != REMIXAPI_STRUCT_TYPE_VOLUME_SHAFT_EXT || in.shape > REMIXAPI_VOLUME_SHAFT_ELLIPSE_EXT ||
          (in.flags & ~(REMIXAPI_VOLUME_SHAFT_SHADOWED_EXT | REMIXAPI_VOLUME_SHAFT_HOLLOW_EXT)))
        throw invalid;
      const float values[] = {in.origin.x,   in.origin.y,   in.origin.z,  in.axis.x,    in.axis.y,
                              in.axis.z,     in.halfU.x,    in.halfU.y,   in.halfU.z,   in.halfV.x,
                              in.halfV.y,    in.halfV.z,    in.farScaleU, in.farScaleV, in.radiance.x,
                              in.radiance.y, in.radiance.z, in.farFade,   in.softness};
      finite(values, std::size(values));
      if (in.farScaleU < 0 || in.farScaleV < 0 || in.radiance.x < 0 || in.radiance.y < 0 || in.radiance.z < 0 ||
          in.farFade < 0)
        throw invalid;
      // An orthonormal frame from what was given: the sides made perpendicular
      // to the axis and to each other. A degenerate shaft (no length, no width,
      // no glow) is left out, not refused: a host's fitted mesh may collapse.
      VolumeShaft s;
      float axis[3] = {in.axis.x, in.axis.y, in.axis.z};
      s.length = std::sqrt(dot(axis, axis));
      if (!(s.length > 1e-6f))
        continue;
      for (int c = 0; c < 3; ++c)
        s.axis[c] = axis[c] / s.length;
      float u[3] = {in.halfU.x, in.halfU.y, in.halfU.z}, v[3] = {in.halfV.x, in.halfV.y, in.halfV.z};
      const float ua = dot(u, s.axis.data());
      for (int c = 0; c < 3; ++c)
        u[c] -= ua * s.axis[c];
      s.nearHalf[0] = std::sqrt(dot(u, u));
      if (!(s.nearHalf[0] > 1e-6f))
        continue;
      for (int c = 0; c < 3; ++c)
        s.u[c] = u[c] / s.nearHalf[0];
      const float va = dot(v, s.axis.data()), vu = dot(v, s.u.data());
      for (int c = 0; c < 3; ++c)
        v[c] -= va * s.axis[c] + vu * s.u[c];
      s.nearHalf[1] = std::sqrt(dot(v, v));
      if (!(s.nearHalf[1] > 1e-6f))
        continue;
      for (int c = 0; c < 3; ++c)
        s.v[c] = v[c] / s.nearHalf[1];
      s.shape = in.shape;
      s.flags = in.flags;
      float scaleU = in.farScaleU, scaleV = in.farScaleV;
      if (s.shape == REMIXAPI_VOLUME_SHAFT_ELLIPSE_EXT)
        scaleU = scaleV = (scaleU + scaleV) * .5f;
      s.farHalf = {s.nearHalf[0] * scaleU, s.nearHalf[1] * scaleV};
      s.origin = {in.origin.x, in.origin.y, in.origin.z};
      s.radiance = {in.radiance.x, in.radiance.y, in.radiance.z};
      s.farFade = in.farFade;
      s.softness = std::clamp(in.softness, 0.f, 1.f);
      if (std::max({s.radiance[0], s.radiance[1], s.radiance[2]}) * std::max(1.f, s.farFade) <= 0)
        continue;
      accepted.push_back(s);
    }
    m_volumeShafts = std::move(accepted);
  }

  void NativeResources::appendHalo(const Halo &halo, std::vector<Draw> &&draws, const float *origin) {
    if (draws.empty() || m_haloDraws + draws.size() > maxHaloDraws)
      return;
    auto group = std::find_if(m_halos.begin(), m_halos.end(),
                              [&](const HaloGroup &candidate) { return candidate.halo == halo; });
    if (group == m_halos.end()) {
      if (m_halos.size() >= maxHaloGroups)
        return;
      group = m_halos.insert(m_halos.end(), HaloGroup{halo, {}});
    }
    m_haloDraws += draws.size();
    for (auto &draw : draws) {
      if (origin)
        for (int c = 0; c < 3; ++c)
          draw.model[12 + c] -= origin[c];
      group->draws.push_back(std::move(draw));
    }
  }

  void NativeResources::noteCut(const InstanceDescription &description, const std::vector<Draw> &draws) {
    if (!(description.cutGroup || description.cameraCull) ||
        std::none_of(draws.begin(), draws.end(), [](const Draw &draw) { return draw.traced(); }))
      return;
    if (description.cutGroup)
      m_cutGroups |= 1u << (description.cutGroup - 1);
    m_cameraCull |= description.cameraCull;
  }

  void NativeResources::appendMask(const Mask &mask, std::vector<Draw> &&draws, const float *origin) {
    if (draws.empty() || m_maskDraws + draws.size() > maxMaskDraws)
      return;
    auto run = m_masks.end();
    for (auto it = m_masks.rbegin(); it != m_masks.rend(); ++it) {
      if (it->mask == mask) {
        run = std::prev(it.base());
        break;
      }
      // Joining a run before this one would change what it read or reads.
      if (it->mask.within == mask.group || (mask.within && it->mask.group == mask.within))
        break;
    }
    if (run == m_masks.end()) {
      if (m_masks.size() >= maxMaskRuns)
        return;
      run = m_masks.insert(m_masks.end(), MaskRun{mask, {}});
    }
    m_maskDraws += draws.size();
    for (auto &draw : draws) {
      if (origin)
        for (int c = 0; c < 3; ++c)
          draw.model[12 + c] -= origin[c];
      run->draws.push_back(std::move(draw));
    }
  }

  bool NativeResources::buildDraws(const InstanceDescription &description, const std::shared_ptr<Mesh> &mesh,
                                   const Matrix *models, uint32_t count,
                                   const std::shared_ptr<Material> &materialOverride, bool strict,
                                   std::vector<Draw> &out, std::vector<std::shared_ptr<Material>> *resolved) {
    const auto &d = description;
    if (!m_default) {
      m_default = std::make_shared<Material>();
      m_default->texture = texturePath(nullptr);
    }
    // A mod replaces the material by its own hash (ownKey; 0: unknown), by
    // the key its host named for it (sourceHash: a captured material's hash,
    // or remixapi_MaterialInfoReplacementHashEXT), alternate host keys, or its
    // albedo texture's hash, in that order.
    // Dev aid (OPENREMIX_MODS_TRACE=1): every material looked up while a mod
    // has materials is appended once to mods_trace.txt, with the keys tried
    // and the one a mod replaced it by (0: none).
    auto traceMaterial = [&](const Material &original, uint64_t ownKey, uint64_t matched) {
      static const bool trace = [] {
        const char *v = std::getenv("OPENREMIX_MODS_TRACE");
        return v && v[0] == '1';
      }();
      if (!trace || m_modMaterials.empty())
        return;
      static std::set<std::pair<uint64_t, uint64_t>> seen;
      if (!seen.insert({ownKey ? ownKey : original.sourceHash, matched}).second)
        return;
      if (FILE *f = std::fopen("mods_trace.txt", "a")) {
        std::fprintf(f, "material own=%016llX source=%016llX texture=%016llX alternates=%d replaced=%016llX\n",
                     static_cast<unsigned long long>(ownKey), static_cast<unsigned long long>(original.sourceHash),
                     static_cast<unsigned long long>(original.texture ? original.texture->getHash() : 0),
                     int(original.replacementKeys.size()), static_cast<unsigned long long>(matched));
        std::fclose(f);
      }
    };
    auto modMaterial = [&](const std::shared_ptr<Material> &original, uint64_t ownKey) -> std::shared_ptr<Material> {
      const auto &alternates = original->replacementKeys;
      for (size_t index = 0; index < alternates.size() + 3; ++index) {
        uint64_t modKey = 0;
        if (index == 0)
          modKey = ownKey;
        else if (index == 1)
          modKey = original->sourceHash;
        else if (index < alternates.size() + 2)
          modKey = alternates[index - 2];
        else if (original->texture)
          modKey = original->texture->getHash();
        if (!modKey)
          continue;
        if (auto replacement = m_modMaterials.find(modKey); replacement != m_modMaterials.end()) {
          const auto &mod = replacement->second;
          traceMaterial(*original, ownKey, modKey);
          // A partial override (an `over` of a captured material) changes
          // only what it authors: the game's own values (PBR constants,
          // glass, alpha state) stay for the rest.
          if (auto parts = m_modParts.find(modKey); parts != m_modParts.end() && parts->second != ModParts::all) {
            auto &entry = m_modMerged[ownKey ? ownKey : modKey];
            if (!entry.merged || entry.mod.lock() != mod || entry.original.lock() != original) {
              const uint32_t p = parts->second;
              auto merged = std::make_shared<scene::Material>(*original);
              const bool textured = mod->texture != m_default->texture;
              if (p & (ModParts::color | ModParts::transmission)) {
                if (textured)
                  merged->texture = mod->texture;
                std::copy(std::begin(mod->tint), std::end(mod->tint), merged->tint);
              }
              if (p & ModParts::transmission) {
                merged->translucent = mod->translucent;
                merged->transmission = mod->transmission;
                merged->refractiveIndex = mod->refractiveIndex;
                merged->transmittanceDistance = mod->transmittanceDistance;
                merged->fogBody = mod->fogBody;
                std::copy_n(mod->refractTint, 3, merged->refractTint);
                merged->fogStart = mod->fogStart;
              }
              if (p & ModParts::roughness) {
                merged->roughness = mod->roughness;
                merged->roughnessTexture = mod->roughnessTexture;
                merged->remap[0] = mod->remap[0];
              }
              if (p & ModParts::metallic) {
                merged->metallic = mod->metallic;
                merged->metallicTexture = mod->metallicTexture;
                merged->remap[1] = mod->remap[1];
              }
              if (p & ModParts::normal) {
                merged->normalTexture = mod->normalTexture;
                merged->normalEncoding = mod->normalEncoding;
                merged->scrollLayers = mod->scrollLayers;
                std::copy(std::begin(mod->scroll), std::end(mod->scroll), merged->scroll);
                merged->normalFlow = mod->normalFlow;
              }
              if (p & ModParts::emission) {
                std::copy(std::begin(mod->emission), std::end(mod->emission), merged->emission);
                merged->emissionTexture = mod->emissionTexture;
                merged->suppressEmissionLight = mod->suppressEmissionLight;
                merged->selfIllumination = mod->selfIllumination;
                merged->selfIlluminationScale = mod->selfIlluminationScale;
              }
              if (p & ModParts::displacement) {
                merged->heightTexture = mod->heightTexture;
                merged->reliefField = mod->reliefField;
                merged->reliefCones = mod->reliefCones;
                merged->displaceIn = mod->displaceIn;
                merged->displaceOut = mod->displaceOut;
              }
              if (p & ModParts::film)
                merged->iridescence = mod->iridescence;
              if (p & ModParts::subsurface)
                merged->subsurface = mod->subsurface;
              // OpenPBR's layers over the game's surface.
              if (p & ModParts::layers)
                merged->openPbr = mod->openPbr;
              if (p & ModParts::alpha) {
                merged->compare = mod->compare;
                merged->reference = mod->reference;
                merged->drawAlpha = mod->drawAlpha;
                merged->blendOverride = mod->blendOverride;
                merged->blendSrc = mod->blendSrc;
                merged->blendDst = mod->blendDst;
              }
              if (p & ModParts::sampling) {
                merged->filter = mod->filter;
                merged->wrapU = mod->wrapU;
                merged->wrapV = mod->wrapV;
              }
              // As materials.cpp: PBR where either the game or the mod's
              // authored parts ask for it, a film on glass over a smooth
              // dielectric, caustics through translucent bumps.
              merged->pbr = original->pbr || merged->transmittanceDistance > 0 ||
                            merged->openPbr.enabled ||
                            (mod->pbr && (p & (ModParts::roughness | ModParts::metallic | ModParts::normal |
                                               ModParts::film | ModParts::transmission | ModParts::subsurface)));
              if (merged->transmission && merged->iridescence.strength > 0 && (p & ModParts::film)) {
                merged->roughness = .04f;
                merged->metallic = 0;
              }
              merged->caustics = merged->translucent && merged->normalTexture;
              merged->emissionCache.clear();
              merged->retired = false;
              merged->streamUse = mod->streamUse;
              entry = {mod, original, std::move(merged)};
            }
            return entry.merged;
          }
          // A replacement without an albedo texture (generated PBR mods
          // give normals and roughness only) keeps the albedo of the
          // material it replaces, with that texture's alpha state and
          // sampling, as the capture runtime does; alone it would paint
          // the surface its constant colour.
          // (No albedo texture: the default one every such material gets.)
          const bool keepAlbedo = mod->texture == m_default->texture && original->texture != m_default->texture;
          const bool keepBoundary = original->bakeSmoothBoundary && validSmoothBoundary(*mod);
          if (!keepAlbedo && !keepBoundary)
            return mod;
          auto &entry = m_modMerged[ownKey ? ownKey : modKey];
          if (!entry.merged || entry.mod.lock() != mod || entry.original.lock() != original) {
            auto merged = std::make_shared<scene::Material>(*mod);
            if (keepAlbedo) {
              merged->texture = original->texture;
              // A transmissive material's RGB describes absorption, rather
              // than the diffuse multiplier of an opaque generated material.
              if (!mod->transmission)
                std::copy(std::begin(original->tint), std::end(original->tint), merged->tint);
              merged->compare = original->compare;
              merged->reference = original->reference;
              merged->drawAlpha = original->drawAlpha;
              merged->blendOverride = original->blendOverride;
              merged->blendSrc = original->blendSrc;
              merged->blendDst = original->blendDst;
              merged->filter = original->filter;
              merged->wrapU = original->wrapU;
              merged->wrapV = original->wrapV;
              merged->rows = original->rows;
              merged->columns = original->columns;
              merged->fps = original->fps;
            }
            merged->bakeSmoothBoundary |= keepBoundary;
            entry = {mod, original, std::move(merged)};
          }
          return entry.merged;
        }
      }
      traceMaterial(*original, ownKey, 0);
      return original;
    };
    bool complete = true;
    // remixapi_InstanceInfoWoundCutEXT: its cut texture, named as material
    // textures are; one that does not resolve leaves the instance uncut.
    std::shared_ptr<const WoundCut> wound;
    if (d.wound) {
      try {
        auto resolved = std::make_shared<WoundCut>(*d.wound);
        resolved->path.clear();
        resolved->texture = dataTexturePath(d.wound->path.c_str());
        resolved->sampler = samplerMaterial(resolved->texture, 1, 3);
        wound = std::move(resolved);
      } catch (remixapi_ErrorCode) {
        if (strict)
          throw;
        complete = false;
      }
    }
    for (uint32_t i = 0; i < count; ++i) {
      for (const auto &surface : mesh->surfaces) {
        Draw draw;
        draw.surface = surface;
        draw.mesh = mesh;
        draw.surfaceIndex = uint32_t(&surface - mesh->surfaces.data());
        draw.instanceIndex = i;
        draw.instanceId = d.instanceId;
        draw.classification = d.classification;
        draw.rasterVisible = d.rasterVisible;
        draw.maskGroup = d.maskGroup;
        draw.maskOutside = d.maskOutside;
        draw.cutGroup = d.cutGroup;
        draw.cameraCull = d.cameraCull;
        draw.cameraOnly = d.cameraOnly;
        draw.backdrop = d.backdrop;
        draw.wound = wound;
        draw.rasterOrder = d.rasterOrder;
        draw.texcoord = d.texcoord;
        draw.texcoordVelocity = d.texcoordVelocity;
        draw.spriteFlags = d.spriteFlags;
        std::copy_n(d.spriteSoft, 3, draw.spriteSoft);
        // Frames and sequences come from the mesh's sprite vertices.
        if (surface->sprite.empty())
          draw.spriteFlags &= REMIXAPI_SPRITE_SOFT_DEPTH_EXT | REMIXAPI_SPRITE_MODULATE_EXT |
                              REMIXAPI_SPRITE_MODULATE_FADE_EXT | REMIXAPI_SPRITE_LIT_EXT |
                              REMIXAPI_SPRITE_LINEAR_ADD_EXT;
        draw.model = models[i];
        draw.bones = d.bones;
        if (d.hasRasterState) {
          draw.depth = d.depthTest;
          draw.depthWriteOverride = true;
          draw.depthWrite = d.depthWrite;
          draw.depthCompare = d.depthCompare;
        }
        draw.wireframe = d.wireframe;
        draw.depthBias = (d.categoryFlags &
                          (REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_DYNAMIC | REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_STATIC |
                           REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_SINGLE_OFFSET)) != 0;
        draw.decal = (d.categoryFlags &
                      (REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_STATIC | REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_DYNAMIC |
                       REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_SINGLE_OFFSET |
                       REMIXAPI_INSTANCE_CATEGORY_BIT_DECAL_NO_OFFSET)) != 0;
        draw.terrain = (d.categoryFlags & REMIXAPI_INSTANCE_CATEGORY_BIT_TERRAIN) != 0;
        draw.material = m_default;
        if (surface->material) {
          auto it = m_materials.find(key(surface->material));
          if (it == m_materials.end()) {
            if (strict) {
              throw invalid;
            }
            complete = false;
          } else {
            if (resolved && i == 0)
              resolved->push_back(it->second);
            draw.material = modMaterial(it->second, key(surface->material));
            draw.reflectionMaterial = key(surface->material);
          }
        }
        // An instance's override is replaced as a mesh's own material is: a
        // host that names every draw's material that way (a translation
        // layer whose meshes are shared between materials) has no other.
        if (materialOverride) {
          draw.material = modMaterial(materialOverride, d.materialOverride);
          draw.reflectionMaterial = d.materialOverride;
        }
        draw.material = applyUserMaterialOverride(draw.material);
        draw.material = instanceColored(draw.material, d.emissiveColor, d.transmittanceColor);
        // A scene instance replays these records without coming back here.
        if (draw.material && draw.material->streamUse)
          *draw.material->streamUse = std::max<uint8_t>(*draw.material->streamUse, resolved ? 2 : 1);
        if (surface->bonesPerVertex) {
          if (!d.bones || d.bones->empty()) {
            throw invalid;
          }
          for (auto index : surface->bones) {
            if (index >= d.bones->size()) {
              throw invalid;
            }
          }
        }
        draw.blend = d.blend;
        // A material's own blend type replaces the draw call's colour blend
        // (Material::blendOverride); alpha keeps the draw's factors.
        if (draw.material->blendOverride) {
          draw.blend.enabled = true;
          draw.blend.src = draw.material->blendSrc;
          draw.blend.dst = draw.material->blendDst;
          draw.blend.op = 0;
        }
        if (d.hasRasterState && d.disableColorWrites)
          draw.blend.mask = 0;
        draw.blend.enabled |= draw.material->translucent;
        if (draw.material->forceOpaque)
          draw.blend.enabled = false;
        // A ray portal pairs by the frame's transforms (scene/portals.h): it
        // is in every frame's draw list, never part of the static set.
        if (draw.material->rayPortal && draw.classification == REMIXAPI_INSTANCE_STATIC_EXT)
          draw.classification = REMIXAPI_INSTANCE_DYNAMIC_EXT;
        draw.doubleSided = d.doubleSided;
        draw.ignoreAlpha = (d.categoryFlags & REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE_ALPHA_CHANNEL) != 0;
        if (draw.material->transmission && draw.material->translucent)
          draw.ignoreAlpha = false;
        if (draw.ignoreAlpha) {
          draw.blend.enabled = false;
        }
        draw.alphaOverride = draw.material->drawAlpha && d.hasAlphaState;
        if (draw.alphaOverride && d.alphaTest) {
          draw.compare = d.alphaCompare;
          draw.reference = d.alphaReference;
        }
        // "rtx.native.scene.blendedCutouts": a plainly alpha-blended layer
        // whose texture is a cutout (Texture::cutout: foliage, fences) is
        // drawn alpha-tested at half coverage instead, as the opaque surface
        // with holes it depicts: it shadows, takes opacity micromaps and is
        // no sheet for rays to walk through. Its own alpha test stays where
        // it asks for more coverage than that.
        if (m_blendedCutouts && !draw.ui && !draw.decal && draw.blendedCoverage() && draw.blend.op == 0 &&
            draw.blend.src == 6 && draw.blend.dst == 7 && draw.material->tint[3] >= .99f &&
            draw.material->texture && draw.material->texture->cutout()) {
          const uint32_t compare = draw.alphaOverride ? draw.compare : draw.material->compare;
          const float reference = draw.alphaOverride ? draw.reference : draw.material->reference;
          const bool tested = (compare == 4 || compare == 6) && reference >= .5f; // GREATER, GREATER_OR_EQUAL
          draw.blend.enabled = false;
          draw.alphaOverride = true;
          draw.compare = tested ? compare : 6;
          draw.reference = tested ? reference : .5f;
        } else if (auto *trace = m_blendedCutouts && draw.blend.enabled ? scene::cutoutTrace() : nullptr) {
          const auto &m = *draw.material;
          const uint64_t texture = m.texture ? m.texture->getHash() : 0;
          const bool cutout = m.texture && m.texture->cutout();
          const uint32_t reasons =
              uint32_t(draw.ui) | uint32_t(draw.decal) << 1 | uint32_t(bool(draw.wound)) << 2 | uint32_t(draw.ignoreAlpha) << 3 |
              uint32_t(m.translucent) << 4 | uint32_t(m.transmission) << 5 | uint32_t(bool(m.blendModulation)) << 6 |
              uint32_t(bool(m.gradient)) << 7 | uint32_t(bool(m.portalRim)) << 8 | uint32_t(draw.blend.op != 0) << 9 |
              uint32_t(draw.blend.src != 6) << 10 | uint32_t(draw.blend.dst != 7) << 11 |
              uint32_t(!(m.tint[3] >= .99f)) << 12 | uint32_t(!m.texture) << 13 | uint32_t(!cutout) << 14;
          static std::mutex lock;
          static std::set<std::pair<uint64_t, uint32_t>> seen;
          std::lock_guard guard(lock);
          if (seen.size() < 4096 && seen.emplace(texture, reasons).second) {
            std::fprintf(trace,
                         "blended draw kept, texture %016llx:%s%s%s%s%s%s%s%s%s%s%s%s%s%s%s | blend %u/%u op %u, tint alpha "
                         "%.3f\n",
                         static_cast<unsigned long long>(texture), draw.ui ? " ui" : "", draw.decal ? " decal" : "",
                         draw.wound ? " wound" : "", draw.ignoreAlpha ? " ignoreAlpha" : "",
                         m.translucent ? " translucent material" : "", m.transmission ? " transmission" : "",
                         m.blendModulation ? " blend modulation" : "", m.gradient ? " gradient map" : "",
                         m.portalRim ? " portal rim" : "", draw.blend.op != 0 ? " blend op" : "",
                         draw.blend.src != 6 ? " source factor" : "", draw.blend.dst != 7 ? " destination factor" : "",
                         !(m.tint[3] >= .99f) ? " tint alpha" : "", !m.texture ? " no texture" : "",
                         m.texture && !cutout ? " texture is no cutout" : "", draw.blend.src, draw.blend.dst,
                         draw.blend.op, m.tint[3]);
            std::fflush(trace);
          }
        }
        draw.reflectionOnly = (d.categoryFlags & (REMIXAPI_INSTANCE_CATEGORY_BIT_THIRD_PERSON_PLAYER_MODEL |
                                                  REMIXAPI_INSTANCE_CATEGORY_BIT_THIRD_PERSON_PLAYER_BODY)) != 0;
        if (d.categoryFlags & REMIXAPI_INSTANCE_CATEGORY_BIT_VIEW_MODEL) {
          draw.camera = REMIXAPI_CAMERA_TYPE_VIEW_MODEL;
          // Follows the camera every frame: never part of the static set.
          if (draw.classification == REMIXAPI_INSTANCE_STATIC_EXT)
            draw.classification = REMIXAPI_INSTANCE_DYNAMIC_EXT;
        } else if (d.categoryFlags & REMIXAPI_INSTANCE_CATEGORY_BIT_SKY) {
          draw.camera = REMIXAPI_CAMERA_TYPE_SKY;
          draw.depth = false;
        }
        out.push_back(std::move(draw));
      }
    }
    return complete;
  }
} // namespace remix

namespace remix::scene {
  using namespace detail;

  std::array<float, 4> surfaceTexcoord(const Draw &draw, double seconds, uint32_t &animationFrame, bool scroll) {
    const auto &m = *draw.material;
    animationFrame = uint32_t(std::fmod(seconds * m.fps, uint32_t(m.rows) * m.columns));
    const float scale[2] = {1.f / m.columns, 1.f / m.rows};
    const float cell[2] = {float(animationFrame % m.columns) / m.columns, float(animationFrame / m.columns) / m.rows};
    std::array<float, 4> uv;
    for (unsigned axis = 0; axis < 2; ++axis) {
      const float moved =
          scroll ? draw.texcoord[axis + 2] + float(std::fmod(double(draw.texcoordVelocity[axis]) * seconds, 2.0)) : 0.f;
      uv[axis] = draw.texcoord[axis] * scale[axis];
      uv[axis + 2] = moved * scale[axis] + cell[axis];
    }
    return uv;
  }

  void describeInstance(const remixapi_InstanceInfo &info, InstanceDescription &d) {
    d.mesh = key(info.mesh);
    d.model = transform(info.transform);
    d.categoryFlags = info.categoryFlags;
    d.doubleSided = info.doubleSided != 0;
    if (info.categoryFlags & (REMIXAPI_INSTANCE_CATEGORY_BIT_HIDDEN | REMIXAPI_INSTANCE_CATEGORY_BIT_IGNORE |
                              REMIXAPI_INSTANCE_CATEGORY_BIT_FIRST_PERSON_PLAYER_SHADOW)) {
      d.hidden = true;
      return;
    }
    if (const auto *override = static_cast<const remixapi_InstanceInfoMaterialEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MATERIAL_EXT)))
      d.materialOverride = key(override->material);
    if (const auto *texcoord = static_cast<const remixapi_InstanceInfoTexcoordTransformEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_TEXCOORD_TRANSFORM_EXT))) {
      const float values[] = {texcoord->scale[0],  texcoord->scale[1],    texcoord->offset[0],
                              texcoord->offset[1], texcoord->velocity[0], texcoord->velocity[1]};
      finite(values, 6);
      std::copy_n(values, 4, d.texcoord.begin());
      std::copy_n(values + 4, 2, d.texcoordVelocity.begin());
    }
    const auto *alpha = static_cast<const remixapi_InstanceInfoBlendEXT *>(
        extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BLEND_EXT));
    d.blend = blend(alpha);
    const auto *identity = static_cast<const remixapi_InstanceIdentityEXT *>(
        extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_IDENTITY_EXT));
    if (identity && (identity->classification > 2 || identity->rasterVisible > 1 ||
                     (!identity->instanceId && identity->classification != 2)))
      throw invalid;
    if (identity) {
      d.hasIdentity = true;
      d.instanceId = identity->instanceId;
      d.classification = identity->classification;
      d.rasterVisible = identity->rasterVisible != 0;
    }
    d.traceIdentity =
        identity && identity->classification != REMIXAPI_INSTANCE_RASTER_ONLY_EXT &&
        !(info.categoryFlags & (REMIXAPI_INSTANCE_CATEGORY_BIT_SKY | REMIXAPI_INSTANCE_CATEGORY_BIT_VIEW_MODEL));
    const auto *rasterState = static_cast<const remixapi_InstanceRasterStateEXT *>(
        extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_RASTER_STATE_EXT));
    if (rasterState && (rasterState->depthTest > 1 || rasterState->depthWrite > 1 || rasterState->depthCompare > 7 ||
                        rasterState->disableColorWrites > 1)) {
      throw invalid;
    }
    if (rasterState) {
      d.hasRasterState = true;
      d.depthTest = rasterState->depthTest != 0;
      d.depthWrite = rasterState->depthWrite != 0;
      d.depthCompare = rasterState->depthCompare;
      d.disableColorWrites = rasterState->disableColorWrites != 0;
    }
    if (alpha && alpha->alphaTestEnabled && alpha->alphaTestCompareOp > 7) {
      throw invalid;
    }
    if (alpha) {
      d.hasAlphaState = true;
      d.alphaTest = alpha->alphaTestEnabled != 0;
      d.alphaCompare = alpha->alphaTestCompareOp;
      d.alphaReference = float(alpha->alphaTestReferenceValue) / 255;
    }
    if (const auto *skin = static_cast<const remixapi_InstanceInfoBoneTransformsEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BONE_TRANSFORMS_EXT))) {
      if (skin->boneTransforms_count > 256 || (skin->boneTransforms_count && !skin->boneTransforms_values)) {
        throw invalid;
      }
      d.bones = std::make_shared<std::vector<Matrix>>();
      for (uint32_t i = 0; i < skin->boneTransforms_count; ++i) {
        d.bones->push_back(transform(skin->boneTransforms_values[i]));
      }
    }
    if (const auto *halo = static_cast<const remixapi_InstanceInfoHaloEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_HALO_EXT))) {
      const float values[] = {halo->color.x, halo->color.y, halo->color.z, halo->blurX, halo->blurY};
      finite(values, 5);
      if (halo->blurX <= 0 || halo->blurY <= 0 || halo->additive > 1 || halo->ignoreZ > 1)
        throw invalid;
      d.halo = true;
      auto &h = d.haloParameters;
      for (int c = 0; c < 3; ++c)
        h.color[c] = std::clamp(values[c], 0.f, 1.f);
      h.blurX = std::min(halo->blurX, Halo::maxBlur);
      h.blurY = std::min(halo->blurY, Halo::maxBlur);
      h.passes = std::clamp(halo->passes, 1u, Halo::maxPasses);
      h.additive = halo->additive != 0;
      h.ignoreZ = halo->ignoreZ != 0;
      // Not a scene instance: no identity, so no duplicate check and no
      // temporal lineage; classification and raster visibility are unused.
      d.traceIdentity = false;
    }
    if (const auto *mask = static_cast<const remixapi_InstanceInfoMaskEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_MASK_EXT))) {
      if (!mask->group || mask->group > Mask::maxGroup || mask->role > REMIXAPI_INSTANCE_MASK_CUT_EXT || d.halo)
        throw invalid;
      if (mask->role == REMIXAPI_INSTANCE_MASK_CUT_EXT) {
        // Still the scene instance it was: identity, classification and
        // lineage stay. Only the camera's view of it is limited.
        d.cutGroup = uint8_t(mask->group);
      } else {
        if (mask->role == REMIXAPI_INSTANCE_MASK_SOURCE_EXT) {
          if (mask->within > Mask::maxGroup || mask->within == mask->group || mask->depthTest > 1)
            throw invalid;
          d.maskSource = true;
          d.maskParameters = {mask->group, mask->within, mask->depthTest != 0};
        } else {
          // A raster-only overlay whatever its blend mode and identity say.
          d.maskGroup = uint8_t(mask->group);
          d.maskOutside = mask->role == REMIXAPI_INSTANCE_MASK_OUTSIDE_EXT;
          d.classification = REMIXAPI_INSTANCE_RASTER_ONLY_EXT;
        }
        // Neither is a scene instance: no identity, duplicate check or lineage.
        d.traceIdentity = false;
      }
    }
    if (const auto *wire = static_cast<const remixapi_InstanceInfoWireframeEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_WIREFRAME_EXT))) {
      if (wire->flags)
        throw invalid;
      // A raster-only overlay of lines, whatever its identity says.
      d.wireframe = true;
      d.classification = REMIXAPI_INSTANCE_RASTER_ONLY_EXT;
      d.traceIdentity = false;
    }
    if (const auto *culling = static_cast<const remixapi_InstanceInfoCameraCullingEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_CAMERA_CULLING_EXT))) {
      constexpr uint32_t known =
          REMIXAPI_INSTANCE_CAMERA_CULL_BACK_FACES_EXT | REMIXAPI_INSTANCE_CAMERA_CULL_VISIBILITY_EXT;
      if (culling->flags & ~known)
        throw invalid;
      // A scene instance like any other; sources and masked overlays are not
      // in the scene, and a one-sided instance has no back faces left to hide.
      if (!d.halo && !d.maskSource && !d.maskGroup)
        d.cameraCull =
            uint8_t(culling->flags & (d.doubleSided ? known : uint32_t(REMIXAPI_INSTANCE_CAMERA_CULL_VISIBILITY_EXT)));
    }
    if (extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_CAMERA_ONLY_EXT))
      d.cameraOnly = true;
    if (const auto *emissive = static_cast<const remixapi_InstanceInfoEmissiveColorEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_EMISSIVE_COLOR_EXT))) {
      const float values[] = {emissive->color.x, emissive->color.y, emissive->color.z};
      finite(values, 3);
      if (values[0] < 0 || values[1] < 0 || values[2] < 0)
        throw invalid;
      std::copy_n(values, 3, d.emissiveColor.begin());
    }
    if (const auto *glass = static_cast<const remixapi_InstanceInfoTransmittanceColorEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_TRANSMITTANCE_COLOR_EXT))) {
      const float values[] = {glass->color.x, glass->color.y, glass->color.z};
      finite(values, 3);
      if (values[0] < 0 || values[1] < 0 || values[2] < 0)
        throw invalid;
      std::copy_n(values, 3, d.transmittanceColor.begin());
    }
    if (const auto *backdrop = static_cast<const remixapi_InstanceInfoBackdropEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_BACKDROP_EXT))) {
      if (backdrop->role < REMIXAPI_INSTANCE_BACKDROP_GEOMETRY_EXT ||
          backdrop->role > REMIXAPI_INSTANCE_BACKDROP_PORTAL_EXT)
        throw invalid;
      // A scene instance like any other; sources and masked overlays are not
      // in the scene. A portal or a backdrop behind one is the camera's only,
      // and no raster pass draws it.
      if (!d.halo && !d.maskSource && !d.maskGroup) {
        d.backdrop = uint8_t(backdrop->role);
        if (d.backdrop >= REMIXAPI_INSTANCE_BACKDROP_BEHIND_EXT) {
          d.cameraOnly = true;
          d.rasterVisible = false;
        }
      }
    }
    if (const auto *order = static_cast<const remixapi_InstanceInfoRasterOrderEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_RASTER_ORDER_EXT))) {
      // Not masked ones, which keep their depth-sorted place. A traced
      // instance has its order where it is rasterized (the raster backend).
      if (!d.halo && !d.maskSource && !d.maskGroup)
        d.rasterOrder = order->order;
    }
    if (const auto *sprite = static_cast<const remixapi_InstanceInfoSpriteEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_SPRITE_EXT))) {
      constexpr uint32_t known = 0x7ff;
      const bool soft = (sprite->flags & REMIXAPI_SPRITE_SOFT_DEPTH_EXT) != 0;
      if ((sprite->flags & ~known) || !std::isfinite(sprite->softDistance) || !std::isfinite(sprite->softFadeStart) ||
          !std::isfinite(sprite->softFadeEnd) || (soft && !(sprite->softDistance > 0)))
        throw invalid;
      if (d.classification == REMIXAPI_INSTANCE_RASTER_ONLY_EXT && !d.halo && !d.maskSource && !d.maskGroup) {
        d.spriteFlags = sprite->flags;
        d.spriteSoft[0] = sprite->softDistance;
        d.spriteSoft[1] = sprite->softFadeStart;
        d.spriteSoft[2] = sprite->softFadeEnd;
      }
    }
    if (const auto *cut = static_cast<const remixapi_InstanceInfoWoundCutEXT *>(
            extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_WOUND_CUT_EXT))) {
      auto wound = std::make_shared<WoundCut>();
      for (unsigned e = 0; e < 2; ++e) {
        const auto &in = cut->ellipsoids[e];
        const remixapi_Float3D *vectors[] = {&in.center, &in.axisX, &in.axisY, &in.axisZ};
        for (unsigned v = 0; v < 4; ++v) {
          const float value[3] = {vectors[v]->x, vectors[v]->y, vectors[v]->z};
          finite(value, 3);
          std::copy_n(value, 3, wound->ellipsoids[e][v]);
        }
      }
      const float scalars[] = {cut->mappingScale, cut->secondBlend, cut->threshold};
      finite(scalars, 3);
      finite(cut->projectionScale, 4);
      finite(cut->projectionBias, 4);
      finite(cut->cutScaleBias[0], 4);
      finite(cut->cutScaleBias[1], 4);
      if (!cut->cutTexture || !*cut->cutTexture || !(cut->mappingScale > 0))
        throw invalid;
      wound->path = cut->cutTexture;
      wound->mappingScale = cut->mappingScale;
      wound->secondBlend = cut->secondBlend;
      wound->threshold = cut->threshold;
      std::copy_n(cut->projectionScale, 4, wound->projectionScale);
      std::copy_n(cut->projectionBias, 4, wound->projectionBias);
      for (unsigned h = 0; h < 2; ++h)
        std::copy_n(cut->cutScaleBias[h], 4, wound->cutScaleBias[h]);
      // Scene instances only (sources, overlays and lines are not cut). Its
      // cut changes with the wounds it takes: never part of the static set.
      if (!d.halo && !d.maskSource && !d.maskGroup && !d.wireframe) {
        d.wound = std::move(wound);
        if (d.classification == REMIXAPI_INSTANCE_STATIC_EXT)
          d.classification = REMIXAPI_INSTANCE_DYNAMIC_EXT;
      }
    }
    const auto *instances = static_cast<const remixapi_InstanceInfoGpuInstancingEXT *>(
        extension(info.pNext, REMIXAPI_STRUCT_TYPE_INSTANCE_INFO_GPU_INSTANCING_EXT));
    if (instances) {
      if (instances->instanceTransforms_count && !instances->instanceTransforms_values) {
        throw invalid;
      }
      d.instanced = true;
      d.instanceValues = instances->instanceTransforms_values;
      d.instanceCount = instances->instanceTransforms_count;
    }
  }
} // namespace remix::scene

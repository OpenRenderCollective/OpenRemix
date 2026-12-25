// PhysX splashes (physx_world.h): one GPU scene with one PBD particle system; each splash a
// particle buffer of its own (water and its spray), retired when its water has fallen back
// through the surface or its time is up. The water's surface: PhysX's sparse grid isosurface
// of the water particles, extracted on the GPU after a job's last step (Surface).
#include "physics/physx_world.h"
#include <PxPhysicsAPI.h>
#include <PxAnisotropy.h>
#include <PxIsosurfaceExtraction.h>
#include <PxSmoothing.h>
#include <PxSparseGridParams.h>
#include <cudamanager/PxCudaContext.h>
#include <extensions/PxCudaHelpersExt.h>
#include <gpu/PxGpu.h>
#include <gpu/PxPhysicsGpu.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif

using namespace physx;

namespace remix::physics {
  namespace {
    constexpr float stepSeconds = 1.f / 60.f;
    constexpr uint32_t maxStepsPerJob = 4;

    struct Basis {
      float n[3], t[3], b[3];
    };
    Basis basisFor(const float up[3]) {
      Basis basis;
      const float length = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
      for (int k = 0; k < 3; ++k)
        basis.n[k] = length > 1e-6f ? up[k] / length : (k == 2 ? 1.f : 0.f);
      const float *n = basis.n;
      const float other[3] = {std::fabs(n[0]) < .9f ? 1.f : 0.f, std::fabs(n[0]) < .9f ? 0.f : 1.f, 0};
      // t = normalize(other x n), b = n x t
      float t[3] = {other[1] * n[2] - other[2] * n[1], other[2] * n[0] - other[0] * n[2],
                    other[0] * n[1] - other[1] * n[0]};
      const float tl = std::sqrt(t[0] * t[0] + t[1] * t[1] + t[2] * t[2]);
      for (int k = 0; k < 3; ++k)
        basis.t[k] = t[k] / tl;
      basis.b[0] = n[1] * basis.t[2] - n[2] * basis.t[1];
      basis.b[1] = n[2] * basis.t[0] - n[0] * basis.t[2];
      basis.b[2] = n[0] * basis.t[1] - n[1] * basis.t[0];
      return basis;
    }

    // A small deterministic generator (a splash looks the same for the same seed).
    struct Random {
      uint32_t state;
      float next() { // 0..1
        state = state * 1664525u + 1013904223u;
        return float(state >> 8) / 16777216.f;
      }
      float jitter(float amount) { return 1 + (next() * 2 - 1) * amount; }
    };
  } // namespace

  SplashLaunch launchSplash(const scene::Splash &splash, float metersPerUnit, const float up[3], float spacing,
                            float speed, float amount, uint32_t budget) {
    SplashLaunch out;
    const Basis basis = basisFor(up);
    const float s = std::max(spacing, 1e-3f);
    const float e = std::clamp(splash.energy, .1f, 10.f);
    const float root = std::sqrt(e);
    const float r = std::max(splash.radius * metersPerUnit, 2 * s);
    float origin[3], motion[3];
    for (int k = 0; k < 3; ++k)
      origin[k] = splash.position[k] * metersPerUnit, motion[k] = splash.velocity[k] * metersPerUnit;
    // The impactor's motion along the surface (a wake's heading, a crown's lean).
    const float mt = motion[0] * basis.t[0] + motion[1] * basis.t[1] + motion[2] * basis.t[2];
    const float mb = motion[0] * basis.b[0] + motion[1] * basis.b[1] + motion[2] * basis.b[2];
    Random random{splash.seed * 2654435761u + 12345u};
    const float layersScale = std::clamp(amount, .1f, 4.f);

    // A point at (radius rho, angle phi, height h) in the surface's frame, and its velocity
    // (outward, along the normal).
    auto add = [&](float rho, float phi, float h, float outward, float rise, float lean) {
      const float c = std::cos(phi), sn = std::sin(phi);
      float dir[3], p[3], v[3];
      for (int k = 0; k < 3; ++k) {
        dir[k] = basis.t[k] * c + basis.b[k] * sn;
        p[k] = origin[k] + dir[k] * rho + basis.n[k] * h;
        v[k] = (dir[k] * outward + basis.n[k] * rise) * speed + (basis.t[k] * mt + basis.b[k] * mb) * lean;
      }
      out.positions.insert(out.positions.end(), p, p + 3);
      out.velocities.insert(out.velocities.end(), v, v + 3);
    };
    // Rings from rho0 to rho1 and layers from 0 up to `layers`, each a spacing apart.
    auto rings = [&](float rho0, float rho1, uint32_t layers, float startAngle, float arc, auto &&velocity) {
      for (uint32_t layer = 0; layer < layers; ++layer)
        for (float rho = rho0; rho <= rho1 + 1e-4f; rho += s) {
          const uint32_t count = std::max(1u, uint32_t(arc * rho / s));
          const float offset = (layer & 1) ? .5f : 0.f;
          for (uint32_t i = 0; i < count; ++i) {
            const float phi = startAngle + arc * (float(i) + offset) / float(count);
            float outward, rise;
            velocity(rho, float(layer) / float(std::max(layers, 1u)), outward, rise);
            add(rho, phi, s * (float(layer) + .5f), outward, rise, .15f);
          }
        }
    };
    // A disc of the lattice within radius R, `layers` high.
    auto column = [&](float radius, uint32_t layers, auto &&velocity) {
      const int n = int(std::ceil(radius / s));
      for (uint32_t layer = 0; layer < layers; ++layer)
        for (int i = -n; i <= n; ++i)
          for (int j = -n; j <= n; ++j) {
            const float x = float(i) * s, y = float(j) * s, rho = std::sqrt(x * x + y * y);
            if (rho > radius)
              continue;
            float outward, rise;
            velocity(rho / std::max(radius, 1e-4f), float(layer) / float(std::max(layers, 1u)), outward, rise);
            add(rho, std::atan2(y, x), s * (float(layer) + .5f), outward, rise, .05f);
          }
    };

    switch (splash.kind) {
    case REMIXAPI_SPLASH_PLUME_EXT: {
      // A column thrown up by the blast, fastest in its middle, and a skirt along the water.
      const float R = std::max(r, .25f + .2f * root);
      const uint32_t layers = uint32_t(std::ceil((3 + 4 * root) * layersScale));
      column(R, layers, [&](float u, float height, float &outward, float &rise) {
        rise = (5 + 4 * root) * (1 - .55f * u * u) * (.55f + .45f * height) * random.jitter(.15f);
        outward = (.4f + .6f * root) * u * random.jitter(.3f);
      });
      rings(R + s, R + s * (2 + 2 * root), uint32_t(std::ceil(2 * layersScale)), 0, 6.2831853f,
            [&](float, float height, float &outward, float &rise) {
              outward = (2 + 1.5f * root) * random.jitter(.25f);
              rise = (1.5f + 1.2f * root) * (.7f + .3f * height) * random.jitter(.25f);
            });
      break;
    }
    case REMIXAPI_SPLASH_WAKE_EXT: {
      // Spray thrown ahead and to the sides of the motion.
      const float heading = (std::fabs(mt) + std::fabs(mb) > 1e-4f) ? std::atan2(mb, mt) : 0.f;
      const float moving = std::sqrt(mt * mt + mb * mb);
      rings(r, r + 2 * s, uint32_t(std::ceil(2 * layersScale)), heading - 1.5707963f, 3.1415926f,
            [&](float, float, float &outward, float &rise) {
              outward = (.8f + .5f * root + .25f * moving) * random.jitter(.3f);
              rise = (.8f + .8f * root) * random.jitter(.3f);
            });
      break;
    }
    default: {
      // A crown around the impact, flaring out and up, and a jet up its middle.
      const float width = std::max(2 * s, .4f * r);
      const uint32_t crownLayers = uint32_t(std::ceil((2 + 1.5f * std::pow(e, .35f)) * layersScale));
      rings(r, r + width, crownLayers, random.next() * 6.2831853f, 6.2831853f,
            [&](float rho, float height, float &outward, float &rise) {
              const float edge = (rho - r) / width; // the crown's outer rim flies out further
              outward = (1 + .8f * root) * (.8f + .4f * edge) * random.jitter(.2f);
              rise = (1.8f + 1.6f * root) * (1 - .3f * height) * random.jitter(.2f);
            });
      const uint32_t jetLayers = uint32_t(std::ceil((4 + 5 * root) * layersScale));
      column(std::max(s, .35f * r), jetLayers, [&](float u, float height, float &outward, float &rise) {
        rise = (2.5f + 2.5f * root) * (.6f + .4f * height) * (1 - .3f * u) * random.jitter(.1f);
        outward = .3f * u * random.jitter(.5f);
      });
      break;
    }
    }

    // Over budget: an even subset (keeps the shape).
    const size_t count = out.positions.size() / 3;
    if (count > budget) {
      SplashLaunch kept;
      const double stride = double(count) / double(std::max(budget, 1u));
      for (uint32_t i = 0; i < budget; ++i) {
        const size_t at = size_t(double(i) * stride) * 3;
        kept.positions.insert(kept.positions.end(), out.positions.begin() + at, out.positions.begin() + at + 3);
        kept.velocities.insert(kept.velocities.end(), out.velocities.begin() + at, out.velocities.begin() + at + 3);
      }
      out = std::move(kept);
    }
    return out;
  }

  namespace {
    struct ErrorCallback : PxErrorCallback {
      void reportError(PxErrorCode::Enum code, const char *message, const char *file, int line) override {
        if (code == PxErrorCode::eDEBUG_INFO)
          return;
        std::fprintf(stderr, "[remix] PhysX (%d): %s (%s:%d)\n", int(code), message, file, line);
      }
    };
    struct GpuHook : PxGpuLoadHook {
      std::string path;
      const char *getPhysXGpuDllName() const override { return path.c_str(); }
    };
    ErrorCallback g_error;
    PxDefaultAllocator g_allocator;
    GpuHook g_hook;

    // The water's surface, made in the particle system's post-solve of the step it is asked
    // for (extract): the particles' positions smoothed and stretched along their neighbours
    // (anisotropy), then a sparse grid isosurface around those of the fluid phase into host
    // buffers. Its tools are made for a spacing and a particle count (make).
    struct Surface : PxParticleSystemCallback {
      PxCudaContextManager *cuda = nullptr;
      PxSparseGridIsosurfaceExtractor *extractor = nullptr;
      PxAnisotropyGenerator *anisotropy = nullptr;
      PxSmoothedPositionGenerator *smoothing = nullptr;
      PxVec4 *smoothed = nullptr, *axes[3] = {};
      uint32_t capacity = 0, maxTriangles = 0;
      std::vector<PxVec4> vertices, normals;
      std::vector<PxU32> indices;
      bool extract = false, extracted = false;
      // What the tools were made for (remade with no water about when it changes).
      float spacing = 0, distance = 0, stretch = 0;
      uint32_t smoothingPasses = 0;

      bool matches(const SplashSettings &s, float systemSpacing) const {
        return extractor && spacing == systemSpacing && capacity >= s.maxParticles && maxTriangles == s.surfaceMaxTriangles &&
               distance == s.surfaceDistance && stretch == s.surfaceAnisotropy && smoothingPasses == s.surfaceSmoothing;
      }

      bool make(PxCudaContextManager *context, const SplashSettings &s, float systemSpacing) {
        release();
        PxPhysicsGpu *gpu = PxGetPhysicsGpu();
        if (!gpu)
          return false;
        cuda = context;
        spacing = systemSpacing;
        capacity = s.maxParticles;
        maxTriangles = s.surfaceMaxTriangles;
        distance = s.surfaceDistance;
        stretch = s.surfaceAnisotropy;
        smoothingPasses = s.surfaceSmoothing;
        const float fluidRest = .5f * systemSpacing; // the system's fluid rest offset (configure)
        PxSparseGridParams grid;
        grid.subgridSizeX = grid.subgridSizeY = grid.subgridSizeZ = 16;
        grid.haloSize = 0;
        grid.maxNumSubgrids = 1024;
        grid.gridSpacing = 1.5f * fluidRest;
        PxIsosurfaceParams params;
        params.particleCenterToIsosurfaceDistance = s.surfaceDistance * fluidRest;
        params.clearFilteringPasses();
        params.numMeshSmoothingPasses = s.surfaceSmoothing;
        params.numMeshNormalSmoothingPasses = 4;
        const uint32_t maxVertices = maxTriangles;
        smoothing = gpu->createSmoothedPositionGenerator(cuda, capacity, .5f);
        anisotropy = gpu->createAnisotropyGenerator(cuda, capacity, std::max(s.surfaceAnisotropy, 1e-3f), 1.f, 2.f);
        extractor = gpu->createSparseGridIsosurfaceExtractor(cuda, grid, params, capacity, maxVertices, maxTriangles);
        if (!smoothing || !anisotropy || !extractor) {
          release();
          return false;
        }
        smoothed = PX_EXT_DEVICE_MEMORY_ALLOC(PxVec4, *cuda, capacity);
        for (auto &axis : axes)
          axis = PX_EXT_DEVICE_MEMORY_ALLOC(PxVec4, *cuda, capacity);
        smoothing->setResultBufferDevice(smoothed);
        anisotropy->setResultBufferDevice(axes[0], axes[1], axes[2]);
        vertices.assign(maxVertices, PxVec4(0.f));
        normals.assign(maxVertices, PxVec4(0.f));
        indices.assign(size_t(maxTriangles) * 3, 0);
        extractor->setResultBufferHost(vertices.data(), indices.data(), normals.data());
        return true;
      }

      void release() {
        if (extractor) {
          extractor->release();
          PX_DELETE(extractor);
        }
        if (anisotropy) {
          anisotropy->release();
          anisotropy = nullptr;
        }
        if (smoothing) {
          smoothing->release();
          smoothing = nullptr;
        }
        if (smoothed)
          PX_EXT_DEVICE_MEMORY_FREE(*cuda, smoothed);
        for (auto &axis : axes)
          if (axis)
            PX_EXT_DEVICE_MEMORY_FREE(*cuda, axis);
        smoothed = nullptr;
        axes[0] = axes[1] = axes[2] = nullptr;
        capacity = 0;
      }

      void onBegin(const PxGpuMirroredPointer<PxGpuParticleSystem> &, CUstream) override {}
      void onAdvance(const PxGpuMirroredPointer<PxGpuParticleSystem> &, CUstream) override {}
      void onPostSolve(const PxGpuMirroredPointer<PxGpuParticleSystem> &system, CUstream stream) override {
        if (!extract || !extractor)
          return;
        PxGpuParticleSystem &p = *system.mHostPtr;
        if (p.mCommonData.mMaxParticles > capacity)
          return;
        anisotropy->generateAnisotropy(system.mDevicePtr, p.mCommonData.mMaxParticles, stream);
        smoothing->generateSmoothedPositions(system.mDevicePtr, p.mCommonData.mMaxParticles, stream);
        extractor->extractIsosurface(smoothed, p.mCommonData.mNumParticles, stream, p.mUnsortedPhaseArray,
                                     PxParticlePhaseFlag::eParticlePhaseFluid, nullptr, axes[0], axes[1], axes[2],
                                     p.mCommonData.mParticleContactDistance);
        extracted = true;
      }
    };

    // The CUDA device whose UUID is the renderer's, through the driver API (loaded here: the
    // runtime links no CUDA). -1: none matches or no driver; then CUDA's default.
    int cudaOrdinal(const uint8_t uuid[16]) {
      bool zero = true;
      for (int i = 0; i < 16; ++i)
        zero &= uuid[i] == 0;
      if (zero)
        return -1;
      using Init = int (*)(unsigned);
      using Count = int (*)(int *);
      using Get = int (*)(int *, int);
      using Uuid = int (*)(uint8_t *, int);
#ifdef _WIN32
      HMODULE module = LoadLibraryA("nvcuda.dll");
      auto symbol = [&](const char *name) { return module ? (void *)GetProcAddress(module, name) : nullptr; };
#else
      void *module = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
      auto symbol = [&](const char *name) { return module ? dlsym(module, name) : nullptr; };
#endif
      auto init = (Init)symbol("cuInit");
      auto count = (Count)symbol("cuDeviceGetCount");
      auto get = (Get)symbol("cuDeviceGet");
      auto deviceUuid = (Uuid)symbol("cuDeviceGetUuid");
      int found = -1, n = 0;
      if (init && count && get && deviceUuid && init(0) == 0 && count(&n) == 0)
        for (int i = 0; i < n && found < 0; ++i) {
          int device = 0;
          uint8_t id[16] = {};
          if (get(&device, i) == 0 && deviceUuid(id, device) == 0 && std::memcmp(id, uuid, 16) == 0)
            found = i;
        }
      // The driver stays loaded: PhysX loads it too.
      return found;
    }
  } // namespace

  struct PhysXWorld::State {
    PxFoundation *foundation = nullptr;
    PxPhysics *physics = nullptr;
    PxCudaContextManager *cuda = nullptr;
    PxDefaultCpuDispatcher *dispatcher = nullptr;
    PxScene *scene = nullptr;
    PxMaterial *rigid = nullptr;
    PxPBDParticleSystem *system = nullptr;
    PxPBDMaterial *water = nullptr;
    PxU32 phase = 0;
    // Water that has fallen back through its surface: no longer fluid, so out of the surface
    // and of the water's density (it sinks away until its splash retires).
    PxU32 spent = 0;
    Surface surface;
    bool surfaceFailed = false;
    float spacing = 0; // the system's, metres
    PxRigidStatic *collision = nullptr;
    uint64_t collisionVersion = ~0ull;

    struct Live {
      PxParticleAndDiffuseBuffer *buffer = nullptr;
      uint32_t count = 0, alive = 0, spray = 0;
      uint32_t upAxis = 2;
      float upSign = 1, surface = 0; // metres along the up axis
      double age = 0;
      std::vector<PxVec4> positions, diffuse; // read back
      std::vector<PxU32> phases;              // as uploaded
    };
    std::vector<Live> live;

    // The Present thread's job for the worker.
    struct Job {
      std::vector<scene::Splash> splashes;
      double seconds = 0;
      SplashSettings settings;
      float metersPerUnit = 1;
      uint32_t upAxis = 2;
      bool collisionChanged = false;
      std::vector<float> collision; // world units, 9 a triangle
    };
    std::mutex mutex;
    std::condition_variable wake;
    bool hasJob = false, quit = false, busy = false;
    Job job;
    std::shared_ptr<const SplashParticles> result;
    scene::PhysicsRegistry::SplashReport report;
    bool active = false;
    double accumulated = 0;
    uint64_t steps = 0;
    std::thread worker;

    void configure(const SplashSettings &settings) {
      water->setViscosity(settings.viscosity);
      water->setSurfaceTension(settings.surfaceTension);
      water->setCohesion(settings.cohesion);
      water->setVorticityConfinement(settings.vorticity);
      if (!live.empty())
        return;
      if (settings.surface && !surfaceFailed && !surface.matches(settings, settings.spacing) &&
          !surface.make(cuda, settings, settings.spacing)) {
        surfaceFailed = true;
        std::fprintf(stderr, "[remix] PhysX: the water's surface could not be made; drawing drops\n");
      }
      if (spacing == settings.spacing)
        return;
      // The particles' offsets follow the spacing; they change only with no water about.
      spacing = settings.spacing;
      const float rest = .5f * spacing / .6f;
      system->setRestOffset(rest);
      system->setContactOffset(rest + .01f);
      system->setParticleContactOffset(rest);
      system->setSolidRestOffset(rest);
      system->setFluidRestOffset(rest * .6f);
      system->setMaxVelocity(40.f);
      system->setParticleFlag(PxParticleFlag::eENABLE_SPECULATIVE_CCD, true);
    }

    void setCollision(const std::vector<float> &triangles, float metersPerUnit) {
      if (collision) {
        scene->removeActor(*collision);
        collision->release();
        collision = nullptr;
      }
      const uint32_t count = uint32_t(triangles.size() / 9);
      if (!count)
        return;
      std::vector<PxVec3> points(count * 3);
      std::vector<PxU32> indices(count * 3);
      for (uint32_t i = 0; i < count * 3; ++i) {
        points[i] = PxVec3(triangles[i * 3], triangles[i * 3 + 1], triangles[i * 3 + 2]) * metersPerUnit;
        indices[i] = i;
      }
      PxTriangleMeshDesc desc;
      desc.points.count = count * 3;
      desc.points.stride = sizeof(PxVec3);
      desc.points.data = points.data();
      desc.triangles.count = count;
      desc.triangles.stride = 3 * sizeof(PxU32);
      desc.triangles.data = indices.data();
      PxCookingParams params(physics->getTolerancesScale());
      params.buildGPUData = true;
      params.meshPreprocessParams |= PxMeshPreprocessingFlag::eWELD_VERTICES;
      params.meshWeldTolerance = 1e-3f;
      PxTriangleMesh *mesh = PxCreateTriangleMesh(params, desc, physics->getPhysicsInsertionCallback());
      if (!mesh)
        return;
      collision = physics->createRigidStatic(PxTransform(PxIdentity));
      PxShape *shape = PxRigidActorExt::createExclusiveShape(*collision, PxTriangleMeshGeometry(mesh), *rigid);
      if (shape)
        shape->setContactOffset(.02f);
      mesh->release();
      scene->addActor(*collision);
    }

    void spawn(const scene::Splash &splash, const Job &j) {
      float up[3] = {};
      up[j.upAxis] = 1;
      uint32_t used = 0;
      for (const auto &l : live)
        used += l.count;
      // The oldest splashes make room (their water is mostly down by now).
      const uint32_t want = std::min(j.settings.maxParticles, 8192u);
      while (!live.empty() && used + want / 4 > j.settings.maxParticles) {
        used -= live.front().count;
        retire(0);
      }
      const uint32_t budget = std::min(want, j.settings.maxParticles - std::min(used, j.settings.maxParticles));
      if (budget < 16)
        return;
      const auto launch = launchSplash(splash, j.metersPerUnit, up, spacing, j.settings.speed, j.settings.amount, budget);
      const uint32_t n = uint32_t(launch.positions.size() / 3);
      if (!n)
        return;
      uint32_t sprayUsed = 0;
      for (const auto &l : live)
        sprayUsed += l.spray;
      const uint32_t spray = std::min(n * 2, j.settings.maxSpray - std::min(sprayUsed, j.settings.maxSpray));
      PxParticleAndDiffuseBuffer *buffer = physics->createParticleAndDiffuseBuffer(n, std::max(spray, 1u), cuda);
      if (!buffer)
        return;
      PxDiffuseParticleParams diffuse;
      diffuse.threshold = j.settings.sprayThreshold;
      diffuse.lifetime = j.settings.sprayLifetime;
      diffuse.airDrag = .2f;
      diffuse.bubbleDrag = .9f;
      diffuse.buoyancy = .9f;
      diffuse.kineticEnergyWeight = .01f;
      diffuse.pressureWeight = 1;
      diffuse.divergenceWeight = 10;
      buffer->setDiffuseParticleParams(diffuse);
      buffer->setMaxActiveDiffuseParticles(spray);
      const float mass = 1000 * 1.333f * 3.14159f * spacing * spacing * spacing;
      std::vector<PxVec4> positions(n), velocities(n);
      std::vector<PxU32> phases(n, phase);
      for (uint32_t i = 0; i < n; ++i) {
        positions[i] = PxVec4(launch.positions[i * 3], launch.positions[i * 3 + 1], launch.positions[i * 3 + 2], 1 / mass);
        velocities[i] = PxVec4(launch.velocities[i * 3], launch.velocities[i * 3 + 1], launch.velocities[i * 3 + 2], 0);
      }
      cuda->acquireContext();
      PxCudaContext *context = cuda->getCudaContext();
      context->memcpyHtoDAsync(CUdeviceptr(buffer->getPositionInvMasses()), positions.data(), n * sizeof(PxVec4), 0);
      context->memcpyHtoDAsync(CUdeviceptr(buffer->getVelocities()), velocities.data(), n * sizeof(PxVec4), 0);
      context->memcpyHtoDAsync(CUdeviceptr(buffer->getPhases()), phases.data(), n * sizeof(PxU32), 0);
      context->streamSynchronize(0);
      cuda->releaseContext();
      buffer->setNbActiveParticles(n);
      system->addParticleBuffer(buffer);
      Live l;
      l.buffer = buffer;
      l.count = l.alive = n;
      l.spray = spray;
      l.upAxis = j.upAxis;
      l.surface = splash.position[j.upAxis] * j.metersPerUnit;
      l.positions.resize(n);
      l.phases = std::move(phases);
      live.push_back(std::move(l));
    }

    void retire(size_t index) {
      system->removeParticleBuffer(live[index].buffer);
      live[index].buffer->release();
      live.erase(live.begin() + ptrdiff_t(index));
    }

    void readBack() {
      cuda->acquireContext();
      PxCudaContext *context = cuda->getCudaContext();
      for (auto &l : live) {
        context->memcpyDtoH(l.positions.data(), CUdeviceptr(l.buffer->getPositionInvMasses()), l.count * sizeof(PxVec4));
        const PxU32 diffuse = std::min<PxU32>(l.buffer->getNbActiveDiffuseParticles(), l.spray);
        l.diffuse.resize(diffuse);
        if (diffuse)
          context->memcpyDtoH(l.diffuse.data(), CUdeviceptr(l.buffer->getDiffusePositionLifeTime()),
                              diffuse * sizeof(PxVec4));
      }
      cuda->releaseContext();
    }

    void run(Job j) {
      const auto start = std::chrono::steady_clock::now();
      // REMIX_SPLASH_PROFILE=1: a job's phases (milliseconds), when it takes over 10 ms.
      static const bool profile = std::getenv("REMIX_SPLASH_PROFILE") && *std::getenv("REMIX_SPLASH_PROFILE") == '1';
      auto lap = [last = start]() mutable {
        const auto now = std::chrono::steady_clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - last).count();
        last = now;
        return ms;
      };
      double cook = 0, launch = 0, simulate = 0, back = 0, wait = 0, triangles = 0, mesh = 0;
      configure(j.settings);
      if (j.collisionChanged)
        setCollision(j.collision, j.metersPerUnit);
      cook = lap();
      for (const auto &splash : j.splashes)
        spawn(splash, j);
      launch = lap();
      PxVec3 gravity(0, 0, 0);
      gravity[j.upAxis] = -9.81f;
      scene->setGravity(gravity);

      accumulated = std::min(accumulated + j.seconds, double(stepSeconds * maxStepsPerJob));
      uint32_t stepped = 0;
      // The surface is made on the job's last step only.
      const uint32_t planned = live.empty() ? 0 : std::min(uint32_t(accumulated / stepSeconds), maxStepsPerJob);
      const bool drawSurface = j.settings.surface && surface.extractor && surface.capacity >= j.settings.maxParticles;
      surface.extracted = false;
      while (!live.empty() && accumulated >= stepSeconds && stepped < maxStepsPerJob) {
        surface.extract = drawSurface && stepped + 1 == planned;
        scene->simulate(stepSeconds);
        scene->fetchResults(true);
        scene->fetchResultsParticleSystem();
        accumulated -= stepSeconds;
        ++stepped;
        ++steps;
        for (auto &l : live)
          l.age += stepSeconds;
      }
      surface.extract = false;
      if (live.empty())
        accumulated = 0;
      std::shared_ptr<SplashParticles> particles;
      scene::PhysicsRegistry::SplashReport r;
      simulate = lap();
      if (stepped) {
        readBack();
        back = lap();
        particles = std::make_shared<SplashParticles>();
        const float toWorld = 1 / std::max(j.metersPerUnit, 1e-6f);
        particles->dropRadius = spacing * .75f * toWorld;
        particles->sprayRadius = spacing * .25f * toWorld;
        particles->step = steps;
        if (surface.extracted) {
          surface.extractor->getNumTriangles(); // waits for the extraction
          wait = lap();
          surfaceTriangles(*particles, toWorld);
          triangles = lap();
        }
        for (size_t i = 0; i < live.size();) {
          auto &l = live[i];
          // Water that has fallen back below the surface has rejoined it.
          const float below = l.surface - 1.5f * spacing;
          l.alive = 0;
          bool spentNow = false;
          for (size_t k = 0; k < l.positions.size(); ++k) {
            const auto &p = l.positions[k];
            if (l.phases[k] == spent)
              continue;
            if (l.age > .05 && p[l.upAxis] < below) {
              l.phases[k] = spent;
              spentNow = true;
              continue;
            }
            ++l.alive;
            if (!particles->hasSurface)
              particles->drops.insert(particles->drops.end(), {p.x * toWorld, p.y * toWorld, p.z * toWorld});
          }
          if (spentNow) {
            cuda->acquireContext();
            cuda->getCudaContext()->memcpyHtoD(CUdeviceptr(l.buffer->getPhases()), l.phases.data(),
                                               l.phases.size() * sizeof(PxU32));
            cuda->releaseContext();
            l.buffer->raiseFlags(PxParticleBufferFlag::eUPDATE_PHASE);
          }
          for (const auto &p : l.diffuse)
            if (p.w > 0 && p[l.upAxis] >= below)
              particles->spray.insert(particles->spray.end(), {p.x * toWorld, p.y * toWorld, p.z * toWorld});
          if ((l.alive == 0 && l.age > .25) || l.age > j.settings.lifetime)
            retire(i);
          else
            ++i;
        }
        for (const auto &l : live)
          r.particles += l.alive, r.spray += uint32_t(l.diffuse.size());
      }
      mesh = lap();
      r.splashes = uint32_t(live.size());
      if (profile && cook + launch + simulate + back + wait + triangles + mesh > 10)
        std::fprintf(stderr,
                     "[remix] splash job: cook %.1f, spawn %.1f, %u steps %.1f, read back %.1f, surface %.1f + %.1f, "
                     "particles %.1f ms; %zu triangles\n",
                     cook, launch, stepped, simulate, back, wait, triangles, mesh,
                     particles ? particles->surface.size() / 9 : size_t(0));
      r.milliseconds = float(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
      std::lock_guard lock(mutex);
      if (stepped)
        result = live.empty() ? nullptr : std::shared_ptr<const SplashParticles>(particles);
      else if (live.empty())
        result = nullptr;
      report = r;
      active = !live.empty();
    }

    // The extracted surface as triangles in world units, each wound to face along its
    // corners' normals (out of the water).
    void surfaceTriangles(SplashParticles &out, float toWorld) {
      out.hasSurface = true;
      const PxU32 vertices = std::min<PxU32>(surface.extractor->getNumVertices(), PxU32(surface.vertices.size()));
      const PxU32 triangles = std::min<PxU32>(surface.extractor->getNumTriangles(), surface.maxTriangles);
      out.surface.resize(size_t(triangles) * 9);
      out.surfaceNormals.resize(size_t(triangles) * 9);
      float *position = out.surface.data(), *normal = out.surfaceNormals.data();
      const PxVec4 *v = surface.vertices.data(), *n = surface.normals.data();
      const PxU32 *index = surface.indices.data();
      for (PxU32 t = 0; t < triangles; ++t, index += 3) {
        PxU32 c[3] = {index[0], index[1], index[2]};
        if (c[0] >= vertices || c[1] >= vertices || c[2] >= vertices)
          continue;
        const float *a = &v[c[0]].x, *b = &v[c[1]].x, *d = &v[c[2]].x;
        const float u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, w[3] = {d[0] - a[0], d[1] - a[1], d[2] - a[2]};
        const float g[3] = {u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0]};
        float facing = 0;
        for (int k = 0; k < 3; ++k)
          facing += g[k] * (n[c[0]][k] + n[c[1]][k] + n[c[2]][k]);
        if (facing < 0)
          std::swap(c[1], c[2]);
        for (PxU32 corner : c) {
          const float *p = &v[corner].x, *q = &n[corner].x;
          const float length = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2]);
          const float scale = length > 1e-6f ? 1 / length : 0;
          for (int k = 0; k < 3; ++k) {
            *position++ = p[k] * toWorld;
            *normal++ = q[k] * scale;
          }
          if (scale == 0)
            normal[-1] = 1;
        }
      }
      // Triangles skipped above (out of range): none drawn.
      out.surface.resize(size_t(position - out.surface.data()));
      out.surfaceNormals.resize(out.surface.size());
    }

    void loop() {
      std::unique_lock lock(mutex);
      while (true) {
        wake.wait(lock, [&] { return quit || hasJob; });
        if (quit)
          return;
        Job j = std::move(job);
        job = Job{};
        hasJob = false;
        busy = true;
        lock.unlock();
        run(std::move(j));
        lock.lock();
        busy = false;
      }
    }

    ~State() {
      {
        std::lock_guard lock(mutex);
        quit = true;
      }
      wake.notify_all();
      if (worker.joinable())
        worker.join();
      while (!live.empty())
        retire(live.size() - 1);
      if (system)
        system->setParticleSystemCallback(nullptr);
      surface.release();
      if (collision)
        collision->release();
      if (system)
        system->release();
      if (water)
        water->release();
      if (rigid)
        rigid->release();
      if (scene)
        scene->release();
      if (dispatcher)
        dispatcher->release();
      if (cuda)
        cuda->release();
      if (physics)
        physics->release();
      if (foundation)
        foundation->release();
    }
  };

  std::string defaultGpuLibrary() {
    if (const char *path = std::getenv("REMIX_PHYSX_GPU"); path && *path)
      return path;
#ifdef _WIN32
    const char *name = "PhysXGpu_64.dll";
    HMODULE self = nullptr;
    wchar_t buffer[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&defaultGpuLibrary), &self) ||
        !GetModuleFileNameW(self, buffer, MAX_PATH))
      return name;
    char utf8[MAX_PATH * 4] = {};
    WideCharToMultiByte(CP_UTF8, 0, buffer, -1, utf8, sizeof(utf8), nullptr, nullptr);
    std::string folder = utf8;
    const size_t slash = folder.find_last_of("\\/");
#else
    const char *name = "libPhysXGpu_64.so";
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void *>(&defaultGpuLibrary), &info) || !info.dli_fname)
      return name;
    std::string folder = info.dli_fname;
    const size_t slash = folder.find_last_of('/');
#endif
    return slash == std::string::npos ? std::string(name) : folder.substr(0, slash + 1) + name;
  }

  std::unique_ptr<PhysXWorld> PhysXWorld::create(const std::string &gpuLibrary, const uint8_t uuid[16],
                                                 std::string &error) {
    std::unique_ptr<PhysXWorld> world(new PhysXWorld);
    world->m_state = std::make_unique<State>();
    auto &s = *world->m_state;
    g_hook.path = gpuLibrary;
    PxSetPhysXGpuLoadHook(&g_hook);
    s.foundation = PxCreateFoundation(PX_PHYSICS_VERSION, g_allocator, g_error);
    if (!s.foundation) {
      error = "PxCreateFoundation failed";
      return nullptr;
    }
    s.physics = PxCreatePhysics(PX_PHYSICS_VERSION, *s.foundation, PxTolerancesScale(), false);
    if (!s.physics) {
      error = "PxCreatePhysics failed";
      return nullptr;
    }
    PxCudaContextManagerDesc desc;
    desc.deviceOrdinal = cudaOrdinal(uuid);
    s.cuda = PxCreateCudaContextManager(*s.foundation, desc, nullptr);
    if (!s.cuda || !s.cuda->contextIsValid()) {
      error = "no CUDA context (" + gpuLibrary + " missing, or no CUDA driver)";
      return nullptr;
    }
    PxSceneDesc sceneDesc(s.physics->getTolerancesScale());
    sceneDesc.gravity = PxVec3(0, 0, -9.81f);
    s.dispatcher = PxDefaultCpuDispatcherCreate(1);
    sceneDesc.cpuDispatcher = s.dispatcher;
    sceneDesc.filterShader = PxDefaultSimulationFilterShader;
    sceneDesc.cudaContextManager = s.cuda;
    sceneDesc.flags |= PxSceneFlag::eENABLE_GPU_DYNAMICS | PxSceneFlag::eENABLE_PCM;
    sceneDesc.broadPhaseType = PxBroadPhaseType::eGPU;
    sceneDesc.solverType = PxSolverType::eTGS;
    s.scene = s.physics->createScene(sceneDesc);
    if (!s.scene) {
      error = "the GPU scene could not be created";
      return nullptr;
    }
    s.rigid = s.physics->createMaterial(.5f, .5f, .1f);
    const SplashSettings defaults;
    s.water = s.physics->createPBDMaterial(.05f, .05f, 0, defaults.viscosity, defaults.vorticity,
                                           defaults.surfaceTension, defaults.cohesion, 0, 0);
    s.system = s.physics->createPBDParticleSystem(*s.cuda, 96);
    if (!s.water || !s.system) {
      error = "the PBD particle system could not be created";
      return nullptr;
    }
    s.scene->addActor(*s.system);
    s.phase = s.system->createPhase(s.water, PxParticlePhaseFlags(PxParticlePhaseFlag::eParticlePhaseFluid |
                                                                  PxParticlePhaseFlag::eParticlePhaseSelfCollide));
    s.spent = s.system->createPhase(s.water, PxParticlePhaseFlags(0));
    s.system->setParticleSystemCallback(&s.surface);
    s.configure(defaults);
    s.worker = std::thread([state = &s] { state->loop(); });
    return world;
  }

  PhysXWorld::~PhysXWorld() = default;

  std::shared_ptr<const SplashParticles> PhysXWorld::step(const scene::PhysicsFrame &frame,
                                                          const SplashSettings &settings, const SplashScene &scene) {
    auto &s = *m_state;
    std::lock_guard lock(s.mutex);
    // The worker takes the latest: while it runs a step, frames' splashes and time add up.
    auto &j = s.job;
    j.splashes.insert(j.splashes.end(), frame.splashes.begin(), frame.splashes.end());
    j.seconds += frame.seconds;
    j.settings = settings;
    j.settings.spacing = std::clamp(settings.spacing, .01f, .5f);
    j.metersPerUnit = std::max(frame.metersPerUnit, 1e-6f);
    j.upAxis = std::min(frame.upAxis, 2u);
    const uint64_t version = settings.collision && scene.collision ? scene.collisionVersion : 0;
    if (version != s.collisionVersion) {
      s.collisionVersion = version;
      j.collisionChanged = true;
      j.collision = version ? scene.collision->positions : std::vector<float>{};
    }
    if (s.active || !j.splashes.empty() || j.collisionChanged) {
      s.hasJob = true;
      s.wake.notify_one();
    }
    return s.result;
  }

  scene::PhysicsRegistry::SplashReport PhysXWorld::report() const {
    std::lock_guard lock(m_state->mutex);
    return m_state->report;
  }

  bool PhysXWorld::active() const {
    std::lock_guard lock(m_state->mutex);
    return m_state->active || m_state->hasJob || m_state->busy;
  }
} // namespace remix::physics

// Optional physics effects: NVIDIA Flow fire and smoke, PhysX water splashes. No change to the retained
// API table or layouts.
#pragma once
#include "remix_c.h"

// Explosions: fireballs and their smoke, simulated by NVIDIA Flow (a sparse
// GPU fluid solver) and path-traced by the runtime as a participating
// medium. The fire emits light by its temperature (blackbody) and lights the
// world through a sphere light the runtime adds for each explosion; the
// smoke absorbs and scatters the sun's and the sky's light. The volume is
// seen by camera rays (not in reflections or refraction, and it casts no
// shadows yet). Only these calls create explosions; the runtime never
// derives them from the game's content.
//
// Volume sources (EmitVolumeSourcesEXT): the game's own fire and smoke, its
// sprites as the frame draws them, fed into the same simulation for one
// frame each. A game that hides its explosion and smoke sprites and passes
// them here gets a volume of their shape, size and timing (and the sprites'
// own fading); an explosion created with REMIXAPI_EXPLOSION_SOURCES_EXT adds
// only what the sprites lack (the dust thrown along the ground, the light).
//
// Resolve the functions as named exports (GetProcAddress / dlsym). Every
// call takes the API lock and returns REMIXAPI_ERROR_CODE_NOT_INITIALIZED
// before Startup. Check GetPhysicsCapabilitiesEXT before replacing the
// game's own effects: without FLOW_VOLUMES, CreateExplosionEXT succeeds and
// shows nothing (the runtime was built without Flow, its device could not be
// created, or rtx.native.physics.flow.enabled is 0).
//
// Splashes (SpawnSplashEXT): water thrown up where something meets a water
// surface, simulated by PhysX as a position-based fluid on the GPU (CUDA) with
// its spray, colliding with the scene around it, and drawn as drops of water
// (traced like any other mesh: reflected, refracted, shadowed). The game's
// surface stays as it is: what falls back through it is gone. Without
// GPU_PARTICLES (no CUDA, PhysX's GPU library PhysXGpu_64 missing beside the
// runtime, or rtx.native.physics.splash.enabled 0) SpawnSplashEXT succeeds
// and shows nothing: keep the game's own splash.
//
// Units are the scene's (the camera's world units). The simulation runs in
// metres through rtx.native.pathtrace.sceneScale (metres per unit), its
// buoyancy along the scene's up axis (rtx.native.pathtrace.volumetricUpAxis).
typedef uint64_t remixapi_ExplosionHandleEXT; // 0: none

// FLOW_VOLUMES: explosions are simulated and drawn. TRACED_VOLUMES: the path
// tracer draws them (the raster backend shows only their light).
#define REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT 0x1u
#define REMIXAPI_PHYSICS_TRACED_VOLUMES_EXT 0x2u
// GPU_PARTICLES: splashes are simulated (PhysX on CUDA) and drawn.
#define REMIXAPI_PHYSICS_GPU_PARTICLES_EXT 0x4u

#define REMIXAPI_STRUCT_TYPE_PHYSICS_CAPABILITIES_EXT ((remixapi_StructType)0x7fff1051)
typedef struct remixapi_PhysicsCapabilitiesEXT {
  remixapi_StructType sType;
  void *pNext;
  uint32_t flags; // REMIXAPI_PHYSICS_*_EXT
  uint32_t maxExplosions; // rtx.native.physics.flow.maxExplosions
} remixapi_PhysicsCapabilitiesEXT;

// NO_LIGHT: no sphere light (the game lights it itself). NO_SMOKE: fire only,
// no smoke left behind. UNDERWATER: little fire, a short-lived bubble of
// smoke.
#define REMIXAPI_EXPLOSION_NO_LIGHT_EXT 0x1u
#define REMIXAPI_EXPLOSION_NO_SMOKE_EXT 0x2u
#define REMIXAPI_EXPLOSION_UNDERWATER_EXT 0x4u
// SOURCES: the game passes the explosion's fire and smoke as volume sources
// (EmitVolumeSourcesEXT): no fireball or column of its own, only the dust
// along the ground, the light and the scene's collision.
#define REMIXAPI_EXPLOSION_SOURCES_EXT 0x8u

#define REMIXAPI_STRUCT_TYPE_EXPLOSION_INFO_EXT ((remixapi_StructType)0x7fff1052)
typedef struct remixapi_ExplosionInfoEXT {
  remixapi_StructType sType;
  const void *pNext;
  uint32_t flags;           // REMIXAPI_EXPLOSION_*_EXT
  remixapi_Float3D position; // world
  float radius;             // the fireball's reach, units, > 0
  // Scale of the blast, 0.1..10 (1: a grenade): the fuel, the heat and the
  // outward push of the emitted gas, and the light's power.
  float energy;
  float duration;            // seconds the source emits, 0.02..2 (0: 0.15)
  float smoke;               // smoke left behind, 0..4 (1: as much as the fire)
  remixapi_Float3D velocity; // inherited motion, units/s (a moving vehicle)
  uint32_t seed;
} remixapi_ExplosionInfoEXT;

// FIRE: burning gas (the source's density is its heat and fuel: the
// sprite's brightness). SMOKE: smoke or dust (its density: the sprite's
// opacity). Both may be set.
#define REMIXAPI_VOLUME_SOURCE_FIRE_EXT 0x1u
#define REMIXAPI_VOLUME_SOURCE_SMOKE_EXT 0x2u

#define REMIXAPI_STRUCT_TYPE_VOLUME_SOURCE_EXT ((remixapi_StructType)0x7fff1053)
typedef struct remixapi_VolumeSourceEXT {
  remixapi_StructType sType;
  const void *pNext;
  uint32_t flags;            // REMIXAPI_VOLUME_SOURCE_*_EXT, at least one
  remixapi_Float3D position; // world, the sprite's centre
  float radius;              // half the sprite's size, units, > 0
  remixapi_Float3D velocity; // units/s
  float density;             // 0..4 (1: an opaque sprite at full brightness)
  // The host's id of the effect the source belongs to (an explosion, a smoke
  // grenade), the same each frame: the runtime finds the scene around a
  // group once, keeping its smoke out of walls. 0: the source alone.
  uint64_t group;
} remixapi_VolumeSourceEXT;

// IMPACT: something falling or shot into the water: a crown of drops around
// it and a jet up from where it went in. PLUME: a blast at or under the
// surface: a tall column of water and a wide skirt. WAKE: a body moving along
// the surface: low spray thrown ahead and to the sides of its motion.
#define REMIXAPI_SPLASH_IMPACT_EXT 0u
#define REMIXAPI_SPLASH_PLUME_EXT 1u
#define REMIXAPI_SPLASH_WAKE_EXT 2u

#define REMIXAPI_STRUCT_TYPE_SPLASH_INFO_EXT ((remixapi_StructType)0x7fff1054)
typedef struct remixapi_SplashInfoEXT {
  remixapi_StructType sType;
  const void *pNext;
  uint32_t kind;             // REMIXAPI_SPLASH_*_EXT
  remixapi_Float3D position; // world, on the water's surface (its height there)
  remixapi_Float3D velocity; // the impactor's, units/s (0: straight down)
  float radius;              // the impactor's size, units, > 0
  // Scale of the splash, 0.1..10 (1: a body falling in from a few metres; a
  // bullet 0.2, a grenade's blast 4): how much water and how fast it flies.
  float energy;
  uint32_t seed;
} remixapi_SplashInfoEXT;

// Live counts are the last completed frame's.
typedef struct remixapi_PhysicsStatisticsEXT {
  uint64_t structSize;     // caller sets to at least sizeof; written back
  uint32_t flags;          // as GetPhysicsCapabilitiesEXT
  uint32_t explosions;     // emitting or still visible
  uint32_t requested;      // created since Startup
  uint32_t dropped;        // created past maxExplosions (the oldest went)
  uint32_t activeBlocks;   // Flow's allocated sparse blocks
  uint32_t volumeBytes;    // the volume uploaded for the last frame
  uint32_t latencyFrames;  // frames between a simulation step and the frame that shows it
  float simulateMilliseconds; // CPU time of the last step (Flow's GPU work runs on its own queue)
  uint32_t splashes;       // whose water is still in the air
  uint32_t splashRequested; // spawned since Startup
  uint32_t particles;      // water particles simulated
  uint32_t sprayParticles; // PhysX's diffuse (spray) particles
  float splashMilliseconds; // the splashes' last step, wall time (PhysX's GPU work included)
} remixapi_PhysicsStatisticsEXT;

#ifdef __cplusplus
extern "C" {
#endif
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_GetPhysicsCapabilitiesEXT)(remixapi_PhysicsCapabilitiesEXT *out);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetPhysicsCapabilitiesEXT(remixapi_PhysicsCapabilitiesEXT *out);
// Starts an explosion at the next frame. out may be null: explosions end by
// themselves when their smoke has faded. Invalid arguments: a null info, a
// wrong sType, an unknown flag bit, values that are not finite or outside
// the ranges above. Past rtx.native.physics.flow.maxExplosions the oldest
// explosion is removed.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_CreateExplosionEXT)(const remixapi_ExplosionInfoEXT *info,
                                                                         remixapi_ExplosionHandleEXT *out);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_CreateExplosionEXT(const remixapi_ExplosionInfoEXT *info,
                                                                     remixapi_ExplosionHandleEXT *out);
// Stops the explosion's source and its light; what it emitted fades on its
// own. A handle that has already ended is ignored (SUCCESS).
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_DestroyExplosionEXT)(remixapi_ExplosionHandleEXT explosion);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_DestroyExplosionEXT(remixapi_ExplosionHandleEXT explosion);
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_GetPhysicsStatisticsEXT)(remixapi_PhysicsStatisticsEXT *out);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetPhysicsStatisticsEXT(remixapi_PhysicsStatisticsEXT *out);
// This frame's volume sources: they emit at the next Present's simulation
// step only (sources passed again each frame move and fade with the
// sprites). Calls before a Present add up, to at most
// rtx.native.physics.flow.maxSources a frame (the rest are dropped). Invalid
// arguments: count above 0 with null sources, a wrong sType, no or unknown
// flags, values that are not finite or outside the ranges above; then none
// of the call's sources is taken.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_EmitVolumeSourcesEXT)(const remixapi_VolumeSourceEXT *sources,
                                                                           uint32_t count);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_EmitVolumeSourcesEXT(const remixapi_VolumeSourceEXT *sources,
                                                                       uint32_t count);
// A splash at the next frame (nothing to destroy: it ends when its water has
// fallen back). Invalid arguments: a null info, a wrong sType, an unknown
// kind, values that are not finite or outside the ranges above. Past
// rtx.native.physics.splash.maxParticles the oldest splash goes first.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_SpawnSplashEXT)(const remixapi_SplashInfoEXT *info);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SpawnSplashEXT(const remixapi_SplashInfoEXT *info);
#ifdef __cplusplus
}
#endif

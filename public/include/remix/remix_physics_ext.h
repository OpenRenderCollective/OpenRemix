// Optional physics effects: NVIDIA Flow fire and smoke. No change to the retained API table or
// layouts.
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
// Units are the scene's (the camera's world units). The simulation runs in
// metres through rtx.native.pathtrace.sceneScale (metres per unit), its
// buoyancy along the scene's up axis (rtx.native.pathtrace.volumetricUpAxis).
typedef uint64_t remixapi_ExplosionHandleEXT; // 0: none

// FLOW_VOLUMES: explosions are simulated and drawn. TRACED_VOLUMES: the path
// tracer draws them (the raster backend shows only their light).
#define REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT 0x1u
#define REMIXAPI_PHYSICS_TRACED_VOLUMES_EXT 0x2u
// FLAME_SOURCES: volume sources take REMIXAPI_VOLUME_SOURCE_FLAME_EXT
// (rtx.native.physics.flow.fire.enabled). Without it, leave steady fires to
// the game's own sprites.
#define REMIXAPI_PHYSICS_FLAME_SOURCES_EXT 0x4u
// WATER_SPLASHES: volume sources take REMIXAPI_VOLUME_SOURCE_SPLASH_EXT
// (rtx.native.pathtrace.waterWaves).
#define REMIXAPI_PHYSICS_WATER_SPLASHES_EXT 0x8u
// SPLATTERS: CreateSplatterEXT's blood is drawn
// (rtx.native.pathtrace.blood). Without it, leave the game's own decals.
#define REMIXAPI_PHYSICS_SPLATTERS_EXT 0x10u
// SPLATTER_CANVASES: and blood on the host's own meshes (SPLATTER_CANVAS).
#define REMIXAPI_PHYSICS_SPLATTER_CANVASES_EXT 0x20u
// VAPOUR_SOURCES: volume sources take REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT
// (rtx.native.physics.flow.vapour.enabled). PUSH_SOURCES: and PUSH and SHOT
// (rtx.native.physics.flow.push).
#define REMIXAPI_PHYSICS_VAPOUR_SOURCES_EXT 0x40u
#define REMIXAPI_PHYSICS_PUSH_SOURCES_EXT 0x80u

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
// FLAME: the base of a fire that goes on burning (a campfire, a burning
// prop), passed again each frame while it burns. Simulated apart from the
// explosions, with a steady flame's own cooling, lift and smoke
// (rtx.native.physics.flow.fire.*). radius is the burning spot's (not
// scaled); density its strength (1: full). Not with FIRE or SMOKE. Its
// group's scene is found again as the group moves.
#define REMIXAPI_VOLUME_SOURCE_FLAME_EXT 0x4u
// SPLASH: something too small or quick to be met as geometry struck water
// here (a bullet): passed once, it leaves a ring of waves. radius is the
// hole's; density its force. Alone, without the other flags.
#define REMIXAPI_VOLUME_SOURCE_SPLASH_EXT 0x8u
// VAPOUR: steam, mist, thin light smoke (density: its opacity). Simulated
// apart from the explosions, white (rtx.native.physics.flow.vapour.*): it
// rises, spreads and is soon gone. Alone, without the other flags.
#define REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT 0x10u
// PUSH: adds nothing, and moves the smoke and fire within the sphere along
// with `velocity`; density: how firmly (1: they take it on at once). What the
// scene holds pushes them by itself (rtx.native.physics.flow.push): this is
// for what it does not. SHOT: something small went from `position` by
// `velocity` (units, its whole way) at once, and cuts through them. radius:
// its wake's. Passed once. Each alone, without the other flags.
#define REMIXAPI_VOLUME_SOURCE_PUSH_EXT 0x20u
#define REMIXAPI_VOLUME_SOURCE_SHOT_EXT 0x40u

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

// Of a VAPOUR source, in its pNext chain: how light it is (its albedo as a
// share of the vapour's colour; without this, 1). Below 1 it is smoke: a
// chimney's, a smouldering wreck's.
#define REMIXAPI_STRUCT_TYPE_VOLUME_SOURCE_SHADE_EXT ((remixapi_StructType)0x7fff1055)
typedef struct remixapi_VolumeSourceShadeEXT {
  remixapi_StructType sType;
  const void *pNext;
  float shade; // 0..1
} remixapi_VolumeSourceShadeEXT;

// Blood thrown by a hit: drops fly from `origin`, splatter over the still
// surfaces they meet, run and dry. It lies on the static scene only
// (StaticScene instances, and instances said to be static).
typedef uint64_t remixapi_SplatterHandleEXT; // 0: none
// SETTLED: made before it was seen: it lies there at once, dry within a second.
#define REMIXAPI_SPLATTER_SETTLED_EXT 0x1u
// CANVAS: blood on something that moves (a character). It is a square, 2 x
// radius wide, that the host draws itself: as an alpha-blended decal on a mesh
// whose texture coordinates 0..1 span it, with GetSplatterMaterialEXT's
// material. It starts clean and takes its blood from SplashSplatterEXT:
// position, normal, origin, amount and seed say nothing. It lives until
// DestroySplatterEXT or ClearSplattersEXT; at most 128 do.
#define REMIXAPI_SPLATTER_CANVAS_EXT 0x2u
#define REMIXAPI_STRUCT_TYPE_SPLATTER_INFO_EXT ((remixapi_StructType)0x7fff1054)
typedef struct remixapi_SplatterInfoEXT {
  remixapi_StructType sType;
  const void *pNext;
  uint32_t flags;             // REMIXAPI_SPLATTER_*_EXT
  remixapi_Float3D position;  // world, the middle of the stain, on the surface
  remixapi_Float3D normal;    // the surface's, any length
  remixapi_Float3D origin;    // world, the wound; `position` again: not known
  float radius;               // half the size of the game's own decal, units, > 0
  float amount;               // 0..4 (1: as much as such a decal shows)
  remixapi_Float3D thinColor; // linear RGB of a film of it
  remixapi_Float3D deepColor; // linear RGB where it stands thick
  uint32_t seed;
} remixapi_SplatterInfoEXT;
// GetSplatterStateEXT. GONE: cleared, or too long ago to be told. PENDING:
// not yet placed. PLACED: on a surface. FAILED: no still surface was found
// there: show the game's own decal.
#define REMIXAPI_SPLATTER_GONE_EXT 0u
#define REMIXAPI_SPLATTER_PENDING_EXT 1u
#define REMIXAPI_SPLATTER_PLACED_EXT 2u
#define REMIXAPI_SPLATTER_FAILED_EXT 3u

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
// Blood from a hit, at the next frame. out may be null. Invalid arguments: a
// null info, a wrong sType, unknown flags, values that are not finite or
// outside the ranges above, a zero normal.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_CreateSplatterEXT)(const remixapi_SplatterInfoEXT *info,
                                                                        remixapi_SplatterHandleEXT *out);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_CreateSplatterEXT(const remixapi_SplatterInfoEXT *info,
                                                                    remixapi_SplatterHandleEXT *out);
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_GetSplatterStateEXT)(remixapi_SplatterHandleEXT splatter,
                                                                          uint32_t *out);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetSplatterStateEXT(remixapi_SplatterHandleEXT splatter,
                                                                      uint32_t *out);
// All blood gone (the game cleared its decals, or loads another level).
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_ClearSplattersEXT)(void);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_ClearSplattersEXT(void);
// A canvas's material, there from its creation. NOT a canvas, or gone:
// INVALID_ARGUMENTS.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_GetSplatterMaterialEXT)(remixapi_SplatterHandleEXT splatter,
                                                                             remixapi_MaterialHandle *out);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_GetSplatterMaterialEXT(remixapi_SplatterHandleEXT splatter,
                                                                         remixapi_MaterialHandle *out);
// A hit on a canvas, at (u, v) of its texture. radius: half the size of the
// splash, units; amount and flags (SETTLED or 0) as for CreateSplatterEXT. No
// drops fly: it lies there at once, on what the canvas has already.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_SplashSplatterEXT)(remixapi_SplatterHandleEXT splatter, float u,
                                                                        float v, float radius, float amount,
                                                                        uint32_t seed, uint32_t flags);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_SplashSplatterEXT(remixapi_SplatterHandleEXT splatter, float u,
                                                                    float v, float radius, float amount,
                                                                    uint32_t seed, uint32_t flags);
// Which way a canvas's blood runs now: gravity along its texture's axes, as a
// share of all of it (0, 0: it lies level). Call it as the canvas turns.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_TurnSplatterEXT)(remixapi_SplatterHandleEXT splatter,
                                                                      float downU, float downV);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_TurnSplatterEXT(remixapi_SplatterHandleEXT splatter, float downU,
                                                                  float downV);
// A canvas and its material gone. Others: ignored.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_DestroySplatterEXT)(remixapi_SplatterHandleEXT splatter);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_DestroySplatterEXT(remixapi_SplatterHandleEXT splatter);
#ifdef __cplusplus
}
#endif

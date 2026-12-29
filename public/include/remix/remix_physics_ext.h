// Physics effects: fire, smoke and steam simulated by NVIDIA Flow (a sparse GPU fluid solver) and path traced as volumes.
// OpenRemix has the same functions under the same names, so one host can use both runtimes. Its blood is not here.
//
// Explosions (CreateExplosionEXT) are fireballs and their smoke. The fire emits light by its temperature and lights the
// scene through sphere lights that the runtime adds, and the smoke takes and scatters the scene's light and shades the sun.
// Volume sources (EmitVolumeSourcesEXT) are the host's own fire and smoke, its sprites as the frame draws them, fed into the
// simulations for one frame each. A host that hides its explosion sprites and passes them here gets volumes of their shape,
// size and timing. An explosion with REMIXAPI_EXPLOSION_SOURCES_EXT then adds only what the sprites lack.
//
// The functions are named exports of the runtime, not members of remixapi_Interface: find them with GetProcAddress.
// They return REMIXAPI_ERROR_CODE_REMIX_DEVICE_WAS_NOT_REGISTERED before there is a device.
// Check GetPhysicsCapabilitiesEXT before replacing the host's own effects. Without FLOW_VOLUMES the other calls succeed and
// show nothing: rtx.flow.enable is off, the runtime was built without Flow, or Flow could not create its device.
//
// Units are the scene's. The simulations run in metres by rtx.sceneScale, with their lift along the scene's up axis.
#pragma once
#include "remix_c.h"

typedef uint64_t remixapi_ExplosionHandleEXT; // 0: none

// FLOW_VOLUMES: explosions are simulated and drawn. TRACED_VOLUMES: the path
// tracer draws them .
#define REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT 0x1u
#define REMIXAPI_PHYSICS_TRACED_VOLUMES_EXT 0x2u
// FLAME_SOURCES: volume sources take REMIXAPI_VOLUME_SOURCE_FLAME_EXT
// (rtx.flow.fire.enable). Without it, leave steady fires to
// the game's own sprites.
#define REMIXAPI_PHYSICS_FLAME_SOURCES_EXT 0x4u
// Effects of OpenRemix that this runtime never offers: rings on water (SPLASH sources are taken and ignored) and blood.
#define REMIXAPI_PHYSICS_WATER_SPLASHES_EXT 0x8u
#define REMIXAPI_PHYSICS_SPLATTERS_EXT 0x10u
#define REMIXAPI_PHYSICS_SPLATTER_CANVASES_EXT 0x20u
// VAPOUR_SOURCES: volume sources take REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT
// (rtx.flow.vapour.enable). PUSH_SOURCES: and PUSH and SHOT
// (rtx.flow.push).
#define REMIXAPI_PHYSICS_VAPOUR_SOURCES_EXT 0x40u
#define REMIXAPI_PHYSICS_PUSH_SOURCES_EXT 0x80u
// VIEW_SOURCES: FLAME sources take REMIXAPI_VOLUME_SOURCE_VIEW_EXT too.
#define REMIXAPI_PHYSICS_VIEW_SOURCES_EXT 0x100u

#define REMIXAPI_STRUCT_TYPE_PHYSICS_CAPABILITIES_EXT ((remixapi_StructType)0x7fff1051)
typedef struct remixapi_PhysicsCapabilitiesEXT {
  remixapi_StructType sType;
  void *pNext;
  uint32_t flags; // REMIXAPI_PHYSICS_*_EXT
  uint32_t maxExplosions; // rtx.flow.maxExplosions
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
// (rtx.flow.fire.*). radius is the burning spot's (not
// scaled); density its strength (1: full). Not with FIRE or SMOKE. Its
// group's scene is found again as the group moves.
#define REMIXAPI_VOLUME_SOURCE_FLAME_EXT 0x4u
// SPLASH: something too small or quick to be met as geometry struck water
// here (a bullet): passed once, it leaves a ring of waves. radius is the
// hole's; density its force. Alone, without the other flags.
#define REMIXAPI_VOLUME_SOURCE_SPLASH_EXT 0x8u
// VAPOUR: steam, mist, thin light smoke (density: its opacity). Simulated
// apart from the explosions, white (rtx.flow.vapour.*): it
// rises, spreads and is soon gone. Alone, without the other flags.
#define REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT 0x10u
// PUSH: adds nothing, and moves the smoke and fire within the sphere along
// with `velocity`; density: how firmly (1: they take it on at once). What the
// scene holds pushes them by itself (rtx.flow.push): this is
// for what it does not. SHOT: something small went from `position` by
// `velocity` (units, its whole way) at once, and cuts through them. radius:
// its wake's. Passed once. Each alone, without the other flags.
#define REMIXAPI_VOLUME_SOURCE_PUSH_EXT 0x20u
#define REMIXAPI_VOLUME_SOURCE_SHOT_EXT 0x40u
// VIEW: with FLAME, a fire on the viewer's own hands (a spell held ready, a
// torch), a few centimetres wide. It burns in a fine grid of its own that goes
// with the camera: pass no velocity.
#define REMIXAPI_VOLUME_SOURCE_VIEW_EXT 0x80u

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
// the ranges above. Past rtx.flow.maxExplosions the oldest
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
// rtx.flow.maxSources a frame (the rest are dropped). Invalid
// arguments: count above 0 with null sources, a wrong sType, no or unknown
// flags, values that are not finite or outside the ranges above; then none
// of the call's sources is taken.
typedef remixapi_ErrorCode(REMIXAPI_PTR *PFN_remixapi_EmitVolumeSourcesEXT)(const remixapi_VolumeSourceEXT *sources,
                                                                           uint32_t count);
REMIXAPI remixapi_ErrorCode REMIXAPI_CALL remixapi_EmitVolumeSourcesEXT(const remixapi_VolumeSourceEXT *sources,
                                                                       uint32_t count);
#ifdef __cplusplus
}
#endif

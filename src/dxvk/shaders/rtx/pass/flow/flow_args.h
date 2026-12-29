#pragma once

// What the CPU and the shaders of rtx.flow share. documentation/FlowEffects.md describes the boxes, maps and bricks.

#include "rtx/utility/shader_types.h"
#include "rtx/pass/flow/flow_shadow_args.h"

#define FLOW_MAX_BOXES 8
#define FLOW_SIMULATIONS 4
// The flames on the viewer's hands.
#define FLOW_SIMULATION_VIEW 3
#define FLOW_EMISSION_ENTRIES 16

#define FLOW_BINDING_ARGS 40
#define FLOW_BINDING_MAPS 41
#define FLOW_BINDING_BRICKS_EXPLOSIONS 42
#define FLOW_BINDING_BRICKS_FIRES 43
#define FLOW_BINDING_BRICKS_VAPOUR 44
#define FLOW_BINDING_BRICKS_HANDS 45
#define FLOW_BINDING_SHARED_FLAGS 46
#define FLOW_BINDING_LINEAR_VIEW_Z 47
#define FLOW_BINDING_PRIMARY_ATTENUATION 48
#define FLOW_BINDING_RADIANCE_Y 49
#define FLOW_BINDING_RADIANCE_CO_CG 50
#define FLOW_BINDING_COLOR 51
#define FLOW_BINDING_SHADOW_OUTPUT 52

#define FLOW_SHADOW_SIZE 256

#define FLOW_PROBE_BINDING_HITS 40
// Rays along each side of a probe's box, how many surfaces each one may meet, and the words a triangle takes.
#define FLOW_PROBE_RAYS 40
#define FLOW_PROBE_LAYERS 4
#define FLOW_PROBE_HEADER_WORDS 4
#define FLOW_PROBE_HIT_WORDS 12
#define FLOW_PROBE_MAX_HITS (3 * FLOW_PROBE_RAYS * FLOW_PROBE_RAYS * FLOW_PROBE_LAYERS)

// A box of 8^3 bricks of cells. Its map has a word for each brick.
struct FlowBoxArgs {
  vec3 minimum;
  uint simulation;
  vec3 maximum;
  uint mapOffset;
  // In bricks.
  uvec3 size;
  // The power the bricks' temperatures are raised to.
  float contrast;
  // The fire's emission integrated over the box, and where it burns.
  vec3 firePower;
  float meanSmoke;
  vec3 fireCentre;
  float fireSpread;
};

struct FlowMediumArgs {
  vec3 albedo;
  // Extinction per metre at a smoke density of 1.
  float density;
  // What the hottest gas takes of the light through it, per metre.
  float soot;
  // The bricks' temperatures say how dark the smoke is.
  uint marked;
  // How much brighter its flames are than their depth makes them.
  float glow;
  uint pad1;
};

struct FlowArgs {
  FlowBoxArgs boxes[FLOW_MAX_BOXES];
  FlowMediumArgs media[FLOW_SIMULATIONS];
  // Radiance per metre by temperature, 0 to maxTemperature, in this frame's pre-exposed units.
  vec4 emission[FLOW_EMISSION_ENTRIES];
  FlowShadowArgs shadow;
  // The axes of the viewer's space, which its boxes are in, and each one's offset.
  vec4 viewAxes[3];
  // The sun's irradiance, in this frame's pre-exposed units.
  vec3 sunIrradiance;
  // The sun is the sky provider's, whose clouds shade it.
  uint sunBehindClouds;
  uint boxCount;
  uint marchSteps;
  float maxTemperature;
  float metersPerUnit;
  // The linear view Z of a pixel that shows the sky.
  float missLinearViewZ;
  // The sun's volumetric radiance scale: how much of it the radiance cache holds.
  float sunInCache;
  uint pad0;
  uint pad1;
};

struct FlowProbeArgs {
  vec3 minimum;
  uint maxHits;
  vec3 maximum;
  float waterReach;
  vec3 centre;
  uint pad0;
  vec3 up;
  uint pad1;
};

#ifdef __cplusplus
static_assert(sizeof(FlowShadowArgs) == 64);
static_assert(sizeof(FlowBoxArgs) == 80);
static_assert(sizeof(FlowMediumArgs) == 32);
static_assert((sizeof(FlowArgs) & 15) == 0);
static_assert(sizeof(FlowProbeArgs) == 64);
#endif

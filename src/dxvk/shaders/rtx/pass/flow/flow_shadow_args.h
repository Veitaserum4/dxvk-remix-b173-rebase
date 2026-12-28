#pragma once

#include "rtx/utility/shader_types.h"

// The sun's shadow of the simulated smoke as every pass reads it (documentation/FlowEffects.md, "Shadows"): a picture of
// the smoke seen from the sun. Its x is the optical depth of all the smoke at a place, its y and z the depths where that
// smoke begins and ends, along toSun.
struct FlowShadowArgs {
  // From the scene toward the sun, unit length.
  vec3 toSun;
  // 0: there is no smoke, or no sun.
  uint enable;
  // The corner of the picture in the world.
  vec3 origin;
  float inverseWidth;
  // The directions of its columns and rows, unit length.
  vec3 right;
  float inverseHeight;
  vec3 up;
  uint pad0;
};

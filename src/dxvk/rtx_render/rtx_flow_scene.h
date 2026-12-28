#pragma once
#include <cstdint>
#include <vector>

// What the simulation needs of the scene around an explosion
// (RtxFlowEffects gathers it once, when the explosion starts): the
// triangles within its reach, which Flow keeps the smoke out of (a collision
// mesh emitter), and where the ground is below it. World units. CPU only.
namespace dxvk::flow {
  struct FlowBounds {
    float min[3] = {}, max[3] = {};
    bool overlaps(const FlowBounds& o) const {
      for (int a = 0; a < 3; ++a) {
        if (min[a] > o.max[a] || o.min[a] > max[a]) {
          return false;
        }
      }
      return true;
    }
  };

  struct FlowTriangles {
    std::vector<float> positions; // xyz, three per triangle
    size_t count() const { return positions.size() / 9; }
  };

  // A mesh's bounds under a column-major transform (the box of its transformed corners).
  FlowBounds transformBounds(const FlowBounds& local, const float* model);
  // The nearest hit along `direction` (unit) from `origin` within `reach`,
  // either side facing; -1: none.
  float castRay(const FlowTriangles& triangles, const float origin[3], const float direction[3], float reach);
} // namespace dxvk::flow

#include "rtx_flow_scene.h"
#include <algorithm>
#include <cmath>
#include <limits>

namespace dxvk::flow {
  namespace {
    void apply(const float* m, const float* p, float* out) {
      for (int r = 0; r < 3; ++r) {
        out[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r];
      }
    }
  } // namespace

  FlowBounds transformBounds(const FlowBounds& local, const float* model) {
    FlowBounds out;
    for (int k = 0; k < 3; ++k) {
      out.min[k] = std::numeric_limits<float>::max(), out.max[k] = -std::numeric_limits<float>::max();
    }
    for (int corner = 0; corner < 8; ++corner) {
      const float p[3] = {corner & 1 ? local.max[0] : local.min[0], corner & 2 ? local.max[1] : local.min[1],
                          corner & 4 ? local.max[2] : local.min[2]};
      float w[3];
      apply(model, p, w);
      for (int k = 0; k < 3; ++k) {
        out.min[k] = std::min(out.min[k], w[k]), out.max[k] = std::max(out.max[k], w[k]);
      }
    }
    return out;
  }

  float castRay(const FlowTriangles& triangles, const float origin[3], const float direction[3], float reach) {
    float best = -1;
    const float* p = triangles.positions.data();
    for (size_t t = 0; t < triangles.count(); ++t, p += 9) {
      // Moller-Trumbore, both faces.
      float e1[3], e2[3], s[3];
      for (int k = 0; k < 3; ++k) {
        e1[k] = p[3 + k] - p[k], e2[k] = p[6 + k] - p[k], s[k] = origin[k] - p[k];
      }
      const float h[3] = {direction[1] * e2[2] - direction[2] * e2[1], direction[2] * e2[0] - direction[0] * e2[2],
                          direction[0] * e2[1] - direction[1] * e2[0]};
      const float det = e1[0] * h[0] + e1[1] * h[1] + e1[2] * h[2];
      if (std::abs(det) < 1e-12f) {
        continue;
      }
      const float inv = 1 / det;
      const float u = (s[0] * h[0] + s[1] * h[1] + s[2] * h[2]) * inv;
      if (u < 0 || u > 1) {
        continue;
      }
      const float q[3] = {s[1] * e1[2] - s[2] * e1[1], s[2] * e1[0] - s[0] * e1[2], s[0] * e1[1] - s[1] * e1[0]};
      const float v = (direction[0] * q[0] + direction[1] * q[1] + direction[2] * q[2]) * inv;
      if (v < 0 || u + v > 1) {
        continue;
      }
      const float t0 = (e2[0] * q[0] + e2[1] * q[1] + e2[2] * q[2]) * inv;
      if (t0 >= 0 && t0 <= reach && (best < 0 || t0 < best)) {
        best = t0;
      }
    }
    return best;
  }
} // namespace dxvk::flow

#pragma once
#include "rtx_flow_scene.h"
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

// What moves through the smoke pushes it: the scene's things as a few balls
// each, and how fast each ball goes, from where it was the frame before
// (RtxFlowEffects). World units. CPU only.
namespace dxvk::flow {
  // A mesh as balls along its longest side.
  struct MoverBody {
    struct Ball {
      float centre[3] = {}, radius = 0; // the mesh's own space
    };
    std::vector<Ball> balls;
  };
  MoverBody rigidBody(const FlowBounds& bounds);

  struct MovingBall {
    float position[3] = {}, velocity[3] = {}, radius = 0; // units, units/s
  };
  class FlowMovers {
  public:
    // A frame `seconds` after the last one.
    void begin(double seconds, float metersPerUnit);
    // Something in this frame's scene, the same `key` in each, placed by a column-major transform.
    void add(uint64_t key, const MoverBody& body, const float* model, bool rigid = true);
    // A ball by itself (the player).
    void add(uint64_t key, const float (&position)[3], float radius);
    // This frame's, the ones that matter most first, at most `most`; what was
    // not in it is forgotten.
    std::vector<MovingBall> end(size_t most);

  private:
    struct Track {
      std::vector<MovingBall> balls;
      std::vector<MoverBody::Ball> shape;  // in the mesh's own space
      uint64_t frame = 0;
    };
    void move(Track& track, bool known, size_t index, const float (&position)[3], float radius);
    std::unordered_map<uint64_t, Track> m_tracks;
    std::vector<MovingBall> m_moving;
    uint64_t m_frame = 0;
    float m_seconds = 0, m_metres = 1;
  };
} // namespace dxvk::flow

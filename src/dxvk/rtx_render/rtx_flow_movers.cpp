#include "rtx_flow_movers.h"
#include <algorithm>
#include <cmath>

namespace dxvk::flow {
  namespace {
    void transform(const float* m, const float (&p)[3], float (&out)[3]) {
      for (int k = 0; k < 3; ++k) {
        out[k] = m[k] * p[0] + m[4 + k] * p[1] + m[8 + k] * p[2] + m[12 + k];
      }
    }
    float scale(const float* m) {
      return std::sqrt(std::max(
          {m[0] * m[0] + m[1] * m[1] + m[2] * m[2], m[4] * m[4] + m[5] * m[5] + m[6] * m[6], m[8] * m[8] + m[9] * m[9] + m[10] * m[10]}));
    }
  } // namespace

  MoverBody rigidBody(const FlowBounds& bounds) {
    MoverBody body;
    float half[3], centre[3];
    int order[3] = {0, 1, 2};
    for (int k = 0; k < 3; ++k) {
      half[k] = (bounds.max[k] - bounds.min[k]) * .5f;
      centre[k] = (bounds.max[k] + bounds.min[k]) * .5f;
      if (!(half[k] >= 0) || !std::isfinite(half[k])) {
        return body;
      }
    }
    std::sort(order, order + 3, [&](int a, int b) { return half[a] > half[b]; });
    // As thick as its middle side (a plank fans, a pole does not).
    const float radius = std::max(half[order[1]], half[order[0]] * .15f);
    const int count = std::clamp(int(std::ceil(half[order[0]] / std::max(radius, 1e-6f))), 1, 4);
    for (int i = 0; i < count; ++i) {
      MoverBody::Ball ball;
      std::copy(centre, centre + 3, ball.centre);
      ball.centre[order[0]] += (half[order[0]] - radius) * (count > 1 ? float(i) * 2 / float(count - 1) - 1 : 0.f);
      ball.radius = radius;
      body.balls.push_back(ball);
    }
    return body;
  }

  void FlowMovers::begin(double seconds, float metersPerUnit) {
    ++m_frame;
    m_seconds = float(seconds);
    m_metres = std::max(metersPerUnit, 1e-6f);
    m_moving.clear();
  }

  void FlowMovers::move(Track& track, bool known, size_t index, const float (&position)[3], float radius) {
    auto& ball = track.balls[index];
    float velocity[3] = {}, squared = 0;
    // (Not one that was put somewhere else.)
    if (known && m_seconds > 1e-5f) {
      for (int k = 0; k < 3; ++k) {
        velocity[k] = (position[k] - ball.position[k]) / m_seconds;
        squared += velocity[k] * velocity[k];
      }
      if (!(std::sqrt(squared) * m_metres < 60)) {
        std::fill(velocity, velocity + 3, 0.f), known = false;
      }
    }
    // A game moves its things in ticks, some frames not at all.
    const float share = known ? 1 - std::exp(-m_seconds / .04f) : 1.f;
    float speed = 0;
    for (int k = 0; k < 3; ++k) {
      ball.velocity[k] = known ? ball.velocity[k] + (velocity[k] - ball.velocity[k]) * share : 0.f;
      ball.position[k] = position[k];
      speed += ball.velocity[k] * ball.velocity[k];
    }
    ball.radius = radius;
    if (std::sqrt(speed) * m_metres > .3f) {
      m_moving.push_back(ball);
    }
  }

  void FlowMovers::add(uint64_t key, const MoverBody& body, const float* model, bool rigid) {
    auto& track = m_tracks[key];
    if (track.frame == m_frame) {
      return;
    }
    bool known = track.frame + 1 == m_frame && track.balls.size() == body.balls.size();
    // A mesh that got another shape has not moved.
    for (size_t i = 0; rigid && known && i < body.balls.size() && i < track.shape.size(); ++i) {
      const auto& now = body.balls[i];
      const auto& before = track.shape[i];
      for (int k = 0; k < 3; ++k) {
        known &= std::abs(now.centre[k] - before.centre[k]) <= now.radius * .001f;
      }
    }
    track.shape = body.balls;
    track.frame = m_frame;
    track.balls.resize(body.balls.size());
    for (size_t i = 0; i < body.balls.size(); ++i) {
      float position[3];
      transform(model, body.balls[i].centre, position);
      move(track, known, i, position, body.balls[i].radius * scale(model));
    }
  }

  void FlowMovers::add(uint64_t key, const float (&position)[3], float radius) {
    auto& track = m_tracks[key];
    if (track.frame == m_frame) {
      return;
    }
    const bool known = track.frame + 1 == m_frame && track.balls.size() == 1;
    track.frame = m_frame;
    track.balls.resize(1);
    move(track, known, 0, position, radius);
  }

  std::vector<MovingBall> FlowMovers::end(size_t most) {
    for (auto it = m_tracks.begin(); it != m_tracks.end();) {
      it = it->second.frame != m_frame ? m_tracks.erase(it) : std::next(it);
    }
    const auto weight = [](const MovingBall& b) {
      return b.radius * b.radius * (b.velocity[0] * b.velocity[0] + b.velocity[1] * b.velocity[1] + b.velocity[2] * b.velocity[2]);
    };
    std::sort(m_moving.begin(), m_moving.end(), [&](const MovingBall& a, const MovingBall& b) { return weight(a) > weight(b); });
    if (m_moving.size() > most) {
      m_moving.resize(most);
    }
    return std::move(m_moving);
  }
} // namespace dxvk::flow

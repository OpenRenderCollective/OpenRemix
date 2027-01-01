#include "physics/flow_movers.h"
#include <algorithm>
#include <cmath>

namespace remix::physics {
  namespace {
    void transform(const float *m, const float (&p)[3], float (&out)[3]) {
      for (int k = 0; k < 3; ++k)
        out[k] = m[k] * p[0] + m[4 + k] * p[1] + m[8 + k] * p[2] + m[12 + k];
    }
    float scale(const float *m) {
      return std::sqrt(std::max({m[0] * m[0] + m[1] * m[1] + m[2] * m[2], m[4] * m[4] + m[5] * m[5] + m[6] * m[6],
                                 m[8] * m[8] + m[9] * m[9] + m[10] * m[10]}));
    }
  } // namespace

  MoverBody rigidBody(const FlowBounds &bounds) {
    MoverBody body;
    float half[3], centre[3];
    int order[3] = {0, 1, 2};
    for (int k = 0; k < 3; ++k) {
      half[k] = (bounds.max[k] - bounds.min[k]) * .5f;
      centre[k] = (bounds.max[k] + bounds.min[k]) * .5f;
      if (!(half[k] >= 0) || !std::isfinite(half[k]))
        return body;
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

  MoverBody skinnedBody(const float *positions, size_t stride, size_t vertices, const float *weights,
                        const uint32_t *bones, uint32_t per) {
    MoverBody body;
    body.skinned = true;
    struct Sum {
      double weight = 0, place[3] = {}, square = 0;
    };
    std::vector<Sum> sums;
    for (size_t v = 0; v < vertices; ++v)
      for (uint32_t k = 0; k < per; ++k) {
        const float w = weights[v * per + k];
        const uint32_t bone = bones[v * per + k];
        if (!(w > .3f) || bone >= 1024)
          continue;
        if (sums.size() <= bone)
          sums.resize(bone + 1);
        auto &sum = sums[bone];
        const float *p = positions + v * stride;
        sum.weight += w;
        for (int a = 0; a < 3; ++a)
          sum.place[a] += w * p[a], sum.square += double(w) * p[a] * p[a];
      }
    double all = 0;
    for (const auto &sum : sums)
      all += sum.weight;
    for (size_t bone = 0; bone < sums.size(); ++bone) {
      const auto &sum = sums[bone];
      if (sum.weight < all * .01) // (fingers, a face)
        continue;
      MoverBody::Ball ball;
      double middle = 0;
      for (int a = 0; a < 3; ++a) {
        ball.centre[a] = float(sum.place[a] / sum.weight);
        middle += double(ball.centre[a]) * ball.centre[a];
      }
      ball.radius = float(std::sqrt(std::max(sum.square / sum.weight - middle, 0.0)));
      ball.bone = uint32_t(bone);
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

  void FlowMovers::move(Track &track, bool known, size_t index, const float (&position)[3], float radius) {
    auto &ball = track.balls[index];
    float velocity[3] = {}, squared = 0;
    // (Not one that was put somewhere else.)
    if (known && m_seconds > 1e-5f) {
      for (int k = 0; k < 3; ++k) {
        velocity[k] = (position[k] - ball.position[k]) / m_seconds;
        squared += velocity[k] * velocity[k];
      }
      if (!(std::sqrt(squared) * m_metres < 60))
        std::fill(velocity, velocity + 3, 0.f), known = false;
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
    if (std::sqrt(speed) * m_metres > .3f)
      m_moving.push_back(ball);
  }

  void FlowMovers::add(uint64_t key, const MoverBody &body, const float *model, const float *bones, size_t boneCount) {
    auto &track = m_tracks[key];
    if (track.frame == m_frame)
      return;
    const bool known = track.frame + 1 == m_frame && track.balls.size() == body.balls.size();
    track.frame = m_frame;
    track.balls.resize(body.balls.size());
    for (size_t i = 0; i < body.balls.size(); ++i) {
      const auto &ball = body.balls[i];
      const float *m = model;
      if (body.skinned) {
        if (ball.bone >= boneCount)
          continue;
        m = bones + size_t(ball.bone) * 16;
      }
      float position[3];
      transform(m, ball.centre, position);
      move(track, known, i, position, ball.radius * scale(m));
    }
  }

  void FlowMovers::add(uint64_t key, const float (&position)[3], float radius) {
    auto &track = m_tracks[key];
    if (track.frame == m_frame)
      return;
    const bool known = track.frame + 1 == m_frame && track.balls.size() == 1;
    track.frame = m_frame;
    track.balls.resize(1);
    move(track, known, 0, position, radius);
  }

  std::vector<MovingBall> FlowMovers::end(size_t most) {
    std::erase_if(m_tracks, [&](const auto &t) { return t.second.frame != m_frame; });
    const auto weight = [](const MovingBall &b) {
      return b.radius * b.radius *
             (b.velocity[0] * b.velocity[0] + b.velocity[1] * b.velocity[1] + b.velocity[2] * b.velocity[2]);
    };
    std::sort(m_moving.begin(), m_moving.end(),
              [&](const MovingBall &a, const MovingBall &b) { return weight(a) > weight(b); });
    if (m_moving.size() > most)
      m_moving.resize(most);
    return std::move(m_moving);
  }

  namespace {
    constexpr double wakeSeconds = 3;
    float distance(const float (&a)[3], const float (&b)[3]) {
      float squared = 0;
      for (int k = 0; k < 3; ++k)
        squared += (a[k] - b[k]) * (a[k] - b[k]);
      return std::sqrt(squared);
    }
  } // namespace

  // Whole for a moment, and gone without a jump.
  float FlowWakes::Wake::now() const {
    const float t = float(std::clamp(age / wakeSeconds, 0., 1.));
    return strength * (1 - t * t * (3 - 2 * t));
  }

  void FlowWakes::step(double seconds, float metersPerUnit) {
    m_metres = std::max(metersPerUnit, 1e-6f);
    for (auto &wake : m_wakes)
      wake.age += seconds;
    std::erase_if(m_wakes, [](const Wake &wake) { return wake.age >= wakeSeconds; });
  }

  void FlowWakes::add(const float (&position)[3], const float (&velocity)[3], float radius) {
    // (Who strolls through it hardly parts it.)
    const float still[3] = {};
    Wake wake;
    wake.strength = std::clamp((distance(velocity, still) * m_metres - 1) / 5, 0.f, 1.f);
    if (!(wake.strength > 0) || !(radius > 0))
      return;
    std::copy(position, position + 3, wake.position);
    wake.radius = radius;
    for (auto &w : m_wakes)
      if (distance(w.position, position) < radius * .25f && w.radius < radius * 1.5f && w.radius > radius * .67f) {
        if (wake.strength >= w.now())
          w = wake;
        return;
      }
    if (m_wakes.size() >= 128)
      m_wakes.erase(std::min_element(m_wakes.begin(), m_wakes.end(),
                                     [](const Wake &a, const Wake &b) { return a.now() * a.radius < b.now() * b.radius; }));
    m_wakes.push_back(wake);
  }

  float FlowWakes::left(const float (&position)[3], float radius) const {
    float left = 1;
    for (const auto &wake : m_wakes) {
      if (distance(wake.position, position) >= wake.radius + radius * .5f)
        continue;
      // (Something small takes little out of a large source.)
      const float size = radius > wake.radius ? wake.radius * wake.radius / (radius * radius) : 1.f;
      left = std::min(left, 1 - wake.now() * size);
    }
    return left;
  }

  float FlowWakes::stirred() const {
    float most = 0;
    for (const auto &wake : m_wakes)
      most = std::max(most, wake.now() * std::min(wake.radius * m_metres, 1.f));
    return most;
  }
} // namespace remix::physics

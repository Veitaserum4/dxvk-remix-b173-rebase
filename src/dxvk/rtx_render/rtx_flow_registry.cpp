#include "rtx_flow_registry.h"
#include "../../lssusd/usd_include_begin.h"
#include <pxr/usd/usdLux/blackbody.h>
#include "../../lssusd/usd_include_end.h"
#include <algorithm>
#include <cmath>
#include <iterator>
#include <limits>

namespace dxvk::flow {
  namespace {
    constexpr uint32_t kExplosionFlags = REMIXAPI_EXPLOSION_NO_LIGHT_EXT | REMIXAPI_EXPLOSION_NO_SMOKE_EXT | REMIXAPI_EXPLOSION_UNDERWATER_EXT |
                                    REMIXAPI_EXPLOSION_SOURCES_EXT;
    constexpr uint32_t kSourceFlags = REMIXAPI_VOLUME_SOURCE_FIRE_EXT | REMIXAPI_VOLUME_SOURCE_SMOKE_EXT | REMIXAPI_VOLUME_SOURCE_FLAME_EXT |
                                     REMIXAPI_VOLUME_SOURCE_SPLASH_EXT | REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT |
                                     REMIXAPI_VOLUME_SOURCE_PUSH_EXT | REMIXAPI_VOLUME_SOURCE_SHOT_EXT | REMIXAPI_VOLUME_SOURCE_VIEW_EXT;
    constexpr uint32_t kLoneFlags = REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT | REMIXAPI_VOLUME_SOURCE_PUSH_EXT | REMIXAPI_VOLUME_SOURCE_SHOT_EXT;
    bool finite(const remixapi_Float3D& v) {
      return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }
  } // namespace

  const char* validateExplosion(const remixapi_ExplosionInfoEXT& info) {
    if (info.sType != REMIXAPI_STRUCT_TYPE_EXPLOSION_INFO_EXT) {
      return "wrong sType";
    }
    if (info.flags & ~kExplosionFlags) {
      return "unknown flag";
    }
    if (!finite(info.position) || !finite(info.velocity)) {
      return "position or velocity not finite";
    }
    if (!std::isfinite(info.radius) || info.radius <= 0) {
      return "radius not above 0";
    }
    if (!std::isfinite(info.energy) || info.energy < .1f || info.energy > 10) {
      return "energy outside 0.1..10";
    }
    if (!std::isfinite(info.duration) || (info.duration != 0 && (info.duration < .02f || info.duration > 2))) {
      return "duration outside 0.02..2";
    }
    if (!std::isfinite(info.smoke) || info.smoke < 0 || info.smoke > 4) {
      return "smoke outside 0..4";
    }
    return nullptr;
  }

  // The shade its chain tells: -1 when it does not, NaN when it is no number.
  static float sourceShade(const remixapi_VolumeSourceEXT& source) {
    for (auto next = static_cast<const remixapi_VolumeSourceShadeEXT*>(source.pNext); next;
         next = static_cast<const remixapi_VolumeSourceShadeEXT*>(next->pNext)) {
      if (next->sType == REMIXAPI_STRUCT_TYPE_VOLUME_SOURCE_SHADE_EXT) {
        return next->shade >= 0 && next->shade <= 1 ? next->shade : std::numeric_limits<float>::quiet_NaN();
      }
    }
    return -1;
  }

  const char* validateVolumeSource(const remixapi_VolumeSourceEXT& source) {
    if (source.sType != REMIXAPI_STRUCT_TYPE_VOLUME_SOURCE_EXT) {
      return "wrong sType";
    }
    if (!(source.flags & kSourceFlags) || (source.flags & ~kSourceFlags)) {
      return "no or unknown flags";
    }
    if ((source.flags & REMIXAPI_VOLUME_SOURCE_FLAME_EXT) && (source.flags & ~REMIXAPI_VOLUME_SOURCE_VIEW_EXT) != REMIXAPI_VOLUME_SOURCE_FLAME_EXT) {
      return "FLAME with FIRE or SMOKE";
    }
    if ((source.flags & REMIXAPI_VOLUME_SOURCE_VIEW_EXT) && !(source.flags & REMIXAPI_VOLUME_SOURCE_FLAME_EXT)) {
      return "VIEW without FLAME";
    }
    if ((source.flags & REMIXAPI_VOLUME_SOURCE_SPLASH_EXT) && source.flags != REMIXAPI_VOLUME_SOURCE_SPLASH_EXT) {
      return "SPLASH with another flag";
    }
    if ((source.flags & kLoneFlags) && (source.flags & (source.flags - 1))) {
      return "VAPOUR, PUSH or SHOT with another flag";
    }
    if (!finite(source.position) || !finite(source.velocity)) {
      return "position or velocity not finite";
    }
    if (!std::isfinite(source.radius) || source.radius <= 0) {
      return "radius not above 0";
    }
    if (!std::isfinite(source.density) || source.density < 0 || source.density > 4) {
      return "density outside 0..4";
    }
    if (std::isnan(sourceShade(source))) {
      return "shade outside 0..1";
    }
    return nullptr;
  }

  namespace {
    FlowFrame part(const FlowFrame& whole, const std::vector<VolumeSource>& sources, bool visible, bool flame, bool vapour) {
      FlowFrame out;
      out.enabled = whole.enabled;
      out.seconds = whole.seconds;
      out.frame = whole.frame;
      out.metersPerUnit = whole.metersPerUnit;
      out.upAxis = whole.upAxis;
      out.sources = sources;
      out.sourcesVisible = visible;
      std::copy_if(whole.groups.begin(), whole.groups.end(), std::back_inserter(out.groups),
                   [&](const SourceGroup& g) { return g.flame == flame && g.vapour == vapour; });
      return out;
    }
  } // namespace
  FlowFrame FlowFrame::smokeFrame() const {
    auto out = part(*this, sources, sourcesVisible, false, false);
    out.explosions = explosions;
    return out;
  }
  FlowFrame FlowFrame::flameFrame() const {
    return part(*this, flames, flamesVisible, true, false);
  }
  FlowFrame FlowFrame::vapourFrame() const {
    return part(*this, vapours, vapoursVisible, false, true);
  }
  FlowFrame FlowFrame::handsFrame() const {
    auto out = part(*this, hands, handsVisible, true, false);
    out.groups.clear();
    return out;
  }

  std::array<std::array<float, 4>, kFlowEmissionEntries> flowEmissionTable(const FlowEmission& emission) {
    std::array<std::array<float, 4>, kFlowEmissionEntries> table{};
    const float top = std::max(emission.temperatureMax, 1e-3f);
    const float ignition = std::clamp(emission.ignition, 0.f, top * .99f);
    for (uint32_t i = 0; i < kFlowEmissionEntries; ++i) {
      const float t = top * float(i) / float(kFlowEmissionEntries - 1);
      // Above the ignition temperature the fire's own temperature runs from
      // kelvinMin to kelvinMax: its colour, and an intensity following T^4.
      const float hot = std::clamp((t - ignition) / (top - ignition), 0.f, 1.f);
      const float kelvin = emission.kelvinMin + (emission.kelvinMax - emission.kelvinMin) * hot;
      const float relative = kelvin / std::max(emission.kelvinMax, 1.f);
      const float intensity = hot > 0 ? emission.scale * std::pow(relative, 4.f) * std::min(hot * 4, 1.f) : 0.f;
      const pxr::GfVec3f colour = pxr::UsdLuxBlackbodyTemperatureAsRgb(kelvin);
      table[i] = {colour[0] * intensity, colour[1] * intensity, colour[2] * intensity, t};
    }
    return table;
  }

  std::array<float, 3> flowEmissionAt(const std::array<std::array<float, 4>, kFlowEmissionEntries>& table, float temperatureMax,
                                      float temperature) {
    const float x = std::clamp(temperature / std::max(temperatureMax, 1e-3f), 0.f, 1.f) * (kFlowEmissionEntries - 1);
    const uint32_t i = std::min(uint32_t(x), kFlowEmissionEntries - 2);
    const float u = x - float(i);
    return {table[i][0] + (table[i + 1][0] - table[i][0]) * u, table[i][1] + (table[i + 1][1] - table[i][1]) * u,
            table[i][2] + (table[i + 1][2] - table[i][2]) * u};
  }

  remixapi_ErrorCode FlowRegistry::create(const remixapi_ExplosionInfoEXT& info, remixapi_ExplosionHandleEXT* out) {
    if (validateExplosion(info)) {
      return REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS;
    }
    std::lock_guard lock(m_mutex);
    Entry entry;
    auto& e = entry.explosion;
    e.handle = m_next++;
    e.flags = info.flags;
    e.seed = info.seed;
    e.position[0] = info.position.x, e.position[1] = info.position.y, e.position[2] = info.position.z;
    e.velocity[0] = info.velocity.x, e.velocity[1] = info.velocity.y, e.velocity[2] = info.velocity.z;
    e.radius = info.radius;
    e.energy = info.energy;
    e.duration = info.duration == 0 ? .15f : info.duration;
    e.smoke = (info.flags & REMIXAPI_EXPLOSION_NO_SMOKE_EXT) ? 0.f : info.smoke;
    e.started = true;
    m_entries.push_back(entry);
    ++m_statistics.requested;
    while (m_entries.size() > std::max(m_maxExplosions, 1u)) {
      m_entries.erase(m_entries.begin());
      ++m_statistics.dropped;
    }
    if (out) {
      *out = e.handle;
    }
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  remixapi_ErrorCode FlowRegistry::destroy(remixapi_ExplosionHandleEXT handle) {
    std::lock_guard lock(m_mutex);
    for (auto& entry : m_entries) {
      if (entry.explosion.handle == handle) {
        entry.cancelled = true;
      }
    }
    return REMIXAPI_ERROR_CODE_SUCCESS;
  }

  void FlowRegistry::reset() {
    std::lock_guard lock(m_mutex);
    m_entries.clear();
    m_sources.clear();
    m_flames.clear();
    m_splashes.clear();
    m_vapours.clear();
    m_hands.clear();
    m_pushes.clear();
    m_offered.clear();
    m_atWork.clear();
    m_groups.clear();
    m_sinceSource = m_sinceFlame = m_sinceVapour = m_sinceHands = 1e30;
    m_frame = 0;
    m_flags = 0;
    m_statistics = {};
    m_testRequested = false;
  }

  bool convertVolumeSources(const remixapi_VolumeSourceEXT* sources, uint32_t count, std::vector<VolumeSource>& out) {
    out.clear();
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
      const remixapi_VolumeSourceEXT& in = sources[i];
      if (validateVolumeSource(in) != nullptr) {
        return false;
      }
      VolumeSource source;
      source.flags = in.flags;
      source.position[0] = in.position.x;
      source.position[1] = in.position.y;
      source.position[2] = in.position.z;
      source.velocity[0] = in.velocity.x;
      source.velocity[1] = in.velocity.y;
      source.velocity[2] = in.velocity.z;
      source.radius = in.radius;
      source.density = in.density;
      source.group = in.group;
      if (const float shade = sourceShade(in); shade >= 0) {
        source.shade = shade;
      }
      out.push_back(source);
    }
    return true;
  }

  void FlowRegistry::emit(const std::vector<VolumeSource>& sources) {
    std::lock_guard lock(m_mutex);
    for (const VolumeSource& source : sources) {
      auto& list = source.flags & REMIXAPI_VOLUME_SOURCE_SPLASH_EXT ? m_splashes
        : source.flags & REMIXAPI_VOLUME_SOURCE_VIEW_EXT ? m_hands
        : source.flags & REMIXAPI_VOLUME_SOURCE_FLAME_EXT ? m_flames
        : source.flags & REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT ? m_vapours
        : source.flags & (REMIXAPI_VOLUME_SOURCE_PUSH_EXT | REMIXAPI_VOLUME_SOURCE_SHOT_EXT) ? m_pushes
        : m_sources;
      if (list.size() < m_maxSources) {
        list.push_back(source);
      }
    }
  }

  void FlowRegistry::offer(const AuthoredEmitter& emitter) {
    for (int k = 0; k < 3; ++k) {
      if (!std::isfinite(emitter.position[k]) || !std::isfinite(emitter.velocity[k])) {
        return;
      }
    }
    if (!std::isfinite(emitter.radius) || emitter.radius <= 0 || !(emitter.strength > 0)) {
      return;
    }
    std::lock_guard lock(m_mutex);
    if (m_offered.size() < 4096) {
      m_offered.push_back(emitter);
    }
  }

  void FlowRegistry::shift(const float (&delta)[3]) {
    std::lock_guard<std::mutex> lock(m_mutex);
    for (int k = 0; k < 3; ++k) {
      for (Entry& entry : m_entries) {
        if (entry.published) {
          entry.explosion.position[k] += delta[k];
        }
      }
      for (SourceGroup& group : m_groups) {
        group.min[k] += delta[k];
        group.max[k] += delta[k];
      }
    }
  }

  FlowFrame FlowRegistry::publish(const PublishSettings& settings) {
    std::lock_guard lock(m_mutex);
    m_maxExplosions = std::clamp(settings.maxExplosions, 1u, kMaxExplosions);
    FlowFrame frame;
    frame.enabled = settings.enabled;
    frame.seconds = settings.seconds;
    frame.frame = ++m_frame;
    frame.metersPerUnit = settings.metersPerUnit;
    frame.upAxis = settings.upAxis;
    const double seconds = std::max(settings.seconds, 0.0);
    std::vector<Entry> kept;
    kept.reserve(m_entries.size());
    for (auto& entry : m_entries) {
      auto& e = entry.explosion;
      entry.published = true;
      // A new explosion starts at age 0 this frame; the others move on.
      if (!e.started) {
        e.age += seconds;
      }
      // A cancelled source stops at once; its smoke lingers as any other.
      if (entry.cancelled && e.age < e.duration) {
        e.duration = float(e.age);
      }
      e.emitting = !entry.cancelled && e.age < e.duration;
      if (e.age > e.duration + std::max(settings.linger, 0.f)) {
        continue;
      }
      if (settings.enabled) {
        frame.explosions.push_back(e);
      }
      e.started = false;
      kept.push_back(entry);
    }
    m_entries.swap(kept);

    // The mods' emitters: the nearest, those at work a little preferred (two as
    // far away must not take turns).
    {
      std::vector<std::pair<float, const AuthoredEmitter*>> nearest;
      for (const auto& e : m_offered) {
        const bool working = std::find(m_atWork.begin(), m_atWork.end(), e.id) != m_atWork.end();
        float squared = 0;
        for (int k = 0; settings.eye && k < 3; ++k) {
          squared += (e.position[k] - settings.eye[k]) * (e.position[k] - settings.eye[k]);
        }
        const float metres = std::sqrt(squared) * settings.metersPerUnit;
        if (metres < e.distance * (working ? 1.1f : 1.f) &&
            std::none_of(nearest.begin(), nearest.end(), [&](const auto& n) { return n.second->id == e.id; })) {
          nearest.push_back({metres * (working ? .8f : 1.f), &e});
        }
      }
      std::stable_sort(nearest.begin(), nearest.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
      if (nearest.size() > settings.maxAuthored) {
        nearest.resize(settings.maxAuthored);
      }
      m_atWork.clear();
      for (const auto& [metres, e] : nearest) {
        m_atWork.push_back(e->id);
        VolumeSource s;
        s.flags = e->kind == AuthoredEmitter::Fire ? REMIXAPI_VOLUME_SOURCE_FLAME_EXT : REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT;
        std::copy_n(e->position, 3, s.position);
        std::copy_n(e->velocity, 3, s.velocity);
        s.radius = e->kind == AuthoredEmitter::Fire ? e->radius : e->radius / std::max(settings.spriteScale, .05f);
        s.density = std::min(e->strength, 4.f);
        s.shade = e->shade;
        s.group = e->id | 1ull << 59;
        (e->kind == AuthoredEmitter::Fire ? m_flames : m_vapours).push_back(s);
      }
      m_offered.clear();
    }

    // The frame's sources, and the groups they belong to.
    m_maxSources = std::clamp(settings.maxSources, 1u, kMaxSources);
    const double linger = std::max(settings.linger, 0.f);
    for (auto& g : m_groups) {
      g.idle += seconds, g.age += seconds;
    }
    auto gather = [&](const std::vector<VolumeSource>& sources, bool flame, bool vapour = false) {
      std::vector<uint64_t> seen; // flame groups met this frame
      for (const auto& source : sources) {
        if (!source.group) {
          continue;
        }
        auto found = std::find_if(m_groups.begin(), m_groups.end(),
                                  [&](const SourceGroup& g) { return g.id == source.group && g.flame == flame && g.vapour == vapour; });
        const bool added = found == m_groups.end();
        if (added) {
          SourceGroup g;
          g.id = source.group;
          g.flame = flame;
          g.vapour = vapour;
          m_groups.push_back(g);
          found = m_groups.end() - 1;
        }
        const bool first = flame && std::find(seen.begin(), seen.end(), source.group) == seen.end();
        if (first) {
          seen.push_back(source.group);
        }
        if (added || first) {
          for (int k = 0; k < 3; ++k) {
            found->min[k] = found->max[k] = source.position[k];
          }
        }
        found->idle = 0;
        for (int k = 0; k < 3; ++k) {
          found->min[k] = std::min(found->min[k], source.position[k] - source.radius);
          found->max[k] = std::max(found->max[k], source.position[k] + source.radius);
        }
      }
    };
    gather(m_sources, false);
    gather(m_flames, true);
    gather(m_vapours, false, true);
    m_groups.erase(std::remove_if(m_groups.begin(), m_groups.end(), [&](const SourceGroup& g) { return g.idle > linger; }), m_groups.end());
    m_sinceSource = m_sources.empty() ? m_sinceSource + seconds : 0;
    m_sinceFlame = m_flames.empty() ? m_sinceFlame + seconds : 0;
    m_sinceVapour = m_vapours.empty() ? m_sinceVapour + seconds : 0;
    m_sinceHands = m_hands.empty() ? m_sinceHands + seconds : 0;
    if (settings.enabled) {
      frame.sources.swap(m_sources);
      frame.groups = m_groups;
      frame.sourcesVisible = m_sinceSource <= linger;
      frame.flames.swap(m_flames);
      frame.flamesVisible = m_sinceFlame <= linger;
      frame.vapours.swap(m_vapours);
      frame.vapoursVisible = m_sinceVapour <= linger;
      frame.hands.swap(m_hands);
      frame.handsVisible = m_sinceHands <= std::min(linger, 1.0);
      frame.pushes.swap(m_pushes);
    }
    m_sources.clear();
    m_flames.clear();
    m_vapours.clear();
    m_hands.clear();
    m_pushes.clear();
    frame.splashes.swap(m_splashes);
    m_splashes.clear();
    // Disabled, explosions still age (and end) but none is simulated.
    m_statistics.explosions = uint32_t(frame.explosions.size());
    return frame;
  }

  void FlowRegistry::report(const SimulationReport& report) {
    std::lock_guard lock(m_mutex);
    m_statistics.activeBlocks = report.activeBlocks;
    m_statistics.volumeBytes = report.volumeBytes;
    m_statistics.latencyFrames = report.latencyFrames;
    m_statistics.simulateMilliseconds = report.milliseconds;
  }

  void FlowRegistry::setCapabilities(uint32_t flags, uint32_t maxExplosions) {
    std::lock_guard lock(m_mutex);
    m_flags = flags;
    m_maxExplosions = std::clamp(maxExplosions, 1u, kMaxExplosions);
  }

  remixapi_PhysicsCapabilitiesEXT FlowRegistry::capabilities() const {
    m_asked = true;
    std::lock_guard lock(m_mutex);
    remixapi_PhysicsCapabilitiesEXT out{};
    out.sType = REMIXAPI_STRUCT_TYPE_PHYSICS_CAPABILITIES_EXT;
    out.flags = m_flags;
    out.maxExplosions = m_maxExplosions;
    return out;
  }

  remixapi_PhysicsStatisticsEXT FlowRegistry::statistics() const {
    std::lock_guard lock(m_mutex);
    auto out = m_statistics;
    out.structSize = sizeof(out);
    out.flags = m_flags;
    return out;
  }

  void FlowRegistry::requestTest(const TestRequest& request) {
    std::lock_guard lock(m_mutex);
    m_test = request;
    m_testRequested = true;
  }

  bool FlowRegistry::takeTestRequest(TestRequest& request) {
    std::lock_guard lock(m_mutex);
    if (!m_testRequested) {
      return false;
    }
    request = m_test;
    m_testRequested = false;
    return true;
  }
} // namespace dxvk::flow

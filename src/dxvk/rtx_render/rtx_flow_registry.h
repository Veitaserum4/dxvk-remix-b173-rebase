#pragma once
#include "../../../public/include/remix/remix_physics_ext.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

// The explosions and volume sources that the API (remix_physics_ext.h), USD mods and the menu ask for. RtxFlowEffects takes
// them once a frame for the simulations, whose volumes (FlowVolume) the renderer draws. No GPU state lives here.
namespace dxvk::flow {
  inline constexpr uint32_t kMaxExplosions = 64;
  // Volume sources a frame takes at most (rtx.flow.maxSources).
  inline constexpr uint32_t kMaxSources = 1024;
  // Volume boxes a frame traces (FLOW_MAX_BOXES).
  inline constexpr uint32_t kFlowVolumeSlots = 8;
  // Entries of the temperature to radiance table (FLOW_EMISSION_ENTRIES).
  inline constexpr uint32_t kFlowEmissionEntries = 16;

  // A null message: valid.
  const char* validateExplosion(const remixapi_ExplosionInfoEXT& info);
  const char* validateVolumeSource(const remixapi_VolumeSourceEXT& source);

  struct Explosion {
    uint64_t handle = 0;
    uint32_t flags = 0, seed = 0;
    float position[3] = {}; // world units
    float velocity[3] = {}; // world units/s
    float radius = 1, energy = 1, duration = .15f, smoke = 1;
    double age = 0;        // seconds since it started, at this frame
    bool emitting = false; // its source runs this frame
    bool started = false;  // its first frame
  };

  // One frame's volume source (remixapi_VolumeSourceEXT), world units.
  struct VolumeSource {
    uint32_t flags = 0;
    float position[3] = {}, velocity[3] = {};
    float radius = 1, density = 1;
    uint64_t group = 0;
    float shade = 1; // of vapour: remixapi_VolumeSourceShadeEXT
  };
  // The sources of one host group (not 0) so far: the bounds of their
  // spheres, and seconds since the last of them (a group goes after the
  // linger time without any).
  struct SourceGroup {
    uint64_t id = 0;
    float min[3] = {}, max[3] = {};
    double idle = 0, age = 0; // since its last source, and its first
    // Of flame sources: the bounds are the last frame's with any (a fire moves).
    bool flame = false;
    bool vapour = false; // of vapour sources
  };

  // An emitter of fire, smoke or steam that a USD mod or scene places
  // offered each frame it is drawn. World units.
  struct AuthoredEmitter {
    enum Kind : uint32_t { Fire, Smoke, Steam } kind = Fire;
    uint64_t id = 0; // the same each frame, another for each instance
    float position[3] = {}, velocity[3] = {};
    float radius = 1, strength = 1, shade = 1;
    float distance = 40; // metres from the camera it works within
  };

  struct FlowFrame {
    bool enabled = false;
    double seconds = 0; // since the previous frame
    uint64_t frame = 0;
    float metersPerUnit = 1;
    uint32_t upAxis = 2;
    std::vector<Explosion> explosions; // emitting or still visible
    std::vector<VolumeSource> sources; // emitting this frame
    std::vector<SourceGroup> groups;   // seen within the linger time
    // Whether any source's smoke may still be visible (one emitted within
    // the linger time): the simulation keeps stepping.
    bool sourcesVisible = false;
    // The frame's flame sources (VOLUME_SOURCE_FLAME), likewise.
    std::vector<VolumeSource> flames;
    bool flamesVisible = false;
    std::vector<VolumeSource> splashes; // what struck water since the last frame (VOLUME_SOURCE_SPLASH)
    std::vector<VolumeSource> vapours;  // the frame's vapour sources, like its flames
    bool vapoursVisible = false;
    std::vector<VolumeSource> hands;    // the frame's flames on the viewer's hands
    bool handsVisible = false;
    std::vector<VolumeSource> pushes; // what moves the smoke (VOLUME_SOURCE_PUSH), and shots since the last frame (SHOT)
    // The explosions, the flames or the vapour alone, each as the frame of a
    // simulation of its own.
    FlowFrame smokeFrame() const;
    FlowFrame flameFrame() const;
    FlowFrame vapourFrame() const;
    FlowFrame handsFrame() const;
    bool empty() const { return explosions.empty() && sources.empty() && !sourcesVisible; }
  };

  // The simulated medium as the path tracer takes it: boxes of 8^3 bricks of
  // cells, of which only those with something in them are kept. A box starts
  // with its map, a word per brick (x fastest): where its brick is, in words
  // from the map's start, or for an empty one whether it touches a brick that is not (Near).
  // A brick is its largest smoke density and temperature (floats) and 512
  // cells, x fastest, a word each as Flow packs them (NvFlowBrickVolume.h):
  // from the low bits, the square root of the smoke over the largest (10
  // bits), the temperature over the largest (8, to the box's contrast), and
  // the sun's and the sky's transmittance through the smoke (7 each).
  struct FlowVolumeBox {
    float min[3] = {}, max[3] = {};
    uint32_t dims[3] = {}; // bricks
    uint32_t offset = 0;   // the map's first word in FlowVolume::cells
    float contrast = 1, meanSmoke = 0;
  };
  inline constexpr uint32_t kFlowBrickFar = 0, kFlowBrickNear = 1;
  // Flow's bricks as they lie in their buffer (NvFlowBrickExportParams.h): a
  // map's word above kFlowBrickNear is a brick's place in it, plus kFlowBrickFirst.
  inline constexpr uint32_t kFlowBrickFirst = 2, kFlowBrickHeader = 16, kFlowBrickWords = 516;
  struct FlowVolume {
    std::vector<FlowVolumeBox> boxes; // at most kFlowVolumeSlots
    std::vector<uint32_t> cells;      // the boxes' maps
    // The bricks: in a buffer of the renderer's that Flow wrote (a FlowTargets::Slot), or here, to be uploaded.
    std::shared_ptr<const void> owner;
    std::vector<uint32_t> bricks;
    // Where the fire is, for its lights: temperature-weighted centre (world),
    // spread (world units) and emitted power (linear RGB, the emission table's
    // radiance per metre integrated over the box's volume in cubic metres) of
    // each box.
    struct Glow {
      float centre[3] = {};
      float radius = 0;
      float power[3] = {};
    };
    std::vector<Glow> glows;
  };

  // Flow's temperature (0.. temperatureMax) to emitted radiance: blackbody
  // colour (kelvinMin at 0 to kelvinMax at temperatureMax) times an intensity
  // that rises from zero at the ignition temperature as the Stefan-Boltzmann
  // law's T^4, scaled so that temperatureMax emits `scale`.
  struct FlowEmission {
    float temperatureMax = 2, ignition = .1f;
    float kelvinMin = 1000, kelvinMax = 2600;
    float scale = 40;
  };
  std::array<std::array<float, 4>, kFlowEmissionEntries> flowEmissionTable(const FlowEmission& emission);
  // The table's radiance at temperature (linear between entries).
  std::array<float, 3> flowEmissionAt(const std::array<std::array<float, 4>, kFlowEmissionEntries>& table, float temperatureMax,
                                      float temperature);

  // Returns false, for a host's mistake, when one of the sources is not valid.
  bool convertVolumeSources(const remixapi_VolumeSourceEXT* sources, uint32_t count, std::vector<VolumeSource>& out);

  class FlowRegistry {
  public:
    remixapi_ErrorCode create(const remixapi_ExplosionInfoEXT& info, remixapi_ExplosionHandleEXT* out);
    remixapi_ErrorCode destroy(remixapi_ExplosionHandleEXT handle);
    // This frame's volume sources, added to those of earlier calls since the
    // last publish (past maxSources, dropped; flames are counted apart).
    void emit(const std::vector<VolumeSource>& sources);
    // An emitter of a mod's, for this frame. publish takes the nearest few.
    void offer(const AuthoredEmitter& emitter);
    // What is kept from earlier frames moves by delta (world units): the host's
    // positions of this frame are around the new origin already.
    void shift(const float (&delta)[3]);
    // Every explosion and statistic gone (Shutdown).
    void reset();

    struct PublishSettings {
      bool enabled = true;
      double seconds = 0;
      uint32_t maxExplosions = 8;
      uint32_t maxSources = 256;
      // Seconds an explosion stays after its source stops (its smoke fades).
      float linger = 8;
      float metersPerUnit = 1;
      uint32_t upAxis = 2;
      const float* eye = nullptr; // the camera's place (null: not known)
      float spriteScale = 1;      // a vapour source's sphere over its radius (FlowSettings)
      uint32_t maxAuthored = 12;  // emitters of mods at work at once
    };
    FlowFrame publish(const PublishSettings& settings);

    // What the simulation reports after a frame.
    struct SimulationReport {
      uint32_t activeBlocks = 0, volumeBytes = 0, latencyFrames = 0;
      float milliseconds = 0;
    };
    void report(const SimulationReport& report);
    // REMIXAPI_PHYSICS_*_EXT the runtime offers now.
    void setCapabilities(uint32_t flags, uint32_t maxExplosions);
    remixapi_PhysicsCapabilitiesEXT capabilities() const;
    // Whether a host has asked for them: it means to use the effects.
    bool asked() const { return m_asked; }
    remixapi_PhysicsStatisticsEXT statistics() const;

    // The developer UI's test explosion: asked for here, placed in front of
    // the camera by the runtime at its next Present (takeTestRequest).
    struct TestRequest {
      float energy = 1, distanceMeters = 6, radiusMeters = 2;
    };
    void requestTest(const TestRequest& request);
    bool takeTestRequest(TestRequest& request);

  private:
    struct Entry {
      Explosion explosion;
      bool cancelled = false;
      bool published = false; // in an earlier frame
    };
    mutable std::mutex m_mutex;
    mutable std::atomic<bool> m_asked{false};
    std::vector<Entry> m_entries; // oldest first
    std::vector<VolumeSource> m_sources, m_flames, m_vapours, m_hands, m_pushes;
    std::vector<VolumeSource> m_splashes; // since the last publish
    std::vector<AuthoredEmitter> m_offered;
    std::vector<uint64_t> m_atWork;    // the authored ones the last frame took
    uint32_t m_maxSources = 256;
    std::vector<SourceGroup> m_groups;
    double m_sinceSource = 1e30, m_sinceFlame = 1e30, m_sinceVapour = 1e30, m_sinceHands = 1e30; // seconds since a frame had one
    remixapi_ExplosionHandleEXT m_next = 1;
    uint64_t m_frame = 0;
    uint32_t m_flags = 0, m_maxExplosions = 8;
    remixapi_PhysicsStatisticsEXT m_statistics{};
    bool m_testRequested = false;
    TestRequest m_test;
  };

} // namespace dxvk::flow

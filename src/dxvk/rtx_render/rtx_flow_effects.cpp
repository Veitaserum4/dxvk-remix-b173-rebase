#include "rtx_flow_effects.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <future>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>

#include "dxvk_device.h"
#include "dxvk_scoped_annotation.h"
#include "rtx_context.h"
#include "rtx_flow_movers.h"
#include "rtx_flow_scene.h"
#if REMIX_HAS_FLOW
#include "rtx_flow_simulation.h"
#include "rtx_flow_targets.h"
#endif
#include "rtx_flow_volume.h"
#include "rtx_global_volumetrics.h"
#include "rtx_host_calibration.h"
#include "rtx_imgui.h"
#include "rtx_options.h"
#include "rtx_pre_exposure.h"
#include "rtx_scene_manager.h"
#include "rtx_shader_manager.h"
#include "rtx/pass/common_binding_indices.h"
#include "rtx/pass/flow/flow_args.h"

#include <rtx_shaders/flow_composite.h>
#include <rtx_shaders/flow_probe.h>
#include <rtx_shaders/flow_shadow.h>

#include "../util/util_global_time.h"

namespace dxvk {

  using namespace flow;

  static_assert(kFlowVolumeSlots == FLOW_MAX_BOXES);
  static_assert(kFlowEmissionEntries == FLOW_EMISSION_ENTRIES);

  namespace {

#define FLOW_VOLUME_PARAMETERS \
        CONSTANT_BUFFER(FLOW_BINDING_ARGS) \
        STRUCTURED_BUFFER(FLOW_BINDING_MAPS) \
        STRUCTURED_BUFFER(FLOW_BINDING_BRICKS_EXPLOSIONS) \
        STRUCTURED_BUFFER(FLOW_BINDING_BRICKS_FIRES) \
        STRUCTURED_BUFFER(FLOW_BINDING_BRICKS_VAPOUR) \
        STRUCTURED_BUFFER(FLOW_BINDING_BRICKS_HANDS)

    class FlowShadowShader : public ManagedShader {
      SHADER_SOURCE(FlowShadowShader, VK_SHADER_STAGE_COMPUTE_BIT, flow_shadow)

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS
        FLOW_VOLUME_PARAMETERS
        RW_TEXTURE2D(FLOW_BINDING_SHADOW_OUTPUT)
      END_PARAMETER()
    };

    class FlowProbeShader : public ManagedShader {
      SHADER_SOURCE(FlowProbeShader, VK_SHADER_STAGE_COMPUTE_BIT, flow_probe)

      // The triangles come from the meshes' own buffers, and the alpha test reads the surfaces' textures.
      BINDLESS_ENABLED()

      PUSH_CONSTANTS(FlowProbeArgs)

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS
        RW_STRUCTURED_BUFFER(FLOW_PROBE_BINDING_HITS)
      END_PARAMETER()
    };

    class FlowCompositeShader : public ManagedShader {
      SHADER_SOURCE(FlowCompositeShader, VK_SHADER_STAGE_COMPUTE_BIT, flow_composite)

      BINDLESS_ENABLED()

      BEGIN_PARAMETER()
        COMMON_RAYTRACING_BINDINGS
        FLOW_VOLUME_PARAMETERS
        RW_TEXTURE2D_READONLY(FLOW_BINDING_SHARED_FLAGS)
        TEXTURE2D(FLOW_BINDING_LINEAR_VIEW_Z)
        RW_TEXTURE2D_READONLY(FLOW_BINDING_PRIMARY_ATTENUATION)
        SAMPLER3D(FLOW_BINDING_RADIANCE_Y)
        SAMPLER3D(FLOW_BINDING_RADIANCE_CO_CG)
        RW_TEXTURE2D(FLOW_BINDING_COLOR)
      END_PARAMETER()
    };

#undef FLOW_VOLUME_PARAMETERS

    enum Simulation : uint32_t {
      Explosions = 0,
      Fires,
      Vapour,
      Hands,  // of the viewer: finer than the rest, in a space that moves and turns with the camera
      SimulationCount
    };
    static_assert(SimulationCount == FLOW_SIMULATIONS && Hands == FLOW_SIMULATION_VIEW);
    constexpr float kHandsGlow = 5.0f;  // How much brighter their flames are than a few centimetres of gas would be.
    constexpr float kHandsLight = 50.0f;  // And how much more light they cast, to be seen on the hands.

    // A group's site is told apart from an explosion's by the top bit.
    constexpr uint64_t kGroupSite = 1ull << 63;
    // Vapour that the runtime makes itself: plumes of blasts, and the steam of drowned fires.
    constexpr uint64_t kPlumeGroup = 1ull << 62;
    constexpr uint64_t kDrownedGroup = 1ull << 61;
    // Triangles that the smoke of one effect may meet.
    constexpr size_t kSiteTriangles = 20000;
    constexpr size_t kProbesInFlight = 6;
    constexpr size_t kProbesPerFrame = 2;
    // Past this many blocks in use the simulations step half as often, which costs about as much as a blast and a few fires.
    constexpr uint32_t kHeavyBlocks = 900;

    // What a quality stands for.
    struct Detail {
      float cells[SimulationCount];  // metres
      uint32_t blocks[SimulationCount];
      float stepsPerSecond;
      uint32_t marchSteps;
    };

    Detail currentDetail() {
      // A blast in finer cells crosses several of them in a step, which stripes its smoke.
      static constexpr Detail kDetails[] = {
        { { 0.06f, 0.03f, 0.075f, 0.007f }, { 768, 512, 384, 128 }, 30.0f, 64 },
        { { 0.04f, 0.02f, 0.05f, 0.005f }, { 1536, 1024, 768, 192 }, 60.0f, 128 },
        { { 0.04f, 0.016f, 0.04f, 0.004f }, { 2560, 1536, 1024, 256 }, 60.0f, 192 },
      };
      const FlowQuality quality = RtxFlowEffects::quality();
      if (quality != FlowQuality::Custom) {
        return kDetails[std::clamp(static_cast<int>(quality), 0, 2)];
      }
      Detail detail;
      detail.cells[Explosions] = RtxFlowEffects::ExplosionOptions::cellSize();
      detail.cells[Fires] = RtxFlowEffects::FireOptions::cellSize();
      detail.cells[Vapour] = RtxFlowEffects::VapourOptions::cellSize();
      detail.blocks[Explosions] = RtxFlowEffects::ExplosionOptions::maxBlocks();
      detail.blocks[Fires] = RtxFlowEffects::FireOptions::maxBlocks();
      detail.blocks[Vapour] = RtxFlowEffects::VapourOptions::maxBlocks();
      detail.cells[Hands] = detail.cells[Fires] * 0.25f;
      detail.blocks[Hands] = 192;
      detail.stepsPerSecond = RtxFlowEffects::stepsPerSecond();
      detail.marchSteps = RtxFlowEffects::marchSteps();
      return detail;
    }

    FlowEmission currentEmission() {
      FlowEmission emission;
      emission.temperatureMax = RtxFlowEffects::EmissionOptions::maxTemperature();
      emission.ignition = RtxFlowEffects::EmissionOptions::ignition();
      emission.kelvinMin = RtxFlowEffects::EmissionOptions::kelvinMin();
      emission.kelvinMax = RtxFlowEffects::EmissionOptions::kelvinMax();
      emission.scale = RtxFlowEffects::EmissionOptions::scale();
      return emission;
    }

    // Returns the radiance of a sphere that sends out as much light as a volume does whose emission, integrated over it, is
    // power per steradian.
    float sphereRadiance(float power, float meters) {
      return power / (3.14159265f * std::max(meters * meters, 1e-6f));
    }

    // What the emission table is multiplied by for the picture, before the pre-exposure.
    float flowDisplayScale(const std::array<float, 4>& hottest) {
      const float exposure = PreExposure::trackedExposure();
      if (RtxFlowEffects::EmissionOptions::displayLevel() > 0.0f && std::isfinite(exposure) && exposure > 0.0f) {
        return RtxFlowEffects::EmissionOptions::displayLevel() / (exposure * std::max({ hottest[0], hottest[1], hottest[2], 1e-6f }));
      }
      return HostCalibration::lightScale();
    }

    void copyTo(const Vector3& from, float (&to)[3]) {
      to[0] = from.x;
      to[1] = from.y;
      to[2] = from.z;
    }

    float distanceSquared(const float (&a)[3], const float (&b)[3]) {
      float sum = 0.0f;
      for (int k = 0; k < 3; ++k) {
        sum += (a[k] - b[k]) * (a[k] - b[k]);
      }
      return sum;
    }

    template<typename T, typename Predicate>
    void eraseIf(std::vector<T>& list, Predicate&& predicate) {
      list.erase(std::remove_if(list.begin(), list.end(), predicate), list.end());
    }

    // The scene around an effect: the triangles its smoke meets, how far below it the ground is and the water above it. A
    // probe finds them a few frames after the effect starts.
    struct Site {
      uint64_t handle = 0;
      float position[3] = {};
      float radius = 1.0f;
      bool flame = false;
      FlowTriangles triangles;
      float ground = -1.0f;
      bool hasWater = false;
      float waterHeight = 0.0f;
      bool probed = false;
      // Whether the effect has taken note of the water.
      bool waterMet = false;
    };

    struct SiteRequest {
      uint64_t handle = 0;
      float position[3] = {};
      float radius = 1.0f;
      // It may move, and what burns must not stop its own flames.
      bool flame = false;
    };

    struct ProbeRequest {
      uint32_t simulation = 0;
      SiteRequest site;
    };

    struct SiteSet {
      std::vector<Site> sites;
      FlowTriangles collision;
      uint64_t version = 0;

      Site* find(uint64_t handle) {
        const auto found = std::find_if(sites.begin(), sites.end(), [&](const Site& s) { return s.handle == handle; });
        return found == sites.end() ? nullptr : &*found;
      }

      void rebuild() {
        collision.positions.clear();
        for (const Site& site : sites) {
          collision.positions.insert(collision.positions.end(), site.triangles.positions.begin(), site.triangles.positions.end());
        }
        ++version;
      }

      void update(const std::vector<SiteRequest>& wanted, uint32_t simulation, std::vector<ProbeRequest>& probes) {
        const size_t before = sites.size();
        eraseIf(sites, [&](const Site& site) {
          return std::none_of(wanted.begin(), wanted.end(), [&](const SiteRequest& w) { return w.handle == site.handle; });
        });
        const bool changed = sites.size() != before;
        for (const SiteRequest& w : wanted) {
          Site* site = find(w.handle);
          // The scene around a fire that moved is found again.
          if (site != nullptr && !(w.flame && distanceSquared(site->position, w.position) > w.radius * w.radius)) {
            continue;
          }
          if (site == nullptr) {
            site = &sites.emplace_back();
            site->handle = w.handle;
          }
          std::copy_n(w.position, 3, site->position);
          site->radius = w.radius;
          site->flame = w.flame;
          eraseIf(probes, [&](const ProbeRequest& p) { return p.simulation == simulation && p.site.handle == w.handle; });
          probes.push_back({ simulation, w });
        }
        if (changed) {
          rebuild();
        }
      }

#if REMIX_HAS_FLOW
      FlowScene scene() const {
        FlowScene out;
        if (RtxFlowEffects::collision()) {
          out.collision = &collision;
          out.collisionVersion = version;
        }
        for (const Site& site : sites) {
          out.sites.push_back({ site.handle, site.ground });
        }
        return out;
      }
#endif
    };

    // A probe of the scene whose results are on their way back from the GPU.
    struct Probe {
      ProbeRequest request;
      Rc<DxvkBuffer> hits;
      Rc<DxvkBuffer> readback;
      uint32_t frame = 0;
      bool pending = false;
      // RtxFlowEffects::m_renderToSimulation when it was sent.
      Vector3d renderToSimulation { 0.0, 0.0, 0.0 };
    };

    // Moves a frame's sources and explosions, which are what a simulation reads of it.
    void moveFrame(FlowFrame& frame, const Vector3& by) {
      for (int k = 0; k < 3; ++k) {
        for (flow::Explosion& e : frame.explosions) {
          e.position[k] += by[k];
        }
        for (VolumeSource& s : frame.sources) {
          s.position[k] += by[k];
        }
      }
    }

    // The space of the flames on the viewer's hands: it moves and turns with the game's camera, so they stay on the hands. Its
    // third axis is the picture's up.
    struct ViewSpace {
      Vector3 axes[3];
      Vector3 eye;

      explicit ViewSpace(const RtCamera& camera)
        : axes { normalize(camera.getRight(false)), normalize(camera.getDirection(false)), normalize(camera.getUp(false)) }
        , eye(camera.getPosition(false)) {
      }

      Vector3 turned(const Vector3& way) const {
        return Vector3(dot(axes[0], way), dot(axes[1], way), dot(axes[2], way));
      }

      Vector3 into(const Vector3& at) const {
        return turned(at - eye);
      }

      Vector3 out(const Vector3& at) const {
        return eye + axes[0] * at.x + axes[1] * at.y + axes[2] * at.z;
      }

      void move(FlowFrame& frame) const {
        for (VolumeSource& s : frame.sources) {
          copyTo(into(Vector3(s.position[0], s.position[1], s.position[2])), s.position);
          copyTo(turned(Vector3(s.velocity[0], s.velocity[1], s.velocity[2])), s.velocity);
        }
        frame.upAxis = 2;
      }
    };

    // Records and submits Flow's steps beside the frame. They are on Flow's own Vulkan device, and only the next ones wait
    // for them.
    class StepThread {
    public:
      ~StepThread() {
        {
          std::lock_guard<std::mutex> guard(m_mutex);
          m_stop = true;
        }
        m_wake.notify_all();
        if (m_thread.joinable()) {
          m_thread.join();
        }
      }

      // Returns whether the work given last is done, a moment later at most. Then what it uses is the caller's again.
      bool done(std::chrono::microseconds within) {
        std::unique_lock<std::mutex> guard(m_mutex);
        return m_done.wait_for(guard, within, [&] { return !m_work; });
      }

      // Call only after done() returned true.
      void run(std::function<void()> work) {
        {
          std::lock_guard<std::mutex> guard(m_mutex);
          m_work = std::move(work);
          if (!m_thread.joinable()) {
            m_thread = std::thread([this] { loop(); });
          }
        }
        m_wake.notify_all();
      }

    private:
      void loop() {
        std::unique_lock<std::mutex> guard(m_mutex);
        for (;;) {
          m_wake.wait(guard, [&] { return m_stop || m_work; });
          if (!m_work) {
            return;
          }
          guard.unlock();
          m_work();
          guard.lock();
          m_work = {};
          m_done.notify_all();
        }
      }

      std::mutex m_mutex;
      std::condition_variable m_wake;
      std::condition_variable m_done;
      std::function<void()> m_work;
      bool m_stop = false;
      std::thread m_thread;
    };

  }

  // The simulations that are being made ready, each on a thread of its own. That can take minutes, so nothing here waits for
  // one to end: not switching the effects off (it goes on, and is there when they come back), and not the end of the game.
  struct RtxFlowEffects::Starts {
#if REMIX_HAS_FLOW
    struct Started {
      std::unique_ptr<FlowSimulation> simulation;
      std::unique_ptr<FlowSimulation> hands;  // With the fires: it runs on their device.
      std::string error;
    };

    ~Starts() {
      for (auto& start : starting) {
        drop(std::move(start));
      }
      for (auto& start : dropped) {
        leave(std::move(start));
      }
    }

    void begin(uint32_t i, const uint8_t (&deviceUuid)[VK_UUID_SIZE], const Detail& detail, bool queue) {
      std::array<uint8_t, VK_UUID_SIZE> uuid;
      std::copy_n(deviceUuid, VK_UUID_SIZE, uuid.begin());
      FlowSettings warm;
      warm.maxBlocks = detail.blocks[i];
      warm.cellSize = detail.cells[i];
      FlowSettings hands;
      hands.maxBlocks = detail.blocks[Hands];
      hands.cellSize = detail.cells[Hands];
      computeQueue = queue;
      startedAt[i] = std::chrono::steady_clock::now();
      starting[i] = std::async(std::launch::async, [uuid, warm, hands, queue, withHands = i == Fires] {
        uint8_t id[VK_UUID_SIZE];
        std::copy(uuid.begin(), uuid.end(), id);
        Started started;
        started.simulation = FlowSimulation::create(id, queue, started.error);
        if (started.simulation != nullptr) {
          started.simulation->warm(warm);
          if (withHands) {
            started.hands = FlowSimulation::beside(*started.simulation);
            started.hands->warm(hands);
          }
        }
        return started;
      });
    }

    static bool ready(const std::future<Started>& start) {
      return start.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
    }

    // Frees what is ready of those that nobody wants.
    void sweep(bool all) {
      dropped.erase(std::remove_if(dropped.begin(), dropped.end(), ready), dropped.end());
      for (auto& start : starting) {
        if (all && start.valid() && ready(start)) {
          start = {};
        }
      }
    }

    void drop(std::future<Started>&& start) {
      if (start.valid()) {
        dropped.push_back(std::move(start));
      }
    }

    // The destructor of a future waits, so one that is not ready outlives the device.
    static void leave(std::future<Started>&& start) {
      if (!ready(start)) {
        new std::future<Started>(std::move(start));
      }
    }

    // The API's thread begins the first one, the render thread the rest.
    std::mutex mutex;
    std::future<Started> starting[SimulationCount];
    std::chrono::steady_clock::time_point startedAt[SimulationCount];
    std::vector<std::future<Started>> dropped;
    bool computeQueue = false;
    bool any = false;
#endif
  };

  struct RtxFlowEffects::State {
#if REMIX_HAS_FLOW
    // The targets outlive the simulations that write them.
    std::unique_ptr<FlowTargets> targets[SimulationCount];
    std::unique_ptr<FlowSimulation> simulations[SimulationCount];
#endif
    bool failed[SimulationCount] = {};
    uint32_t losses[SimulationCount] = {};
    bool computeQueue = false;

    SiteSet sites[SimulationCount];
    std::vector<ProbeRequest> probeQueue;
    std::vector<Probe> probes;

    // The volumes last shown.
    std::array<std::shared_ptr<const FlowVolume>, SimulationCount> volumes;
    Rc<DxvkBuffer> uploadedBricks[SimulationCount];
    const FlowVolume* uploadedFrom[SimulationCount] = {};
    Rc<DxvkBuffer> args;
    Rc<DxvkBuffer> maps;
    FlowArgs argsData = {};

    // The cells of fires and steam, in metres. 0: nothing burns, there is no steam.
    float cells[SimulationCount] = {};
    // Where the flames on the hands are, in the viewer's space: each lights the hand it is on.
    std::vector<Vector3> handLights;
    // How long the grid of each has been full, in seconds.
    double crowded[SimulationCount] = {};
    double pace = 0.0;  // Seconds a frame, smoothed.
    bool slow = false;
    double clock = 0.0;  // Seconds the simulations have been given.
    uint32_t blocks = 0;
    bool heavy = false;
    size_t lights = 0;

    FlowMovers movers;
    struct Shot {
      VolumeSource source;
      double age = 0.0;
    };
    // Shots whose way through the smoke is still open.
    std::vector<Shot> shots;

    // Mist that rises off water where a blast broke its surface.
    struct Plume {
      float position[3] = {};
      float radius = 1.0f;
      float energy = 1.0f;
      double age = 0.0;
      uint64_t group = 0;
    };
    std::vector<Plume> plumes;
    uint64_t plumeSerial = 0;
    // Fires that water put out, by group, and how long ago.
    std::unordered_map<uint64_t, double> drowned;
    double sinceSteam = 1e30;

    float toSun[3] = { 0.0f, 0.0f, 1.0f };
    bool asked = false;

    // Last, because it ends before what it steps does.
    StepThread steps;

    void steamOffWater(FlowFrame& frame);
#if REMIX_HAS_FLOW
    void gatherPushes(const FlowFrame& frame, SceneManager& sceneManager, const float (&eye)[3], uint32_t frameId,
                      const Vector3& renderToSimulation, std::array<std::vector<FlowPush>, SimulationCount>& out);
#endif
  };

  bool RtxFlowEffects::isFireLight(remixapi_LightHandle handle) {
    return (reinterpret_cast<uint64_t>(handle) & 0xffffffff00000000ull) == kLightHandles;
  }

  RtxFlowEffects::RtxFlowEffects(DxvkDevice* device)
    : CommonDeviceObject(device)
    , m_starts(std::make_unique<Starts>()) {
  }

  RtxFlowEffects::~RtxFlowEffects() = default;

  void RtxFlowEffects::onDestroy() {
    m_state.reset();
    m_starts = std::make_unique<Starts>();
    m_shadowMap.reset();
  }

  remixapi_PhysicsCapabilitiesEXT RtxFlowEffects::capabilities() {
#if REMIX_HAS_FLOW
    if (enable() && warmStart()) {
      std::lock_guard<std::mutex> guard(m_starts->mutex);
      if (!m_starts->any) {
        m_starts->any = true;
        m_starts->begin(Explosions, m_device->adapter()->devicePropertiesExt().coreDeviceId.deviceUUID, currentDetail(), computeQueue());
      }
    }
#endif
    return m_registry.capabilities();
  }

  void RtxFlowEffects::shiftOrigin(const Vector3d& delta) {
    m_renderToSimulation -= delta;
    const float by[3] = { static_cast<float>(delta.x), static_cast<float>(delta.y), static_cast<float>(delta.z) };
    m_registry.shift(by);
    if (m_state == nullptr) {
      return;
    }
    State& state = *m_state;
    const Vector3 sceneUp = SceneManager::getSceneUp();
    const uint32_t upAxis = std::fabs(sceneUp.x) > 0.5f ? 0 : std::fabs(sceneUp.y) > 0.5f ? 1 : 2;
    for (SiteSet& set : state.sites) {
      for (Site& site : set.sites) {
        for (int k = 0; k < 3; ++k) {
          site.position[k] += by[k];
        }
        site.waterHeight += by[upAxis];
      }
    }
    for (int k = 0; k < 3; ++k) {
      for (ProbeRequest& request : state.probeQueue) {
        request.site.position[k] += by[k];
      }
      for (State::Shot& shot : state.shots) {
        shot.source.position[k] += by[k];
      }
      for (State::Plume& plume : state.plumes) {
        plume.position[k] += by[k];
      }
    }
    // Things that moved with the origin did not stir the air.
    state.movers = {};
  }

  void RtxFlowEffects::setQualityLevel(FlowQuality level) {
    quality.setDeferred(level);
  }

#if REMIX_HAS_FLOW
  // What moves the smoke and the fire this frame: what the host says does, new explosions near what was there before, and what
  // moves in the scene.
  void RtxFlowEffects::State::gatherPushes(const FlowFrame& frame, SceneManager& sceneManager, const float (&eye)[3], uint32_t frameId,
                                           const Vector3& renderToSimulation, std::array<std::vector<FlowPush>, SimulationCount>& out) {
    constexpr size_t kMostPushes = 64;  // Balls of each simulation.
    constexpr size_t kMostShots = 640;
    const float units = 1.0f / frame.metersPerUnit;
    const float strength = push();

    // Where there is any smoke: the volumes last shown, and a little around them.
    std::array<std::vector<FlowBounds>, SimulationCount> regions;
    bool any = false;
    for (size_t kind = 0; kind < regions.size(); ++kind) {
      if (const auto& volume = volumes[kind]; volume != nullptr && kind != Hands) {
        for (const auto& box : volume->boxes) {
          FlowBounds bounds;
          for (int k = 0; k < 3; ++k) {
            bounds.min[k] = box.min[k] - renderToSimulation[k] - 0.3f * units;
            bounds.max[k] = box.max[k] - renderToSimulation[k] + 0.3f * units;
          }
          regions[kind].push_back(bounds);
          any = true;
        }
      }
    }
    const auto overlaps = [](const std::vector<FlowBounds>& list, const FlowBounds& bounds) {
      return std::any_of(list.begin(), list.end(), [&](const FlowBounds& r) { return r.overlaps(bounds); });
    };
    const auto give = [&](const FlowPush& one) {
      FlowBounds ball;
      for (int k = 0; k < 3; ++k) {
        ball.min[k] = one.position[k] - one.radius;
        ball.max[k] = one.position[k] + one.radius;
      }
      for (size_t kind = 0; kind < regions.size(); ++kind) {
        if (out[kind].size() < kMostPushes && overlaps(regions[kind], ball)) {
          out[kind].push_back(one);
        }
      }
    };

    movers.begin(frame.seconds, frame.metersPerUnit);
    if (!any) {
      movers.end(0);
      shots.clear();
      return;
    }

    for (const VolumeSource& source : frame.pushes) {
      if (source.flags & REMIXAPI_VOLUME_SOURCE_PUSH_EXT) {
        FlowPush one;
        one.radius = source.radius;
        std::copy_n(source.position, 3, one.position);
        std::copy_n(source.velocity, 3, one.velocity);
        one.firm = std::min(source.density * strength, 1.0f);
        give(one);
      } else if (shots.size() < 24) {
        shots.push_back({ source, 0.0 });
      }
    }

    // A shot is a row of balls along the part of its way that lies in the smoke. The hole is open for a moment and closes
    // from the outside.
    constexpr double kOpenSeconds = 0.22;
    for (Shot& shot : shots) {
      const VolumeSource& source = shot.source;
      const float left = static_cast<float>(1.0 - shot.age / kOpenSeconds);
      FlowPush one;
      one.once = shot.age == 0.0;
      shot.age += frame.seconds;
      const float origin[3] = {};
      const float length = std::sqrt(distanceSquared(source.velocity, origin));
      if (!(length > 0.0f)) {
        continue;
      }
      one.cut = true;
      one.radius = std::max(source.radius * (0.45f + 0.55f * left), 0.05f * units);
      one.firm = std::min(0.3f * strength * left, 1.0f);
      for (int k = 0; k < 3; ++k) {
        one.velocity[k] = source.velocity[k] / length * 6.0f * units;
      }
      for (size_t kind = 0; kind < regions.size(); ++kind) {
        for (const FlowBounds& region : regions[kind]) {
          float from = 0.0f;
          float to = 1.0f;
          for (int k = 0; k < 3; ++k) {
            const float v = source.velocity[k];
            if (std::fabs(v) < 1e-9f) {
              if (source.position[k] < region.min[k] || source.position[k] > region.max[k]) {
                to = -1.0f;
              }
              continue;
            }
            const float a = (region.min[k] - source.position[k]) / v;
            const float b = (region.max[k] - source.position[k]) / v;
            from = std::max(from, std::min(a, b));
            to = std::min(to, std::max(a, b));
          }
          const float step = one.radius * 1.3f / length;
          for (float t = from; t <= to && out[kind].size() < kMostShots; t += step) {
            for (int k = 0; k < 3; ++k) {
              one.position[k] = source.position[k] + source.velocity[k] * t;
            }
            out[kind].push_back(one);
          }
        }
      }
    }
    eraseIf(shots, [&](const Shot& s) { return s.age > kOpenSeconds; });

    // An explosion throws the smoke that was there aside. The explosions' own simulation takes part only where another
    // explosion left some.
    for (const Explosion& e : frame.explosions) {
      if (e.age > 0.1) {
        continue;
      }
      const bool others = std::any_of(frame.explosions.begin(), frame.explosions.end(), [&](const Explosion& o) {
        const float reach = 3.0f * (e.radius + o.radius);
        return o.age > 0.7 && distanceSquared(o.position, e.position) < reach * reach;
      });
      const float radius = e.radius * 2.0f;
      const float speed = 9.0f * units * std::sqrt(std::max(e.energy, 0.1f));
      for (int i = 0; i < 14; ++i) {  // A cube's sides and corners.
        float way[3] = {};
        if (i < 6) {
          way[i / 2] = i % 2 ? 1.0f : -1.0f;
        } else {
          for (int k = 0; k < 3; ++k) {
            way[k] = (i - 6) >> k & 1 ? 0.57735f : -0.57735f;
          }
        }
        FlowPush one;
        for (int k = 0; k < 3; ++k) {
          one.position[k] = e.position[k] + way[k] * radius * 0.6f;
          one.velocity[k] = way[k] * speed;
        }
        one.radius = radius * 0.42f;
        one.firm = std::min(0.6f * strength, 1.0f);
        for (size_t kind = others ? 0 : 1; kind < out.size(); ++kind) {
          if (!regions[kind].empty()) {
            out[kind].push_back(one);
          }
        }
      }
    }

    // The scene's things. Not what is blended over the picture: glows, sparks and shafts of light move no air. A game may send
    // all sparks of a fire as one mesh, which wanders and swells as they come and go.
    for (const RtInstance* instance : sceneManager.getInstanceTable()) {
      if (instance == nullptr || instance->isHidden() || instance->getFrameLastUpdated() + 1 < frameId || instance->isViewModel() ||
          instance->getBlas() == nullptr || instance->isCreatedByRenderer() || instance->surface.alphaState.isParticle ||
          !instance->surface.alphaState.isBlendingDisabled ||
          instance->surface.alphaState.isDecal || instance->getVkInstance().mask == 0) {
        continue;
      }
      const SceneDraw& input = instance->getBlas()->input;
      const RasterGeometry& geometry = input.getGeometryData();
      const AxisAlignedBoundingBox& mesh = geometry.boundingBox.isValid() ? geometry.boundingBox : geometry.hostBounds;
      if (!mesh.isValid()) {
        continue;
      }
      Matrix4 transform = instance->getTransform();
      // A skinned mesh moves as its bones do on average.
      const SkinningData& skinning = input.getSkinningState();
      if (skinning.numBones > 0 && skinning.pBoneMatrices.size() >= skinning.numBones) {
        Matrix4 mean = skinning.pBoneMatrices[0];
        for (uint32_t bone = 1; bone < skinning.numBones; ++bone) {
          mean = mean + skinning.pBoneMatrices[bone];
        }
        transform = transform * (mean * (1.0f / static_cast<float>(skinning.numBones)));
      }
      FlowBounds local;
      copyTo(mesh.minPos, local.min);
      copyTo(mesh.maxPos, local.max);
      FlowBounds bounds = transformBounds(local, &transform[0][0]);
      // What is as large as a room belongs to the map. A door is the largest thing that moves smoke.
      float largest = 0.0f;
      for (int k = 0; k < 3; ++k) {
        largest = std::max(largest, bounds.max[k] - bounds.min[k]);
        bounds.min[k] -= units;
        bounds.max[k] += units;
      }
      if (largest * frame.metersPerUnit > 8.0f ||
          std::none_of(regions.begin(), regions.end(), [&](const auto& list) { return overlaps(list, bounds); })) {
        continue;
      }
      movers.add(instance->getId() * 0x9e3779b97f4a7c15ull, rigidBody(local), &transform[0][0], skinning.numBones == 0);
    }

    // Whoever holds the camera.
    for (int i = 0; i < 3; ++i) {
      float at[3] = { eye[0], eye[1], eye[2] };
      at[frame.upAxis] -= (0.1f + 0.55f * static_cast<float>(i)) * units;
      movers.add(1 + static_cast<uint64_t>(i), at, 0.28f * units);
    }

    for (const MovingBall& ball : movers.end(kMostPushes)) {
      FlowPush one;
      std::copy_n(ball.position, 3, one.position);
      std::copy_n(ball.velocity, 3, one.velocity);
      // It drags along some of the air around it.
      one.radius = ball.radius * 1.35f;
      one.firm = std::min(0.8f * strength, 1.0f);
      give(one);
    }
  }
#endif

  // An explosion below animated water throws up mist, and fire below it is out and hisses for a moment. The probes of the scene
  // tell where the water is.
  void RtxFlowEffects::State::steamOffWater(FlowFrame& frame) {
    const float units = 1.0f / frame.metersPerUnit;
    const uint32_t up = frame.upAxis;
    const uint32_t side0 = up == 0 ? 1 : 0;
    const uint32_t side1 = up == 2 ? 1 : 2;

    for (const Explosion& e : frame.explosions) {
      Site* site = sites[Explosions].find(e.handle);
      if (site == nullptr || !site->hasWater || site->waterMet) {
        continue;
      }
      site->waterMet = true;
      const float depth = (site->waterHeight - e.position[up]) / std::max(e.radius, 1e-6f);
      if (depth > std::max(1.5f, 3.0f * units / e.radius) || plumes.size() >= 8) {
        continue;
      }
      Plume plume;
      std::copy_n(e.position, 3, plume.position);
      plume.position[up] = site->waterHeight;
      plume.radius = e.radius * 0.22f;
      plume.energy = e.energy * std::max(1.0f - depth * 0.5f, 0.2f);
      plume.group = kPlumeGroup + ++plumeSerial;
      plumes.push_back(plume);
    }

    sinceSteam += frame.seconds;
    // Keeps a group's scene known while its mist is about.
    const auto keepGroup = [&](const float (&at)[3], float radius, uint64_t group) {
      const auto found = std::find_if(frame.groups.begin(), frame.groups.end(), [&](const SourceGroup& g) {
        return g.vapour && g.id == group;
      });
      if (found == frame.groups.end()) {
        SourceGroup made;
        made.id = group;
        made.vapour = true;
        for (int k = 0; k < 3; ++k) {
          made.min[k] = at[k] - radius;
          made.max[k] = at[k] + radius;
        }
        frame.groups.push_back(made);
      }
    };
    const auto emit = [&](const float (&at)[3], float radius, float density, float rise, uint64_t group) {
      VolumeSource source;
      source.flags = REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT;
      std::copy_n(at, 3, source.position);
      source.velocity[up] = rise;
      source.radius = radius;
      source.density = density;
      source.group = group;
      frame.vapours.push_back(source);
      sinceSteam = 0.0;
      keepGroup(at, radius, group);
    };

    for (Plume& plume : plumes) {
      const float t = static_cast<float>(plume.age / 0.45);
      if (t < 1.0f) {
        // A jet no wider than the blast broke the surface, thin at its top, and a low skirt around its foot.
        const float speed = (9.0f + 5.0f * std::sqrt(plume.energy)) * units * (1.0f - 0.6f * t);
        const float phase = static_cast<float>(plume.group % 7);
        for (int i = 0; i < 7; ++i) {
          const float along = static_cast<float>(i) / 6.0f;
          // Off the axis by turns, which makes a wisp and not a row of balls.
          const float turn = 2.4f * static_cast<float>(i) + 9.0f * t + phase;
          const float aside = plume.radius * 0.45f * (1.0f - 0.5f * along);
          float at[3];
          at[up] = plume.position[up] + plume.radius * (0.2f + (1.5f + 3.0f * t) * along);
          at[side0] = plume.position[side0] + std::cos(turn) * aside;
          at[side1] = plume.position[side1] + std::sin(turn) * aside;
          emit(at, plume.radius * (0.95f - 0.45f * along), 0.22f * (1.0f - t) * (1.0f - 0.6f * along), speed, plume.group);
        }
        for (int i = 0; i < 6; ++i) {
          const float angle = static_cast<float>(i) * 1.0472f + phase;
          float at[3];
          at[up] = plume.position[up] + plume.radius * 0.15f;
          at[side0] = plume.position[side0] + std::cos(angle) * plume.radius * (1.2f + t);
          at[side1] = plume.position[side1] + std::sin(angle) * plume.radius * (1.2f + t);
          emit(at, plume.radius * 0.8f, 0.14f * (1.0f - t), speed * 0.2f, plume.group);
        }
      }
      keepGroup(plume.position, plume.radius * 2.0f, plume.group);
      plume.age += frame.seconds;
    }
    eraseIf(plumes, [](const Plume& p) { return p.age > 8.0; });

    std::vector<uint64_t> wet;
    const auto drown = [&](const VolumeSource& source, Simulation simulation) {
      const Site* site = source.group ? sites[simulation].find(source.group | kGroupSite) : nullptr;
      if (site == nullptr || !site->hasWater || source.position[up] > site->waterHeight) {
        return false;
      }
      double& age = drowned.try_emplace(source.group, 0.0).first->second;
      if (std::find(wet.begin(), wet.end(), source.group) == wet.end()) {
        age += frame.seconds;
      }
      wet.push_back(source.group);
      if (age < 1.6 && site->waterHeight - source.position[up] < 1.5f * units &&
          std::count(wet.begin(), wet.end(), source.group) <= 8) {
        float at[3] = { source.position[0], source.position[1], source.position[2] };
        at[up] = site->waterHeight + 0.15f * units;
        emit(at, std::max(source.radius * 3.0f, 0.7f * units), 1.4f * static_cast<float>(1.0 - age / 1.6), 2.2f * units,
             source.group ^ kDrownedGroup);
      }
      return true;
    };
    eraseIf(frame.flames, [&](const VolumeSource& s) { return drown(s, Fires); });
    eraseIf(frame.sources, [&](const VolumeSource& s) { return (s.flags & REMIXAPI_VOLUME_SOURCE_FIRE_EXT) && drown(s, Explosions); });
    for (auto it = drowned.begin(); it != drowned.end();) {
      const bool gone = std::none_of(frame.groups.begin(), frame.groups.end(), [&](const SourceGroup& g) { return g.id == it->first; });
      it = gone ? drowned.erase(it) : std::next(it);
    }
    frame.vapoursVisible |= sinceSteam < 8.0;
  }

  void RtxFlowEffects::update(RtxContext& ctx) {
    ScopedCpuProfileZone();
    m_visible = false;

    if (!enable()) {
      // Explosions still age and end while the effects are off, but none is simulated.
      FlowRegistry::PublishSettings settings;
      settings.enabled = false;
      settings.seconds = std::clamp(static_cast<double>(GlobalTime::get().deltaTime()), 0.0, 0.1);
      settings.maxExplosions = maxExplosions();
      m_registry.publish(settings);
      m_registry.setCapabilities(0, maxExplosions());
      if (m_state != nullptr) {
        destroyLights(ctx, 0);
        m_state.reset();
        m_shadowMap.reset();
      }
#if REMIX_HAS_FLOW
      std::lock_guard<std::mutex> guard(m_starts->mutex);
      m_starts->sweep(true);
#endif
      return;
    }

#if REMIX_HAS_FLOW
    if (m_state == nullptr) {
      m_state = std::make_unique<State>();
    }
    State& state = *m_state;

    // A step that is not done yet holds no frame up, since a grid that grows takes tens of milliseconds.
    // This frame shows the smoke and the lights of the last one.
    if (!state.steps.done(std::chrono::milliseconds(1))) {
      m_visible = std::any_of(state.volumes.begin(), state.volumes.end(), [](const auto& v) { return v != nullptr; });
      LightManager& lightManager = ctx.getSceneManager().getLightManager();
      for (size_t i = 0; i < state.lights; ++i) {
        lightManager.addExternalLightInstance(reinterpret_cast<remixapi_LightHandle>(kLightHandles + i));
      }
      return;
    }

    SceneManager& sceneManager = ctx.getSceneManager();
    const RtCamera& camera = sceneManager.getCamera();
    const uint32_t frameId = m_device->getCurrentFrameId();
    const Detail detail = currentDetail();
    const float metersPerUnit = 1.0f / std::max(RtxOptions::getMeterToWorldUnitScale(), 1e-6f);
    const double seconds = std::clamp(static_cast<double>(GlobalTime::get().deltaTime()), 0.0, 0.1);
    const Vector3 sceneUp = SceneManager::getSceneUp();
    const uint32_t upAxis = std::fabs(sceneUp.x) > 0.5f ? 0 : std::fabs(sceneUp.y) > 0.5f ? 1 : 2;
    float eye[3];
    copyTo(camera.getPosition(), eye);
    const ViewSpace viewSpace(camera);

    FlowRegistry::TestRequest test;
    if (m_registry.takeTestRequest(test)) {
      const Vector3 at = camera.getPosition() + camera.getDirection() * (test.distanceMeters / metersPerUnit);
      remixapi_ExplosionInfoEXT info = {};
      info.sType = REMIXAPI_STRUCT_TYPE_EXPLOSION_INFO_EXT;
      info.position = { at.x, at.y, at.z };
      info.radius = test.radiusMeters / metersPerUnit;
      info.energy = std::clamp(test.energy, 0.1f, 10.0f);
      info.smoke = 1.0f;
      info.seed = m_registry.statistics().requested;
      m_registry.create(info, nullptr);
    }

    // With nothing left in the simulations, their space starts anew at the render origin, which keeps its numbers small.
    if (std::all_of(state.volumes.begin(), state.volumes.end(), [](const auto& v) { return v == nullptr; }) &&
        std::all_of(std::begin(state.sites), std::end(state.sites), [](const SiteSet& s) { return s.sites.empty(); }) && state.blocks == 0) {
      m_renderToSimulation = Vector3d(0.0);
    }
    const Vector3 renderToSimulation(m_renderToSimulation);

    readProbes(ctx, upAxis);
    sceneManager.offerReplacementEmitters(m_registry);

    FlowRegistry::PublishSettings settings;
    settings.enabled = !state.failed[Explosions];
    settings.seconds = seconds;
    settings.maxExplosions = maxExplosions();
    settings.maxSources = maxSources();
    settings.maxAuthored = maxEmitters();
    settings.linger = linger();
    settings.metersPerUnit = metersPerUnit;
    settings.upAxis = upAxis;
    settings.eye = eye;
    settings.spriteScale = ExplosionOptions::spriteScale();
    FlowFrame frame = m_registry.publish(settings);

    if (waterSteam() && VapourOptions::enable()) {
      state.steamOffWater(frame);
    }
    const FlowFrame frames[SimulationCount] = { frame.smokeFrame(), frame.flameFrame(), frame.vapourFrame(), frame.handsFrame() };
    const bool enabled[SimulationCount] = { true, FireOptions::enable(), VapourOptions::enable(), FireOptions::enable() };
    const char* const names[SimulationCount] = { "explosions", "fires", "steam", "flames in the hands" };

    std::unique_lock<std::mutex> startsGuard(m_starts->mutex);
    Starts& starts = *m_starts;
    starts.sweep(false);
    if (starts.computeQueue != computeQueue()) {
      starts.computeQueue = computeQueue();
      for (auto& start : starts.starting) {
        starts.drop(std::move(start));
      }
    }
    if (state.computeQueue != computeQueue()) {
      state.computeQueue = computeQueue();
      for (uint32_t i = 0; i < SimulationCount; ++i) {
        state.simulations[i].reset();
      }
    }

    // One whose device the driver took away starts anew. One that this happens to again and again stays off, and the host keeps
    // its own effects.
    for (uint32_t i = 0; i < SimulationCount; ++i) {
      if (state.simulations[i] != nullptr && state.simulations[i]->lost()) {
        constexpr uint32_t kMostLosses = 4;
        state.failed[i] = ++state.losses[i] >= kMostLosses;
        Logger::warn(str::format("[Flow] The GPU driver stopped the simulation of ", names[i], ": it ", state.failed[i] ? "stays off." : "starts anew."));
        if (i == Fires) {
          state.simulations[Hands].reset();
          state.volumes[Hands].reset();
        }
        state.simulations[i].reset();
        state.volumes[i].reset();
        state.cells[i] = 0.0f;
      }
    }

    // A simulation takes about a third of a second to start (its device, memory and pipelines). Each starts on a thread of its
    // own as soon as a host asks for physics effects, the first already in a main menu (capabilities), one after the other. Its
    // driver calls hold up the frame's otherwise. The hands' comes with the fires', on their device: with one device more at work
    // the driver of an RTX 5070 stopped one of them after a minute (Xid 109).
    // Without the driver's shader cache (a first start, a new driver, a full cache) it takes minutes. The capabilities leave out
    // what is still starting, so the host keeps its own sprites that long.
    const bool ahead = warmStart() && m_registry.asked();
    bool startingNow = false;
    for (uint32_t i = 0; i < SimulationCount; ++i) {
      if (!enabled[i]) {
        state.simulations[i].reset();
        continue;
      }
      if (state.simulations[i] != nullptr || state.failed[i]) {
        continue;
      }
      if (i == Hands) {
        continue;  // It comes with the fires.
      }
      const bool needed = !frames[i].empty();
      if (!starts.starting[i].valid()) {
        if (!needed && (!ahead || startingNow)) {
          continue;
        }
        starts.any = true;
        starts.begin(i, m_device->adapter()->devicePropertiesExt().coreDeviceId.deviceUUID, detail, computeQueue());
      }
      startingNow = true;
      // An explosion or a fire that comes before its simulation is ready waits for it, but not for long. Steam does not.
      constexpr auto kLongestWait = std::chrono::milliseconds(500);
      const auto until = needed && i != Vapour ? starts.startedAt[i] + kLongestWait : std::chrono::steady_clock::time_point();
      if (starts.starting[i].wait_until(until) != std::future_status::ready) {
        continue;
      }
      Starts::Started started = starts.starting[i].get();
      state.simulations[i] = std::move(started.simulation);
      if (i == Fires) {
        state.simulations[Hands] = std::move(started.hands);
      }
      if (state.simulations[i] == nullptr) {
        state.failed[i] = true;
        Logger::err(str::format("[Flow] The ", names[i], " are off: ", started.error));
      } else {
        Logger::info(str::format("[Flow] The simulation of ", names[i], " is ready."));
      }
    }

    bool starting[SimulationCount];
    for (uint32_t i = 0; i < SimulationCount; ++i) {
      starting[i] = starts.starting[i].valid();
    }
    startsGuard.unlock();

    // What each simulation needs of the scene around its effects. The top bit tells groups from explosions.
    const auto groupRequest = [&](const SourceGroup& group, float least) {
      SiteRequest request;
      request.handle = group.id | kGroupSite;
      request.flame = group.flame;
      float extent = 0.0f;
      for (int k = 0; k < 3; ++k) {
        request.position[k] = (group.min[k] + group.max[k]) * 0.5f;
        extent = std::max(extent, (group.max[k] - group.min[k]) * 0.5f);
      }
      request.radius = std::max(extent, least / metersPerUnit);
      return request;
    };
    constexpr float kLeastReach[SimulationCount] = { 1.5f, 0.75f, 1.0f, 0.1f };  // metres
    for (uint32_t i = 0; i < SimulationCount; ++i) {
      std::vector<SiteRequest> wanted;
      for (const flow::Explosion& e : frames[i].explosions) {
        wanted.push_back({ e.handle, { e.position[0], e.position[1], e.position[2] }, e.radius, false });
      }
      for (const SourceGroup& group : frames[i].groups) {
        wanted.push_back(groupRequest(group, kLeastReach[i]));
      }
      state.sites[i].update(wanted, i, state.probeQueue);
    }

    // Fewer steps for what is old, far or out of sight, and where the frames are slow, since a frame that steps twice is
    // slower still.
    if (seconds > 0.0) {
      state.pace += (seconds - state.pace) * 0.1;
    }
    state.slow = state.pace > (state.slow ? 1.0 / 55.0 : 1.0 / 45.0);
    state.clock += seconds;
    state.heavy = state.blocks > (state.heavy ? kHeavyBlocks * 3 / 4 : kHeavyBlocks);
    const Matrix4 worldToClip = camera.getViewToProjectionf() * camera.getWorldToViewf();
    const auto rate = [&](const FlowFrame& of) {
      return state.slow || state.heavy || flowCalm(of, eye, &worldToClip[0][0], calmDistance())
        ? std::min(detail.stepsPerSecond, calmStepsPerSecond())
        : detail.stepsPerSecond;
    };

    int shown = 0;
    for (uint32_t i = 0; i < SimulationCount; ++i) {
      shown += state.simulations[i] != nullptr && !frames[i].empty() ? 1 : 0;
    }

    FlowSettings base;
    base.maxBoxes = shown < 2 ? kFlowVolumeSlots : shown == 2 ? kFlowVolumeSlots / 2 : 2;
    base.cellSize = detail.cells[Explosions];
    base.maxBlocks = detail.blocks[Explosions];
    base.clock = state.clock;
    base.stepsPerSecond = rate(frames[Explosions]);
    base.smokeFade = ExplosionOptions::smokeFade();
    base.coolingRate = ExplosionOptions::coolingRate();
    base.buoyancy = ExplosionOptions::buoyancy();
    base.dustWeight = ExplosionOptions::dustWeight();
    base.vorticity = ExplosionOptions::vorticity();
    base.turbulence = ExplosionOptions::turbulence();
    base.burnRate = ExplosionOptions::burnRate();
    base.heatPerBurn = ExplosionOptions::heatPerBurn();
    base.smokePerBurn = ExplosionOptions::smokePerBurn();
    base.fuelDarkening = ExplosionOptions::fuelDarkening();
    base.expansion = ExplosionOptions::expansion();
    base.sourceScale = ExplosionOptions::sourceScale();
    base.dustSpread = ExplosionOptions::dustSpread();
    base.columnRise = ExplosionOptions::columnRise();
    base.spriteScale = ExplosionOptions::spriteScale();
    base.spriteHeat = ExplosionOptions::spriteHeat();
    base.spriteSmoke = ExplosionOptions::spriteSmoke();
    base.smokeDensity = ExplosionOptions::smokeDensity();
    base.emission = currentEmission();
    std::copy_n(state.toSun, 3, base.toSun);

    std::array<std::vector<FlowPush>, SimulationCount> pushes;
    if (push() > 0.0f && shown > 0) {
      state.gatherPushes(frame, sceneManager, eye, frameId, renderToSimulation, pushes);
    }

    FlowRegistry::SimulationReport report;
    std::vector<std::function<void()>> steps;  // Each holds copies of all that it needs.
    std::array<std::shared_ptr<const FlowVolume>, SimulationCount> volumes;
    for (uint32_t i = 0; i < SimulationCount; ++i) {
      FlowSimulation* const simulation = state.simulations[i].get();
      if (simulation == nullptr) {
        continue;
      }
      const FlowFrame& of = frames[i];
      FlowSettings flowSettings = base;

      if (i != Explosions) {
        // A pyre burns in coarser cells than a campfire, because the grid has to hold it. What is left of a fire keeps its
        // cells: other cells are another grid, in which the last flames would go out at once.
        const bool fires = i == Fires;
        if (of.empty()) {
          state.cells[i] = 0.0f;
          state.crowded[i] = 0.0;
        } else if (!of.sources.empty()) {
          const float wanted = flowCells(flowRoom(of.sources, metersPerUnit, upAxis, fires ? FireOptions::sourceScale() : ExplosionOptions::spriteScale(),
                                                  fires ? 0.35f : 0.4f, fires ? 3.0f : 0.5f),
                                         detail.cells[i], detail.blocks[i], state.cells[i]);
          const float cells = flowKeptCells(wanted, state.cells[i], simulation->report().activeBlocks, detail.blocks[i], seconds, state.crowded[i]);
          if (cells != state.cells[i] && i != Hands) {
            Logger::info(str::format("[Flow] The simulation of ", names[i], ": ", of.sources.size(), " sources, cells of ", cells, " m, ",
                                      simulation->report().activeBlocks, " of ", detail.blocks[i], " blocks."));
          }
          state.cells[i] = cells;
        }
        if (i == Hands) {
          state.cells[i] = of.empty() ? 0.0f : detail.cells[i];
        }
        flowSettings.cellSize = state.cells[i] > 0.0f ? state.cells[i] : detail.cells[i];
        flowSettings.maxBlocks = detail.blocks[i];
        flowSettings.dustWeight = 0.0f;
      }
      if (i == Fires || i == Hands) {
        // (Not where the picture says how bright flames are: many small fires need coarse cells too, and went dark in them.)
        const float large = EmissionOptions::displayLevel() > 0.0f ? 0.0f : std::clamp((flowSettings.cellSize / std::max(detail.cells[i], 1e-3f) - 1.0f) * 2.0f, 0.0f, 1.0f);
        flowSettings.phase = 0.5f;
        flowSettings.stepsPerSecond = rate(of);
        flowSettings.coolingRate = FireOptions::coolingRate();
        flowSettings.buoyancy = FireOptions::buoyancy();
        flowSettings.vorticity = FireOptions::vorticity();
        flowSettings.turbulence = FireOptions::turbulence();
        flowSettings.turbulenceSize = 0.2f;  // Licks, not billows.
        flowSettings.turbulenceSmoke = 0.2f;
        flowSettings.burnRate = FireOptions::burnRate();
        flowSettings.heatPerBurn = FireOptions::heatPerBurn();
        flowSettings.smokePerBurn = FireOptions::smokePerBurn();
        flowSettings.smokeFade = FireOptions::smokeFade();
        flowSettings.fuelDarkening = FireOptions::fuelDarkening();
        flowSettings.flameHeat = FireOptions::heat();
        flowSettings.flameFuel = FireOptions::fuel();
        flowSettings.flameScale = FireOptions::sourceScale();
        flowSettings.flameFlicker = FireOptions::flicker();
        flowSettings.temperatureScale = FireOptions::glow() * (1.0f - 0.17f * large);
        flowSettings.temperatureContrast = FireOptions::contrast() + large;
        if (i == Hands) {
          // A flame of a few centimetres is shallow, so it is hotter to look as bright, and it flickers finer.
          flowSettings.phase = 0.75f;
          flowSettings.stepsPerSecond = detail.stepsPerSecond;
          flowSettings.burnRate *= 1.4f;
          flowSettings.coolingRate *= 1.4f;
          flowSettings.flameFlicker *= 0.3f;  // In puffs it would come off the hand.
          flowSettings.turbulenceSize = 0.03f;
          flowSettings.turbulence *= 0.5f;
          flowSettings.buoyancy *= 0.5f;
          flowSettings.temperatureScale *= 1.5f;
          flowSettings.maxBoxes = std::min(base.maxBoxes, 2u);
          copyTo(viewSpace.turned(sceneUp), flowSettings.rise);
          copyTo(viewSpace.turned(Vector3(state.toSun[0], state.toSun[1], state.toSun[2])), flowSettings.toSun);
        }
      } else if (i == Vapour) {
        // Steam is soft and slow, so fewer steps show only where something stirs it.
        const bool stirred = !pushes[i].empty() ||
          std::any_of(state.plumes.begin(), state.plumes.end(), [](const State::Plume& p) { return p.age < 1.5; });
        flowSettings.phase = 0.25f;
        flowSettings.stepsPerSecond = stirred ? rate(of) : std::min(detail.stepsPerSecond, calmStepsPerSecond());
        flowSettings.coolingRate = VapourOptions::coolingRate();
        flowSettings.buoyancy = VapourOptions::buoyancy();
        flowSettings.vorticity = VapourOptions::vorticity();
        flowSettings.turbulence = VapourOptions::turbulence();
        flowSettings.turbulenceSize = 0.5f;
        flowSettings.turbulenceSmoke = 1.0f;
        flowSettings.smokeFade = VapourOptions::fade();
        flowSettings.smokeDensity = VapourOptions::density();
        flowSettings.vapourSmoke = VapourOptions::smoke();
        flowSettings.marked = true;
        flowSettings.emission.scale = 0.0f;
        flowSettings.maxBoxes = std::min(base.maxBoxes, 4u);
      }

      if (!of.empty()) {
        volumes[i] = simulation->newest();
      }
      const FlowRegistry::SimulationReport& one = simulation->report();
      report.activeBlocks += one.activeBlocks;
      report.volumeBytes += one.volumeBytes;
      report.latencyFrames = std::max(report.latencyFrames, one.latencyFrames);
      report.milliseconds += one.milliseconds;

      FlowScene scene = state.sites[i].scene();
      scene.pushes = std::move(pushes[i]);
      for (FlowPush& one : scene.pushes) {
        for (int k = 0; k < 3; ++k) {
          one.position[k] += renderToSimulation[k];
        }
      }
      FlowFrame placed = of;
      if (i == Hands) {
        viewSpace.move(placed);
      } else {
        moveFrame(placed, renderToSimulation);
      }
      FlowTargetSource source;
      if (sharedMemory() && !of.empty()) {
        if (state.targets[i] == nullptr) {
          state.targets[i] = std::make_unique<FlowTargets>(m_device);
        }
        if (!state.targets[i]->failed()) {
          source = [targets = state.targets[i].get()](uint64_t bytes) { return targets->acquire(bytes); };
        }
      } else if (state.targets[i] != nullptr) {
        state.targets[i]->trim();
      }
      // The steps read the collision triangles, which change only while no step runs.
      steps.push_back([simulation, of = std::move(placed), flowSettings, scene = std::move(scene), source = std::move(source)] {
        simulation->step(of, flowSettings, scene, source);
      });
    }
    if (!steps.empty()) {
      state.steps.run([steps = std::move(steps)] {
        for (const auto& step : steps) {
          step();
        }
      });
    }
    state.volumes = std::move(volumes);
    state.blocks = report.activeBlocks;
    m_registry.report(report);
    m_visible = std::any_of(state.volumes.begin(), state.volumes.end(), [](const auto& v) { return v != nullptr; });

    uint32_t flags = 0;
    const auto offered = [&](uint32_t i) { 
      return enabled[i] && !state.failed[i] && (state.simulations[i] != nullptr || (!ahead && !starting[i]));
    };
    if (offered(Explosions)) {
      flags = REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT | REMIXAPI_PHYSICS_TRACED_VOLUMES_EXT;
      flags |= offered(Fires) ? REMIXAPI_PHYSICS_FLAME_SOURCES_EXT : 0u;
      flags |= offered(Vapour) ? REMIXAPI_PHYSICS_VAPOUR_SOURCES_EXT : 0u;
      flags |= enabled[Hands] && state.simulations[Hands] != nullptr ? REMIXAPI_PHYSICS_VIEW_SOURCES_EXT : 0u;
      flags |= push() > 0.0f ? REMIXAPI_PHYSICS_PUSH_SOURCES_EXT : 0u;
    }
    m_registry.setCapabilities(flags, maxExplosions());

    updateLights(ctx, frame, metersPerUnit);
#endif
  }

  void RtxFlowEffects::destroyLights(RtxContext& ctx, size_t kept) {
    LightManager& lightManager = ctx.getSceneManager().getLightManager();
    for (size_t i = kept; i < m_state->lights; ++i) {
      lightManager.removeExternalLight(reinterpret_cast<remixapi_LightHandle>(kLightHandles + i));
    }
    m_state->lights = std::min(m_state->lights, kept);
  }

  // A sphere light at each box's fire or, before the first volume of an explosion has come back, at the explosion.
  void RtxFlowEffects::updateLights(RtxContext& ctx, const FlowFrame& frame, float metersPerUnit) {
    State& state = *m_state;
    const Vector3 renderToSimulation(m_renderToSimulation);
    struct Glow {
      Vector3 centre;
      float radius;
      Vector3 radiance;
    };
    std::vector<Glow> glows;

    const bool lit = frame.flamesVisible ||
      std::any_of(frame.explosions.begin(), frame.explosions.end(),
                  [](const flow::Explosion& e) { return !(e.flags & REMIXAPI_EXPLOSION_NO_LIGHT_EXT); }) ||
      std::any_of(frame.sources.begin(), frame.sources.end(),
                  [](const VolumeSource& s) { return s.flags & REMIXAPI_VOLUME_SOURCE_FIRE_EXT; });
    // The flames on the hands light them, whatever lights the game's other fires.
    const auto& flamesOnHands = state.volumes[Hands];
    if (flamesOnHands != nullptr && FireOptions::viewLight() > 0.0f) {
      const ViewSpace viewSpace(ctx.getSceneManager().getCamera());
      if (!frame.hands.empty()) {
        state.handLights.clear();
        // Of the flame, not of its foot, and on the viewer's side of it: from between the fingers it would light only what is
        // turned away.
        const Vector3 over = (SceneManager::getSceneUp() * 0.06f - viewSpace.axes[1] * 0.06f) * (1.0f / metersPerUnit);
        uint64_t last = 0;
        for (const VolumeSource& s : frame.hands) {
          if (state.handLights.empty() || s.group != last) {
            state.handLights.push_back(viewSpace.into(Vector3(s.position[0], s.position[1], s.position[2]) + over));
          }
          last = s.group;
        }
      }
      Vector3 power(0.0f);
      for (const FlowVolume::Glow& g : flamesOnHands->glows) {
        power += Vector3(g.power[0], g.power[1], g.power[2]);
      }
      const auto hottest = flowEmissionTable(currentEmission()).back();
      const float scale = FireOptions::viewLight() * kHandsLight * flowDisplayScale(hottest) / std::max(HostCalibration::lightScale(), 1e-6f) /
        static_cast<float>(std::max<size_t>(state.handLights.size(), 1));
      const float radius = 0.02f / metersPerUnit;
      if (power.x + power.y + power.z > 0.0f) {
        for (const Vector3& at : state.handLights) {
          Glow glow { viewSpace.out(at), radius, Vector3(0.0f) };
          for (int c = 0; c < 3; ++c) {
            glow.radiance[c] = sphereRadiance(power[c] * scale, 0.02f);
          }
          glows.push_back(glow);
        }
      }
    }
    const size_t onHands = glows.size();

    if (lit && lightScale() > 0.0f) {
      const float smallest = currentDetail().cells[Explosions] / metersPerUnit;
      for (const auto& volume : state.volumes) {
        if (volume == nullptr || &volume == &state.volumes[Hands]) {
          continue;
        }
        for (const FlowVolume::Glow& g : volume->glows) {
          if (g.power[0] + g.power[1] + g.power[2] <= 0.0f) {
            continue;
          }
          // Within the fire's spread, because its light leaves from where most of it burns.
          const float radius = std::max(g.radius * 0.6f, smallest);
          Glow glow { Vector3(g.centre[0], g.centre[1], g.centre[2]) - renderToSimulation, radius, Vector3(0.0f) };
          for (int c = 0; c < 3; ++c) {
            glow.radiance[c] = sphereRadiance(g.power[c], radius * metersPerUnit) * lightScale();
          }
          glows.push_back(glow);
        }
      }
      const auto emission = flowEmissionTable(currentEmission());
      for (const flow::Explosion& e : frame.explosions) {
        if ((e.flags & REMIXAPI_EXPLOSION_NO_LIGHT_EXT) || e.age > 0.12) {
          continue;
        }
        bool covered = false;
        if (const auto& volume = state.volumes[Explosions]) {
          for (const FlowVolumeBox& box : volume->boxes) {
            bool inside = true;
            for (int k = 0; k < 3; ++k) {
              const float at = e.position[k] + renderToSimulation[k];
              inside &= at >= box.min[k] && at <= box.max[k];
            }
            covered |= inside;
          }
        }
        if (covered) {
          continue;
        }
        // The flash: the hottest gas's emission over a sphere of a third of the fireball.
        const float radius = e.radius * 0.35f;
        const float meters = radius * metersPerUnit;
        const float volume = 4.18879f * meters * meters * meters * 0.3f * e.energy;
        Glow glow { Vector3(e.position[0], e.position[1], e.position[2]), radius, Vector3(0.0f) };
        for (int c = 0; c < 3; ++c) {
          glow.radiance[c] = sphereRadiance(emission.back()[c] * volume, meters) * lightScale();
        }
        glows.push_back(glow);
      }
    }

    LightManager& lightManager = ctx.getSceneManager().getLightManager();
    destroyLights(ctx, glows.size());
    for (size_t i = 0; i < glows.size(); ++i) {
      // The lights go into visible fog, but not into the radiance cache that lights the smoke otherwise: the smoke has its
      // fire's light already, and the cache would keep it glowing after the fire.
      // (Not those on the hands: the fog around the camera would be all aglow.)
      const float volumetricScale = RtxGlobalVolumetrics::enable() && i >= onHands ? 1.0f : 0.0f;
      const auto handle = reinterpret_cast<remixapi_LightHandle>(kLightHandles + i);
      const std::optional<RtSphereLight> sphere =
        RtSphereLight::tryCreate(glows[i].centre, glows[i].radiance, glows[i].radius, RtLightShaping(), volumetricScale, kLightHandles + i);
      if (!sphere.has_value()) {
        continue;
      }
      RtLight light(*sphere);
      light.isDynamic = true;
      if (i < onHands) {
        light.setFalloff(1e6f, 0.0f);  // It is centimetres from the hand: rtx.hostCalibration.nearLightLimit would leave nothing of it.
      }
      lightManager.addExternalLight(handle, light);
      lightManager.addExternalLightInstance(handle);
    }
    state.lights = glows.size();
  }

  void RtxFlowEffects::prepareFrame(RtxContext& ctx) {
    m_shadowArgs = {};
    if (!m_visible || m_state == nullptr) {
      return;
    }
    ScopedCpuProfileZone();
    State& state = *m_state;
    FlowArgs& args = state.argsData;
    args = {};

    // The scene's sun is its brightest distant light.
    float brightest = 0.0f;
    Vector3 toSun(state.toSun[0], state.toSun[1], state.toSun[2]);
    for (const RtLight* light : ctx.getSceneManager().getLightManager().getLinearizedLights()) {
      if (light == nullptr || light->getType() != RtLightType::Distant) {
        continue;
      }
      const RtDistantLight& distant = light->getDistantLight();
      // A distant light's radiance is what a white surface that faces it reflects, whatever its angle is.
      const float scale = 3.14159265f * PreExposure::get() * (light->isSkyProviderLight ? 1.0f : HostCalibration::lightScale());
      const Vector3 irradiance = distant.getRadiance() * scale;
      const float luminance = irradiance.x * 0.2126f + irradiance.y * 0.7152f + irradiance.z * 0.0722f;
      if (luminance > brightest) {
        brightest = luminance;
        toSun = normalize(-distant.getDirection());
        args.sunIrradiance = irradiance;
        args.sunBehindClouds = light->atmosphereCloudShadowed;
        args.sunInCache = distant.getVolumetricRadianceScale();
      }
    }
    copyTo(toSun, state.toSun);

    const Detail detail = currentDetail();
    const FlowEmission emission = currentEmission();
    const float metersPerUnit = 1.0f / std::max(RtxOptions::getMeterToWorldUnitScale(), 1e-6f);
    const float large = state.cells[Fires] > 0.0f && !(EmissionOptions::displayLevel() > 0.0f)
      ? std::clamp((state.cells[Fires] / std::max(detail.cells[Fires], 1e-3f) - 1.0f) * 2.0f, 0.0f, 1.0f)
      : 0.0f;
    for (uint32_t i = 0; i < SimulationCount; ++i) {
      FlowMediumArgs& medium = args.media[i];
      medium.density = i == Vapour ? VapourOptions::density() : ExplosionOptions::smokeDensity();
      medium.albedo = i == Vapour ? VapourOptions::color() : ExplosionOptions::smokeColor();
      // Where the picture says how bright flames are, a little of it everywhere: a deep fire would be plain white.
      medium.soot = i == Fires ? FireOptions::soot() * (EmissionOptions::displayLevel() > 0.0f ? 0.22f : large) : 0.0f;
      medium.marked = i == Vapour;
      medium.glow = i == Hands ? kHandsGlow : 1.0f;
    }
    const auto table = flowEmissionTable(emission);
    const float glowScale = PreExposure::get() * flowDisplayScale(table.back());
    for (uint32_t i = 0; i < FLOW_EMISSION_ENTRIES; ++i) {
      args.emission[i] = vec4(table[i][0] * glowScale, table[i][1] * glowScale, table[i][2] * glowScale, table[i][3]);
    }
    args.marchSteps = detail.marchSteps;
    args.maxTemperature = emission.temperatureMax;
    args.metersPerUnit = metersPerUnit;

    const Vector3 renderToSimulation(m_renderToSimulation);
    std::vector<uint32_t> maps;
    Vector3 low(1e30f);
    Vector3 high(-1e30f);
    // The world axes of the shadow map.
    const Vector3 aside = std::fabs(toSun.z) < 0.9f ? Vector3(0.0f, 0.0f, 1.0f) : Vector3(1.0f, 0.0f, 0.0f);
    const Vector3 right = normalize(cross(aside, toSun));
    const Vector3 up = cross(toSun, right);
    for (uint32_t i = 0; i < SimulationCount; ++i) {
      const auto& volume = state.volumes[i];
      if (volume == nullptr) {
        continue;
      }
      const Vector3 offset = i == Hands ? Vector3(0.0f) : renderToSimulation;
      const uint32_t first = static_cast<uint32_t>(maps.size());
      maps.insert(maps.end(), volume->cells.begin(), volume->cells.end());
      for (size_t b = 0; b < volume->boxes.size() && args.boxCount < FLOW_MAX_BOXES; ++b) {
        const FlowVolumeBox& box = volume->boxes[b];
        const FlowVolume::Glow& glow = volume->glows[b];
        FlowBoxArgs& out = args.boxes[args.boxCount++];
        const Vector3 minimum = Vector3(box.min[0], box.min[1], box.min[2]) - offset;
        const Vector3 maximum = Vector3(box.max[0], box.max[1], box.max[2]) - offset;
        out.minimum = minimum;
        out.maximum = maximum;
        out.simulation = i;
        out.mapOffset = first + box.offset;
        out.size.x = box.dims[0];
        out.size.y = box.dims[1];
        out.size.z = box.dims[2];
        out.contrast = box.contrast;
        out.meanSmoke = box.meanSmoke;
        // The steam has its own glow of zero.
        out.firePower = vec3(glow.power[0] * glowScale, glow.power[1] * glowScale, glow.power[2] * glowScale);
        out.fireCentre = Vector3(glow.centre[0], glow.centre[1], glow.centre[2]) - offset;
        out.fireSpread = glow.radius;
        for (int corner = 0; corner < 8 && i != Hands; ++corner) {
          const Vector3 at(corner & 1 ? maximum.x : minimum.x, corner & 2 ? maximum.y : minimum.y, corner & 4 ? maximum.z : minimum.z);
          const Vector3 seen(dot(at, right), dot(at, up), dot(at, toSun));
          for (int k = 0; k < 3; ++k) {
            low[k] = std::min(low[k], seen[k]);
            high[k] = std::max(high[k], seen[k]);
          }
        }
      }

      // The bricks are in a buffer that Flow wrote, or come through system memory.
      if (state.uploadedFrom[i] != volume.get()) {
        state.uploadedFrom[i] = volume.get();
#if REMIX_HAS_FLOW
        if (volume->owner != nullptr) {
          state.uploadedBricks[i] = std::static_pointer_cast<const FlowTargets::Slot>(volume->owner)->buffer;
        } else
#endif
        if (!volume->bricks.empty()) {
          DxvkBufferCreateInfo info;
          info.size = volume->bricks.size() * sizeof(uint32_t);
          info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
          info.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
          info.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
          state.uploadedBricks[i] = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "Flow bricks");
          ctx.writeToBuffer(state.uploadedBricks[i], 0, info.size, volume->bricks.data());
        }
      }
    }
    if (args.boxCount == 0) {
      m_visible = false;
      return;
    }

    const ViewSpace viewSpace(ctx.getSceneManager().getCamera());
    for (int k = 0; k < 3; ++k) {
      const Vector3& axis = viewSpace.axes[k];
      args.viewAxes[k] = vec4(axis.x, axis.y, axis.z, -dot(axis, viewSpace.eye));
    }

    // (No box but the hands' leaves the bounds empty.)
    if (sunShadow() && brightest > 0.0f && low.x <= high.x) {
      const Vector3 size = high - low;
      const Vector3 origin = right * low.x + up * low.y + toSun * low.z;
      m_shadowArgs.toSun = toSun;
      m_shadowArgs.enable = 1;
      m_shadowArgs.origin = origin;
      m_shadowArgs.right = right;
      m_shadowArgs.up = up;
      m_shadowArgs.inverseWidth = 1.0f / std::max(size.x, 1e-6f);
      m_shadowArgs.inverseHeight = 1.0f / std::max(size.y, 1e-6f);
    } else {
      m_shadowArgs.toSun = toSun;
    }
    args.shadow = m_shadowArgs;

    const size_t mapBytes = maps.size() * sizeof(uint32_t);
    if (state.maps == nullptr || state.maps->info().size < mapBytes) {
      DxvkBufferCreateInfo info;
      info.size = align<VkDeviceSize>(mapBytes * 2, 65536);
      info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
      info.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
      info.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
      state.maps = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "Flow maps");
    }
    ctx.writeToBuffer(state.maps, 0, mapBytes, maps.data());
  }

  namespace {
    void bindVolume(RtxContext& ctx, const Rc<DxvkBuffer>& args, const Rc<DxvkBuffer>& maps, const Rc<DxvkBuffer> (&bricks)[SimulationCount]) {
      ctx.bindResourceBuffer(FLOW_BINDING_ARGS, DxvkBufferSlice(args));
      ctx.bindResourceBuffer(FLOW_BINDING_MAPS, DxvkBufferSlice(maps));
      for (uint32_t i = 0; i < SimulationCount; ++i) {
        ctx.bindResourceBuffer(FLOW_BINDING_BRICKS_EXPLOSIONS + i, bricks[i] != nullptr ? DxvkBufferSlice(bricks[i]) : DxvkBufferSlice());
      }
    }
  }

  void RtxFlowEffects::dispatchShadowAndProbes(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput) {
    if (m_state == nullptr) {
      return;
    }
    State& state = *m_state;

    if (m_visible) {
      state.argsData.missLinearViewZ = 0.0f;
      if (state.args == nullptr) {
        DxvkBufferCreateInfo info;
        info.size = sizeof(FlowArgs);
        info.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        info.access = VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        state.args = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "Flow arguments");
      }
    }

    if (m_visible && m_shadowArgs.enable) {
      ScopedGpuProfileZone(&ctx, "Flow Shadow");
      if (!m_shadowMap.isValid()) {
        Rc<DxvkContext> base = &ctx;
        m_shadowMap = Resources::createImageResource(base, "flow sun shadow", { FLOW_SHADOW_SIZE, FLOW_SHADOW_SIZE, 1 }, VK_FORMAT_R32G32B32A32_SFLOAT);
      }
      ctx.writeToBuffer(state.args, 0, sizeof(FlowArgs), &state.argsData);
      ctx.bindCommonRayTracingResources(rtOutput);
      bindVolume(ctx, state.args, state.maps, state.uploadedBricks);
      ctx.bindResourceView(FLOW_BINDING_SHADOW_OUTPUT, m_shadowMap.view, nullptr);
      ctx.bindShader(VK_SHADER_STAGE_COMPUTE_BIT, FlowShadowShader::getShader());
      ctx.dispatch((FLOW_SHADOW_SIZE + 7) / 8, (FLOW_SHADOW_SIZE + 7) / 8, 1);
    }

    const Vector3 sceneUp = SceneManager::getSceneUp();
    for (size_t started = 0; started < kProbesPerFrame && !state.probeQueue.empty(); ++started) {
      auto probe = std::find_if(state.probes.begin(), state.probes.end(), [](const Probe& p) { return !p.pending; });
      if (probe == state.probes.end()) {
        if (state.probes.size() >= kProbesInFlight) {
          break;
        }
        DxvkBufferCreateInfo info;
        info.size = (FLOW_PROBE_HEADER_WORDS + FLOW_PROBE_MAX_HITS * FLOW_PROBE_HIT_WORDS) * sizeof(uint32_t);
        info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.stages = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT;
        info.access = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        Probe made;
        made.hits = m_device->createBuffer(info, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, DxvkMemoryStats::Category::RTXBuffer, "Flow probe");
        info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        info.stages = VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT;
        info.access = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_READ_BIT;
        made.readback = m_device->createBuffer(info,
          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
          DxvkMemoryStats::Category::RTXBuffer, "Flow probe readback");
        state.probes.push_back(std::move(made));
        probe = std::prev(state.probes.end());
      }
      probe->request = state.probeQueue.front();
      state.probeQueue.erase(state.probeQueue.begin());
      probe->frame = m_device->getCurrentFrameId();
      probe->pending = true;
      probe->renderToSimulation = m_renderToSimulation;

      ScopedGpuProfileZone(&ctx, "Flow Probe");
      const SiteRequest& site = probe->request.site;
      const Vector3 centre(site.position[0], site.position[1], site.position[2]);
      // Out along the ground to the dust's reach, and up to the column's.
      const Vector3 upAbsolute(std::fabs(sceneUp.x), std::fabs(sceneUp.y), std::fabs(sceneUp.z));
      const Vector3 level = Vector3(1.0f) - upAbsolute;
      FlowProbeArgs args = {};
      args.minimum = centre - (level * 3.0f + upAbsolute * 1.6f) * site.radius;
      args.maximum = centre + (level * 3.0f + upAbsolute * 4.0f) * site.radius;
      args.maxHits = FLOW_PROBE_MAX_HITS;
      args.centre = centre;
      args.up = sceneUp;
      args.waterReach = std::max(site.radius * 4.0f, 20.0f * RtxOptions::getMeterToWorldUnitScale());

      ctx.clearBuffer(probe->hits, 0, FLOW_PROBE_HEADER_WORDS * sizeof(uint32_t), 0);
      ctx.bindCommonRayTracingResources(rtOutput);
      ctx.bindResourceBuffer(FLOW_PROBE_BINDING_HITS, DxvkBufferSlice(probe->hits));
      ctx.setPushConstantBank(DxvkPushConstantBank::RTX);
      ctx.pushConstants(0, sizeof(args), &args);
      ctx.bindShader(VK_SHADER_STAGE_COMPUTE_BIT, FlowProbeShader::getShader());
      ctx.dispatch((FLOW_PROBE_RAYS + 7) / 8, (FLOW_PROBE_RAYS + 7) / 8, 1);
      ctx.copyBuffer(probe->readback, 0, probe->hits, 0, probe->hits->info().size);
    }
  }

  void RtxFlowEffects::readProbes(RtxContext& ctx, uint32_t upAxis) {
    State& state = *m_state;
    bool changed[SimulationCount] = {};
    for (Probe& probe : state.probes) {
      if (!probe.pending || probe.frame == m_device->getCurrentFrameId() || probe.readback->isInUse()) {
        continue;
      }
      probe.pending = false;
      SiteSet& set = state.sites[probe.request.simulation];
      Site* site = set.find(probe.request.site.handle);
      if (site == nullptr) {
        continue;
      }
      const uint32_t* const words = static_cast<const uint32_t*>(probe.readback->mapPtr(0));
      const uint32_t count = std::min(words[0], static_cast<uint32_t>(FLOW_PROBE_MAX_HITS));
      const auto number = [](uint32_t word) {
        float value;
        std::memcpy(&value, &word, sizeof(value));
        return value;
      };

      // Each surface's bounds, to tell what burns from what a fire stands on.
      struct Extent {
        float min[3] = { 1e30f, 1e30f, 1e30f };
        float max[3] = { -1e30f, -1e30f, -1e30f };
      };
      std::unordered_map<uint32_t, Extent> extents;
      std::set<std::pair<uint32_t, uint32_t>> seen;
      std::vector<const uint32_t*> hits;
      for (uint32_t i = 0; i < count; ++i) {
        const uint32_t* const hit = words + FLOW_PROBE_HEADER_WORDS + i * FLOW_PROBE_HIT_WORDS;
        if (!seen.emplace(hit[9], hit[10]).second) {
          continue;
        }
        hits.push_back(hit);
        Extent& extent = extents[hit[9]];
        for (int v = 0; v < 9; ++v) {
          extent.min[v % 3] = std::min(extent.min[v % 3], number(hit[v]));
          extent.max[v % 3] = std::max(extent.max[v % 3], number(hit[v]));
        }
      }

      // The hits are around the origin the probe was sent with, the site is around this frame's.
      const Vector3 toSimulation(probe.renderToSimulation);
      const Vector3 toRender(probe.renderToSimulation - m_renderToSimulation);
      site->triangles.positions.clear();
      for (const uint32_t* const hit : hits) {
        if (site->triangles.count() >= kSiteTriangles) {
          break;
        }
        if (site->flame) {
          // A small thing around the fire's middle is what burns.
          const Extent& extent = extents[hit[9]];
          bool burns = true;
          for (int k = 0; k < 3; ++k) {
            const float middle = site->position[k] - toRender[k];
            burns &= extent.min[k] <= middle + site->radius && extent.max[k] >= middle - site->radius &&
                     extent.max[k] - extent.min[k] < site->radius * 2.5f;
          }
          if (burns) {
            continue;
          }
        }
        for (int v = 0; v < 9; ++v) {
          site->triangles.positions.push_back(number(hit[v]) + toSimulation[v % 3]);
        }
      }

      float down[3] = {};
      const Vector3 sceneUp = SceneManager::getSceneUp();
      down[upAxis] = sceneUp[upAxis] > 0.0f ? -1.0f : 1.0f;
      float from[3];
      copyTo(Vector3(site->position[0], site->position[1], site->position[2]) + Vector3(m_renderToSimulation), from);
      site->ground = castRay(site->triangles, from, down, 1.5f * site->radius);
      site->hasWater = words[1] != 0;
      site->waterHeight = number(words[2]) + toRender[upAxis];
      site->probed = true;
      changed[probe.request.simulation] = true;
    }
    for (uint32_t i = 0; i < SimulationCount; ++i) {
      if (changed[i]) {
        state.sites[i].rebuild();
      }
    }
  }

  void RtxFlowEffects::composite(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput, float missLinearViewZ) {
    if (!m_visible || m_state == nullptr) {
      return;
    }
    ScopedGpuProfileZone(&ctx, "Flow Composite");
    State& state = *m_state;
    state.argsData.missLinearViewZ = missLinearViewZ;
    ctx.writeToBuffer(state.args, 0, sizeof(FlowArgs), &state.argsData);

    ctx.bindCommonRayTracingResources(rtOutput);
    bindVolume(ctx, state.args, state.maps, state.uploadedBricks);
    ctx.bindResourceView(FLOW_BINDING_SHARED_FLAGS, rtOutput.m_sharedFlags.view, nullptr);
    ctx.bindResourceView(FLOW_BINDING_LINEAR_VIEW_Z, rtOutput.m_primaryLinearViewZ.view, nullptr);
    ctx.bindResourceView(FLOW_BINDING_PRIMARY_ATTENUATION, rtOutput.m_primaryAttenuation.view, nullptr);
    const Rc<DxvkSampler> linearSampler =
      ctx.getResourceManager().getSampler(VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    const RtxGlobalVolumetrics& volumetrics = ctx.getCommonObjects()->metaGlobalVolumetrics();
    ctx.bindResourceView(FLOW_BINDING_RADIANCE_Y, volumetrics.getCurrentVolumeAccumulatedRadianceY().view, nullptr);
    ctx.bindResourceSampler(FLOW_BINDING_RADIANCE_Y, linearSampler);
    ctx.bindResourceView(FLOW_BINDING_RADIANCE_CO_CG, volumetrics.getCurrentVolumeAccumulatedRadianceCoCg().view, nullptr);
    ctx.bindResourceSampler(FLOW_BINDING_RADIANCE_CO_CG, linearSampler);
    ctx.bindResourceView(FLOW_BINDING_COLOR, rtOutput.m_compositeOutput.view(Resources::AccessType::ReadWrite), nullptr);
    ctx.bindShader(VK_SHADER_STAGE_COMPUTE_BIT, FlowCompositeShader::getShader());
    const VkExtent3D groups = util::computeBlockCount(rtOutput.m_compositeOutputExtent, VkExtent3D { 8, 8, 1 });
    ctx.dispatch(groups.width, groups.height, groups.depth);
  }

  void RtxFlowEffects::showImguiSettings() {
    RemixGui::Checkbox("Enable##flow", &enableObject());
#if !REMIX_HAS_FLOW
    ImGui::TextWrapped("This build has no NVIDIA Flow (submodules/janex), so nothing is simulated.");
#endif
#if REMIX_HAS_FLOW
    if (enable() && !(m_registry.statistics().flags & REMIXAPI_PHYSICS_FLOW_VOLUMES_EXT)) {
      ImGui::TextWrapped("Getting ready. After an update or a first start the driver compiles its shaders for a few minutes, and the game "
                         "shows its own fire and smoke until then. If this stays, see the log.");
    }
#endif
    ImGui::BeginDisabled(!enable());
    static RemixGui::ComboWithKey<FlowQuality> qualityCombo {
      "Quality##flow",
      RemixGui::ComboWithKey<FlowQuality>::ComboEntries { {
        { FlowQuality::Low, "Low" },
        { FlowQuality::Medium, "Medium" },
        { FlowQuality::High, "High" },
        { FlowQuality::Custom, "Custom" },
      } }
    };
    qualityCombo.getKey(&qualityObject());

    const remixapi_PhysicsStatisticsEXT statistics = m_registry.statistics();
    ImGui::Text("%u explosions, %u blocks, %.1f MB of smoke, %.2f ms a step (CPU)", statistics.explosions, statistics.activeBlocks,
                static_cast<float>(statistics.volumeBytes) / 1048576.0f, statistics.simulateMilliseconds);
    if (ImGui::Button("Explode in Front of the Camera")) {
      m_registry.requestTest({});
    }

    if (RemixGui::CollapsingHeader("General##flow")) {
      ImGui::PushID("rtx.flow");
      ImGui::Indent();
      RemixGui::DragInt("Most Explosions", &maxExplosionsObject(), 1.0f, 1, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragInt("Most Sources", &maxSourcesObject(), 1.0f, 1, 1024, "%d", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragInt("Most Mod Emitters", &maxEmittersObject(), 1.0f, 0, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Linger (s)", &lingerObject(), 0.06f, 0.0f, 60.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::Checkbox("Start Ahead", &warmStartObject());
      RemixGui::Checkbox("Shared Memory", &sharedMemoryObject());
      RemixGui::Checkbox("Compute Queue", &computeQueueObject());
      RemixGui::Checkbox("Collision", &collisionObject());
      RemixGui::DragFloat("Push", &pushObject(), 0.002f, 0.0f, 2.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::Checkbox("Steam off Water", &waterSteamObject());
      RemixGui::Checkbox("Smoke Shadows", &sunShadowObject());
      RemixGui::DragFloat("Light Scale", &lightScaleObject(), 0.01f, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Steps per Second", &stepsPerSecondObject(), 0.225f, 15.0f, 240.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Calm Steps per Second", &calmStepsPerSecondObject(), 0.225f, 15.0f, 240.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Calm Distance (m)", &calmDistanceObject(), 1.0f, 0.0f, 1000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragInt("March Steps", &marchStepsObject(), 1.0f, 16, 512, "%d", ImGuiSliderFlags_AlwaysClamp);
      ImGui::Unindent();
      ImGui::PopID();
    }

    if (RemixGui::CollapsingHeader("Fire Color##flow")) {
      ImGui::PushID("rtx.flow.emission");
      ImGui::Indent();
      RemixGui::DragFloat("Highest Temperature", &EmissionOptions::maxTemperatureObject(), 0.0199f, 0.1f, 20.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Ignition", &EmissionOptions::ignitionObject(), 0.01f, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Lowest Color Temperature (K)", &EmissionOptions::kelvinMinObject(), 9.5f, 500.0f, 10000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Highest Color Temperature (K)", &EmissionOptions::kelvinMaxObject(), 9.5f, 500.0f, 10000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Emission Scale", &EmissionOptions::scaleObject(), 10.0f, 0.0f, 10000.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
      ImGui::Unindent();
      ImGui::PopID();
    }

    if (RemixGui::CollapsingHeader("Explosions##flow")) {
      ImGui::PushID("rtx.flow.explosion");
      ImGui::Indent();
      RemixGui::DragFloat("Cell Size (m)", &ExplosionOptions::cellSizeObject(), 0.00099f, 0.01f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragInt("Most Blocks", &ExplosionOptions::maxBlocksObject(), 1.0f, 64, 16384, "%d", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Smoke Density", &ExplosionOptions::smokeDensityObject(), 0.1f, 0.0f, 100.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::ColorEdit3("Smoke Color", &ExplosionOptions::smokeColorObject());
      RemixGui::DragFloat("Smoke Fade", &ExplosionOptions::smokeFadeObject(), 0.01f, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Cooling Rate", &ExplosionOptions::coolingRateObject(), 0.1f, 0.0f, 100.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Buoyancy", &ExplosionOptions::buoyancyObject(), 0.1f, -50.0f, 50.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Dust Weight", &ExplosionOptions::dustWeightObject(), 0.01f, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Vorticity", &ExplosionOptions::vorticityObject(), 0.05f, 0.0f, 50.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Turbulence", &ExplosionOptions::turbulenceObject(), 0.1f, 0.0f, 100.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Burn Rate", &ExplosionOptions::burnRateObject(), 0.01999f, 0.01f, 20.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Heat per Burn", &ExplosionOptions::heatPerBurnObject(), 0.02f, 0.0f, 20.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Smoke per Burn", &ExplosionOptions::smokePerBurnObject(), 0.02f, 0.0f, 20.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Fuel Darkening", &ExplosionOptions::fuelDarkeningObject(), 0.01f, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Expansion", &ExplosionOptions::expansionObject(), 0.05f, 0.0f, 50.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Fireball Size", &ExplosionOptions::sourceScaleObject(), 0.00195f, 0.05f, 2.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Dust Spread", &ExplosionOptions::dustSpreadObject(), 0.01f, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Column Rise", &ExplosionOptions::columnRiseObject(), 0.01f, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Sprite Size", &ExplosionOptions::spriteScaleObject(), 0.00195f, 0.05f, 2.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Sprite Heat", &ExplosionOptions::spriteHeatObject(), 0.05f, 0.0f, 50.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Sprite Smoke", &ExplosionOptions::spriteSmokeObject(), 0.05f, 0.0f, 50.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      ImGui::Unindent();
      ImGui::PopID();
    }

    if (RemixGui::CollapsingHeader("Fires##flow")) {
      ImGui::PushID("rtx.flow.fire");
      ImGui::Indent();
      RemixGui::Checkbox("Enable", &FireOptions::enableObject());
      RemixGui::DragFloat("Cell Size (m)", &FireOptions::cellSizeObject(), 0.001f, 0.005f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragInt("Most Blocks", &FireOptions::maxBlocksObject(), 1.0f, 64, 16384, "%d", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Cooling Rate", &FireOptions::coolingRateObject(), 0.1f, 0.0f, 100.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Buoyancy", &FireOptions::buoyancyObject(), 0.1f, -50.0f, 50.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Vorticity", &FireOptions::vorticityObject(), 0.05f, 0.0f, 50.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Turbulence", &FireOptions::turbulenceObject(), 0.1f, 0.0f, 100.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Burn Rate", &FireOptions::burnRateObject(), 0.01999f, 0.01f, 20.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Heat per Burn", &FireOptions::heatPerBurnObject(), 0.02f, 0.0f, 20.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Smoke per Burn", &FireOptions::smokePerBurnObject(), 0.02f, 0.0f, 20.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Smoke Fade", &FireOptions::smokeFadeObject(), 0.01f, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Fuel Darkening", &FireOptions::fuelDarkeningObject(), 0.01f, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Source Heat", &FireOptions::heatObject(), 0.02f, 0.0f, 20.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Source Fuel", &FireOptions::fuelObject(), 0.02f, 0.0f, 20.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Source Size", &FireOptions::sourceScaleObject(), 0.00395f, 0.05f, 4.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Flicker", &FireOptions::flickerObject(), 0.001f, 0.0f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Glow", &FireOptions::glowObject(), 0.01f, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Contrast", &FireOptions::contrastObject(), 0.0099f, 0.1f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Soot", &FireOptions::sootObject(), 0.1f, 0.0f, 100.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      ImGui::Unindent();
      ImGui::PopID();
    }

    if (RemixGui::CollapsingHeader("Steam and Light Smoke##flow")) {
      ImGui::PushID("rtx.flow.vapour");
      ImGui::Indent();
      RemixGui::Checkbox("Enable", &VapourOptions::enableObject());
      RemixGui::DragFloat("Cell Size (m)", &VapourOptions::cellSizeObject(), 0.00099f, 0.01f, 1.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragInt("Most Blocks", &VapourOptions::maxBlocksObject(), 1.0f, 64, 16384, "%d", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Density", &VapourOptions::densityObject(), 0.1f, 0.0f, 100.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::ColorEdit3("Color", &VapourOptions::colorObject());
      RemixGui::DragFloat("Cooling Rate", &VapourOptions::coolingRateObject(), 0.1f, 0.0f, 100.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Buoyancy", &VapourOptions::buoyancyObject(), 0.1f, -50.0f, 50.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Vorticity", &VapourOptions::vorticityObject(), 0.05f, 0.0f, 50.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Turbulence", &VapourOptions::turbulenceObject(), 0.1f, 0.0f, 100.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Fade", &VapourOptions::fadeObject(), 0.01f, 0.0f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      RemixGui::DragFloat("Source Density", &VapourOptions::smokeObject(), 0.02f, 0.0f, 20.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
      ImGui::Unindent();
      ImGui::PopID();
    }
    ImGui::EndDisabled();
  }

}

// The CPU side of the simulated fire and smoke (documentation/FlowEffects.md): bricks to boxes, their maps and glows, the scene
// around an effect, what pushes the smoke, and the registry of explosions and sources.
#include "rtx_render/rtx_flow_movers.h"
#include "rtx_render/rtx_flow_registry.h"
#include "rtx_render/rtx_flow_scene.h"
#include "rtx_render/rtx_flow_volume.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace {
  using dxvk::flow::FlowVolume;
  void require(bool value, const char* message) {
    if (!value) {
      std::fprintf(stderr, "%s\n", message);
      std::exit(1);
    }
  }
  bool approx(float a, float b, float tolerance) {
    return std::abs(a - b) <= tolerance;
  }
  // A readback as Flow lays it out (NvFlowBrickExportParams.h).
  struct Readback {
    std::vector<uint32_t> words = std::vector<uint32_t>(16, 0);
    // A brick at (x, y, z), in bricks, every cell at its largest.
    Readback& brick(int x, int y, int z, float smoke, float temperature) {
      ++words[0];
      words.push_back((uint32_t(x) & 0xffff) | uint32_t(y) << 16);
      words.push_back(uint32_t(z) & 0xffff);
      uint32_t bits;
      std::memcpy(&bits, &smoke, 4), words.push_back(bits);
      std::memcpy(&bits, &temperature, 4), words.push_back(bits);
      words.insert(words.end(), 512, (smoke > 0 ? 1023u : 0) | (temperature > 0 ? 255u : 0) << 10 | 0xfffc0000u);
      return *this;
    }
    FlowVolume build(const dxvk::flow::FlowVolumeLimits& limits = {}, float cellSize = 1) const {
      FlowVolume v;
      const auto records =
          dxvk::flow::flowBrickRecords(words.data(), words.size(), limits.temperatureContrast, limits.emission.temperatureMax);
      require(dxvk::flow::buildFlowVolume(records.data(), records.size(), cellSize, limits, v), "A whole readback was refused");
      return v;
    }
  };
  uint32_t map(const FlowVolume& v, size_t box, uint32_t x, uint32_t y, uint32_t z) {
    const auto& b = v.boxes[box];
    return v.cells[b.offset + (z * b.dims[1] + y) * b.dims[0] + x];
  }
  // Which brick a place leads to.
  uint32_t at(const FlowVolume& v, size_t box, uint32_t x, uint32_t y, uint32_t z) {
    return map(v, box, x, y, z) - dxvk::flow::kFlowBrickFirst;
  }
} // namespace

int main() {
  using namespace dxvk::flow;
  require(Readback{}.build().boxes.empty(), "An empty readback made a box");
  {
    // Touching bricks become one box, a far one its own; negative places too.
    const auto v = Readback{}.brick(-1, 0, 0, 1, 0).brick(0, 0, 0, 2, 0).brick(100, 0, 0, 3, 0).build({}, .5f);
    require(v.boxes.size() == 2, "Touching bricks were not grouped apart from a far one");
    const auto& a = v.boxes[0];
    require(a.dims[0] == 2 && a.dims[1] == 1 && a.dims[2] == 1, "The grouped box had the wrong bricks");
    require(approx(a.min[0], -4, 1e-4f) && approx(a.max[0], 4, 1e-4f) && approx(a.max[1], 4, 1e-4f), "The box was not placed by cell size");
    require(at(v, 0, 0, 0, 0) == 0 && at(v, 0, 1, 0, 0) == 1 && at(v, 1, 0, 0, 0) == 2, "The map did not lead to each brick");
    require(a.offset == 0 && v.boxes[1].offset == 2, "The maps did not follow each other");
    require(approx(a.meanSmoke, 1.5f, 1e-4f), "The mean smoke was wrong");
    require(map(v, 1, 0, 0, 0) > kFlowBrickNear, "A lone brick's place read as an empty one's");
  }
  {
    // Bricks that touch at a corner only, and one two away on a diagonal: the
    // empty ones beside a brick are near, the others far.
    FlowVolumeLimits one;
    one.maxBoxes = 1;
    const auto v = Readback{}.brick(0, 0, 0, 1, 0).brick(4, 0, 0, 1, 0).build(one);
    require(v.boxes.size() == 1 && v.boxes[0].dims[0] == 5, "The box limit did not merge the groups");
    require(map(v, 0, 1, 0, 0) == kFlowBrickNear && map(v, 0, 3, 0, 0) == kFlowBrickNear && map(v, 0, 2, 0, 0) == kFlowBrickFar,
            "Empty bricks were not told apart by their neighbours");
    FlowVolumeLimits narrow = one;
    narrow.maxBoxBricks = 4;
    require(Readback{}.brick(0, 0, 0, 1, 0).brick(4, 0, 0, 1, 0).build(narrow).boxes.empty(), "A box past its bricks was kept");
  }
  {
    // More groups than slots merge to kFlowVolumeSlots; boxes never overlap.
    Readback many;
    for (int i = 0; i < 12; ++i) {
      many.brick(i * 8, 0, 0, 1, 0);
    }
    const auto v = many.build();
    require(v.boxes.size() == kFlowVolumeSlots, "Groups were not merged to the slots");
    for (size_t i = 0; i < v.boxes.size(); ++i) {
      for (size_t j = i + 1; j < v.boxes.size(); ++j) {
        require(v.boxes[i].max[0] <= v.boxes[j].min[0] || v.boxes[j].max[0] <= v.boxes[i].min[0], "Two boxes overlapped");
      }
    }
  }
  {
    // Glow: a hot brick's centre and power; a cold one gives none.
    FlowVolumeLimits limits;
    const auto v = Readback{}.brick(0, 0, 0, 0, 2).build(limits);
    require(v.glows.size() == 1, "No glow for a box");
    const auto& g = v.glows[0];
    require(approx(g.centre[0], 4, 1e-3f) && approx(g.centre[2], 4, 1e-3f), "The glow was not at the fire's centre");
    const auto table = flowEmissionTable(limits.emission);
    require(approx(g.power[0], table.back()[0] * 512, table.back()[0] * 512 * 1e-3f),
            "The glow's power was not the emission over the volume");
    require(g.radius > 3.5f && g.radius < 4.5f, "The glow's spread was wrong");
    require(Readback{}.brick(0, 0, 0, 1, 0).build(limits).glows[0].power[0] == 0, "Cold smoke glowed");
    // Between two entries of the table, their mean.
    const float step = limits.emission.temperatureMax / 15;
    const auto between = Readback{}.brick(0, 0, 0, 1, 10.5f * step).build(limits);
    require(approx(between.glows[0].power[0], (table[10][0] + table[11][0]) * 256, table[11][0] * 512 * 1e-2f),
            "A brick's histogram lost its light");
    // The power the cells are still to be taken to.
    limits.temperatureContrast = 2;
    require(Readback{}.brick(0, 0, 0, 1, .5f).build(limits).boxes[0].contrast == 2, "The contrast was lost");
  }
  {
    // A readback that is cut short, or none.
    FlowVolume v;
    require(!buildFlowVolume(nullptr, 0, 1, {}, v), "A null readback was taken");
    Readback cut;
    cut.brick(0, 0, 0, 1, 0).brick(1, 0, 0, 1, 0);
    const auto records = flowBrickRecords(cut.words.data(), cut.words.size(), 1, 2);
    auto crowded = records;
    crowded[1] = 1; // room for one of the two
    require(!buildFlowVolume(crowded.data(), crowded.size(), 1, {}, v), "Bricks their buffer had no room for were taken");
    require(!buildFlowVolume(records.data(), records.size() - 1, 1, {}, v) && v.boxes.empty(), "A readback cut short was taken");
  }
  {
    // The scene: a floor of two triangles at z 0 from -10 to 10.
    FlowTriangles triangles;
    triangles.positions = {-10, -10, 0, 10, -10, 0, 10, 10, 0, -10, -10, 0, 10, 10, 0, -10, 10, 0};
    const float origin[3] = {0, 0, 1.5f}, down[3] = {0, 0, -1}, up[3] = {0, 0, 1};
    require(approx(castRay(triangles, origin, down, 5), 1.5f, 1e-4f), "The ground was not found below");
    require(castRay(triangles, origin, down, 1) < 0, "Ground past the reach was found");
    require(castRay(triangles, origin, up, 5) < 0, "Ground was found above");
    float raised[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 10, 1};
    FlowBounds local;
    local.max[0] = local.max[1] = local.max[2] = 1;
    const auto moved = transformBounds(local, raised);
    require(approx(moved.min[2], 10, 1e-5f) && approx(moved.max[2], 11, 1e-5f), "Bounds did not follow the model");
  }
  {
    // When fewer steps will do. The camera is at the origin and looks along
    // +x, 90 degrees each way: clip x is -y, clip y is z, w is x.
    float clip[16] = {};
    clip[3] = 1, clip[4] = -1, clip[9] = 1;
    const float eye[3] = {0, 0, 0};
    dxvk::flow::FlowFrame frame;
    require(flowCalm(frame, eye, clip, 30), "A frame of nothing was lively");
    dxvk::flow::Explosion e;
    e.position[0] = 10, e.radius = 1;
    frame.explosions = {e};
    require(!flowCalm(frame, eye, clip, 30), "A new explosion in view was calm");
    require(flowCalm(frame, eye, clip, 5) && !flowCalm(frame, eye, clip, 8), "The distance is not to its smoke");
    frame.explosions[0].age = 4;
    require(flowCalm(frame, eye, clip, 30), "Old smoke was lively");
    frame.explosions[0].age = 0, frame.explosions[0].position[0] = -10;
    require(flowCalm(frame, eye, clip, 30), "An explosion behind the camera was lively");
    require(!flowCalm(frame, eye, nullptr, 30), "Without a camera something was out of sight");
    frame.explosions[0].position[0] = 10, frame.explosions[0].position[1] = 20;
    require(flowCalm(frame, eye, clip, 30), "An explosion beside the view was lively");
    frame.explosions[0].position[1] = 12;
    require(!flowCalm(frame, eye, clip, 30), "One whose smoke reaches the view was calm");
    frame.explosions.clear();
    dxvk::flow::SourceGroup fire;
    fire.min[0] = 9, fire.max[0] = 10;
    frame.groups = {fire};
    require(!flowCalm(frame, eye, clip, 30), "A burning fire was calm");
    frame.groups[0].idle = 2;
    require(flowCalm(frame, eye, clip, 30), "A fire that is out was lively");
  }
  {
    // The room a fire takes, and cells that hold it.
    std::vector<dxvk::flow::VolumeSource> fire(1);
    fire[0].radius = 10;
    const float one = flowRoom(fire, .0254f, 2, 1, .25f, 2);
    require(one > 1.5f && one < 6, "A campfire's room was wrong");
    fire.push_back(fire[0]);
    require(approx(flowRoom(fire, .0254f, 2, 1, .25f, 2), one, 1e-4f), "Flames in one place took twice the room");
    require(flowCells(one, .02f, 1024, 0) == .02f, "A campfire's cells were coarse");
    fire.clear();
    for (int i = 0; i < 48; ++i) {
      dxvk::flow::VolumeSource s;
      s.position[0] = float(i % 8) * 40, s.position[1] = float(i / 8) * 40, s.radius = 20;
      fire.push_back(s);
    }
    const float pyre = flowRoom(fire, .0254f, 2, 1, .25f, 2), cells = flowCells(pyre, .02f, 1024, 0);
    require(pyre > 100 && pyre < 260 && cells > .03f && cells < .06f, "A pyre's cells were wrong");
    require(flowCells(pyre * .8f, .02f, 1024, cells) == cells && flowCells(pyre * 1.05f, .02f, 1024, cells * 1.25f) == cells * 1.25f,
            "The cells changed with a flicker");
    require(flowCells(one, .02f, 1024, cells) == .02f && flowCells(1e9f, .02f, 1024, 0) <= .0801f, "The cells stayed coarse");
  }
  {
    // What moves pushes: a pole as balls along it.
    FlowBounds pole;
    pole.min[0] = -40, pole.max[0] = 40, pole.min[1] = pole.min[2] = -4, pole.max[1] = pole.max[2] = 4;
    const auto rod = rigidBody(pole);
    require(rod.balls.size() == 4 && rod.balls[0].centre[0] < -30 && rod.balls[3].centre[0] > 30, "A pole was no row of balls");
    float still[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}, moved[16];
    std::copy_n(still, 16, moved);
    moved[13] = 1; // 1 unit in 10 ms, 0.0254 m each: 2.5 m/s
    FlowMovers movers;
    const auto frame = [&](const float* model) {
      movers.begin(.01, .0254f);
      movers.add(5, rod, model);
      return movers.end(8);
    };
    require(frame(still).empty() && frame(still).empty(), "A thing at rest pushed");
    const auto pushing = frame(moved);
    require(pushing.size() == 4 && pushing[0].velocity[1] > 15 && approx(pushing[0].velocity[0], 0, 1e-3f), "A moving thing did not push");
    moved[13] = 4000;
    require(frame(moved).empty(), "A thing put elsewhere pushed");
    // The sparks of a fire as one mesh: its box wanders, nothing moves.
    auto sparks = rod;
    const auto shapeless = [&](float by) {
      for (auto& ball : sparks.balls) {
        ball.centre[1] += by;
      }
      movers.begin(.01, .0254f);
      movers.add(6, sparks, still);
      return movers.end(8);
    };
    require(shapeless(0).empty() && shapeless(1).empty() && shapeless(1).empty(), "A mesh that changed its shape pushed");
  }
  {
    // The flames on the viewer's hands are a simulation's of their own.
    FlowRegistry registry;
    remixapi_VolumeSourceEXT source = {};
    source.sType = REMIXAPI_STRUCT_TYPE_VOLUME_SOURCE_EXT;
    source.radius = 2;
    source.density = 1;
    source.flags = REMIXAPI_VOLUME_SOURCE_VIEW_EXT;
    require(validateVolumeSource(source) != nullptr, "VIEW was taken without FLAME");
    source.flags |= REMIXAPI_VOLUME_SOURCE_FLAME_EXT;
    require(validateVolumeSource(source) == nullptr, "A flame on the hands was refused");
    VolumeSource hand;
    hand.flags = source.flags;
    hand.radius = 2;
    registry.emit({ hand });
    FlowRegistry::PublishSettings settings;
    settings.seconds = .1;
    settings.enabled = true;
    const auto frame = registry.publish(settings);
    require(frame.flames.empty() && frame.flameFrame().empty() && frame.handsFrame().sources.size() == 1, "The hands' flames were not apart");
  }
  {
    // The registry: an explosion ages, stops and goes; sources are of one frame, and their groups linger.
    FlowRegistry registry;
    remixapi_ExplosionInfoEXT info = {};
    info.sType = REMIXAPI_STRUCT_TYPE_EXPLOSION_INFO_EXT;
    info.radius = 100;
    info.energy = 1;
    info.smoke = 1;
    remixapi_ExplosionHandleEXT handle = 0;
    require(registry.create(info, &handle) == REMIXAPI_ERROR_CODE_SUCCESS && handle != 0, "An explosion was refused");
    info.energy = 0;
    require(registry.create(info, nullptr) == REMIXAPI_ERROR_CODE_INVALID_ARGUMENTS, "An explosion without energy was taken");
    FlowRegistry::PublishSettings settings;
    settings.seconds = .1;
    settings.linger = 1;
    auto frame = registry.publish(settings);
    require(frame.explosions.size() == 1 && frame.explosions[0].started && frame.explosions[0].emitting, "A new explosion did not start");
    frame = registry.publish(settings);
    require(!frame.explosions[0].started && frame.explosions[0].emitting, "An explosion did not go on");
    {
      // The render origin moves: what was there follows, what this frame brought is around the new origin already.
      const float was = frame.explosions[0].position[0];
      remixapi_ExplosionInfoEXT late = {};
      late.sType = REMIXAPI_STRUCT_TYPE_EXPLOSION_INFO_EXT;
      late.position = {5, 0, 0};
      late.radius = late.energy = 1;
      late.duration = .1f;
      FlowRegistry other;
      require(other.create(late, nullptr) == REMIXAPI_ERROR_CODE_SUCCESS, "An explosion was refused");
      const float delta[3] = {-4096, 0, 0};
      other.shift(delta);
      require(other.publish(settings).explosions[0].position[0] == 5, "A new explosion moved with the origin");
      other.shift(delta);
      require(other.publish(settings).explosions[0].position[0] == 5 - 4096, "An explosion stayed behind the origin");
      registry.shift(delta);
      frame = registry.publish(settings);
      require(frame.explosions[0].position[0] == was - 4096, "An explosion stayed behind the origin");
    }
    for (int i = 0; i < 12; ++i) {
      frame = registry.publish(settings);
    }
    require(frame.explosions.empty(), "An explosion stayed past its linger time");

    remixapi_VolumeSourceShadeEXT shade = {REMIXAPI_STRUCT_TYPE_VOLUME_SOURCE_SHADE_EXT, nullptr, .25f};
    remixapi_VolumeSourceEXT sources[2] = {};
    for (auto& source : sources) {
      source.sType = REMIXAPI_STRUCT_TYPE_VOLUME_SOURCE_EXT;
      source.radius = 10;
      source.density = 1;
      source.group = 7;
    }
    sources[0].flags = REMIXAPI_VOLUME_SOURCE_FLAME_EXT;
    sources[1].flags = REMIXAPI_VOLUME_SOURCE_VAPOUR_EXT;
    sources[1].pNext = &shade;
    std::vector<VolumeSource> converted;
    require(convertVolumeSources(sources, 2, converted) && converted.size() == 2 && converted[1].shade == .25f,
            "Sources were not converted");
    registry.emit(converted);
    frame = registry.publish(settings);
    require(frame.flames.size() == 1 && frame.vapours.size() == 1 && frame.groups.size() == 2, "Sources were not told apart");
    require(frame.flameFrame().sources.size() == 1 && frame.flameFrame().groups.size() == 1, "The fires' frame held something else");
    frame = registry.publish(settings);
    require(frame.flames.empty() && frame.flamesVisible && frame.groups.size() == 2, "A source outlived its frame, or its smoke did not");
    sources[0].flags |= REMIXAPI_VOLUME_SOURCE_SMOKE_EXT;
    require(!convertVolumeSources(sources, 2, converted), "A flame that is smoke too was taken");

    // The mods' emitters: the nearest few within their distance.
    const float eye[3] = {0, 0, 0};
    settings.eye = eye;
    settings.maxAuthored = 2;
    for (int i = 0; i < 4; ++i) {
      AuthoredEmitter emitter;
      emitter.id = 1 + i;
      emitter.position[0] = float(10 * (4 - i));
      registry.offer(emitter);
    }
    frame = registry.publish(settings);
    require(frame.flames.size() == 2 && frame.flames[0].position[0] == 10 && frame.flames[1].position[0] == 20,
            "Not the nearest emitters were taken");
  }
  std::puts("Flow effects tests passed.");
}

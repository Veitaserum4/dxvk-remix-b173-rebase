#pragma once

#include <memory>

#include "rtx_common_object.h"
#include "rtx_flow_registry.h"
#include "rtx_option.h"
#include "rtx_resources.h"
#include "rtx/pass/flow/flow_shadow_args.h"

namespace dxvk {

  class RtxContext;

  enum class FlowQuality : int {
    Low = 0,
    Medium,
    High,
    Custom
  };

  // Fire, smoke and steam simulated by NVIDIA Flow and drawn as volumes in the path traced frame.
  // documentation/FlowEffects.md describes how it works.
  class RtxFlowEffects : public CommonDeviceObject {
  public:
    RTX_OPTION("rtx.flow", bool, enable, false,
      "Simulates explosions, fire, smoke and steam as volumes (NVIDIA Flow) and draws them in the path traced frame. They come "
      "from a host that asks for them through the Remix API and from the emitters of USD mods. While nothing burns or smokes it "
      "costs next to nothing, apart from video memory for the simulations.");
    RTX_OPTION("rtx.flow", FlowQuality, quality, FlowQuality::Medium,
      "How fine the simulations are and how often they step. It sets the cell sizes, the block limits, the steps per second and the march steps.\n"
      "0: Low. Coarse cells and 30 steps a second, for about two thirds of the cost of Medium.\n"
      "1: Medium.\n"
      "2: High. Finer fire and steam, about a quarter dearer than Medium.\n"
      "3: Custom. Those options as they are set.");
    RTX_OPTION_ARGS("rtx.flow", int32_t, maxExplosions, 8,
      "The most explosions at once. A new one beyond it removes the oldest.",
      args.minValue = 1, args.maxValue = 64);
    RTX_OPTION_ARGS("rtx.flow", int32_t, maxSources, 1024,
      "The most volume sources (the fire and smoke sprites a host passes) a frame takes, of each kind.",
      args.minValue = 1, args.maxValue = 1024);
    RTX_OPTION_ARGS("rtx.flow", int32_t, maxEmitters, 12,
      "The most fire, smoke and steam emitters of USD mods at work at once. The nearest ones are taken.",
      args.minValue = 0, args.maxValue = 64);
    RTX_OPTION_ARGS("rtx.flow", float, linger, 8.0f,
      "Seconds that an effect goes on after its source stops, for its smoke to fade.",
      args.minValue = 0.0f, args.maxValue = 60.0f);
    RTX_OPTION("rtx.flow", bool, warmStart, true,
      "Makes the simulations ready when a host asks for physics effects, not at the first explosion, which would wait about a third of a second.");
    RTX_OPTION("rtx.flow", bool, sharedMemory, true,
      "Flow writes its smoke straight into the renderer's video memory. Off, it goes through system memory, which is slower. Turn it off when the smoke is corrupt or missing.");
    RTX_OPTION("rtx.flow", bool, computeQueue, false,
      "Runs the simulations on a GPU queue of their own beside the renderer's work.");
    RTX_OPTION("rtx.flow", bool, collision, true,
      "Keeps the smoke out of the scene's surfaces around each effect.");
    RTX_OPTION_ARGS("rtx.flow", float, push, 1.0f,
      "How strongly moving things, the camera, shots and new explosions push the smoke and the fire. 0: not at all.",
      args.minValue = 0.0f, args.maxValue = 2.0f);
    RTX_OPTION("rtx.flow", bool, waterSteam, true,
      "An explosion under animated water throws up mist, and fire below it goes out in steam.");
    RTX_OPTION("rtx.flow", bool, sunShadow, true,
      "The smoke casts a shadow of the sun on the scene.");
    RTX_OPTION_ARGS("rtx.flow", float, lightScale, 1.0f,
      "The brightness of the lights that explosions and fires cast on the scene, relative to what their flames emit. 0: no light.",
      args.minValue = 0.0f, args.maxValue = 10.0f);
    RTX_OPTION_ARGS("rtx.flow", float, stepsPerSecond, 60.0f,
      "Simulation steps a second. The smoke changes at most this often. Only used with the Custom quality.",
      args.minValue = 15.0f, args.maxValue = 240.0f);
    RTX_OPTION_ARGS("rtx.flow", float, calmStepsPerSecond, 30.0f,
      "Steps a second while everything a simulation shows is old, out of sight or beyond the calm distance, and while the frame rate is low.",
      args.minValue = 15.0f, args.maxValue = 240.0f);
    RTX_OPTION_ARGS("rtx.flow", float, calmDistance, 30.0f,
      "Effects farther from the camera than this simulate with the calm steps per second.",
      args.minValue = 0.0f, args.maxValue = 1000.0f);
    RTX_OPTION_ARGS("rtx.flow", int32_t, marchSteps, 128,
      "The most steps a camera ray takes through a box of smoke. Only used with the Custom quality.",
      args.minValue = 16, args.maxValue = 512);

    struct EmissionOptions {
      RTX_OPTION_ARGS("rtx.flow.emission", float, maxTemperature, 2.0f,
        "The simulation's temperature that glows at the highest color temperature and the full emission scale.",
        args.minValue = 0.1f, args.maxValue = 20.0f);
      RTX_OPTION_ARGS("rtx.flow.emission", float, ignition, 0.1f,
        "The simulation's temperature below which gas does not glow.",
        args.minValue = 0.0f, args.maxValue = 10.0f);
      RTX_OPTION_ARGS("rtx.flow.emission", float, kelvinMin, 1000.0f,
        "The color temperature of the coolest glowing gas, in kelvin.",
        args.minValue = 500.0f, args.maxValue = 10000.0f);
      RTX_OPTION_ARGS("rtx.flow.emission", float, kelvinMax, 2600.0f,
        "The color temperature of the hottest gas, in kelvin.",
        args.minValue = 500.0f, args.maxValue = 10000.0f);
      RTX_OPTION_ARGS("rtx.flow.emission", float, scale, 40.0f,
        "The radiance that a metre of the hottest gas emits.",
        args.minValue = 0.0f, args.maxValue = 10000.0f);
      RTX_OPTION_ARGS("rtx.flow.emission", float, displayLevel, 0.0f,
        "How bright a metre of the hottest gas is in the picture, before tone mapping, at any exposure. For games whose own flames are "
        "always equally bright on the screen. It takes the place of rtx.flow.emission.scale for the look of the flames, while the lights "
        "that they cast still follow that one. 0: off.",
        args.minValue = 0.0f, args.maxValue = 1000.0f);
    };

    struct ExplosionOptions {
      RTX_OPTION_ARGS("rtx.flow.explosion", float, cellSize, 0.04f,
        "The size of a simulation cell, in metres. Only used with the Custom quality.",
        args.minValue = 0.01f, args.maxValue = 1.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", int32_t, maxBlocks, 1536,
        "The most sparse blocks of the simulation. Each takes about 0.4 MB of video memory while it is in use. Only used with the Custom quality.",
        args.minValue = 64, args.maxValue = 16384);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, smokeDensity, 3.5f,
        "How much light a metre of smoke takes, at a smoke density of 1.",
        args.minValue = 0.0f, args.maxValue = 100.0f);
      RTX_OPTION("rtx.flow.explosion", Vector3, smokeColor, Vector3(0.0588f, 0.0588f, 0.0588f),
        "The albedo of the smoke of explosions and fires, linear.");
      RTX_OPTION_ARGS("rtx.flow.explosion", float, smokeFade, 0.25f,
        "How fast the smoke fades, a second.",
        args.minValue = 0.0f, args.maxValue = 10.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, coolingRate, 20.0f,
        "How fast the fire cools, a second.",
        args.minValue = 0.0f, args.maxValue = 100.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, buoyancy, 2.0f,
        "How strongly heat lifts the gas.",
        args.minValue = -50.0f, args.maxValue = 50.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, dustWeight, 0.5f,
        "How strongly smoke sinks. It then settles and spreads over the ground.",
        args.minValue = 0.0f, args.maxValue = 10.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, vorticity, 5.0f,
        "How strongly small swirls are kept alive.",
        args.minValue = 0.0f, args.maxValue = 50.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, turbulence, 10.0f,
        "The strength of the noise that stirs the fire and the smoke, in metres per second squared.",
        args.minValue = 0.0f, args.maxValue = 100.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, burnRate, 1.2f,
        "How fast the fuel burns. Higher values make a shorter fire.",
        args.minValue = 0.01f, args.maxValue = 20.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, heatPerBurn, 2.18f,
        "The temperature that burning fuel adds.",
        args.minValue = 0.0f, args.maxValue = 20.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, smokePerBurn, 3.0f,
        "The smoke that burning fuel makes.",
        args.minValue = 0.0f, args.maxValue = 20.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, fuelDarkening, 0.5f,
        "How much less gas glows that has yet to burn, which makes flames a sheet and not a solid lump.",
        args.minValue = 0.0f, args.maxValue = 10.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, expansion, 6.0f,
        "How strongly the fireball pushes outward.",
        args.minValue = 0.0f, args.maxValue = 50.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, sourceScale, 0.4f,
        "The fireball's size at the start, relative to the explosion's radius.",
        args.minValue = 0.05f, args.maxValue = 2.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, dustSpread, 1.0f,
        "The outward speed of the ring of dust along the ground.",
        args.minValue = 0.0f, args.maxValue = 10.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, columnRise, 1.0f,
        "The upward speed of the column of smoke.",
        args.minValue = 0.0f, args.maxValue = 10.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, spriteScale, 0.39f,
        "The size of the gas a host's sprite becomes, relative to half the sprite's size.",
        args.minValue = 0.05f, args.maxValue = 2.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, spriteHeat, 4.0f,
        "The heat of a host's fire sprite at full brightness.",
        args.minValue = 0.0f, args.maxValue = 50.0f);
      RTX_OPTION_ARGS("rtx.flow.explosion", float, spriteSmoke, 4.0f,
        "The smoke of a host's opaque smoke sprite.",
        args.minValue = 0.0f, args.maxValue = 50.0f);
    };

    struct FireOptions {
      RTX_OPTION("rtx.flow.fire", bool, enable, true,
        "Simulates fires that go on burning, apart from the explosions. Only used while rtx.flow.enable is on.");
      RTX_OPTION_ARGS("rtx.flow.fire", float, cellSize, 0.02f,
        "The size of a simulation cell, in metres. Large fires use coarser cells. Only used with the Custom quality.",
        args.minValue = 0.005f, args.maxValue = 1.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", int32_t, maxBlocks, 1024,
        "The most sparse blocks of the simulation. Each takes about 0.4 MB of video memory while it is in use. Only used with the Custom quality.",
        args.minValue = 64, args.maxValue = 16384);
      RTX_OPTION_ARGS("rtx.flow.fire", float, coolingRate, 3.0f,
        "How fast the flames cool, a second. Lower values make taller flames.",
        args.minValue = 0.0f, args.maxValue = 100.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, buoyancy, 13.0f,
        "How strongly heat lifts the gas.",
        args.minValue = -50.0f, args.maxValue = 50.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, vorticity, 5.0f,
        "How strongly small swirls are kept alive.",
        args.minValue = 0.0f, args.maxValue = 50.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, turbulence, 9.0f,
        "The strength of the noise that stirs the flames, in metres per second squared.",
        args.minValue = 0.0f, args.maxValue = 100.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, burnRate, 1.0f,
        "How fast the fuel burns.",
        args.minValue = 0.01f, args.maxValue = 20.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, heatPerBurn, 2.0f,
        "The temperature that burning fuel adds.",
        args.minValue = 0.0f, args.maxValue = 20.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, smokePerBurn, 0.4f,
        "The smoke that burning fuel makes.",
        args.minValue = 0.0f, args.maxValue = 20.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, smokeFade, 0.6f,
        "How fast the smoke fades, a second.",
        args.minValue = 0.0f, args.maxValue = 10.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, fuelDarkening, 0.8f,
        "How much less gas glows that has yet to burn.",
        args.minValue = 0.0f, args.maxValue = 10.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, heat, 1.0f,
        "The temperature at the base of a fire.",
        args.minValue = 0.0f, args.maxValue = 20.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, fuel, 2.0f,
        "The fuel at the base of a fire.",
        args.minValue = 0.0f, args.maxValue = 20.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, sourceScale, 0.7f,
        "The size of the burning spot, relative to the fire's radius.",
        args.minValue = 0.05f, args.maxValue = 4.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, flicker, 0.7f,
        "How unevenly a fire burns. 0: steadily. 1: in puffs.",
        args.minValue = 0.0f, args.maxValue = 1.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, viewLight, 1.0f,
        "The brightness of the light that flames on the viewer's own hands cast on them. It does not follow "
        "rtx.flow.lightScale. 0: no light.",
        args.minValue = 0.0f, args.maxValue = 10.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, glow, 1.15f,
        "Multiplies the temperatures the flames glow by, for their color and brightness.",
        args.minValue = 0.0f, args.maxValue = 10.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, contrast, 2.2f,
        "How much the hottest gas stands out.",
        args.minValue = 0.1f, args.maxValue = 10.0f);
      RTX_OPTION_ARGS("rtx.flow.fire", float, soot, 18.0f,
        "How much of what burns behind them the flames of a large fire hide, a metre at their hottest.",
        args.minValue = 0.0f, args.maxValue = 100.0f);
    };

    struct VapourOptions {
      RTX_OPTION("rtx.flow.vapour", bool, enable, true,
        "Simulates steam, mist and thin smoke. Only used while rtx.flow.enable is on.");
      RTX_OPTION_ARGS("rtx.flow.vapour", float, cellSize, 0.05f,
        "The size of a simulation cell, in metres. Large clouds use coarser cells. Only used with the Custom quality.",
        args.minValue = 0.01f, args.maxValue = 1.0f);
      RTX_OPTION_ARGS("rtx.flow.vapour", int32_t, maxBlocks, 768,
        "The most sparse blocks of the simulation. Each takes about 0.4 MB of video memory while it is in use. Only used with the Custom quality.",
        args.minValue = 64, args.maxValue = 16384);
      RTX_OPTION_ARGS("rtx.flow.vapour", float, density, 3.0f,
        "How much light a metre of steam takes, at a density of 1.",
        args.minValue = 0.0f, args.maxValue = 100.0f);
      RTX_OPTION("rtx.flow.vapour", Vector3, color, Vector3(0.86f, 0.88f, 0.9f),
        "The albedo of the steam, linear.");
      RTX_OPTION_ARGS("rtx.flow.vapour", float, coolingRate, 0.8f,
        "How fast the steam loses the warmth that lifts it, a second.",
        args.minValue = 0.0f, args.maxValue = 100.0f);
      RTX_OPTION_ARGS("rtx.flow.vapour", float, buoyancy, 2.2f,
        "How strongly warmth lifts the steam.",
        args.minValue = -50.0f, args.maxValue = 50.0f);
      RTX_OPTION_ARGS("rtx.flow.vapour", float, vorticity, 4.0f,
        "How strongly small swirls are kept alive.",
        args.minValue = 0.0f, args.maxValue = 50.0f);
      RTX_OPTION_ARGS("rtx.flow.vapour", float, turbulence, 7.0f,
        "The strength of the noise that stirs the steam, in metres per second squared.",
        args.minValue = 0.0f, args.maxValue = 100.0f);
      RTX_OPTION_ARGS("rtx.flow.vapour", float, fade, 0.75f,
        "How fast the steam fades, a second.",
        args.minValue = 0.0f, args.maxValue = 10.0f);
      RTX_OPTION_ARGS("rtx.flow.vapour", float, smoke, 1.8f,
        "How dense the steam is at its source.",
        args.minValue = 0.0f, args.maxValue = 20.0f);
    };

    explicit RtxFlowEffects(DxvkDevice* device);
    ~RtxFlowEffects();

    void onDestroy() override;
    void showImguiSettings();

    static void setQualityLevel(FlowQuality level);

    // The render origin moved, so every kept render position moves by delta (SceneManager::applyRenderOriginShift).
    void shiftOrigin(const Vector3d& delta);

    // Returns whether a light is one that the simulated fires cast.
    static bool isFireLight(remixapi_LightHandle handle);

    // What the API and USD mods ask for. Any thread.
    flow::FlowRegistry& registry() { return m_registry; }

    // What a host may ask for now. Begins to make the simulations ready, if the effects are on. Any thread.
    remixapi_PhysicsCapabilitiesEXT capabilities();

    // Once per frame, before the scene data: takes the frame's sources, shows the newest volumes, adds the fires' lights and
    // starts the next simulation steps.
    void update(RtxContext& ctx);

    // After the scene data and before the raytrace arguments: uploads what this frame draws.
    void prepareFrame(RtxContext& ctx);
    const FlowShadowArgs& shadowArgs() const { return m_shadowArgs; }

    // Draws the smoke's shadow of the sun, and probes the scene around new effects. Before the passes that sample lights.
    void dispatchShadowAndProbes(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput);
    Rc<DxvkImageView> shadowView() const { return m_shadowMap.view; }

    // Lays the smoke and the fire over the composited frame.
    void composite(RtxContext& ctx, const Resources::RaytracingOutput& rtOutput, float missLinearViewZ);

  private:
    struct State;
    struct Starts;

    // The handle of the first light that the fires cast.
    static constexpr uint64_t kLightHandles = 0x464c4f5700000000ull;  // "FLOW"

    void destroyLights(RtxContext& ctx, size_t kept);
    void updateLights(RtxContext& ctx, const flow::FlowFrame& frame, float metersPerUnit);
    void readProbes(RtxContext& ctx, uint32_t upAxis);

    flow::FlowRegistry m_registry;
    std::unique_ptr<State> m_state;
    std::unique_ptr<Starts> m_starts;
    // The simulations keep a space of their own, because a grid cannot move with the render origin: render position + this
    // is a place in it. Their volumes and the collision triangles are in that space.
    Vector3d m_renderToSimulation { 0.0, 0.0, 0.0 };
    FlowShadowArgs m_shadowArgs = {};
    Resources::Resource m_shadowMap;
    // Whether this frame has something to draw.
    bool m_visible = false;
  };

}

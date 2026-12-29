# Fire, smoke and steam (NVIDIA Flow)

Explosions, fires, smoke and steam simulated as fluids by [NVIDIA Flow](https://github.com/Veitaserum4/JaneX) and drawn as
volumes in the path traced frame: they light the scene, take its light, shade the sun and flow around walls. The options
are under `rtx.flow.*`, in the menu's **FreeFlow** section. `rtx.flow.enable` is off by default.

Something has to ask for an effect. The runtime never derives one from a game's own particles.

- **A host** creates explosions and passes the fire and smoke it would draw as sprites, through the functions of
  `remix/remix_physics_ext.h` (see [RemixApi.md](../docs/RemixApi.md), "Physics effects").
- **A mod** places emitters in USD, see [Emitters in mod USD](#emitters-in-mod-usd).
- The menu's **Explode in Front of the Camera** button makes one to look at.

## Emitters in mod USD

An emitter is a prim under a mesh replacement, usually an `Xform`, with these attributes. OpenRemix reads the same ones.
It follows the transform and scale of the prim and of the mesh instance it belongs to.

| Attribute | Type | Default | Meaning |
|---|---|---|---|
| `openremix:flow:kind` | token | | `fire`, `smoke` or `steam`. Without it the prim is no emitter. |
| `openremix:flow:enabled` | bool | true | Off: it does nothing. |
| `openremix:flow:radius` | float | 10 | The radius of the burning spot or of the opening, in the prim's units. |
| `openremix:flow:strength` | float | 1 | How fiercely it burns or how thick it is, 0 to 4. |
| `openremix:flow:shade` | float | 0.3 for smoke, 1 for steam | 0: black smoke. 1: white steam. |
| `openremix:flow:velocity` | float3 | 0 | How fast it leaves, in the prim's units a second. |
| `openremix:flow:distance` | float | 40 | It works within this many metres of the camera, 1 to 1000. |

The nearest `rtx.flow.maxEmitters` of them work at once. An emitter needs a mesh of the replacement (or the game's kept mesh)
to be placed on. Emitters under a light replacement, or under a mesh that a host GPU-instances, are not placed.

## The simulations

There are three, each a `FlowSimulation` with a sparse grid of its own: explosions, fires that go on burning, and steam. A
blast cools at once and smokes heavily, a flame does not, and steam has a color of its own, so each has its own options.
`FlowRegistry` collects what the hosts and mods ask for, and `RtxFlowEffects::update` takes it once a frame, before the scene
data is prepared.

Flow runs on a Vulkan device of its own, on the same GPU. A step is recorded on a thread of its own (`StepThread`) and nobody
waits for its GPU work: the frame shows the newest volume that is done, one to three frames later.

The simulations step `rtx.flow.stepsPerSecond` times a second, and `rtx.flow.calmStepsPerSecond` times while all they show is
old, far or out of sight, while they are very full, or while the frame rate is low. Large fires and clouds take coarser cells
(`flowCells`), so that the grid holds them.

`rtx.flow.quality` sets the cells, block limits, steps and march steps. The graphics presets set it: Ultra uses High, High and
Medium use Medium, and Low uses Low.

## The volume

Flow's grid is exported as bricks of 8³ cells, and only those that hold something. Flow writes them straight into a buffer of
the renderer's (`FlowTargets`, shared through `VK_KHR_external_memory_win32`), or through system memory when that fails or
`rtx.flow.sharedMemory` is off. A cell is a word: the square root of the smoke's density (10 bits), the temperature (8 bits)
and how much of the sun's and of the sky's light the smoke itself lets through to it (7 bits each).

`buildFlowVolume` groups the bricks into at most eight boxes for each simulation, of which a frame draws eight. A box has a map with a
word for each of its bricks: which brick it is, or whether an empty one has a neighbor that is not. The march steps over the
empty ones.

## Drawing

`flow_composite.comp.slang` runs after the composite pass and before the upscaler. It marches each camera ray through the boxes, up to
the surface the ray met, and lays the result over the frame. At a mirror (a pixel with reflection PSR and no transmission) it finds
the mirror again with a ray query and marches the reflected ray as well. Other reflections do not show the smoke.

- **Fire** emits by its temperature: a blackbody color between `rtx.flow.emission.kelvinMin` and `kelvinMax`.
  `rtx.flow.emission.displayLevel` ties its brightness to the exposure, for games whose own flames look the same in a dark room and at noon.
- **The sun** is the scene's brightest distant light. Its light at a cell is what the smoke lets through, times one shadow ray
  a box for the scene, times the sky provider's cloud shadow.
- **All other light** is the volumetric radiance cache's, without the sun's share. The cache runs at Low at least while
  `rtx.flow.enable` is on, whatever `rtx.volumetrics.consumerCacheQuality` says.
- **The fire's light on its own smoke** comes from the middle of each box's fire.

A sample reads two cells, a random one nearby and its mirror image, whose mean is a smooth filter. The noise is blue noise and
the upscaler takes it out.

## Lights and shadows

`RtxFlowEffects::updateLights` adds a sphere light for the fire of each box, with the power that its flames emit. It is a light
like any other, so the scene around a fire is lit and casts shadows.

`flow_shadow.comp.slang` draws the smoke as the sun sees it: the optical depth at each place, and where it begins and ends.
`flowSunShadow` (`flow_shadow.slangh`) reads that picture wherever a sample of the sun's light is taken, for primary surfaces and
bounces. The smoke does not shade other lights or the sky's light on the scene.

## The scene around an effect

When an effect starts, or a fire has moved by its own size, a probe finds the scene around it (`flow_probe.comp.slang`): rays along the
three axes write out every opaque triangle they meet, and the CPU reads the list back a few frames later. The simulation
keeps its smoke out of those triangles. They are not looked for again, so a door that closes later does not hold smoke back. A
fire ignores small things around its middle, which are what burns.

The probe also finds animated water above the effect. With `rtx.flow.waterSteam` an explosion below it throws up mist, and a fire below
it goes out in steam.

Things that move push the smoke (`FlowMovers`): mesh instances as a few balls along their bounding box, the camera, and what a host
passes. A skinned mesh moves as its bones do on average.

## Flames on the viewer's hands

`FLAME` sources with `REMIXAPI_VOLUME_SOURCE_VIEW_EXT` burn in a fourth simulation with cells of about 5 mm, in a space that moves and
turns with the camera, so they stay on the hands while the player walks and looks around. Its boxes are in that space too (`viewAxes`). Each
flame lights the hands and what is near (`rtx.flow.fire.viewLight`). It starts with the fires'
simulation and shares its GPU device (`FlowSimulation::beside`); `REMIXAPI_PHYSICS_VIEW_SOURCES_EXT` says that it is there.

A simulation whose device the driver took away after a hang starts anew, and stays off after the fourth time.

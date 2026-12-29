// Lays the simulated smoke and fire over the composited frame (documentation/FlowEffects.md, "Drawing"). Each camera ray is
// marched through the boxes of bricks, up to the surface it met, and on along the reflected ray at a mirror (PSR).

#include "rtx/pass/common_bindings.slangh"
#include "rtx/pass/flow/flow_volume.slangh"
#include "rtx/algorithm/precipitation_cover.slangh"
#include "rtx/algorithm/sky_provider.slangh"
#include "rtx/algorithm/volume_lighting_consumer.slangh"
#include "rtx/concept/camera/camera.slangh"
#include "rtx/utility/geometry_flags.slangh"
#include "rtx/utility/noise.slangh"
#include "rtx/utility/packing.slangh"

layout(binding = FLOW_BINDING_SHARED_FLAGS)
RWTexture2D<uint16_t> SharedFlags;
layout(binding = FLOW_BINDING_LINEAR_VIEW_Z)
Texture2D<float> PrimaryLinearViewZ;
layout(binding = FLOW_BINDING_PRIMARY_ATTENUATION)
RWTexture2D<uint> PrimaryAttenuation;
layout(binding = FLOW_BINDING_RADIANCE_Y)
Sampler3D<float4> VolumeFilteredRadianceY;
layout(binding = FLOW_BINDING_RADIANCE_CO_CG)
Sampler3D<float2> VolumeFilteredRadianceCoCg;
layout(binding = FLOW_BINDING_COLOR)
RWTexture2D<float4> Color;

// Smoke samples between two reads of the scene's light.
static const uint kSceneLightInterval = 8;

struct FlowCell
{
  float smoke;
  float temperature;
  // What the smoke itself lets through of the sun's and of the sky's light.
  vec2 light;
};

// Reads a cell. (brick, word) is a brick of the box and its word in the map, read already.
// Returns false where there is nothing.
bool loadFlowCell(uint box, ivec3 brick, uint word, ivec3 cell, out FlowCell result)
{
  result.smoke = 0.0f;
  result.temperature = 0.0f;
  result.light = vec2(1.0f);
  if (any((cell >> 3) != brick))
  {
    if (any(cell < 0) || any(cell >= ivec3(flow.boxes[box].size * 8u)))
    {
      return false;
    }
    word = flowMapWord(box, cell >> 3);
  }
  if (word < kFlowBrickFirst)
  {
    return false;
  }
  const uint simulation = flow.boxes[box].simulation;
  const uint start = flowBrickStart(word);
  const uint packed = flowBrickWord(simulation, start + 4 + flowCellIndex(cell));
  if ((packed & 0x3ffffu) == 0)
  {
    return false;
  }
  const float root = float(packed & 1023u) / 1023.0f;
  const float heat = float((packed >> 10) & 255u) / 255.0f;
  result.smoke = root * root * asfloat(flowBrickWord(simulation, start + 2));
  result.temperature = heat > 0.0f ? pow(heat, flow.boxes[box].contrast) * asfloat(flowBrickWord(simulation, start + 3)) : 0.0f;
  const vec2 light = vec2(float((packed >> 18) & 127u), float(packed >> 25)) / 127.0f;
  result.light = light * light;
  return true;
}

vec3 flowEmission(float temperature)
{
  const float x = saturate(temperature / max(flow.maxTemperature, 1e-3f)) * float(FLOW_EMISSION_ENTRIES - 1);
  const uint i = min(uint(x), FLOW_EMISSION_ENTRIES - 2);
  return lerp(flow.emission[i].rgb, flow.emission[i + 1].rgb, x - float(i));
}

// Whether the sun reaches a position past the scene's solid surfaces.
bool flowSunReaches(vec3 position, vec3 toSun)
{
  const Ray ray = precipitationCoverRay(position, toSun, 1e6f);
  RayQuery<RAY_FLAG_NONE> query;
  query.TraceRayInline(topLevelAS, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH, OBJECT_MASK_OPAQUE, rayToRayDesc(ray));
  while (query.Proceed())
  {
    if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
    {
      continue;
    }
    RayHitInfo candidate;
    RAY_HIT_INFO_CREATE_RAY_QUERY_CANDIDATE(candidate, query)
    if (precipitationClassifyCandidate(ray, candidate, 1.0f / 16.0f) != kPrecipitationHole)
    {
      query.CommitNonOpaqueTriangleHit();
    }
  }
  return query.CommittedStatus() == COMMITTED_NOTHING;
}

// The mean over the sphere of the scene's light at a position, from the volumetric radiance cache, but the sun's.
vec3 flowSceneLight(vec3 position, float sunVisible)
{
  const SphericalHarmonic cache = loadVolumetricCache(VolumeFilteredRadianceY, VolumeFilteredRadianceCoCg, cb.volumeArgs, position);
  const vec3 all = cache.evaluateHenyeyGreenstein(vec3(0.0f, 0.0f, 1.0f), 0.0f);
  return max(all - flow.sunIrradiance * (flow.sunInCache * sunVisible / fourPi), vec3(0.0f));
}

// Marches a ray through the smoke and the fire, nearest box first. Adds their light and dims the transmittance.
void flowMarch(vec3 origin, vec3 direction, float farthest, vec4 noise, inout vec3 radiance, inout float transmittance)
{
  const uint boxCount = min(flow.boxCount, FLOW_MAX_BOXES);
  float entries[FLOW_MAX_BOXES];
  uint order[FLOW_MAX_BOXES];
  uint hits = 0;
  for (uint box = 0; box < boxCount; ++box)
  {
    float entry;
    float leave;
    vec3 boxOrigin = origin;
    vec3 boxDirection = direction;
    flowIntoBox(box, boxOrigin, boxDirection);
    if (!flowClip(box, boxOrigin, boxDirection, farthest, entry, leave))
    {
      continue;
    }
    uint slot = hits++;
    while (slot > 0 && entries[slot - 1] > entry)
    {
      entries[slot] = entries[slot - 1];
      order[slot] = order[slot - 1];
      --slot;
    }
    entries[slot] = entry;
    order[slot] = box;
  }

  const vec3 toSun = flow.shadow.toSun;
  // Henyey-Greenstein, per steradian: dust scatters forward.
  const float g = 0.3f;
  const float cosine = dot(direction, toSun);
  const float phase = (1.0f - g * g) / (fourPi * pow(max(1.0f + g * g - 2.0f * g * cosine, 1e-4f), 1.5f));
  const uint mostSteps = max(flow.marchSteps, 4u);

  for (uint hit = 0; hit < hits && transmittance > 1e-3f; ++hit)
  {
    const uint box = order[hit];
    const FlowMediumArgs medium = flow.media[flow.boxes[box].simulation];
    const bool marked = medium.marked != 0;
    const float extinction = medium.density * flow.metersPerUnit;
    const float soot = medium.soot * flow.metersPerUnit * 0.5f / max(flow.maxTemperature, 1e-3f);
    const float cellSize = flowCellSize(box);
    const ivec3 size = ivec3(flow.boxes[box].size);
    const vec3 firePower = flow.boxes[box].firePower;
    const bool burning = any(firePower > 0.0f);
    float entry;
    float leave;
    vec3 boxOrigin = origin;
    vec3 boxDirection = direction;
    flowIntoBox(box, boxOrigin, boxDirection);
    flowClip(box, boxOrigin, boxDirection, farthest, entry, leave);

    // A cell a step, or what a pixel covers where that is more.
    const float stepSize = max(max(cellSize, entry * 0.002f), (leave - entry) / float(mostSteps));
    const vec3 perUnit = boxDirection / cellSize;
    const vec3 start = (boxOrigin - flow.boxes[box].minimum) / cellSize;
    float sunVisible = -1.0f;
    vec3 sun = vec3(0.0f);
    vec3 sceneLight = vec3(0.0f);
    uint smokeSamples = 0;
    float t = entry + noise.w * stepSize;
    for (uint i = 0; i < mostSteps * 2 && t < leave; ++i)
    {
      const vec3 at = start + perUnit * t;
      const ivec3 brick = clamp(ivec3(floor(at)) >> 3, ivec3(0), size - 1);
      const uint word = flowMapWord(box, brick);
      if (word == kFlowBrickFar)
      {
        t += max(ceil(flowDistanceToBrickEnd(at, brick, perUnit) / stepSize), 1.0f) * stepSize;
        continue;
      }
      const vec3 position = origin + direction * t;
      // Behind most of the smoke a longer step hides as well as a short one before it.
      const float currentStep = transmittance < 0.3f ? 2.0f * stepSize : stepSize;
      t += currentStep;

      // Two cells: a random one nearby, by a triangle distribution, and the one mirrored through the sample. Their mean over
      // the samples is a quadratic B-spline's, which does not show the grid.
      const vec3 u = frac(noise.xyz + float(i) * vec3(0.8191725f, 0.6710436f, 0.5497005f)) * 2.0f - 1.0f;
      const vec3 shift = sign(u) * (1.0f - sqrt(1.0f - abs(u)));
      FlowCell a;
      FlowCell b;
      const bool foundA = loadFlowCell(box, brick, word, ivec3(floor(at + shift)), a);
      const bool foundB = loadFlowCell(box, brick, word, ivec3(floor(at - shift)), b);
      if (!foundA && !foundB)
      {
        continue;
      }
      const float bothSmoke = a.smoke + b.smoke;
      vec2 light = bothSmoke > 0.0f ? (a.light * a.smoke + b.light * b.smoke) / bothSmoke : vec2(1.0f);
      const float segment = 1.0f - exp(-0.5f * bothSmoke * extinction * currentStep);
      vec3 emitted = vec3(0.0f);
      vec3 albedo = medium.albedo;
      if (marked)
      {
        const float darkness = (a.temperature * a.smoke + b.temperature * b.smoke) / max(bothSmoke, 1e-6f);
        albedo *= 1.0f - 0.95f * saturate(darkness);
        // Light that scatters many times in white smoke: more of it leaves, and it reaches deeper.
        albedo /= 1.0f - 0.72f * albedo;
        light = sqrt(light);
      }
      else
      {
        emitted = (flowEmission(a.temperature) + flowEmission(b.temperature)) * (0.5f * currentStep * flow.metersPerUnit * medium.glow);
      }

      vec3 scattered = vec3(0.0f);
      if (segment > 1e-4f)
      {
        if (smokeSamples % kSceneLightInterval == 0)
        {
          if (sunVisible < 0.0f)
          {
            sunVisible = 0.0f;
            if (any(flow.sunIrradiance > 0.0f))
            {
              // The ray starts somewhere in the smoke's first metre and a half and leans a little, so that a wall's shadow
              // through a cloud has no edge.
              const vec3 lean = (noise.zxy - 0.5f) * 0.08f;
              const vec3 within = position + direction * min(noise.x * 1.5f / flow.metersPerUnit, max(leave - t, 0.0f));
              sunVisible = flowSunReaches(within, normalize(toSun + lean)) ? 1.0f : 0.0f;
              sun = flow.sunIrradiance * (sunVisible * phase);
              if (flow.sunBehindClouds && skyProviderActive())
              {
                sun *= skyProviderCloudShadow(position, toSun);
              }
            }
          }
          sceneLight = flowSceneLight(position, sunVisible);
        }
        ++smokeSamples;

        // Light scattered again and again reaches deeper than light scattered once: each further turn as if the smoke was half
        // as thick (Wrenninge's octaves). The darkest stored value stands for e^-5.
        light = max(light, vec2(0.0067f));
        const vec2 deep = sqrt(light);
        const vec2 through = marked ? light : 0.4f * light + 0.35f * deep + 0.25f * sqrt(deep);
        scattered = sun * through.x + sceneLight * through.y;
        if (burning)
        {
          // The fire's power from its middle, by the inverse square no nearer than its spread, through the box's mean smoke.
          const float spread = max(flow.boxes[box].fireSpread, cellSize) * flow.metersPerUnit;
          const float distance = length(boxOrigin + boxDirection * (t - currentStep) - flow.boxes[box].fireCentre) * flow.metersPerUnit;
          const float reach = max(distance, spread);
          scattered += firePower * (exp(-medium.density * flow.boxes[box].meanSmoke * max(distance - spread, 0.0f)) / (fourPi * reach * reach));
        }
      }

      // The glowing soot of a large fire hides what burns behind it.
      const float hidden = soot * (a.temperature + b.temperature) * currentStep;
      if (hidden > 1e-3f)
      {
        emitted *= (1.0f - exp(-hidden)) / hidden;
      }
      radiance += transmittance * (emitted + albedo * segment * scattered);
      transmittance *= (1.0f - segment) * exp(-hidden);
      if (transmittance < 1e-3f)
      {
        break;
      }
    }
  }
}

// Finds the mirror a camera ray met first. Returns its distance, or a negative one when there is none.
float findMirror(vec3 origin, vec3 direction, float farthest, out vec3 normal)
{
  normal = -direction;
  const Ray ray = precipitationCoverRay(origin, direction, farthest);
  RayQuery<RAY_FLAG_NONE> query;
  query.TraceRayInline(topLevelAS, RAY_FLAG_NONE, OBJECT_MASK_OPAQUE | OBJECT_MASK_TRANSLUCENT, rayToRayDesc(ray));
  while (query.Proceed())
  {
    if (query.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
    {
      continue;
    }
    RayHitInfo candidate;
    RAY_HIT_INFO_CREATE_RAY_QUERY_CANDIDATE(candidate, query)
    if (precipitationClassifyCandidate(ray, candidate, 1.0f / 16.0f) != kPrecipitationHole)
    {
      query.CommitNonOpaqueTriangleHit();
    }
  }
  if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
  {
    return -1.0f;
  }
  RAY_HIT_INFO_CREATE_RAY_QUERY_COMMITTED(hit, query)
  const RayInteraction interaction = rayInteractionCreate(ray, hit);
  const SurfaceInteraction surfaceInteraction =
    surfaceInteractionCreate<SurfaceIgnoreTangents>(surfaces[uint(interaction.surfaceIndex)], interaction, ray, false);
  normal = surfaceInteraction.geometryNormal;
  return query.CommittedRayT();
}

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
  if (any(pixel >= cb.camera.resolution))
  {
    return;
  }
  const CameraDirections directions = cameraPixelCoordinateToDirection(cb.camera, pixel);
  const vec3 origin = cameraGetWorldPosition(cb.camera);
  const vec3 direction = directions.worldDirection;

  const GeometryFlags geometryFlags = geometryFlagsReadFromGBuffer(pixel, SharedFlags);
  const float viewZ = PrimaryLinearViewZ[pixel];
  const bool miss = viewZ == flow.missLinearViewZ;
  float farthest = miss ? 1e30f : length(cameraReconstructViewPosition(cb.camera, directions.viewDirection, viewZ));

  RNG rng = createRNG(pixel, cb.frameIdx, 211);
  vec4 noise;
  noise.x = getNextSampleBlueNoise(rng);
  noise.y = getNextSampleBlueNoise(rng);
  noise.z = getNextSampleBlueNoise(rng);
  noise.w = getNextSampleBlueNoise(rng);

  // At a mirror the primary surface is the one it shows, at the whole path's length.
  float mirrorDistance = -1.0f;
  vec3 mirrorNormal;
  if (geometryFlags.performPSRR && !geometryFlags.performPSTR)
  {
    mirrorDistance = findMirror(origin, direction, farthest, mirrorNormal);
  }

  vec3 radiance = vec3(0.0f);
  float transmittance = 1.0f;
  flowMarch(origin, direction, mirrorDistance >= 0.0f ? mirrorDistance : farthest, noise, radiance, transmittance);
  if (mirrorDistance >= 0.0f && farthest > mirrorDistance && transmittance > 1e-3f)
  {
    vec3 behind = vec3(0.0f);
    float through = 1.0f;
    const vec3 position = origin + direction * mirrorDistance;
    flowMarch(position, reflect(direction, mirrorNormal), miss ? 1e30f : farthest - mirrorDistance, noise, behind, through);
    radiance += transmittance * behind * r11g11b10ToColor(PrimaryAttenuation[pixel]);
    transmittance *= through;
  }
  if (transmittance >= 1.0f && all(radiance == 0.0f))
  {
    return;
  }
  const vec4 color = Color[pixel];
  const vec3 result = radiance + color.rgb * transmittance;
  Color[pixel] = vec4(all(isfinite(result)) ? min(result, vec3(float16Max)) : color.rgb, color.a);
}

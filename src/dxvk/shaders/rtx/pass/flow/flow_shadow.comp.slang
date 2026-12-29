// Draws the smoke as the sun sees it, for the shadow it casts on the scene (flow_shadow.slangh).

#include "rtx/pass/common_bindings.slangh"
#include "rtx/pass/flow/flow_volume.slangh"

// x = the optical depth, y and z = the depths where the smoke begins and ends, each times x.
layout(binding = FLOW_BINDING_SHADOW_OUTPUT)
RWTexture2D<float4> ShadowOutput;

[shader("compute")]
[numthreads(8, 8, 1)]
void main(uint2 pixel : SV_DispatchThreadID)
{
  const FlowShadowArgs shadow = flow.shadow;
  const vec2 uv = (vec2(pixel) + 0.5f) / float(FLOW_SHADOW_SIZE);
  // The rays start below all smoke and go toward the sun, so a distance along one is a depth.
  const vec3 origin = shadow.origin + shadow.right * (uv.x / shadow.inverseWidth) + shadow.up * (uv.y / shadow.inverseHeight);
  const vec3 direction = shadow.toSun;

  float opticalDepth = 0.0f;
  float begin = 1e30f;
  float end = 0.0f;
  for (uint box = 0; box < flow.boxCount; ++box)
  {
    // What little smoke the flames on the hands make casts none.
    if (flow.boxes[box].simulation == FLOW_SIMULATION_VIEW)
    {
      continue;
    }
    float entry;
    float leave;
    if (!flowClip(box, origin, direction, 1e30f, entry, leave))
    {
      continue;
    }
    const uint simulation = flow.boxes[box].simulation;
    const float cellSize = flowCellSize(box);
    const ivec3 size = ivec3(flow.boxes[box].size);
    const float extinction = flow.media[simulation].density * flow.metersPerUnit;
    const float stepSize = max(2.0f * cellSize, (leave - entry) / 128.0f);
    const vec3 perUnit = direction / cellSize;
    const vec3 start = (origin - flow.boxes[box].minimum) / cellSize;
    float t = entry + 0.5f * stepSize;
    for (uint i = 0; i < 192 && t < leave; ++i)
    {
      const vec3 at = start + perUnit * t;
      const ivec3 cell = clamp(ivec3(floor(at)), ivec3(0), size * 8 - 1);
      const uint word = flowMapWord(box, cell >> 3);
      if (word < kFlowBrickFirst)
      {
        t += max(ceil(flowDistanceToBrickEnd(at, cell >> 3, perUnit) / stepSize), 1.0f) * stepSize;
        continue;
      }
      const uint brick = flowBrickStart(word);
      const float root = float(flowBrickWord(simulation, brick + 4 + flowCellIndex(cell)) & 1023u) / 1023.0f;
      const float smoke = root * root * asfloat(flowBrickWord(simulation, brick + 2));
      if (smoke > 0.0f)
      {
        opticalDepth += smoke * extinction * stepSize;
        begin = min(begin, t);
        end = max(end, t);
      }
      t += stepSize;
    }
  }
  opticalDepth = min(opticalDepth, 20.0f);
  ShadowOutput[pixel] = opticalDepth > 0.0f ? vec4(opticalDepth, begin * opticalDepth, end * opticalDepth, 0.0f) : vec4(0.0f);
}

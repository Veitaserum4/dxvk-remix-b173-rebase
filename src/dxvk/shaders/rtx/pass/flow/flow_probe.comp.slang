// Finds the scene around an effect for the simulation: the triangles that hold its smoke back, and the water above it
// (documentation/FlowEffects.md, "The scene around an effect"). A lattice of rays along the three axes crosses the
// probe's box, and every opaque triangle they meet is written out once for each ray.

#include "rtx/pass/common_bindings.slangh"
#include "rtx/pass/flow/flow_args.h"
#include "rtx/algorithm/precipitation_cover.slangh"

// The header: the number of triangles, whether there is water, and its height along FlowProbeArgs::up (a float).
// Then for each triangle its three corners, its surface index, its primitive index and whether it is static.
layout(binding = FLOW_PROBE_BINDING_HITS)
RWStructuredBuffer<uint> Hits;

layout(push_constant)
ConstantBuffer<FlowProbeArgs> args;

void writeTriangle(uint surfaceIndex, uint primitiveIndex)
{
  const Surface surface = surfaces[surfaceIndex];
  vec3 corners[3];
  [unroll]
  for (uint i = 0; i < 3; ++i)
  {
    const uint indexIndex = primitiveIndex * 3 + i + surface.firstIndex;
    uint vertex = indexIndex;
    if (surface.indexBufferIndex != BINDING_INDEX_INVALID)
    {
      const uint indexBuffer = surface.indexBufferIndex;
      vertex = surface.indexStride == 4 ? BUFFER_ARRAY(indices32, indexBuffer, indexIndex) : uint(BUFFER_ARRAY(indices, indexBuffer, indexIndex));
    }
    const uint element = (vertex * uint(surface.positionStride) + surface.positionOffset) / 4;
    const uint buffer = surface.positionBufferIndex;
    const vec3 position = vec3(BUFFER_ARRAY(geometries, buffer, element + 0),
                               BUFFER_ARRAY(geometries, buffer, element + 1),
                               BUFFER_ARRAY(geometries, buffer, element + 2));
    corners[i] = mul(surface.objectToWorld, vec4(position, 1.0f));
  }

  uint slot;
  InterlockedAdd(Hits[0], 1, slot);
  if (slot >= args.maxHits)
  {
    return;
  }
  const uint first = FLOW_PROBE_HEADER_WORDS + slot * FLOW_PROBE_HIT_WORDS;
  for (uint i = 0; i < 3; ++i)
  {
    Hits[first + i * 3 + 0] = asuint(corners[i].x);
    Hits[first + i * 3 + 1] = asuint(corners[i].y);
    Hits[first + i * 3 + 2] = asuint(corners[i].z);
  }
  Hits[first + 9] = surfaceIndex;
  Hits[first + 10] = primitiveIndex;
  Hits[first + 11] = surface.isStatic ? 1u : 0u;
}

// Finds the nearest solid surface. Returns its distance, or a negative one when there is none.
float traceSolid(vec3 origin, vec3 direction, float farthest, uint mask, out uint surfaceIndex, out uint primitiveIndex)
{
  const Ray ray = precipitationCoverRay(origin, direction, farthest);
  RayQuery<RAY_FLAG_NONE> query;
  query.TraceRayInline(topLevelAS, RAY_FLAG_NONE, mask, rayToRayDesc(ray));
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
  surfaceIndex = 0;
  primitiveIndex = 0;
  if (query.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
  {
    return -1.0f;
  }
  RAY_HIT_INFO_CREATE_RAY_QUERY_COMMITTED(hit, query)
  const RayInteraction interaction = rayInteractionCreate(ray, hit);
  surfaceIndex = uint(interaction.surfaceIndex);
  primitiveIndex = interaction.primitiveIndex;
  return query.CommittedRayT();
}

void findWater()
{
  vec3 origin = args.centre;
  float left = args.waterReach;
  for (uint i = 0; i < 4 && left > 0.0f; ++i)
  {
    uint surfaceIndex;
    uint primitiveIndex;
    const float distance = traceSolid(origin, args.up, left, OBJECT_MASK_TRANSLUCENT | OBJECT_MASK_OPAQUE, surfaceIndex, primitiveIndex);
    if (distance < 0.0f)
    {
      return;
    }
    if (surfaces[surfaceIndex].isAnimatedWater)
    {
      Hits[1] = 1;
      Hits[2] = asuint(dot(origin + args.up * distance, args.up));
      return;
    }
    origin += args.up * (distance * 1.0001f + 1e-3f);
    left -= distance;
  }
}

[shader("compute")]
[numthreads(8, 8, 3)]
void main(uint3 id : SV_DispatchThreadID)
{
  if (all(id == 0))
  {
    findWater();
  }
  const uint axis = id.z;
  const uint across = (axis + 1) % 3;
  const uint along = (axis + 2) % 3;
  const vec3 size = args.maximum - args.minimum;
  vec3 origin = args.minimum;
  origin[across] += size[across] * (float(id.x) + 0.5f) / float(FLOW_PROBE_RAYS);
  origin[along] += size[along] * (float(id.y) + 0.5f) / float(FLOW_PROBE_RAYS);
  vec3 direction = vec3(0.0f);
  direction[axis] = 1.0f;

  float travelled = 0.0f;
  for (uint layer = 0; layer < FLOW_PROBE_LAYERS; ++layer)
  {
    uint surfaceIndex;
    uint primitiveIndex;
    const float distance = traceSolid(origin + direction * travelled, direction, size[axis] - travelled, OBJECT_MASK_OPAQUE,
                                      surfaceIndex, primitiveIndex);
    if (distance < 0.0f)
    {
      break;
    }
    writeTriangle(surfaceIndex, primitiveIndex);
    travelled += distance + size[axis] * 1e-4f;
    if (travelled >= size[axis])
    {
      break;
    }
  }
}

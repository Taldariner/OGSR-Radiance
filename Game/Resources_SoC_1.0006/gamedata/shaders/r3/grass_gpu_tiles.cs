// GPU grass (grass_gpu.h): the farthest depth of every GG_TILE x GG_TILE pixels of the scene so far (the terrain, the static and the
// dynamic geometry of DEFER_PART0), for grass_gpu_cull.cs: a blade behind all of it is not drawn. One group per tile; the pixels past
// the edge of the depth read 0, the nearest, so they never hide anything.

#include "grass_gpu.h"

Texture2D<float> gg_depth : register(t0);
RWTexture2D<float> gg_tiles : register(u0);

groupshared uint gs_far;

[numthreads(GG_TILE, GG_TILE, 1)]
void main(uint3 id : SV_DispatchThreadID, uint index : SV_GroupIndex, uint3 group : SV_GroupID)
{
    if (index == 0)
        gs_far = 0;
    GroupMemoryBarrierWithGroupSync();

    InterlockedMax(gs_far, asuint(gg_depth[id.xy])); // depth >= 0: the order of the bits is the order of the values

    GroupMemoryBarrierWithGroupSync();
    if (index == 0)
        gg_tiles[group.xy] = asfloat(gs_far);
}

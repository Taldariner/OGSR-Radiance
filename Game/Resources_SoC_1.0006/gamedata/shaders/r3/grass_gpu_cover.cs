// GPU grass (grass_gpu.h), the grass cover of the terrain ($user$grass_cover, grass_cover.h): a texel per detail slot of the level, the
// colour of its grass (its detail models by their density) and how much of the ground the grass covers. At load, and when the fill changes.

#include "grass_gpu.h"

cbuffer grass_gpu_cover
{
    float4 gg_cover_size; // slots in x, in z, fill gain (gg_fill), -
    float4 gg_still; // the detail models out of the fill (gg_fill)
}

StructuredBuffer<uint4> gg_level_slots : register(t0); // DetailSlot, row by row (z, then x)
StructuredBuffer<float4> gg_colors : register(t1); // grass_gpu_color.cs, per detail model
RWTexture2D<unorm float4> gg_cover : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= (uint)gg_cover_size.x || id.y >= (uint)gg_cover_size.y)
        return;

    const uint4 s = gg_level_slots[id.y * (uint)gg_cover_size.x + id.x];
    const uint ids[4] = {(s.x >> 20) & 63, (s.x >> 26) & 63, s.y & 63, (s.y >> 6) & 63};
    const uint pal[4] = {s.z & 0xFFFF, s.z >> 16, s.w & 0xFFFF, s.w >> 16};

    float3 rgb = 0;
    float weight = 0, bare = 1;

    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        if (ids[i] == GG_TYPE_NONE)
            continue;

        const float4 a = float4(pal[i] & 15, (pal[i] >> 4) & 15, (pal[i] >> 8) & 15, (pal[i] >> 12) & 15) * (1.0 / 15.0);
        const float density = gg_fill(dot(a, 0.25), gg_cover_size.z, gg_still, ids[i]);
        const float4 c = gg_colors[ids[i]];

        rgb += c.rgb * density * c.a;
        weight += density * c.a;
        bare *= 1.0 - density;
    }

    gg_cover[id.xy] = float4(weight > 0 ? rgb / weight : 0, 1.0 - bare);
}

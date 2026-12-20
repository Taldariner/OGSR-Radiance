// GPU grass (grass_gpu.h): every frame, the blades of the visible pages (clusters nearest first) go into the list of their detail model,
// and its DrawIndexedInstancedIndirect instance count. One group per page.
//   Density: a blade is drawn while its rank fraction is below the threshold at its distance: the near fraction up to D0, then
//   (D0 / d)^2, to 0 at the radius. Near its own threshold (of the curve without the near cap, so the blades within D0 keep their size)
//   a blade shrinks to 0: blades never pop.

#include "grass_gpu.h"

cbuffer grass_gpu_cull
{
    float4 gg_eye; // camera position, -
    float4 gg_planes[6]; // view frustum: outside where dot(n, p) + d > r
    float4 gg_thin; // rank fraction drawn near, D0^2, radius, 1 / fade width at the radius
    float4 gg_cull_misc; // plane count, 1 / shrink width (fraction of the threshold), -, -
    float4 gg_types[64]; // per detail model: bounding sphere centre height, radius, scale at random 0, at random 1 (with r__detail_scale)
    float4 gg_lists[64]; // per detail model: list base, list capacity
    float4 gg_cabin[4]; // the car the actor drives (VEHICLE_CABIN): world to box, 3 rows; half sizes, w > 0: active
}

StructuredBuffer<gg_blade> gg_pool : register(t0);
StructuredBuffer<uint2> gg_pages : register(t1); // pool page, first rank

RWStructuredBuffer<uint> gg_list : register(u0);
RWByteAddressBuffer gg_args : register(u1); // DrawIndexedInstancedIndirect args per detail model, 5 uints

// The rank fraction at a distance without the near cap
float gg_threshold(const float d2) { return gg_thin.x * gg_thin.y / max(d2, 0.0001) * saturate((gg_thin.z - sqrt(d2)) * gg_thin.w); }

// The bounding sphere grows by this for the sway of the wind and the benders, so blades at the screen edges do not flicker
#define GG_SWAY_MARGIN 1.5

// Visible blades per detail model in the group, then one atomic per model to the instance count instead of one per blade
groupshared uint gs_count[64];
groupshared uint gs_first[64];

[numthreads(GG_PAGE, 1, 1)]
void main(uint tid : SV_GroupThreadID, uint3 group : SV_GroupID)
{
    if (tid < 64)
        gs_count[tid] = 0;
    GroupMemoryBarrierWithGroupSync();

    const uint2 page = gg_pages[group.x];
    const uint index = page.x * GG_PAGE + tid;
    const gg_blade b = gg_pool[index];
    const uint type = gg_blade_type(b);

    bool visible = type != GG_TYPE_NONE;
    uint size_q = 0;

    if (visible)
    {
        const float3 to = b.pos - gg_eye.xyz;
        const float T = gg_threshold(dot(to, to));
        const float r = (float(page.y + tid) + 0.5) * (1.0 / GG_RANKS);
        size_q = (uint)round(saturate((T - r) / T * gg_cull_misc.y) * 1023.0);
        visible = r < min(T, gg_thin.x) && size_q > 0; // a blade shrunk to nothing is not drawn
    }

    if (visible)
    {
        const float4 tp = gg_types[type];
        const float scale = lerp(tp.z, tp.w, gg_blade_scale(b)) * (float(size_q) * (1.0 / 1023.0));
        const float3 c = b.pos + float3(0, tp.x * scale, 0);
        const float radius = tp.y * scale * GG_SWAY_MARGIN;

        const uint planes = (uint)gg_cull_misc.x;
        for (uint i = 0; i < planes; ++i)
            visible = visible && dot(gg_planes[i].xyz, c) + gg_planes[i].w <= radius;
    }

    if (visible && gg_cabin[3].w > 0)
    {
        const float4 P = float4(b.pos, 1);
        const float3 L = float3(dot(gg_cabin[0], P), dot(gg_cabin[1], P), dot(gg_cabin[2], P));
        visible = any(abs(L) > gg_cabin[3].xyz);
    }

    uint local = 0;
    if (visible)
        InterlockedAdd(gs_count[type], 1, local);
    GroupMemoryBarrierWithGroupSync();

    if (tid < 64 && gs_count[tid])
        gg_args.InterlockedAdd(tid * 20 + 4, gs_count[tid], gs_first[tid]);
    GroupMemoryBarrierWithGroupSync();

    if (visible)
    {
        const uint slot = gs_first[type] + local;
        const float2 list = gg_lists[type].xy;
        if (slot < (uint)list.y)
            gg_list[(uint)list.x + slot] = index | (size_q << 22);
    }
}

// GPU grass (grass_gpu.h): every frame, the blades of the pages (clusters nearest first) go into the lists of their detail model, and their
// DrawIndexedInstancedIndirect instance counts. One group per page.
//   Density: a blade is drawn while its rank fraction is below the threshold at its distance: the near fraction up to D0, then
//   (D0 / d)^2, to 0 at the radius. Near its own threshold (of the curve without the near cap, so the blades within D0 keep their size)
//   a blade shrinks to 0: blades never pop.
//   Lists: the view (pages of the clusters in the frustum, the blades in it and not behind the geometry drawn so far: grass_gpu_tiles.cs;
//   beyond the card distance of their detail model in the list of its cards) and the sun shadows (pages of the clusters around the camera, seen or not; the blades shrink to 0 towards the shadow radius, so their
//   shadows never pop either).

#include "grass_gpu.h"

// DetailGPU::view_bands: the view lists by distance, [2^b, 2^(b+1)) m (the first from 0, the last to the cards), drawn nearest first
#define GG_BANDS 6
#define GG_CARDS (GG_BANDS * 64)
#define GG_SHADOW (GG_CARDS + 64)
#define GG_LISTS (GG_SHADOW + 64)

cbuffer grass_gpu_cull
{
    float4 gg_eye; // camera position, -
    float4 gg_planes[6]; // view frustum: outside where dot(n, p) + d > r
    float4 gg_thin; // rank fraction drawn near, D0^2, radius, 1 / fade width at the radius
    float4 gg_cull_misc; // plane count, 1 / shrink width (fraction of the threshold), falloff / 2 (r__grass_gpu_falloff), 1 / r__grass_gpu_near
    float4x4 gg_vp; // the view-projection of the frame
    float4 gg_occ; // tiles in x, in y; the widening of deffer_grass_gpu.vs: its limit (r__grass_gpu_widen), of the density scale
    float4 gg_occ_depth; // tiles per unit of x / z, of y / z; the depth at z: .z + .w / z
    float4 gg_shadow; // sun shadow radius (horizontal), 1 / its fade width, -, -
    float4 gg_types[64]; // per detail model: bounding sphere centre height, radius, scale at random 0, at random 1 (with r__detail_scale)
    float4 gg_lists[GG_LISTS]; // base, capacity: per detail model in GG_BANDS view lists by distance, then the cards, then the sun shadows
    float4 gg_cards[16]; // per detail model the squared distance of its cards (smaller than DetailGPU::card_pixels on the screen), 4 per entry
    float4 gg_cabin[4]; // the car the actor drives (VEHICLE_CABIN): world to box, 3 rows; half sizes, w > 0: active
}

StructuredBuffer<gg_blade> gg_pool : register(t0);
StructuredBuffer<uint2> gg_pages : register(t1); // pool page, first rank | lists

Texture2D<float> gg_tiles : register(t2); // grass_gpu_tiles.cs

RWStructuredBuffer<uint> gg_list : register(u0);
RWByteAddressBuffer gg_args : register(u1); // DrawIndexedInstancedIndirect args per list, 5 uints

// The rank fraction at a distance without the near cap: (D0 / d)^falloff
float gg_threshold(const float d2)
{
    return gg_thin.x * pow(gg_thin.y / max(d2, 0.0001), gg_cull_misc.z) * saturate((gg_thin.z - sqrt(d2)) * gg_thin.w);
}

// The bounding sphere grows by this for the sway of the wind and the benders, so blades at the screen edges do not flicker
#define GG_SWAY_MARGIN 1.5

// Blades per list in the group, then one atomic per list to the instance count instead of one per blade
groupshared uint gs_count[GG_LISTS];
groupshared uint gs_first[GG_LISTS];

[numthreads(GG_PAGE, 1, 1)]
void main(uint tid : SV_GroupThreadID, uint3 group : SV_GroupID)
{
    for (uint k = tid; k < GG_LISTS; k += GG_PAGE)
        gs_count[k] = 0;
    GroupMemoryBarrierWithGroupSync();

    const uint2 page = gg_pages[group.x];
    const uint index = page.x * GG_PAGE + tid;
    const gg_blade b = gg_pool[index];
    const uint type = gg_blade_type(b);
    const float3 to = b.pos - gg_eye.xyz;
    const float d2 = dot(to, to);

    bool drawn = type != GG_TYPE_NONE;
    uint size_q = 0;

    if (drawn)
    {
        const float T = gg_threshold(d2);
        const float r = (float((page.y & GG_PAGE_RANK) + tid) + 0.5) * (1.0 / GG_RANKS);
        size_q = (uint)round(saturate((T - r) / T * gg_cull_misc.y) * 1023.0);
        drawn = r < min(T, gg_thin.x) && size_q > 0; // a blade shrunk to nothing is not drawn
    }

    if (drawn && gg_cabin[3].w > 0)
    {
        const float4 P = float4(b.pos, 1);
        const float3 L = float3(dot(gg_cabin[0], P), dot(gg_cabin[1], P), dot(gg_cabin[2], P));
        drawn = any(abs(L) > gg_cabin[3].xyz);
    }

    bool view = drawn && (page.y & GG_PAGE_VIEW);
    if (view)
    {
        const float4 tp = gg_types[type];
        const float scale = lerp(tp.z, tp.w, gg_blade_scale(b)) * (float(size_q) * (1.0 / 1023.0));
        const float3 c = b.pos + float3(0, tp.x * scale, 0);
        const float radius = tp.y * scale * GG_SWAY_MARGIN;

        const uint planes = (uint)gg_cull_misc.x;
        for (uint i = 0; i < planes; ++i)
            view = view && dot(gg_planes[i].xyz, c) + gg_planes[i].w <= radius;

        // Hidden: the nearest point of the blade, as wide as the VS draws it, behind the farthest depth of every tile it covers (a blade over
        // more than 4 x 4 tiles is near: not tested)
        const float r_drawn = radius * clamp(pow(max(length(to) * gg_cull_misc.w, 1.0), gg_cull_misc.z), 1.0, gg_occ.z) * gg_occ.w;
        const float4 clip = mul(gg_vp, float4(c, 1));
        const float z = clip.w - r_drawn;
        if (view && z > 0)
        {
            const float2 t = (clip.xy / clip.w * float2(0.5, -0.5) + 0.5) * gg_occ.xy;
            const float2 e = r_drawn * gg_occ_depth.xy / z;
            const int2 lo = max(int2(t - e), 0), hi = min(int2(t + e), int2(gg_occ.xy) - 1);
            if (all(hi - lo < 4))
            {
                float far = 0;
                for (int y = lo.y; y <= hi.y; ++y)
                    for (int x = lo.x; x <= hi.x; ++x)
                        far = max(far, gg_tiles[int2(x, y)]);
                view = gg_occ_depth.z + gg_occ_depth.w / z <= far;
            }
        }
    }

    uint size_shadow = 0;
    if (drawn && (page.y & GG_PAGE_SHADOW))
        size_shadow = (uint)round(float(size_q) * saturate((gg_shadow.x - length(to.xz)) * gg_shadow.y));
    const bool shadow = size_shadow > 0;

    const uint view_list = d2 > gg_cards[type >> 2][type & 3] ? GG_CARDS + type : min((uint)(0.5 * log2(max(d2, 1.0))), GG_BANDS - 1) * 64 + type;

    uint local_view = 0, local_shadow = 0;
    if (view)
        InterlockedAdd(gs_count[view_list], 1, local_view);
    if (shadow)
        InterlockedAdd(gs_count[GG_SHADOW + type], 1, local_shadow);
    GroupMemoryBarrierWithGroupSync();

    for (uint l = tid; l < GG_LISTS; l += GG_PAGE)
        if (gs_count[l])
            gg_args.InterlockedAdd(l * 20 + 4, gs_count[l], gs_first[l]);
    GroupMemoryBarrierWithGroupSync();

    if (view)
    {
        const uint slot = gs_first[view_list] + local_view;
        const float2 list = gg_lists[view_list].xy;
        if (slot < (uint)list.y)
            gg_list[(uint)list.x + slot] = index | (size_q << 22);
    }
    if (shadow)
    {
        const uint slot = gs_first[GG_SHADOW + type] + local_shadow;
        const float2 list = gg_lists[GG_SHADOW + type].xy;
        if (slot < (uint)list.y)
            gg_list[(uint)list.x + slot] = index | (size_shadow << 22);
    }
}

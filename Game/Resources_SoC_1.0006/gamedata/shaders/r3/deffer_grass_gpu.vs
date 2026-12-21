// GPU grass (grass_gpu.h): deffer_grass.vs for the blades of the pool, one instance per entry of the detail model's list
#define SSFX_WIND_ISGRASS

#include "common.h"
#include "check_screenspace.h"

#include "grass_vs_common.h"
#include "grass_gpu.h"

// The grass cover of the terrain (grass_cover.h): far blades take its colour, the blades and the ground between them read as one field
Texture2D s_grass_cover;
uniform float4 grass_cover_uv;
uniform float4 grass_cover_params;

cbuffer grass_gpu_draw
{
    float4 gg_draw; // list base, list capacity, scale at random 0, at random 1 (with r__detail_scale)
    float4 gg_draw_misc; // flags (1: no waving, 2: cards, the far blades as one quad facing the camera), 1 / r__grass_gpu_near, widening limit
                         // (r__grass_gpu_widen), falloff / 2
    float4 gg_draw_eye; // the camera of the cull, widening of the density scale (fewer blades when the pool is short: 1 / sqrt(scale))
    float4 gg_light; // shadow of a light: its position, squared range (w <= 0: no light)
}

// Above the VS textures of the grass (s_waves and the 4 bend maps)
StructuredBuffer<gg_blade> gg_pool : register(t6);
StructuredBuffer<uint> gg_list : register(t7);

struct v_grass_gpu
{
    float4 pos : POSITION; // (float,float,float,1)
    float4 misc : NORMAL; // (u,v,frac,0)
    uint iid : SV_InstanceID;
};

// v2p_grass with the colour of the cover (deffer_grass_gpu.ps); the shadow maps (deffer_grass_gpu_depth.vs) need where the blade is only
struct v2p_grass_gpu
{
    float2 tcdh : TEXCOORD0;
#ifndef GG_DEPTH
    float4 position : TEXCOORD1;
    nointerpolation float4 N : TEXCOORD2; // the same over the blade
    nointerpolation float4 cover : TEXCOORD3; // colour of the cover, how much of it
    float4 hpos_curr : TEXCOORD8;
    float4 hpos_old : TEXCOORD9;
#endif
    float4 hpos : SV_Position;
};

v2p_grass_gpu main(v_grass_gpu v)
{
    const uint entry = gg_list[(uint)gg_draw.x + v.iid];
    const gg_blade b = gg_pool[entry & GG_INDEX_MASK];

    float scale = lerp(gg_draw.z, gg_draw.w, gg_blade_scale(b)) * (float(entry >> 22) * (1.0 / 1023.0));

    // Over the list capacity (never expected), out of the light's range: a point, nothing drawn
    const float3 to_light = b.pos - gg_light.xyz;
    if (v.iid >= (uint)gg_draw.y || (gg_light.w > 0 && dot(to_light, to_light) > gg_light.w))
        scale = 0;

    // The frame of CDetailManager::cache_Decompress: up = the ground normal when aligned (ssfx_terrain_grass_align), a random yaw around it;
    // a card faces the camera, in the shadow map of a light the light
    const uint flags = (uint)gg_draw_misc.x;
    const float3 n = gg_unpack_normal(b.b);
    const float3 J = grass_align ? n : float3(0, 1, 0);
    const float3 to_eye = gg_draw_eye.xyz - b.pos;
    float3 X, Z;
    if (flags & 2)
    {
        const float3 to_viewer = gg_light.w > 0 ? gg_light.xyz - b.pos : to_eye;
        Z = normalize(to_viewer - J * dot(to_viewer, J));
        X = cross(J, Z);
    }
    else
    {
        const float3 T0 = abs(J.x) >= abs(J.y) ? float3(-J.z, 0, J.x) * rsqrt(J.x * J.x + J.z * J.z) : float3(0, J.z, -J.y) * rsqrt(J.y * J.y + J.z * J.z);
        const float3 B0 = cross(T0, J);
        float s, c;
        sincos(gg_blade_yaw(b), s, c);
        X = c * T0 - s * B0;
        Z = s * T0 + c * B0;
    }
    // Beyond r__grass_gpu_near a blade stands for (d / near)^falloff cells: wider by its square root (up to the limit), the cover does
    // not fade with the thinning
    const float d = length(to_eye);
    const float widen = clamp(pow(max(d * gg_draw_misc.y, 1.0), gg_draw_misc.w), 1.0, gg_draw_misc.z) * max(gg_draw_eye.w, 1.0);
    const float3 I = X * (scale * widen);
    const float3 K = Z * (scale * widen);
    const float3 Js = J * scale;

    const float3x4 m_xform = float3x4(
        float4(I.x, Js.x, K.x, b.pos.x),
        float4(I.y, Js.y, K.y, b.pos.y),
        float4(I.z, Js.z, K.z, b.pos.z));

    const v2p_grass g = grass_vs(m_xform, v.pos, v.misc, gg_blade_hemi(b), 1.0, !(flags & 1), n);

    v2p_grass_gpu O;
    O.tcdh = g.tcdh;
    O.hpos = g.hpos;
#ifndef GG_DEPTH
    O.position = g.position;
    O.N = g.N;
    O.hpos_curr = g.hpos_curr;
    O.hpos_old = g.hpos_old;

    // As the terrain: from r__grass_gpu_near the colour of the cover ramps in (r__grass_gpu_tint)
    O.cover = 0;
    if (grass_cover_params.x > 0)
    {
        O.cover.rgb = s_grass_cover.SampleLevel(smp_linear, b.pos.xz * grass_cover_uv.xy + grass_cover_uv.zw, 0).rgb;
        O.cover.a = grass_cover_params.x * saturate((d - grass_cover_params.y) * grass_cover_params.z);
    }
#endif
    return O;
}

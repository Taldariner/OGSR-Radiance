// GPU grass (grass_gpu.h): deffer_grass.vs for the blades of the pool, one instance per entry of the detail model's list
#define SSFX_WIND_ISGRASS

#include "common.h"
#include "check_screenspace.h"

#include "grass_vs_common.h"
#include "grass_gpu.h"

cbuffer grass_gpu_draw
{
    float4 gg_draw; // list base, list capacity, scale at random 0, at random 1 (with r__detail_scale)
    float4 gg_draw_misc; // no waving, 1 / r__grass_gpu_near, widening limit (r__grass_gpu_widen), falloff / 2
    float4 gg_draw_eye; // the camera of the cull, -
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

v2p_grass main(v_grass_gpu v)
{
    const uint entry = gg_list[(uint)gg_draw.x + v.iid];
    const gg_blade b = gg_pool[entry & GG_INDEX_MASK];

    float scale = lerp(gg_draw.z, gg_draw.w, gg_blade_scale(b)) * (float(entry >> 22) * (1.0 / 1023.0));

    // Over the list capacity (never expected), out of the light's range: a point, nothing drawn
    const float3 to_light = b.pos - gg_light.xyz;
    if (v.iid >= (uint)gg_draw.y || (gg_light.w > 0 && dot(to_light, to_light) > gg_light.w))
        scale = 0;

    // The frame of CDetailManager::cache_Decompress: up = the ground normal when aligned (ssfx_terrain_grass_align), a random yaw around it
    const float3 n = gg_unpack_normal(b.b);
    const float3 J = grass_align ? n : float3(0, 1, 0);
    const float3 T0 = abs(J.x) >= abs(J.y) ? float3(-J.z, 0, J.x) * rsqrt(J.x * J.x + J.z * J.z) : float3(0, J.z, -J.y) * rsqrt(J.y * J.y + J.z * J.z);
    const float3 B0 = cross(T0, J);

    float s, c;
    sincos(gg_blade_yaw(b), s, c);
    // Beyond r__grass_gpu_near a blade stands for (d / near)^falloff cells: wider by its square root (up to the limit), the cover does
    // not fade with the thinning
    const float widen = clamp(pow(max(distance(b.pos, gg_draw_eye.xyz) * gg_draw_misc.y, 1.0), gg_draw_misc.w), 1.0, gg_draw_misc.z);
    const float3 I = (c * T0 - s * B0) * (scale * widen);
    const float3 K = (s * T0 + c * B0) * (scale * widen);
    const float3 Js = J * scale;

    const float3x4 m_xform = float3x4(
        float4(I.x, Js.x, K.x, b.pos.x),
        float4(I.y, Js.y, K.y, b.pos.y),
        float4(I.z, Js.z, K.z, b.pos.z));

    return grass_vs(m_xform, v.pos, v.misc, gg_blade_hemi(b), 1.0, gg_draw_misc.x == 0, n);
}

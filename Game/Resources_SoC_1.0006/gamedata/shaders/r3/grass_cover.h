#ifndef GRASS_COVER_H
#define GRASS_COVER_H

// GPU grass (r__grass_gpu 1, DetailManager_GPU.cpp): the terrain takes the colour of the grass that grows on it, more where the blades
// thin out with the distance (r__grass_gpu_tint, r__grass_gpu_tint_near): the ground between the far blades reads as grass, not as bare
// earth, up to the end of the level.

Texture2D s_grass_cover; // $user$grass_cover (grass_gpu_cover.cs): a texel per detail slot, the colour of its grass, how much it covers
uniform float4 grass_cover_uv; // world xz to its uv: scale, offset
uniform float4 grass_cover_params; // strength (0: off), the near distance (DetailGPU), 1 / the ramp to the full strength, strength near

void grass_cover_tint(inout float3 albedo, const float3 Pv)
{
    if (grass_cover_params.x <= 0)
        return;

    const float3 Pw = mul(m_inv_V, float4(Pv, 1));
    const float4 cover = s_grass_cover.SampleLevel(smp_linear, Pw.xz * grass_cover_uv.xy + grass_cover_uv.zw, 0);
    const float far = saturate((length(Pv) - grass_cover_params.y) * grass_cover_params.z);
    albedo = lerp(albedo, cover.rgb, cover.a * grass_cover_params.x * lerp(grass_cover_params.w, 1.0, far));
}

#endif

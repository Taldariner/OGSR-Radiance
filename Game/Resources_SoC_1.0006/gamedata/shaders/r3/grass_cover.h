#ifndef GRASS_COVER_H
#define GRASS_COVER_H

// GPU grass (r__grass_gpu 1, DetailManager_GPU.cpp): the terrain takes the colour of the grass that grows on it as much as the distance
// thins the blades out, 1 - (near / d)^2 of r__grass_gpu_tint: the ground between the far blades reads as grass, not as bare earth, up to
// the end of the level.

Texture2D s_grass_cover; // $user$grass_cover (grass_gpu_cover.cs): a texel per detail slot, the colour of its grass, how much it covers
uniform float4 grass_cover_uv; // world xz to its uv: scale, offset
uniform float4 grass_cover_params; // strength (0: off), the squared near distance (DetailGPU), -, -

void grass_cover_tint(inout float3 albedo, const float3 Pv)
{
    // Nearer than the near distance, the tint off: no texture read
    const float k = grass_cover_params.x * saturate(1.0 - grass_cover_params.y / dot(Pv, Pv));
    if (k <= 0)
        return;

    const float3 Pw = mul(m_inv_V, float4(Pv, 1));
    const float4 cover = s_grass_cover.SampleLevel(smp_linear, Pw.xz * grass_cover_uv.xy + grass_cover_uv.zw, 0);
    albedo = lerp(albedo, cover.rgb, cover.a * k);
}

#endif

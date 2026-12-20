// GPU grass (grass_gpu.h), the grass cover of the terrain: the average colour of a detail model, from its region of the texture (the UV
// bounds of the model), weighted by the alpha; w: the share of the region the model's texture covers. One group per model, at load.

cbuffer grass_gpu_color
{
    float4 gg_rect; // UV bounds of the model: min u, min v, max u, max v
    float4 gg_color_out; // x: detail model
}

Texture2D<float4> gg_texture : register(t0);
RWStructuredBuffer<float4> gg_colors : register(u0);

#define GG_THREADS 64
groupshared float4 gs_sum[GG_THREADS];

[numthreads(GG_THREADS, 1, 1)]
void main(uint tid : SV_GroupThreadID)
{
    uint w, h, levels;
    gg_texture.GetDimensions(0, w, h, levels);

    // A mip where the region is at most about 64 texels wide
    const float2 size = max((gg_rect.zw - gg_rect.xy) * float2(w, h), 1.0);
    const uint mip = (uint)clamp(ceil(log2(max(size.x, size.y) / 64.0)), 0.0, float(levels - 1));
    const float2 mip_size = float2(max(w >> mip, 1u), max(h >> mip, 1u));
    const int2 p0 = (int2)floor(gg_rect.xy * mip_size);
    const int2 p1 = max(p0 + 1, (int2)ceil(gg_rect.zw * mip_size));

    float4 sum = 0;
    for (int y = p0.y + (int)tid; y < p1.y; y += GG_THREADS)
    {
        for (int x = p0.x; x < p1.x; ++x)
        {
            const float4 c = gg_texture.Load(int3(x, y, mip));
            sum += float4(c.rgb * c.a, c.a);
        }
    }

    gs_sum[tid] = sum;
    GroupMemoryBarrierWithGroupSync();

    for (uint step = GG_THREADS / 2; step > 0; step >>= 1)
    {
        if (tid < step)
            gs_sum[tid] += gs_sum[tid + step];
        GroupMemoryBarrierWithGroupSync();
    }

    if (tid == 0)
    {
        const float texels = float((p1.x - p0.x) * (p1.y - p0.y));
        gg_colors[(uint)gg_color_out.x] = float4(gs_sum[0].rgb / max(gs_sum[0].a, 0.0001), gs_sum[0].a / texels);
    }
}

#pragma once

// GPU grass (r__grass_gpu 1). The blades of an 8 x 8 m cluster (4 x 4 detail slots) are generated once into a pool on the GPU
// (grass_gpu_gen.cs: the rules of CDetailManager::cache_Decompress, the ground from the slot triangles given by the CPU); every frame
// the CPU culls the clusters (frustum, HOM) and grass_gpu_cull.cs picks the visible blades into a list per detail model, drawn by
// DrawIndexedInstancedIndirect (deffer_grass_gpu.vs). Nothing per blade on the CPU, nothing copied per frame.
//
// The cells of a cluster have ranks (bit-reversed Morton, grass_gpu.h): the density is the fraction of the ranks drawn, full up to
// r__grass_gpu_near, then falling as (near / d)^2 to 0 at r__detail_radius. A cluster holds the ranks it needs at its distance
// (pages of 256 blades), more are appended when the camera comes closer, the far ones freed.

#include "detailformat.h"

class CDetailManager;
class CBackend;
class light;

class DetailGPU
{
public:
    static constexpr u32 page_blades = 256;
    static constexpr u32 cluster_side = 4; // slots
    static constexpr float cluster_size = cluster_side * DETAIL_SLOT_SIZE;
    static constexpr u32 cluster_ranks = 128 * 128;
    static constexpr u32 cluster_pages = cluster_ranks / page_blades;
    static constexpr u32 max_types = 64;
    static constexpr u32 max_slot_tris = 1024;
    static constexpr u32 max_gen_tris = 131072; // per frame
    static constexpr u32 max_gen_jobs = 64; // per frame while the level is precached
    static constexpr u32 frame_gen_jobs = 16; // per frame in the game
    static constexpr u32 max_pool_pages = 16384; // the list entry keeps 22 bits of the pool index
    static constexpr u32 args_stride = 5 * sizeof(u32);

    struct Blade // grass_gpu.h gg_blade
    {
        float pos[3];
        u32 a, b;
    };
    static_assert(sizeof(Blade) == 20);

    struct SlotIn // grass_gpu_gen.cs gg_slot_in
    {
        DetailSlot raw;
        u32 tri_first, tri_count, pad[2];
    };
    static_assert(sizeof(SlotIn) == 32);

    struct TriIn
    {
        Fvector v[3];
    };
    static_assert(sizeof(TriIn) == 36);

    explicit DetailGPU(CDetailManager& dm);
    ~DetailGPU();

    // false: no GPU path (shaders missing, a resource failed); the reason is in the log
    bool ok() const { return m_ok; }

    void Calc(); // MT_CALC, worker thread: clusters, generation jobs, list sizes
    void Prepare(CBackend& cmd_list); // immediate context, before every grass pass of the frame: generation and culling on the GPU
    void Render(CBackend& cmd_list, bool shadows, light* L);

private:
    struct Cluster // from level.details
    {
        vis_data vis;
        u64 types{}; // detail models of its slots; 0: no grass
        u32 resident{u32(-1)}; // in m_residents
    };

    struct Resident
    {
        u32 cluster;
        u32 pages_n;
        u16 pages[cluster_pages];
    };

    struct Job
    {
        u32 cluster;
        u32 rank_first;
        u32 pages_n;
        u16 pages[cluster_pages];
        u32 slot_first; // in m_gen_slots
    };

    CDetailManager& m_dm;
    bool m_ok{};
    bool m_pool_full_logged{};

    // Level grid of clusters
    u32 m_cx{}, m_cz{};
    xr_vector<Cluster> m_clusters;
    xr_vector<Resident> m_residents;
    xr_vector<u16> m_free_pages;
    u32 m_pool_pages{};

    // Frame data: written by Calc, read by Prepare / Render
    xr_vector<u32> m_vis_pages; // pairs: pool page, first rank
    xr_vector<Job> m_jobs;
    bool m_jobs_done{true}; // m_jobs dispatched by Prepare; else kept for the next frame (no Prepare in a frame Render skips)
    xr_vector<SlotIn> m_gen_slots;
    xr_vector<TriIn> m_gen_tris;
    u32 m_type_count[max_types]{}; // list capacity per detail model
    u32 m_type_base[max_types]{};
    u32 m_list_size{};

    // Culling constants of the frame (Calc)
    Fvector4 m_planes[6]{};
    u32 m_planes_n{};
    Fvector m_eye{};

    xrXRC m_xrc;
    xr_vector<std::pair<float, u32>> m_visible; // distance, cluster
    xr_vector<std::pair<float, u32>> m_wanted; // clusters with fewer ranks than their distance needs
    xr_vector<TriIn> m_slot_tris[cluster_side * cluster_side]; // AddJob

    // GPU
    ID3D11Buffer* m_pool{};
    ID3D11ShaderResourceView* m_pool_srv{};
    ID3D11UnorderedAccessView* m_pool_uav{};

    ID3D11Buffer* m_list{};
    ID3D11ShaderResourceView* m_list_srv{};
    ID3D11UnorderedAccessView* m_list_uav{};
    u32 m_list_capacity{};

    ID3D11Buffer* m_args{};
    ID3D11UnorderedAccessView* m_args_uav{};

    ID3D11Buffer* m_pages{};
    ID3D11ShaderResourceView* m_pages_srv{};
    u32 m_pages_capacity{};

    ID3D11Buffer* m_slots_in{};
    ID3D11ShaderResourceView* m_slots_in_srv{};
    ID3D11Buffer* m_tris_in{};
    ID3D11ShaderResourceView* m_tris_in_srv{};

    ref_cs m_cs_gen, m_cs_cull;

    void LoadClusters();
    void CreateResources();
    bool EnsureList(u32 size);
    bool EnsurePages(u32 pairs);

    float Threshold(float dist) const; // fraction of the ranks drawn at a distance
    u32 PagesNeeded(float dist) const;
    void FreePages(Resident& r, u32 keep);
    void RemoveResident(u32 index);
    bool AddJob(u32 cluster_id, Resident& r, u32 pages_to);
};

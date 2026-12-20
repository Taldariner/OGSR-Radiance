#include "stdafx.h"

#include "DetailManager.h"
#include "DetailManager_GPU.h"
#include "dxRenderDeviceRender.h"

#include "../../xr_3da/gamemtllib.h"

#include <bit>

extern float ps_current_detail_density;
extern float ps_current_detail_scale;

namespace
{
constexpr u32 vs_pool_slot = 6, vs_list_slot = 7; // deffer_grass_gpu.vs: above the grass VS textures
constexpr u32 pool_pages = 6144; // 1.5 M blades, 30 MB
constexpr float shrink_width = 0.3f; // fraction of the density threshold over which a blade shrinks to 0
constexpr float radius_fade = 0.2f; // fraction of the radius over which the density goes to 0

ID3D11Buffer* create_buffer(const u32 size, const u32 bind, const D3D11_USAGE usage, const u32 misc, const u32 stride, LPCSTR name)
{
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = size;
    desc.Usage = usage;
    desc.BindFlags = bind;
    desc.CPUAccessFlags = usage == D3D11_USAGE_DYNAMIC ? D3D11_CPU_ACCESS_WRITE : 0;
    desc.MiscFlags = misc;
    desc.StructureByteStride = stride;

    ID3D11Buffer* buffer{};
    if (FAILED(HW.pDevice->CreateBuffer(&desc, nullptr, &buffer)))
    {
        Msg("! [%s] can't create the buffer [%s] of [%u] bytes", __FUNCTION__, name, size);
        return nullptr;
    }
    return buffer;
}

ID3D11ShaderResourceView* create_srv(ID3D11Buffer* buffer, const u32 elements)
{
    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
    desc.Format = DXGI_FORMAT_UNKNOWN;
    desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    desc.Buffer.FirstElement = 0;
    desc.Buffer.NumElements = elements;

    ID3D11ShaderResourceView* srv{};
    if (!buffer || FAILED(HW.pDevice->CreateShaderResourceView(buffer, &desc, &srv)))
        return nullptr;
    return srv;
}

ID3D11UnorderedAccessView* create_uav(ID3D11Buffer* buffer, const u32 elements, const bool raw)
{
    D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
    desc.Format = raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN;
    desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    desc.Buffer.FirstElement = 0;
    desc.Buffer.NumElements = elements;
    desc.Buffer.Flags = raw ? D3D11_BUFFER_UAV_FLAG_RAW : 0;

    ID3D11UnorderedAccessView* uav{};
    if (!buffer || FAILED(HW.pDevice->CreateUnorderedAccessView(buffer, &desc, &uav)))
        return nullptr;
    return uav;
}

float distance_to_box(const Fvector& P, const Fbox& B)
{
    const float dx = std::max({B.min.x - P.x, 0.f, P.x - B.max.x});
    const float dy = std::max({B.min.y - P.y, 0.f, P.y - B.max.y});
    const float dz = std::max({B.min.z - P.z, 0.f, P.z - B.max.z});
    return _sqrt(dx * dx + dy * dy + dz * dz);
}

bool slot_empty(const DetailSlot& S)
{
    return S.id0 == DetailSlot::ID_Empty && S.id1 == DetailSlot::ID_Empty && S.id2 == DetailSlot::ID_Empty && S.id3 == DetailSlot::ID_Empty;
}

bool shader_exists(LPCSTR file)
{
    string_path name;
    strconcat(sizeof(name), name, RImplementation.getShaderPath(), file);
    return FS.exist(fsgame::game_shaders, name);
}
} // namespace

DetailGPU::DetailGPU(CDetailManager& dm)
    : m_dm(dm)
{
    if (!shader_exists("details_gpu.s") || !shader_exists("grass_gpu_gen.cs") || !shader_exists("grass_gpu_cull.cs") || !shader_exists("deffer_grass_gpu.vs"))
    {
        Msg("! [%s] the shaders of the GPU grass are missing: the CPU grass", __FUNCTION__);
        return;
    }
    if (m_dm.objects.size() > max_types)
    {
        Msg("! [%s] [%u] detail models, at most [%u] on the GPU: the CPU grass", __FUNCTION__, m_dm.objects.size(), max_types);
        return;
    }
    for (const auto& object : m_dm.objects)
    {
        if (!object.shader_gpu || !object.GeomGPU)
        {
            Msg("! [%s] a detail model has no GPU shader: the CPU grass", __FUNCTION__);
            return;
        }
    }

    CreateResources();
    if (!m_pool_srv || !m_pool_uav || !m_args_uav || !m_slots_in_srv || !m_tris_in_srv || !EnsureList(65536) || !EnsurePages(1024))
    {
        Msg("! [%s] the GPU resources failed: the CPU grass", __FUNCTION__);
        return;
    }

    m_cs_gen = DEV->_CreateCS("grass_gpu_gen");
    m_cs_cull = DEV->_CreateCS("grass_gpu_cull");

    LoadClusters();
    m_ok = true;

    Msg("* [%s] GPU grass: [%u] x [%u] clusters, pool [%u] blades", __FUNCTION__, m_cx, m_cz, m_pool_pages * page_blades);
}

DetailGPU::~DetailGPU()
{
    _RELEASE(m_pool_srv);
    _RELEASE(m_pool_uav);
    _RELEASE(m_pool);
    _RELEASE(m_list_srv);
    _RELEASE(m_list_uav);
    _RELEASE(m_list);
    _RELEASE(m_args_uav);
    _RELEASE(m_args);
    _RELEASE(m_pages_srv);
    _RELEASE(m_pages);
    _RELEASE(m_slots_in_srv);
    _RELEASE(m_slots_in);
    _RELEASE(m_tris_in_srv);
    _RELEASE(m_tris_in);
}

void DetailGPU::CreateResources()
{
    m_pool_pages = pool_pages;
    const u32 blades = m_pool_pages * page_blades;
    m_pool = create_buffer(blades * sizeof(Blade), D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
                           sizeof(Blade), "grass pool");
    m_pool_srv = create_srv(m_pool, blades);
    m_pool_uav = create_uav(m_pool, blades, false);

    m_args = create_buffer(max_types * args_stride, D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT,
                           D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0, "grass args");
    m_args_uav = create_uav(m_args, max_types * args_stride / sizeof(u32), true);

    const u32 slots_in = max_gen_jobs * cluster_side * cluster_side;
    m_slots_in = create_buffer(slots_in * sizeof(SlotIn), D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DYNAMIC, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(SlotIn), "grass slots");
    m_slots_in_srv = create_srv(m_slots_in, slots_in);
    m_tris_in = create_buffer(max_gen_tris * sizeof(TriIn), D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DYNAMIC, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(TriIn), "grass tris");
    m_tris_in_srv = create_srv(m_tris_in, max_gen_tris);

    m_free_pages.reserve(m_pool_pages);
    for (u32 p = m_pool_pages; p > 0; --p)
        m_free_pages.push_back(u16(p - 1));
}

// The visible list: grows (from the worker thread, before any pass of the frame records a draw)
bool DetailGPU::EnsureList(const u32 size)
{
    if (size <= m_list_capacity)
        return true;

    const u32 capacity = std::max(size + size / 2, 65536u);
    ID3D11Buffer* list = create_buffer(capacity * sizeof(u32), D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT,
                                       D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(u32), "grass list");
    ID3D11ShaderResourceView* srv = create_srv(list, capacity);
    ID3D11UnorderedAccessView* uav = create_uav(list, capacity, false);
    if (!srv || !uav)
    {
        _RELEASE(srv);
        _RELEASE(uav);
        _RELEASE(list);
        return false;
    }

    _RELEASE(m_list_srv);
    _RELEASE(m_list_uav);
    _RELEASE(m_list);
    m_list = list;
    m_list_srv = srv;
    m_list_uav = uav;
    m_list_capacity = capacity;
    return true;
}

bool DetailGPU::EnsurePages(const u32 pairs)
{
    if (pairs <= m_pages_capacity)
        return true;

    const u32 capacity = std::max(pairs + pairs / 2, 1024u);
    ID3D11Buffer* pages = create_buffer(capacity * 2 * sizeof(u32), D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DYNAMIC, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 2 * sizeof(u32),
                                        "grass pages");
    ID3D11ShaderResourceView* srv = create_srv(pages, capacity);
    if (!srv)
    {
        _RELEASE(pages);
        return false;
    }

    _RELEASE(m_pages_srv);
    _RELEASE(m_pages);
    m_pages = pages;
    m_pages_srv = srv;
    m_pages_capacity = capacity;
    return true;
}

void DetailGPU::LoadClusters()
{
    const DetailHeader& H = m_dm.dtH;
    m_cx = (H.size_x + cluster_side - 1) / cluster_side;
    m_cz = (H.size_z + cluster_side - 1) / cluster_side;
    m_clusters.clear();
    m_clusters.resize(m_cx * m_cz);

    for (u32 cz = 0; cz < m_cz; ++cz)
    {
        for (u32 cx = 0; cx < m_cx; ++cx)
        {
            Cluster& C = m_clusters[cz * m_cx + cx];
            C.vis.clear();

            for (u32 z = 0; z < cluster_side; ++z)
            {
                for (u32 x = 0; x < cluster_side; ++x)
                {
                    const u32 db_x = cx * cluster_side + x, db_z = cz * cluster_side + z;
                    if (db_x >= H.size_x || db_z >= H.size_z)
                        continue;

                    DetailSlot& S = m_dm.dtSlots[db_z * H.size_x + db_x];
                    if (slot_empty(S))
                        continue;

                    for (u32 i = 0; i < dm_obj_in_slot; ++i)
                    {
                        const u32 id = S.r_id(i);
                        if (id != DetailSlot::ID_Empty && id < m_dm.objects.size())
                            C.types |= u64(1) << id;
                    }

                    const float sx = float(int(db_x) - H.offs_x) * DETAIL_SLOT_SIZE, sz = float(int(db_z) - H.offs_z) * DETAIL_SLOT_SIZE;
                    C.vis.box.modify(Fvector{sx, S.r_ybase(), sz});
                    C.vis.box.modify(Fvector{sx + DETAIL_SLOT_SIZE, S.r_ybase() + S.r_yheight(), sz + DETAIL_SLOT_SIZE});
                }
            }

            if (C.types)
            {
                // Blades stand up from the ground: up to the tallest model above the slot top
                float top{};
                for (u64 m = C.types; m; m &= m - 1)
                    top = std::max(top, m_dm.objects[std::countr_zero(m)].bv_bb.max.y * m_dm.objects[std::countr_zero(m)].m_fMaxScale * 2.f);
                C.vis.box.max.y += top;
                C.vis.box.grow(EPS_L);
                C.vis.box.getsphere(C.vis.sphere.P, C.vis.sphere.R);
            }
        }
    }
}

float DetailGPU::Threshold(const float dist) const
{
    const float density = ps_current_detail_density;
    const float near_fraction = std::min(1.f, 1.f / (256.f * density * density)); // a blade per density^2 m2, 256 cells per m2
    const float D0 = ps_r__grass_gpu_near;
    const float R = float(ps_r__detail_radius);
    const float t = near_fraction * std::min(1.f, D0 * D0 / std::max(dist * dist, 0.0001f));
    return t * std::clamp((R - dist) / (radius_fade * R), 0.f, 1.f);
}

u32 DetailGPU::PagesNeeded(const float dist) const
{
    const float T = Threshold(dist);
    if (T <= 0.f)
        return 0;
    return std::min(cluster_pages, u32(std::ceil(T * cluster_ranks / page_blades)));
}

void DetailGPU::FreePages(Resident& r, const u32 keep)
{
    while (r.pages_n > keep)
        m_free_pages.push_back(r.pages[--r.pages_n]);
}

void DetailGPU::RemoveResident(const u32 index)
{
    m_clusters[m_residents[index].cluster].resident = u32(-1);
    if (index != m_residents.size() - 1)
    {
        m_residents[index] = m_residents.back();
        m_clusters[m_residents[index].cluster].resident = index;
    }
    m_residents.pop_back();
}

bool DetailGPU::AddJob(const u32 cluster_id, Resident& r, const u32 pages_to)
{
    if (m_free_pages.empty())
    {
        if (!m_pool_full_logged)
        {
            m_pool_full_logged = true;
            Msg("! [%s] the grass pool is full ([%u] blades): far grass is thinner", __FUNCTION__, m_pool_pages * page_blades);
        }
        return false;
    }

    const DetailHeader& H = m_dm.dtH;
    const u32 cx = cluster_id % m_cx, cz = cluster_id / m_cx;
    const float ox = float(int(cx * cluster_side) - H.offs_x) * DETAIL_SLOT_SIZE, oz = float(int(cz * cluster_side) - H.offs_z) * DETAIL_SLOT_SIZE;
    constexpr u32 slots_n = cluster_side * cluster_side;

    SlotIn slots[slots_n]{};
    Fbox boxes[slots_n];
    for (u32 z = 0; z < cluster_side; ++z)
    {
        for (u32 x = 0; x < cluster_side; ++x)
        {
            SlotIn& in = slots[z * cluster_side + x];
            const u32 db_x = cx * cluster_side + x, db_z = cz * cluster_side + z;
            if (db_x < H.size_x && db_z < H.size_z)
                in.raw = m_dm.dtSlots[db_z * H.size_x + db_x];
            else
                for (u32 i = 0; i < dm_obj_in_slot; ++i)
                    in.raw.w_id(i, DetailSlot::ID_Empty);

            Fbox& box = boxes[z * cluster_side + x];
            box.min.set(ox + x * DETAIL_SLOT_SIZE, in.raw.r_ybase(), oz + z * DETAIL_SLOT_SIZE);
            box.max.set(box.min.x + DETAIL_SLOT_SIZE, in.raw.r_ybase() + in.raw.r_yheight(), box.min.z + DETAIL_SLOT_SIZE);
            box.grow(EPS_L);
        }
    }

    // The ground: one query of the cluster box, each triangle to the slots its bounds reach (cache_Decompress queries each slot box;
    // a few more triangles change nothing, the ray test is exact). Only the non-passable ones a ray down can hit.
    for (auto& list : m_slot_tris)
        list.clear();

    CDB::MODEL* model = g_pGameLevel->ObjectSpace.GetStaticModel();
    const CDB::TRI* tris = g_pGameLevel->ObjectSpace.GetStaticTris();
    const Fvector* verts = g_pGameLevel->ObjectSpace.GetStaticVerts();

    Fvector bC, bD;
    m_clusters[cluster_id].vis.box.get_CD(bC, bD);
    m_xrc.box_query(CDB::OPT_FULL_TEST, model, bC, bD);

    u32 total{};
    for (u32 i = 0, n = m_xrc.r_count(); i < n; ++i)
    {
        const CDB::TRI& T = tris[m_xrc.r_begin()[i].id];
        if (GMLib.GetMaterialByIdx(T.material)->Flags.test(SGameMtl::flPassable))
            continue;

        const TriIn tri{{verts[T.verts[0]], verts[T.verts[1]], verts[T.verts[2]]}};
        Fvector e1, e2, n_up;
        e1.sub(tri.v[1], tri.v[0]);
        e2.sub(tri.v[2], tri.v[0]);
        n_up.crossproduct(e1, e2);
        if (n_up.y <= 0.f)
            continue;

        Fbox tb;
        tb.invalidate();
        for (const Fvector& v : tri.v)
            tb.modify(v);

        const auto slot_of = [](const float w, const float o) { return std::clamp(iFloor((w - o) / DETAIL_SLOT_SIZE), 0, int(cluster_side) - 1); };
        const int x0 = slot_of(tb.min.x, ox), x1 = slot_of(tb.max.x, ox), z0 = slot_of(tb.min.z, oz), z1 = slot_of(tb.max.z, oz);
        for (int z = z0; z <= z1; ++z)
        {
            for (int x = x0; x <= x1; ++x)
            {
                const u32 s = u32(z) * cluster_side + u32(x);
                if (slot_empty(slots[s].raw) || !tb.intersect(boxes[s]) || m_slot_tris[s].size() == max_slot_tris)
                    continue;
                m_slot_tris[s].push_back(tri);
                ++total;
            }
        }
    }

    if (m_gen_tris.size() + total > max_gen_tris)
        return false; // the next frame

    Job& job = m_jobs.emplace_back();
    job.cluster = cluster_id;
    job.rank_first = r.pages_n * page_blades;
    job.pages_n = 0;
    job.slot_first = m_gen_slots.size();

    for (u32 s = 0; s < slots_n; ++s)
    {
        SlotIn& in = m_gen_slots.emplace_back(slots[s]);
        in.tri_first = m_gen_tris.size();
        in.tri_count = m_slot_tris[s].size();
        m_gen_tris.insert(m_gen_tris.end(), m_slot_tris[s].begin(), m_slot_tris[s].end());
    }

    while (r.pages_n < pages_to && !m_free_pages.empty())
    {
        const u16 page = m_free_pages.back();
        m_free_pages.pop_back();
        r.pages[r.pages_n++] = page;
        job.pages[job.pages_n++] = page;
    }

    return true;
}

void DetailGPU::Calc()
{
    ZoneScoped;

    m_vis_pages.clear();
    std::fill(std::begin(m_type_count), std::end(m_type_count), 0);

    // The last jobs not dispatched (Render skipped the frame): kept, their pages already count as generated
    const bool can_generate = m_jobs_done;
    if (can_generate)
    {
        m_jobs.clear();
        m_gen_slots.clear();
        m_gen_tris.clear();
    }

    m_eye = Device.vCameraPositionSaved;

    CFrustum view;
    view.CreateFromMatrix(Device.mFullTransformSaved, FRUSTUM_P_LRTB + FRUSTUM_P_FAR);
    m_planes_n = std::min(u32(view.p_count), u32(std::size(m_planes)));
    for (u32 i = 0; i < m_planes_n; ++i)
        m_planes[i].set(view.planes[i].n.x, view.planes[i].n.y, view.planes[i].n.z, view.planes[i].d);

    const float R = float(ps_r__detail_radius);

    // Free the far clusters, trim the ones far over their need (half of it kept, against back and forth)
    for (u32 i = 0; i < m_residents.size();)
    {
        Resident& r = m_residents[i];
        const float d = distance_to_box(m_eye, m_clusters[r.cluster].vis.box);
        const u32 need = d > R * 1.1f ? 0 : PagesNeeded(d);
        if (r.pages_n > need * 2 + 1 || need == 0)
            FreePages(r, need);
        if (!r.pages_n)
        {
            RemoveResident(i);
            continue;
        }
        ++i;
    }

    // Clusters in the radius: the visible ones (to cull, nearest first), the ones short of ranks (to generate, visible or not: no pop-in
    // when the camera turns)
    m_visible.clear();
    m_wanted.clear();
    {
        const DetailHeader& H = m_dm.dtH;
        const auto cluster_of = [&](const float w, const int offs, const u32 count) {
            return std::clamp(iFloor((w / DETAIL_SLOT_SIZE + float(offs)) / float(cluster_side)), 0, int(count) - 1);
        };
        const int x0 = cluster_of(m_eye.x - R, H.offs_x, m_cx), x1 = cluster_of(m_eye.x + R, H.offs_x, m_cx);
        const int z0 = cluster_of(m_eye.z - R, H.offs_z, m_cz), z1 = cluster_of(m_eye.z + R, H.offs_z, m_cz);

        for (int cz = z0; cz <= z1; ++cz)
        {
            for (int cx = x0; cx <= x1; ++cx)
            {
                const u32 id = u32(cz) * m_cx + u32(cx);
                Cluster& C = m_clusters[id];
                if (!C.types)
                    continue;

                const float d = distance_to_box(m_eye, C.vis.box);
                if (d >= R)
                    continue;

                if (PagesNeeded(d) > (C.resident == u32(-1) ? 0 : m_residents[C.resident].pages_n))
                    m_wanted.emplace_back(d, id);

                u32 mask = view.getMask();
                if (view.testAABB(&C.vis.box.min.x, mask) == fcvNone)
                    continue;
                if (!RImplementation.HOM.visible(C.vis))
                    continue;

                m_visible.emplace_back(d, id);
            }
        }
        std::sort(m_visible.begin(), m_visible.end());
    }

    // Generation of the missing ranks, nearest first; more while the level is precached, so it starts with all of its grass
    if (can_generate && !m_wanted.empty())
    {
        const u32 budget = Device.dwPrecacheFrame ? max_gen_jobs : frame_gen_jobs;
        if (m_wanted.size() > budget)
            std::partial_sort(m_wanted.begin(), m_wanted.begin() + budget, m_wanted.end());
        else
            std::sort(m_wanted.begin(), m_wanted.end());

        for (u32 i = 0; i < std::min(budget, u32(m_wanted.size())); ++i)
        {
            const auto [d, id] = m_wanted[i];
            Cluster& C = m_clusters[id];
            if (C.resident == u32(-1))
            {
                C.resident = m_residents.size();
                Resident& r = m_residents.emplace_back();
                r.cluster = id;
                r.pages_n = 0;
            }
            if (!AddJob(id, m_residents[C.resident], PagesNeeded(d)))
                break;
        }
    }
    m_jobs_done = m_jobs.empty();

    // The pages to cull, the list size per detail model
    for (const auto& [d, id] : m_visible)
    {
        const Cluster& C = m_clusters[id];
        if (C.resident == u32(-1))
            continue;

        const Resident& r = m_residents[C.resident];
        const u32 pages = std::min(r.pages_n, PagesNeeded(d));
        for (u32 p = 0; p < pages; ++p)
        {
            m_vis_pages.push_back(r.pages[p]);
            m_vis_pages.push_back(p * page_blades);
        }
        for (u64 m = C.types; m; m &= m - 1)
            m_type_count[std::countr_zero(m)] += pages * page_blades;
    }

    u32 base{};
    for (u32 t = 0; t < max_types; ++t)
    {
        m_type_base[t] = base;
        base += m_type_count[t];
    }
    m_list_size = base;

    if (!EnsureList(m_list_size) || !EnsurePages(m_vis_pages.size() / 2))
    {
        // Out of video memory: nothing this frame
        m_vis_pages.clear();
        std::fill(std::begin(m_type_count), std::end(m_type_count), 0);
        m_list_size = 0;
    }
}

void DetailGPU::Prepare(CBackend& cmd_list)
{
    ZoneScoped;
    PIX_EVENT_CTX(cmd_list, DetailGPU_Prepare);
    GPU_ZONE_STR(cmd_list, gpu_zone_grass_prepare, "GRASS_PREPARE");

    auto* context = HW.get_context(cmd_list.context_id);

    // The pool and the list are written now: not bound to the VS since the last grass pass
    cmd_list.SRVSManager.SetVSResource(vs_pool_slot, nullptr);
    cmd_list.SRVSManager.SetVSResource(vs_list_slot, nullptr);
    cmd_list.SRVSManager.Apply(cmd_list.context_id);

    if (!m_jobs.empty())
    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(context->Map(m_slots_in, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
        {
            std::memcpy(mapped.pData, m_gen_slots.data(), m_gen_slots.size() * sizeof(SlotIn));
            context->Unmap(m_slots_in, 0);
        }
        if (!m_gen_tris.empty() && SUCCEEDED(context->Map(m_tris_in, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
        {
            std::memcpy(mapped.pData, m_gen_tris.data(), m_gen_tris.size() * sizeof(TriIn));
            context->Unmap(m_tris_in, 0);
        }

        static const shared_str c_pages{"gg_gen_pages"};
        cmd_list.set_CS(m_cs_gen);
        cmd_list.set_Constants(&m_cs_gen->constants);

        const DetailHeader& H = m_dm.dtH;
        for (const Job& job : m_jobs)
        {
            const u32 cx = job.cluster % m_cx, cz = job.cluster / m_cx;
            const float ox = float(int(cx * cluster_side) - H.offs_x) * DETAIL_SLOT_SIZE, oz = float(int(cz * cluster_side) - H.offs_z) * DETAIL_SLOT_SIZE;

            float pages[cluster_pages]{};
            for (u32 p = 0; p < job.pages_n; ++p)
                pages[p] = float(job.pages[p]);

            cmd_list.set_c("gg_gen_origin", ox, oz, float(cx), float(cz));
            cmd_list.set_c("gg_gen_job", float(job.slot_first), float(job.rank_first), ps_ssfx_terrain_grass_slope, 0.f);
            cmd_list.set_ConstantDirect(c_pages, pages, sizeof pages);
            cmd_list.set_CS_SRV(0, m_slots_in_srv);
            cmd_list.set_CS_SRV(1, m_tris_in_srv);
            cmd_list.set_CS_UAV(0, m_pool_uav);
            cmd_list.Dispatch(job.pages_n, 1, 1);
        }
        m_jobs_done = true;
    }

    // Indirect args: the index count of each model, no instances yet
    u32 args[max_types * 5]{};
    for (u32 t = 0; t < m_dm.objects.size(); ++t)
        args[t * 5] = m_dm.objects[t].number_indices;
    context->UpdateSubresource(m_args, 0, nullptr, args, 0, 0);

    const u32 pages_n = m_vis_pages.size() / 2;
    if (!pages_n)
        return;

    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(m_pages, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return;
        std::memcpy(mapped.pData, m_vis_pages.data(), m_vis_pages.size() * sizeof(u32));
        context->Unmap(m_pages, 0);
    }

    Fvector4 types[max_types]{}, lists[max_types]{}, cabin[4]{};
    for (u32 t = 0; t < m_dm.objects.size(); ++t)
    {
        const CDetail& object = m_dm.objects[t];
        const float off_axis = _sqrt(_sqr(object.bv_sphere.P.x) + _sqr(object.bv_sphere.P.z));
        types[t].set(object.bv_sphere.P.y, object.bv_sphere.R + off_axis, object.m_fMinScale * 0.5f * ps_current_detail_scale,
                     object.m_fMaxScale * 0.9f * ps_current_detail_scale);
        lists[t].set(float(m_type_base[t]), float(m_type_count[t]), 0.f, 0.f);
    }
    if (vehicle_cabin.active)
    {
        const Fmatrix& M = vehicle_cabin.world_to_box;
        cabin[0].set(M._11, M._21, M._31, M._41);
        cabin[1].set(M._12, M._22, M._32, M._42);
        cabin[2].set(M._13, M._23, M._33, M._43);
        cabin[3].set(vehicle_cabin.half.x, vehicle_cabin.half.y, vehicle_cabin.half.z, 1.f);
    }

    const float density = ps_current_detail_density;
    const float R = float(ps_r__detail_radius);

    static const shared_str c_planes{"gg_planes"}, c_types{"gg_types"}, c_lists{"gg_lists"}, c_cabin{"gg_cabin"};
    cmd_list.set_CS(m_cs_cull);
    cmd_list.set_Constants(&m_cs_cull->constants);
    cmd_list.set_c("gg_eye", m_eye.x, m_eye.y, m_eye.z, 0.f);
    cmd_list.set_ConstantDirect(c_planes, m_planes, sizeof m_planes);
    cmd_list.set_c("gg_thin", std::min(1.f, 1.f / (256.f * density * density)), _sqr(ps_r__grass_gpu_near), R, 1.f / (radius_fade * R));
    cmd_list.set_c("gg_cull_misc", float(m_planes_n), 1.f / shrink_width, 0.f, 0.f);
    cmd_list.set_ConstantDirect(c_types, types, sizeof types);
    cmd_list.set_ConstantDirect(c_lists, lists, sizeof lists);
    cmd_list.set_ConstantDirect(c_cabin, cabin, sizeof cabin);
    cmd_list.set_CS_SRV(0, m_pool_srv);
    cmd_list.set_CS_SRV(1, m_pages_srv);
    cmd_list.set_CS_UAV(0, m_list_uav);
    cmd_list.set_CS_UAV(1, m_args_uav);
    cmd_list.Dispatch(pages_n, 1, 1);
}

void DetailGPU::Render(CBackend& cmd_list, const bool shadows, light* L)
{
    ZoneScoped;
    PIX_EVENT_CTX(cmd_list, DetailGPU_Render);

    Fvector4 light_sphere{};
    if (L)
        light_sphere.set(L->position.x, L->position.y, L->position.z, _sqr(L->range) * 1.05f);

    const SPass* last_pass{};
    for (u32 t = 0; t < m_dm.objects.size(); ++t)
    {
        if (!m_type_count[t])
            continue;

        CDetail& object = m_dm.objects[t];
        if (ref_pass& pass = object.shader_gpu->E[0]->passes[0]; !last_pass || !pass->equal(*last_pass))
        {
            last_pass = pass._get();
            CDetailManager::SetupCBuffer(cmd_list, pass, shadows);
        }

        cmd_list.set_c("gg_draw", float(m_type_base[t]), float(m_type_count[t]), object.m_fMinScale * 0.5f * ps_current_detail_scale,
                       object.m_fMaxScale * 0.9f * ps_current_detail_scale);
        cmd_list.set_c("gg_draw_misc", object.m_Flags.is(DO_NO_WAVING) ? 1.f : 0.f, 0.f, 0.f, 0.f);
        cmd_list.set_c("gg_light", light_sphere);

        cmd_list.set_Geometry(object.GeomGPU);
        cmd_list.SRVSManager.SetVSResource(vs_pool_slot, m_pool_srv);
        cmd_list.SRVSManager.SetVSResource(vs_list_slot, m_list_srv);
        cmd_list.RenderIndirect(m_args, t * args_stride);
    }

    // Unbound with the next draw: the pool and the list are written by the next frame's compute
    cmd_list.SRVSManager.SetVSResource(vs_pool_slot, nullptr);
    cmd_list.SRVSManager.SetVSResource(vs_list_slot, nullptr);
}

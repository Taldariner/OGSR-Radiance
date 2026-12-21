#include "stdafx.h"

#include "DetailManager.h"
#include "DetailManager_GPU.h"
#include "dxRenderDeviceRender.h"

#include "../../xr_3da/gamemtllib.h"

#include <bit>

extern float ps_current_detail_density;
extern float ps_current_detail_scale;

Fvector4 g_grass_cover[2]{}; // grass_cover.h: uv of the world xz, parameters (Blender_Recorder_StandartBinding.cpp)

// PROBE (not for merge): GPU time of the culling and the view passes (timestamps), CPU time of Calc, the drawn blades and triangles;
// one log line per 60 frames. Independent of the load of the PC: the CPU in cycles of the thread itself (not while preempted), the times
// as the minimum and the median of the frames, the CPU share of the other processes logged
#include <intrin.h>
namespace grass_probe
{
constexpr u32 N = 4;
ID3D11Query *disjoint[N]{}, *stamps[N][5]{};
ID3D11Buffer* args[N]{};
ID3D11Query *pstats[N][2]{}, *occl[N][2]{};
double ia[2]{}, vsi[2]{}, cin[2]{}, cpr[2]{}, psi[2]{}, occ[2]{};
bool used[N]{}, counted[N]{};
u32 frame{}, frames{}, types{1};
double vb{}, vt{}, cb{}, ct{}, sb{}, st{};
double fit{}, trim{}, loop{}, sort{}, calc_last{}; // thread cycles
xr_vector<double> cull, view, depth, calc; // per frame: ms, calc in thread cycles
CTimer frame_timer, window_timer;
u64 window_tsc{}, sys_busy0{}, sys_all0{}, own0{};
double tsc_ms{3e6}; // TSC ticks per ms, measured per window

u64 thread_cycles()
{
    ULONG64 c{};
    QueryThreadCycleTime(GetCurrentThread(), &c);
    return c;
}

struct Scope
{
    double& acc;
    u64 c0;
    Scope(double& a) : acc(a), c0(thread_cycles()) {}
    ~Scope() { acc += double(thread_cycles() - c0); }
};

u64 ft(const FILETIME& f) { return (u64(f.dwHighDateTime) << 32) | f.dwLowDateTime; }

// The CPU busy time of the system and of this process, 100 ns
void cpu_times(u64& busy, u64& all, u64& own)
{
    FILETIME idle, kernel, user, c, e, pk, pu;
    GetSystemTimes(&idle, &kernel, &user);
    GetProcessTimes(GetCurrentProcess(), &c, &e, &pk, &pu);
    all = ft(kernel) + ft(user);
    busy = all - ft(idle);
    own = ft(pk) + ft(pu);
}

double low(xr_vector<double>& v) { return *std::min_element(v.begin(), v.end()); }
double med(xr_vector<double>& v)
{
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

void stamp(ID3D11DeviceContext* c, const u32 k) { c->End(stamps[frame % N][k]); }

void begin(ID3D11DeviceContext* c)
{
    if (!disjoint[0])
    {
        D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC t{D3D11_QUERY_TIMESTAMP, 0};
        D3D11_BUFFER_DESC d{};
        d.ByteWidth = DetailGPU::max_lists * DetailGPU::args_stride;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (u32 i = 0; i < N; ++i)
        {
            HW.pDevice->CreateQuery(&q, &disjoint[i]);
            for (auto& s : stamps[i])
                HW.pDevice->CreateQuery(&t, &s);
            HW.pDevice->CreateBuffer(&d, nullptr, &args[i]);
            D3D11_QUERY_DESC ps{D3D11_QUERY_PIPELINE_STATISTICS, 0}, oc{D3D11_QUERY_OCCLUSION, 0};
            for (u32 p = 0; p < 1; ++p)
            {
                HW.pDevice->CreateQuery(&ps, &pstats[i][p]);
                HW.pDevice->CreateQuery(&oc, &occl[i][p]);
            }
        }
    }
    const double dt = frame_timer.GetElapsed_sec() * 1000.0;
    frame_timer.Start();
    if (dt > 25.0 && frame > N)
        Msg("* [grass probe] long frame %.1f ms, its calc %.3f ms", dt, calc_last / tsc_ms);
    const u32 f = frame % N;
    if (used[f])
    {
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        u64 ts[5]{};
        bool ok = c->GetData(disjoint[f], &dj, sizeof dj, 0) == S_OK && !dj.Disjoint;
        for (u32 k = 0; ok && k < 5; ++k)
            ok = c->GetData(stamps[f][k], &ts[k], sizeof ts[k], 0) == S_OK;
        D3D11_QUERY_DATA_PIPELINE_STATISTICS qs[2]{};
        u64 qo[2]{};
        for (u32 p = 0; ok && p < 1; ++p)
            ok = c->GetData(pstats[f][p], &qs[p], sizeof qs[p], 0) == S_OK && c->GetData(occl[f][p], &qo[p], sizeof qo[p], 0) == S_OK;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (ok && counted[f] && SUCCEEDED(c->Map(args[f], 0, D3D11_MAP_READ, 0, &m)))
        {
            const u32* a = static_cast<const u32*>(m.pData);
            constexpr u32 T = DetailGPU::max_types;
            for (u32 l = 0; l < DetailGPU::list_groups * types; ++l)
            {
                const double n = a[l * 5 + 1], tris = n * a[l * 5] / 3;
                if (l / types == DetailGPU::shadow_lists)
                    sb += n, st += tris;
                else if (l / types == DetailGPU::card_lists)
                    cb += n, ct += tris;
                else
                    vb += n, vt += tris;
            }
            c->Unmap(args[f], 0);
        }
        if (ok)
        {
            const double k = 1000.0 / double(dj.Frequency);
            cull.push_back(double(ts[1] - ts[0]) * k);
            view.push_back(double(ts[3] - ts[2]) * k);
            depth.push_back(double(ts[4] - ts[2]) * k);
            for (u32 p = 0; p < 1; ++p)
            {
                ia[p] += double(qs[p].IAVertices);
                vsi[p] += double(qs[p].VSInvocations);
                cin[p] += double(qs[p].CInvocations);
                cpr[p] += double(qs[p].CPrimitives);
                psi[p] += double(qs[p].PSInvocations);
                occ[p] += double(qo[p]);
            }
            if (++frames == 60 && !calc.empty())
            {
                u64 busy, all, own;
                cpu_times(busy, all, own);
                const double others = sys_all0 && all > sys_all0 ? 100.0 * double((busy - sys_busy0) - (own - own0)) / double(all - sys_all0) : 0.0;
                sys_busy0 = busy, sys_all0 = all, own0 = own;
                const u64 tsc = __rdtsc();
                const double wall = window_timer.GetElapsed_sec() * 1000.0;
                if (window_tsc && wall > 0)
                    tsc_ms = double(tsc - window_tsc) / wall;
                window_tsc = tsc;
                window_timer.Start();
                const double c_max = *std::max_element(calc.begin(), calc.end()), n = double(calc.size());
                Msg("* [grass probe] gpu cull min %.3f med %.3f view min %.3f med %.3f depth min %.3f med %.3f ms | cpu calc min %.3f med %.3f max %.3f fit %.3f trim %.3f loop %.3f sort %.3f ms | view blades %.0f tris %.0f | cards %.0f tris %.0f | shadow blades %.0f tris %.0f | others cpu %.1f",
                    low(cull), med(cull), low(view), med(view), low(depth), med(depth), low(calc) / tsc_ms, med(calc) / tsc_ms, c_max / tsc_ms,
                    fit / n / tsc_ms, trim / n / tsc_ms, loop / n / tsc_ms, sort / n / tsc_ms, vb / frames, vt / frames, cb / frames, ct / frames,
                    sb / frames, st / frames, others);
                for (u32 p = 0; p < 1; ++p)
                {
                    Msg("* [grass stats] pass %u ia verts %.0f vs inv %.0f clip in %.0f prims out %.0f ps inv %.0f samples passed %.0f", p, ia[p] / frames,
                        vsi[p] / frames, cin[p] / frames, cpr[p] / frames, psi[p] / frames, occ[p] / frames);
                    ia[p] = vsi[p] = cin[p] = cpr[p] = psi[p] = occ[p] = 0;
                }
                frames = 0;
                cull.clear(), view.clear(), depth.clear(), calc.clear();
                fit = trim = loop = sort = vb = vt = cb = ct = sb = st = 0;
            }
        }
    }
    used[f] = true;
    counted[f] = false;
    c->Begin(disjoint[f]);
    stamp(c, 0);
}
} // namespace grass_probe

namespace
{
constexpr u32 vs_pool_slot = 6, vs_list_slot = 7; // deffer_grass_gpu.vs: above the grass VS textures
constexpr u32 pool_pages_start = 8192; // 0.5 M blades, 10 MB; grows by a half when short, up to DetailGPU::max_pool_pages
constexpr float shrink_width = 0.3f; // fraction of the density threshold over which a blade shrinks to 0
constexpr float radius_fade = 0.2f; // fraction of the radius over which the density goes to 0
constexpr float shadow_fade = 0.5f; // fraction of the sun shadow radius over which the blades in the shadows shrink to 0
constexpr u32 fit_frames = 16; // FitPool: the radius gathered over this many frames
constexpr float far_check = 200.f; // m: blocks out of sight farther than this are checked for missing ranks every 16th frame
constexpr float gen_ahead = 16.f; // m: a cluster gets the ranks it needs this much closer, fewer appends when the camera runs
constexpr float ground_budget = 0.006f; // s per background task of the ground (the CDB queries)

ID3D11Buffer* create_buffer(const u32 size, const u32 bind, const D3D11_USAGE usage, const u32 misc, const u32 stride, LPCSTR name, const void* data = nullptr)
{
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = size;
    desc.Usage = usage;
    desc.BindFlags = bind;
    desc.CPUAccessFlags = usage == D3D11_USAGE_DYNAMIC ? D3D11_CPU_ACCESS_WRITE : 0;
    desc.MiscFlags = misc;
    desc.StructureByteStride = stride;

    const D3D11_SUBRESOURCE_DATA init{data};
    ID3D11Buffer* buffer{};
    if (FAILED(HW.pDevice->CreateBuffer(&desc, data ? &init : nullptr, &buffer)))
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

// The farthest point of a box
float distance_to_far(const Fvector& P, const Fbox& B)
{
    const float dx = std::max(P.x - B.min.x, B.max.x - P.x), dy = std::max(P.y - B.min.y, B.max.y - P.y), dz = std::max(P.z - B.min.z, B.max.z - P.z);
    return _sqrt(dx * dx + dy * dy + dz * dz);
}

bool slot_empty(const DetailSlot& S)
{
    return S.id0 == DetailSlot::ID_Empty && S.id1 == DetailSlot::ID_Empty && S.id2 == DetailSlot::ID_Empty && S.id3 == DetailSlot::ID_Empty;
}

// A slot of grass next to an empty one: 4 sides first, then the corners
constexpr int hole_dx[8]{1, -1, 0, 0, 1, -1, 1, -1}, hole_dz[8]{0, 0, 1, -1, 1, 1, -1, -1};
constexpr u32 hole_min_neighbours = 5; // of 8 with grass: a hole in a field, not the edge of a road or of a building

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
    if (!shader_exists("details_gpu.s") || !shader_exists("grass_gpu_gen.cs") || !shader_exists("grass_gpu_cull.cs") || !shader_exists("grass_gpu_tiles.cs") ||
        !shader_exists("deffer_grass_gpu.vs"))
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
        if (!object.shader_gpu || !object.shader_gpu->E[depth_element] || !object.GeomGPU)
        {
            Msg("! [%s] a detail model has no GPU shader: the CPU grass", __FUNCTION__);
            return;
        }
    }

    m_lists = list_groups * u32(m_dm.objects.size());
    if (!CreateResources() || !CreateCards() || !EnsureList(65536) || !EnsurePages(4096))
    {
        Msg("! [%s] the GPU resources failed: the CPU grass", __FUNCTION__);
        return;
    }

    m_cs_gen = DEV->_CreateCS("grass_gpu_gen");
    m_cs_cull = DEV->_CreateCS("grass_gpu_cull");
    m_cs_tiles = DEV->_CreateCS("grass_gpu_tiles");

    for (u32 t = 0; t < m_dm.objects.size(); ++t)
        if (m_dm.objects[t].m_Flags.is(DO_NO_WAVING))
            m_still[t >> 4] += float(1u << (t & 15));

    FillHoles();
    LoadClusters();
    CreateCover();
    m_gen_fill = ps_r__grass_gpu_fill;
    m_gen_slope = ps_ssfx_terrain_grass_slope;
    m_ok = true;

    Msg("* [%s] GPU grass: [%u] x [%u] clusters, pool [%u] blades", __FUNCTION__, m_cx, m_cz, m_pool_pages * page_blades);
}

DetailGPU::~DetailGPU()
{
    if (m_ground_task.valid())
        m_ground_task.wait();

    g_grass_cover[1].x = 0.f;
    if (m_cover_tex)
        m_cover_tex->surface_set(nullptr);
    _RELEASE(m_cover_uav);
    _RELEASE(m_cover);
    _RELEASE(m_level_slots_srv);
    _RELEASE(m_level_slots);
    _RELEASE(m_colors_srv);
    _RELEASE(m_colors_uav);
    _RELEASE(m_colors);

    _RELEASE(m_pool_srv);
    _RELEASE(m_pool_uav);
    _RELEASE(m_pool);
    _RELEASE(m_pool_old);
    _RELEASE(m_list_srv);
    _RELEASE(m_list_uav);
    _RELEASE(m_list);
    _RELEASE(m_args_uav);
    _RELEASE(m_args);
    _RELEASE(m_args_empty);
    _RELEASE(m_tiles_srv);
    _RELEASE(m_tiles_uav);
    _RELEASE(m_tiles);
    m_card_geom.destroy();
    _RELEASE(m_card_vb);
    _RELEASE(m_card_ib);
    _RELEASE(m_pages_srv);
    _RELEASE(m_pages);
    _RELEASE(m_slots_in_srv);
    _RELEASE(m_slots_in);
    _RELEASE(m_tris_in_srv);
    _RELEASE(m_tris_in);
}

bool DetailGPU::CreateResources()
{
    if (!GrowPool(pool_pages_start))
        return false;

    // The indirect args with no instances, Cull starts from them every frame: the index count of each model; a card is a quad, its 4
    // vertices from 4 * model
    const u32 types = u32(m_dm.objects.size());
    u32 args[max_lists * 5]{};
    for (u32 t = 0; t < types; ++t)
    {
        for (u32 g = 0; g < list_groups; ++g)
            args[(g * types + t) * 5] = m_dm.objects[t].number_indices;
        args[(card_lists * types + t) * 5] = 6;
        args[(card_lists * types + t) * 5 + 3] = 4 * t;
    }
    constexpr u32 args_misc = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    m_args = create_buffer(m_lists * args_stride, D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, args_misc, 0, "grass args");
    m_args_empty = create_buffer(m_lists * args_stride, D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT, args_misc, 0, "grass args empty", args);
    m_args_uav = create_uav(m_args, m_lists * args_stride / sizeof(u32), true);

    const u32 slots_in = max_gen_jobs * cluster_side * cluster_side;
    m_slots_in = create_buffer(slots_in * sizeof(SlotIn), D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DYNAMIC, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(SlotIn), "grass slots");
    m_slots_in_srv = create_srv(m_slots_in, slots_in);
    m_tris_in = create_buffer(max_gen_tris * sizeof(TriIn), D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_DYNAMIC, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(TriIn), "grass tris");
    m_tris_in_srv = create_srv(m_tris_in, max_gen_tris);

    return m_args_empty && m_args_uav && m_slots_in_srv && m_tris_in_srv;
}

bool DetailGPU::CreateCards()
{
    struct Vertex // CDetail::LoadGeom
    {
        float x, y, z, u, v, frac;
    };
    Vertex vertices[max_types * 4]{};
    for (u32 t = 0; t < m_dm.objects.size(); ++t)
    {
        const CDetail& object = m_dm.objects[t];
        const Fbox& bb = object.bv_bb;
        float u0 = 1.f, u1 = 0.f, v0 = 1.f, v1 = 0.f, v_top{}, y_top = -flt_max;
        for (u32 v = 0; v < object.number_vertices; ++v)
        {
            const auto& vertex = object.vertices[v];
            u0 = std::min(u0, vertex.u);
            u1 = std::max(u1, vertex.u);
            v0 = std::min(v0, vertex.v);
            v1 = std::max(v1, vertex.v);
            if (vertex.P.y > y_top)
            {
                y_top = vertex.P.y;
                v_top = vertex.v;
            }
        }
        // The top of the texture where the model is the highest
        const bool flip = v_top - v0 > v1 - v_top;
        const float vt = flip ? v1 : v0, vb = flip ? v0 : v1;
        const float h = bb.max.y - bb.min.y, w = 0.5f * std::max(bb.max.x - bb.min.x, bb.max.z - bb.min.z);
        const float ft = h > 0.f ? bb.max.y / h : 0.f, fb = h > 0.f ? bb.min.y / h : 0.f;
        Vertex* q = vertices + t * 4;
        q[0] = {-w, bb.max.y, 0.f, u0, vt, ft};
        q[1] = {w, bb.max.y, 0.f, u1, vt, ft};
        q[2] = {-w, bb.min.y, 0.f, u0, vb, fb};
        q[3] = {w, bb.min.y, 0.f, u1, vb, fb};
    }
    constexpr u16 indices[6]{0, 1, 2, 2, 1, 3};

    m_card_vb = create_buffer(sizeof vertices, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_IMMUTABLE, 0, 0, "grass card vertices", vertices);
    m_card_ib = create_buffer(sizeof indices, D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_IMMUTABLE, 0, 0, "grass card indices", indices);
    if (!m_card_vb || !m_card_ib)
        return false;

    static constexpr D3DVERTEXELEMENT9 decl[]{
        {0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
        {0, 12, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_NORMAL, 0},
        D3DDECL_END(),
    };
    m_card_geom.create(decl, m_card_vb, m_card_ib);
    return true;
}

// The pool grows (from the worker thread, before any pass of the frame records a draw): the new pages are free, the old pool is copied
// into the new one by Prepare before anything else reads or writes it
bool DetailGPU::GrowPool(const u32 pages)
{
    VERIFY(!m_pool_old && pages > m_pool_pages && pages <= max_pool_pages);

    const u32 blades = pages * page_blades;
    ID3D11Buffer* pool = create_buffer(blades * sizeof(Blade), D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT,
                                       D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(Blade), "grass pool");
    ID3D11ShaderResourceView* srv = create_srv(pool, blades);
    ID3D11UnorderedAccessView* uav = create_uav(pool, blades, false);
    if (!srv || !uav)
    {
        _RELEASE(srv);
        _RELEASE(uav);
        _RELEASE(pool);
        return false;
    }

    _RELEASE(m_pool_srv);
    _RELEASE(m_pool_uav);
    m_pool_old = m_pool; // nullptr: the first pool
    m_pool = pool;
    m_pool_srv = srv;
    m_pool_uav = uav;

    // Taken from the back: the lowest new page first
    m_free_pages.reserve(pages);
    for (u32 p = pages; p > m_pool_pages; --p)
        m_free_pages.push_back(u16(p - 1));
    m_pool_pages = pages;
    return true;
}

// The visible list: grows (from the worker thread, before any pass of the frame records a draw)
bool DetailGPU::EnsureList(const u32 size)
{
    if (size <= m_list_capacity)
        return true;

    const u32 capacity = std::max(size * 2, 1u << 20); // grown rarely: a new buffer in a frame is a hitch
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

    const u32 capacity = std::max(pairs * 2, 65536u);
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

// The level's grass with no single-slot holes (an empty 2 x 2 m slot amid grass): the grass of a neighbour, its height range covering the
// neighbours' (the ground of the hole is found by the generation's ray between them)
void DetailGPU::FillHoles()
{
    const DetailHeader& H = m_dm.dtH;
    const DetailSlot* level = m_dm.dtSlots;
    m_slots.assign(level, level + size_t(H.size_x) * H.size_z);

    u32 filled{};
    for (u32 z = 1; z + 1 < H.size_z; ++z)
    {
        for (u32 x = 1; x + 1 < H.size_x; ++x)
        {
            if (!slot_empty(level[z * H.size_x + x]))
                continue;

            u32 neighbours{};
            const DetailSlot* from{};
            float y_lo = flt_max, y_hi = -flt_max;
            for (u32 n = 0; n < 8; ++n)
            {
                DetailSlot S = level[(z + hole_dz[n]) * H.size_x + (x + hole_dx[n])];
                if (slot_empty(S))
                    continue;
                ++neighbours;
                if (!from)
                    from = &level[(z + hole_dz[n]) * H.size_x + (x + hole_dx[n])];
                y_lo = std::min(y_lo, S.r_ybase());
                y_hi = std::max(y_hi, S.r_ybase() + S.r_yheight());
            }
            if (neighbours < hole_min_neighbours)
                continue;

            DetailSlot& D = m_slots[z * H.size_x + x];
            D = *from;
            D.y_base = u32(std::clamp(std::floor((y_lo + 200.f) / 0.2f), 0.f, 4095.f));
            D.y_height = u32(std::clamp(std::ceil((y_hi - D.r_ybase()) / 0.1f), 0.f, 255.f));
            ++filled;
        }
    }
    Msg("* [%s] grass: [%u] holes of one slot filled", __FUNCTION__, filled);
}

void DetailGPU::LoadClusters()
{
    const DetailHeader& H = m_dm.dtH;
    m_cx = (H.size_x + cluster_side - 1) / cluster_side;
    m_cz = (H.size_z + cluster_side - 1) / cluster_side;
    m_clusters.clear();
    m_clusters.resize(m_cx * m_cz);

    m_bx = (m_cx + block_side - 1) / block_side;
    m_bz = (m_cz + block_side - 1) / block_side;
    m_blocks.clear();
    m_blocks.resize(m_bx * m_bz);
    for (Block& B : m_blocks)
        B.vis.clear();

    for (u32 cz = 0; cz < m_cz; ++cz)
    {
        for (u32 cx = 0; cx < m_cx; ++cx)
        {
            Cluster& C = m_clusters[cz * m_cx + cx];
            C.box.invalidate();

            for (u32 z = 0; z < cluster_side; ++z)
            {
                for (u32 x = 0; x < cluster_side; ++x)
                {
                    const u32 db_x = cx * cluster_side + x, db_z = cz * cluster_side + z;
                    if (db_x >= H.size_x || db_z >= H.size_z)
                        continue;

                    DetailSlot& S = m_slots[db_z * H.size_x + db_x];
                    if (slot_empty(S))
                        continue;

                    for (u32 i = 0; i < dm_obj_in_slot; ++i)
                    {
                        const u32 id = S.r_id(i);
                        if (id != DetailSlot::ID_Empty && id < m_dm.objects.size())
                            C.types |= u64(1) << id;
                    }

                    const float sx = float(int(db_x) - H.offs_x) * DETAIL_SLOT_SIZE, sz = float(int(db_z) - H.offs_z) * DETAIL_SLOT_SIZE;
                    C.box.modify(Fvector{sx, S.r_ybase(), sz});
                    C.box.modify(Fvector{sx + DETAIL_SLOT_SIZE, S.r_ybase() + S.r_yheight(), sz + DETAIL_SLOT_SIZE});
                }
            }

            if (C.types)
            {
                // Blades stand up from the ground: up to the tallest model above the slot top
                float top{};
                for (u64 m = C.types; m; m &= m - 1)
                {
                    const CDetail& object = m_dm.objects[std::countr_zero(m)];
                    top = std::max(top, object.bv_bb.max.y * object.m_fMaxScale * 2.f);
                }
                C.box.max.y += top;
                C.box.grow(EPS_L);

                Block& B = m_blocks[(cz / block_side) * m_bx + cx / block_side];
                B.vis.box.merge(C.box);
                B.grass = true;
            }
        }
    }

    for (Block& B : m_blocks)
        if (B.grass)
            B.vis.box.getsphere(B.vis.sphere.P, B.vis.sphere.R);
}

// The grass cover: its texture (bound to the terrain as $user$grass_cover), the slots of the level, the colours of the detail models.
// Without its shaders the terrain has no tint, the grass is the same.
void DetailGPU::CreateCover()
{
    if (!shader_exists("grass_gpu_color.cs") || !shader_exists("grass_gpu_cover.cs"))
    {
        Msg("! [%s] the shaders of the grass cover are missing: no terrain tint", __FUNCTION__);
        return;
    }

    const DetailHeader& H = m_dm.dtH;

    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = H.size_x;
    desc.Height = H.size_z;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    if (FAILED(HW.pDevice->CreateTexture2D(&desc, nullptr, &m_cover)))
    {
        Msg("! [%s] can't create the grass cover [%u x %u]: no terrain tint", __FUNCTION__, H.size_x, H.size_z);
        return;
    }

    D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format = desc.Format;
    uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    uav.Texture2D.MipSlice = 0;
    HW.pDevice->CreateUnorderedAccessView(m_cover, &uav, &m_cover_uav);

    static_assert(sizeof(DetailSlot) == 16);
    m_level_slots = create_buffer(H.size_x * H.size_z * sizeof(DetailSlot), D3D11_BIND_SHADER_RESOURCE, D3D11_USAGE_IMMUTABLE,
                                  D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(DetailSlot), "grass level slots", m_slots.data());
    m_level_slots_srv = create_srv(m_level_slots, H.size_x * H.size_z);

    m_colors = create_buffer(max_types * sizeof(Fvector4), D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, D3D11_USAGE_DEFAULT,
                             D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(Fvector4), "grass colours");
    m_colors_srv = create_srv(m_colors, max_types);
    m_colors_uav = create_uav(m_colors, max_types, false);

    if (!m_cover_uav || !m_level_slots_srv || !m_colors_srv || !m_colors_uav)
    {
        Msg("! [%s] the grass cover resources failed: no terrain tint", __FUNCTION__);
        _RELEASE(m_cover_uav);
        _RELEASE(m_cover);
        return;
    }

    for (u32 t = 0; t < m_dm.objects.size(); ++t)
    {
        const CDetail& object = m_dm.objects[t];
        Fvector4& rect = m_type_rect[t];
        rect.set(1.f, 1.f, 0.f, 0.f);
        for (u32 v = 0; v < object.number_vertices; ++v)
        {
            rect.x = std::min(rect.x, object.vertices[v].u);
            rect.y = std::min(rect.y, object.vertices[v].v);
            rect.z = std::max(rect.z, object.vertices[v].u);
            rect.w = std::max(rect.w, object.vertices[v].v);
        }
    }

    m_cs_color = DEV->_CreateCS("grass_gpu_color");
    m_cs_cover = DEV->_CreateCS("grass_gpu_cover");

    m_cover_tex = DEV->_CreateTexture("$user$grass_cover");
    m_cover_tex->surface_set(m_cover);
}

// The colours of the detail models (their textures are loaded once they are drawn: until then, the next frame), then the cover
void DetailGPU::BuildCover(CBackend& cmd_list)
{
    if (!m_cover_dirty || !m_cover_uav)
        return;

    ID3D11ShaderResourceView* textures[max_types]{};
    for (u32 t = 0; t < m_dm.objects.size(); ++t)
    {
        // The texture of the model: the only one of the pixel shader (details_gpu.s)
        const SPass& pass = *m_dm.objects[t].shader_gpu->E[0]->passes[0];
        if (!pass.T)
            return;
        for (const auto& [stage, texture] : *pass.T)
        {
            if (stage < CTexture::rstVertex && texture)
            {
                textures[t] = texture->get_SRView();
                break;
            }
        }
        if (!textures[t])
            return;
    }

    ZoneScoped;

    cmd_list.set_CS(m_cs_color);
    cmd_list.set_Constants(&m_cs_color->constants);
    for (u32 t = 0; t < m_dm.objects.size(); ++t)
    {
        cmd_list.set_c("gg_rect", m_type_rect[t]);
        cmd_list.set_c("gg_color_out", float(t), 0.f, 0.f, 0.f);
        cmd_list.set_CS_SRV(0, textures[t]);
        cmd_list.set_CS_UAV(0, m_colors_uav);
        cmd_list.Dispatch(1, 1, 1);
    }

    const DetailHeader& H = m_dm.dtH;
    cmd_list.set_CS(m_cs_cover);
    cmd_list.set_Constants(&m_cs_cover->constants);
    cmd_list.set_c("gg_cover_size", float(H.size_x), float(H.size_z), 1.f + 4.f * m_gen_fill, 0.f);
    cmd_list.set_c("gg_still", m_still[0], m_still[1], m_still[2], m_still[3]);
    cmd_list.set_CS_SRV(0, m_level_slots_srv);
    cmd_list.set_CS_SRV(1, m_colors_srv);
    cmd_list.set_CS_UAV(0, m_cover_uav);
    cmd_list.Dispatch((H.size_x + 7) / 8, (H.size_z + 7) / 8, 1);

    m_cover_dirty = false;
    m_cover_ready = true;
}

// The curve of grass_gpu_cull.cs, tabulated
void DetailGPU::UpdateLut()
{
    const float density = ps_current_detail_density;
    const float D0 = ps_r__grass_gpu_near;
    const float R = float(ps_r__detail_radius);
    const float falloff = ps_r__grass_gpu_falloff;
    const Fvector4 key{density, D0, R, falloff};
    if (m_lut_inv > 0.f && m_lut_key.similar(key, 1e-6f))
        return;
    m_lut_key = key;
    m_trim_scale = -1.f; // the needs changed: a trim round now

    const float near_fraction = std::min(1.f, 1.f / (256.f * density * density)); // a blade per density^2 m2, 256 cells per m2
    m_lut_inv = float(lut_size) / R;
    for (u32 i = 0; i <= lut_size; ++i)
    {
        const float dist = float(i) / m_lut_inv;
        const float t = near_fraction * std::pow(std::min(1.f, D0 / std::max(dist, 0.0001f)), falloff);
        m_lut[i] = t * std::clamp((R - dist) / (radius_fade * R), 0.f, 1.f);
    }
}

float DetailGPU::Threshold(const float dist, const bool scaled) const
{
    const float x = dist * m_lut_inv;
    if (!(x < float(lut_size)))
        return 0.f;
    const u32 i = u32(x);
    const float t = m_lut[i] + (m_lut[i + 1] - m_lut[i]) * (x - float(i));
    return scaled ? t * m_scale : t;
}

// The pages of all the clusters with grass in the radius (as they are generated: gen_ahead closer) against the pool: the scale of the
// density that leaves a tenth of it free. One uniform scale: the whole field a bit thinner, never far clusters with no grass.
void DetailGPU::FitPool(const float R)
{
    ZoneScoped;

    // Every frame the block rows of its phase; the scale when all the phases are gathered
    if (m_fit_phase == 0)
        m_fit_t.clear();
    const DetailHeader& H = m_dm.dtH;
    constexpr u32 block_slots = cluster_side * block_side;
    const auto block_of = [&](const float w, const int offs, const u32 count) {
        return std::clamp(iFloor((w / DETAIL_SLOT_SIZE + float(offs)) / float(block_slots)), 0, int(count) - 1);
    };
    const int x0 = block_of(m_eye.x - R, H.offs_x, m_bx), x1 = block_of(m_eye.x + R, H.offs_x, m_bx);
    const int z0 = block_of(m_eye.z - R, H.offs_z, m_bz), z1 = block_of(m_eye.z + R, H.offs_z, m_bz);
    for (int bz = z0; bz <= z1; ++bz)
    {
        if (u32(bz) % fit_frames != m_fit_phase)
            continue;
        for (int bx = x0; bx <= x1; ++bx)
        {
            const Block& B = m_blocks[u32(bz) * m_bx + u32(bx)];
            if (!B.grass || distance_to_box(m_eye, B.vis.box) >= R)
                continue;
            const u32 cx_end = std::min(u32(bx + 1) * block_side, m_cx), cz_end = std::min(u32(bz + 1) * block_side, m_cz);
            for (u32 cz = u32(bz) * block_side; cz < cz_end; ++cz)
            {
                for (u32 cx = u32(bx) * block_side; cx < cx_end; ++cx)
                {
                    const Cluster& C = m_clusters[cz * m_cx + cx];
                    if (!C.types)
                        continue;
                    const float d = distance_to_box(m_eye, C.box);
                    if (d < R)
                        m_fit_t.push_back(Threshold(std::max(d - gen_ahead, 0.f), false));
                }
            }
        }
    }

    if (++m_fit_phase < fit_frames)
        return;
    m_fit_phase = 0;

    const float pages_per_t = float(cluster_ranks / page_blades);
    const auto pages_at = [&](const float k) {
        u64 n{};
        for (const float t : m_fit_t)
            n += std::min(cluster_pages, u32(std::ceil(k * t * pages_per_t)));
        return n;
    };

    const u64 budget = u64(m_pool_limit) * 9 / 10;
    u64 need = pages_at(1.f);
    if (need <= budget)
        m_scale_target = 1.f;
    else
    {
        // pages_at is nearly linear in k: false position, a pass or two to within 1% under the budget
        float lo = 0.f, hi = 1.f;
        u64 at_lo = 0, at_hi = need;
        for (int i = 0; i < 10 && at_lo < budget - budget / 100; ++i)
        {
            const float k = lo + (hi - lo) * float(budget - at_lo) / float(at_hi - at_lo);
            const u64 at = pages_at(k);
            if (at <= budget)
                lo = k, at_lo = at;
            else
                hi = k, at_hi = at;
        }
        m_scale_target = std::max(lo, 0.05f);
        need = budget;
    }

    // The pool sized for the radius now, not when the camera runs into the grass: a buffer of tens of MB made then is a hitch
    const u32 want = u32(std::min<u64>(m_pool_limit, need + need / 8));
    if (want > m_pool_pages && !m_pool_old)
    {
        ZoneScopedN("DetailGPU::GrowPool");
        if (!GrowPool(want))
        {
            Msg("! [%s] the grass pool can't grow to [%u] blades", __FUNCTION__, want * page_blades);
            m_pool_limit = m_pool_pages;
        }
    }
}

u32 DetailGPU::PagesNeeded(const float dist) const
{
    const float T = Threshold(dist);
    if (T <= 0.f)
        return 0;
    return std::min(cluster_pages, u32(std::ceil(T * cluster_ranks / page_blades)));
}

// The radius of the blades in the sun shadows: half the size of the last cascade with grass (render_sun::render_cascade)
u32 DetailGPU::PagesAhead(const float dist) const { return PagesNeeded(std::max(dist - gen_ahead, 0.f)); }

float DetailGPU::ShadowRadius() const
{
    if (!ps_r2_ls_flags.test(R2FLAG_SUN_DETAILS))
        return 0.f;

    const float sizes[]{ps_ssfx_shadow_cascades.x, ps_ssfx_shadow_cascades.y, ps_ssfx_shadow_cascades.z};
    const u32 last = ps_ssfx_grass_shadows.x < 0.f ? 2 : std::min(u32(ps_ssfx_grass_shadows.x), 2u); // the cascades <= u32(x)
    return sizes[last] * 0.5f;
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

void DetailGPU::FreeAll()
{
    for (Resident& r : m_residents)
    {
        FreePages(r, 0);
        m_clusters[r.cluster].resident = u32(-1);
    }
    m_residents.clear();
}

// Free the far clusters, trim the ones over their need by a half (against back and forth; exactly when the pool is short)
void DetailGPU::TrimResidents(const float R)
{
    // The pool at its limit and nearly full: no slack, the pages go to the clusters short of them
    const bool pressed = m_pool_pages >= m_pool_limit && m_free_pages.size() < cluster_pages * 4;
    // A round once the needs changed (the camera moved by a quarter of a cluster, the density scale or its curve), at once when pressed;
    // a part of the residents per frame: all of them in 8 frames, 4 when pressed
    if (m_trim_cursor >= m_residents.size())
    {
        if (!pressed && m_trim_scale == m_scale && m_eye.distance_to_sqr(m_trim_eye) < _sqr(cluster_size / 4))
            return;
        m_trim_cursor = 0;
        m_trim_eye = m_eye;
        m_trim_scale = m_scale;
    }
    u32 count = u32(m_residents.size()) / (pressed ? 4 : 8) + 1;
    while (count-- && m_trim_cursor < m_residents.size())
    {
        const u32 i = m_trim_cursor;
        Resident& r = m_residents[i];
        const float d = distance_to_box(m_eye, m_clusters[r.cluster].box);
        const u32 need = d > R * 1.1f ? 0 : PagesAhead(d);
        if (r.pages_n > (pressed ? need : need + need / 2 + 1) || need == 0)
            FreePages(r, need);
        if (!r.pages_n)
        {
            RemoveResident(i); // the last one moved here: the next
            continue;
        }
        ++m_trim_cursor;
    }
}

// The nearest grass first, always: the pages of the clusters farther than dist (by a cluster, against back and forth), their last ranks
// (the far ones thin out, never empty at once), for a cluster that can't get them from the full pool
void DetailGPU::StealPages(const float dist, const u32 count)
{
    if (m_steal.empty())
    {
        for (u32 i = 0; i < m_residents.size(); ++i)
            m_steal.emplace_back(distance_to_box(m_eye, m_clusters[m_residents[i].cluster].box), i);
        std::sort(m_steal.begin(), m_steal.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    }

    u32 got{};
    for (const auto& [d, index] : m_steal)
    {
        if (got >= count || d <= dist + cluster_size)
            break;
        Resident& r = m_residents[index];
        // Not the pages a job of this frame writes
        if (std::any_of(m_jobs.begin(), m_jobs.end(), [&](const Job& j) { return j.cluster == r.cluster; }))
            continue;
        const u32 take = std::min(r.pages_n, count - got);
        FreePages(r, r.pages_n - take);
        got += take;
    }
}

// Background task: the slots and the ground triangles of the requested clusters (nearest first), in a time budget
void DetailGPU::PrepareGround()
{
    ZoneScoped;

    CTimerBase timer;
    timer.Start();

    for (const u32 cluster_id : m_ground_request)
    {
        if (!m_ground_done.empty() && timer.GetElapsed_sec() > ground_budget)
            break;
        if (!BuildGround(cluster_id))
            break;
    }
}

bool DetailGPU::BuildGround(const u32 cluster_id)
{
    const DetailHeader& H = m_dm.dtH;
    const u32 cx = cluster_id % m_cx, cz = cluster_id / m_cx;
    const float ox = float(int(cx * cluster_side) - H.offs_x) * DETAIL_SLOT_SIZE, oz = float(int(cz * cluster_side) - H.offs_z) * DETAIL_SLOT_SIZE;
    constexpr u32 slots_n = cluster_side * cluster_side;

    Ground g{};
    g.cluster = cluster_id;
    Fbox boxes[slots_n];
    for (u32 z = 0; z < cluster_side; ++z)
    {
        for (u32 x = 0; x < cluster_side; ++x)
        {
            SlotIn& in = g.slots[z * cluster_side + x];
            const u32 db_x = cx * cluster_side + x, db_z = cz * cluster_side + z;
            if (db_x < H.size_x && db_z < H.size_z)
                in.raw = m_slots[db_z * H.size_x + db_x];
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
    m_clusters[cluster_id].box.get_CD(bC, bD);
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
                if (slot_empty(g.slots[s].raw) || !tb.intersect(boxes[s]) || m_slot_tris[s].size() == max_slot_tris)
                    continue;
                m_slot_tris[s].push_back(tri);
                ++total;
            }
        }
    }

    // All the ground of a task fits the generation of one frame
    if (m_ground_tris.size() + total > max_gen_tris)
        return false;

    g.tri_first = m_ground_tris.size();
    for (u32 s = 0; s < slots_n; ++s)
    {
        g.slots[s].tri_first = m_ground_tris.size() - g.tri_first; // relative to the cluster's first triangle
        g.slots[s].tri_count = m_slot_tris[s].size();
        m_ground_tris.insert(m_ground_tris.end(), m_slot_tris[s].begin(), m_slot_tris[s].end());
    }
    g.tri_count = total;
    m_ground_done.push_back(g);
    return true;
}

// A generation job of the ranks [r.pages_n, pages_to) of a cluster with its ground ready
bool DetailGPU::AddJob(const Ground& g, Resident& r, const u32 pages_to)
{
    if (m_free_pages.empty())
    {
        if (m_pool_pages >= m_pool_limit && !m_pool_full_logged)
        {
            m_pool_full_logged = true;
            Msg("! [%s] the grass pool is full ([%u] blades): the density is scaled down to fit", __FUNCTION__, m_pool_pages * page_blades);
        }
        return false;
    }
    if (m_jobs.size() == max_gen_jobs || m_gen_tris.size() + g.tri_count > max_gen_tris)
        return false;

    Job& job = m_jobs.emplace_back();
    job.cluster = g.cluster;
    job.rank_first = r.pages_n * page_blades;
    job.pages_n = 0;
    job.slot_first = m_gen_slots.size();

    const u32 tri_base = m_gen_tris.size();
    for (const SlotIn& slot : g.slots)
    {
        SlotIn& in = m_gen_slots.emplace_back(slot);
        in.tri_first += tri_base;
    }
    m_gen_tris.insert(m_gen_tris.end(), m_ground_tris.begin() + g.tri_first, m_ground_tris.begin() + g.tri_first + g.tri_count);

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
    struct ProbeCalc
    {
        u64 c0 = grass_probe::thread_cycles();
        ~ProbeCalc()
        {
            grass_probe::calc_last = double(grass_probe::thread_cycles() - c0);
            grass_probe::calc.push_back(grass_probe::calc_last);
        }
    } probe_calc;

    m_vis_pages.clear();
    std::fill_n(m_type_count, m_lists, 0);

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
    m_shadow_radius = std::min(ShadowRadius(), R);
    UpdateLut();

    // The card distance of a model: its typical blade card_pixels tall on the screen; a model of one quad has no cards
    const float pixels_per_m = Device.mProject._22 * 0.5f * float(Device.dwHeight) / card_pixels;
    for (u32 t = 0; t < m_dm.objects.size(); ++t)
    {
        const CDetail& object = m_dm.objects[t];
        const float scale = (object.m_fMinScale * 0.5f + object.m_fMaxScale * 0.9f) * 0.5f * ps_current_detail_scale;
        m_card_d2[t] = object.number_indices > 6 ? _sqr((object.bv_bb.max.y - object.bv_bb.min.y) * scale * pixels_per_m) : flt_max;
    }

    {
        grass_probe::Scope probe_fit{grass_probe::fit};
        FitPool(R);
    }
    // Eased: the threshold moves slowly, the blades shrink and grow instead of popping
    m_scale += (m_scale_target - m_scale) * 0.1f;
    if (std::abs(m_scale_target - m_scale) < 0.002f)
        m_scale = m_scale_target;
    TracyPlot("grass density scale", m_scale);

    {
        ZoneScopedN("DetailGPU::Calc trim");
        grass_probe::Scope probe_trim{grass_probe::trim};
        TrimResidents(R);
    }

    // Clusters in the radius, block by block: the ones to cull for the view (frustum, HOM of the block; nearest first) and for the sun
    // shadows (around the camera), the ones short of ranks (to generate, seen or not: no pop-in when the camera turns; out of sight checked
    // every 4th frame)
    m_visible.clear();
    m_wanted.clear();
    {
        ZoneScopedN("DetailGPU::Calc clusters");
        grass_probe::Scope probe_loop{grass_probe::loop};
        const DetailHeader& H = m_dm.dtH;
        constexpr u32 block_slots = cluster_side * block_side;
        const auto block_of = [&](const float w, const int offs, const u32 count) {
            return std::clamp(iFloor((w / DETAIL_SLOT_SIZE + float(offs)) / float(block_slots)), 0, int(count) - 1);
        };
        const int x0 = block_of(m_eye.x - R, H.offs_x, m_bx), x1 = block_of(m_eye.x + R, H.offs_x, m_bx);
        const int z0 = block_of(m_eye.z - R, H.offs_z, m_bz), z1 = block_of(m_eye.z + R, H.offs_z, m_bz);

        for (int bz = z0; bz <= z1; ++bz)
        {
            for (int bx = x0; bx <= x1; ++bx)
            {
                Block& B = m_blocks[u32(bz) * m_bx + u32(bx)];
                if (!B.grass)
                    continue;
                const float db = distance_to_box(m_eye, B.vis.box);
                if (db >= R)
                    continue;

                u32 block_mask = view.getMask();
                const bool in_view = view.testAABB(&B.vis.box.min.x, block_mask) != fcvNone && RImplementation.HOM.visible(B.vis);
                const bool in_shadow = db < m_shadow_radius;
                // Out of sight: every 4th frame, far blocks every 16th (their need changes slowly), spread over the frames
                const u32 period_mask = db < far_check ? 3 : 15;
                if (!in_view && !in_shadow && ((u32(bx + bz * 5) + Device.dwFrame) & period_mask) != 0)
                    continue;

                const u32 cx_end = std::min(u32(bx + 1) * block_side, m_cx), cz_end = std::min(u32(bz + 1) * block_side, m_cz);
                for (u32 cz = u32(bz) * block_side; cz < cz_end; ++cz)
                {
                    for (u32 cx = u32(bx) * block_side; cx < cx_end; ++cx)
                    {
                        const u32 id = cz * m_cx + cx;
                        Cluster& C = m_clusters[id];
                        if (!C.types)
                            continue;

                        const float d = distance_to_box(m_eye, C.box);
                        if (d >= R)
                            continue;

                        const u32 need = PagesNeeded(d);
                        if (need > (C.resident == u32(-1) ? 0 : m_residents[C.resident].pages_n))
                            m_wanted.emplace_back(d, id);

                        u32 lists{};
                        if (u32 mask = block_mask; in_view && view.testAABB(&C.box.min.x, mask) != fcvNone)
                            lists |= page_view;
                        if (d < m_shadow_radius)
                            lists |= page_shadow;

                        if (lists)
                            m_visible.push_back({d, id, lists, need});
                    }
                }
            }
        }

        grass_probe::Scope probe_sort{grass_probe::sort};
        // Nearest first, to 2 m (finer order does not matter): a counting sort
        constexpr float bucket = 2.f;
        m_bucket_first.assign(u32(R / bucket) + 2, 0);
        for (const Visible& v : m_visible)
            ++m_bucket_first[u32(v.d / bucket) + 1];
        for (u32 i = 1; i < m_bucket_first.size(); ++i)
            m_bucket_first[i] += m_bucket_first[i - 1];
        m_sorted.resize(m_visible.size());
        for (const Visible& v : m_visible)
            m_sorted[m_bucket_first[u32(v.d / bucket)]++] = v;
        m_visible.swap(m_sorted);
    }

    // Generation of the missing ranks, nearest first: the ground of the clusters is prepared by a background task (the CDB queries, any
    // number per frame), its result becomes the jobs of the next Calc; each cluster gets the ranks it needs gen_ahead closer
    const bool ground_idle = !m_ground_task.valid() || m_ground_task.wait_for(std::chrono::seconds(0)) == std::future_status::ready;

    // New generation settings: all the grass again (no job of the old ones in flight)
    if (can_generate && (m_gen_fill != ps_r__grass_gpu_fill || m_gen_slope != ps_ssfx_terrain_grass_slope))
    {
        FreeAll();
        m_cover_dirty = true;
        m_gen_fill = ps_r__grass_gpu_fill;
        m_gen_slope = ps_ssfx_terrain_grass_slope;
    }
    if (can_generate && ground_idle)
    {
        ZoneScopedN("DetailGPU::Calc generate");
        if (m_ground_task.valid())
            m_ground_task.get();
        m_steal.clear();

        for (const Ground& g : m_ground_done)
        {
            Cluster& C = m_clusters[g.cluster];
            const float d = distance_to_box(m_eye, C.box);
            const u32 need = d < R ? PagesAhead(d) : 0;
            if (need <= (C.resident == u32(-1) ? 0 : m_residents[C.resident].pages_n))
                continue;

            if (C.resident == u32(-1))
            {
                C.resident = m_residents.size();
                Resident& added = m_residents.emplace_back();
                added.cluster = g.cluster;
                added.pages_n = 0;
            }
            Resident& r = m_residents[C.resident];

            if (m_free_pages.size() < need - r.pages_n && !m_pool_old && m_pool_pages < m_pool_limit)
            {
                const u32 pages = std::min(m_pool_limit, m_pool_pages + m_pool_pages / 2);
                if (!GrowPool(pages))
                {
                    Msg("! [%s] the grass pool can't grow to [%u] blades", __FUNCTION__, pages * page_blades);
                    m_pool_limit = m_pool_pages;
                }
            }

            if (const u32 short_of = need - r.pages_n; m_free_pages.size() < short_of && !m_pool_old && m_pool_pages >= m_pool_limit)
                StealPages(d, short_of - u32(m_free_pages.size()));

            if (!AddJob(g, r, need))
                break; // the rest is asked again
        }
        m_ground_done.clear();
        m_ground_tris.clear();

        // The next request: the nearest clusters still short of ranks
        m_ground_request.clear();
        const u32 count = std::min(max_gen_jobs, u32(m_wanted.size()));
        std::partial_sort(m_wanted.begin(), m_wanted.begin() + count, m_wanted.end());
        for (u32 i = 0; i < count; ++i)
        {
            const auto [d, id] = m_wanted[i];
            const Cluster& C = m_clusters[id];
            if (PagesNeeded(d) > (C.resident == u32(-1) ? 0 : m_residents[C.resident].pages_n))
                m_ground_request.push_back(id);
        }
        if (!m_ground_request.empty())
            m_ground_task = TTAPI->submit([this] { PrepareGround(); });
    }
    m_jobs_done = m_jobs.empty();

    // The pages to cull, the list sizes per detail model
    const u32 types = u32(m_dm.objects.size());
    for (const Visible& v : m_visible)
    {
        const Cluster& C = m_clusters[v.cluster];
        if (C.resident == u32(-1))
            continue;

        const Resident& r = m_residents[C.resident];
        const u32 pages = std::min(r.pages_n, v.need), blades = pages * page_blades;
        for (u32 p = 0; p < pages; ++p)
        {
            m_vis_pages.push_back(r.pages[p]);
            m_vis_pages.push_back(p * page_blades | v.lists);
        }

        // The nearest point of the cluster and its farthest against the card distance
        const float d_far = distance_to_far(m_eye, C.box);
        for (u64 m = C.types; m; m &= m - 1)
        {
            const u32 t = std::countr_zero(m);
            if (v.lists & page_view)
            {
                if (_sqr(v.d) <= m_card_d2[t])
                    m_type_count[t] += blades;
                if (_sqr(d_far) > m_card_d2[t])
                    m_type_count[card_lists * types + t] += blades;
            }
            if (v.lists & page_shadow)
                m_type_count[shadow_lists * types + t] += blades;
        }
    }

    u32 base{};
    for (u32 l = 0; l < m_lists; ++l)
    {
        m_type_base[l] = base;
        base += m_type_count[l];
    }
    m_list_size = base;

    bool buffers_ok;
    {
        ZoneScopedN("DetailGPU::Calc buffers");
        buffers_ok = EnsureList(m_list_size) && EnsurePages(m_vis_pages.size() / 2);
    }
    if (!buffers_ok)
    {
        // Out of video memory: nothing this frame
        m_vis_pages.clear();
        std::fill_n(m_type_count, m_lists, 0);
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

    // The grass cover of the terrain: once (and when the fill changes); its parameters for the terrain shaders of the frame
    BuildCover(cmd_list);
    {
        const DetailHeader& H = m_dm.dtH;
        const float D0 = ps_r__grass_gpu_near;
        g_grass_cover[0].set(0.5f / float(H.size_x), 0.5f / float(H.size_z), float(H.offs_x) / float(H.size_x), float(H.offs_z) / float(H.size_z));
        g_grass_cover[1].set(m_cover_ready ? ps_r__grass_gpu_tint : 0.f, D0, 1.f / (2.f * D0), ps_r__grass_gpu_tint_near);
    }

    // The pool grew: its blades into the new one, before the jobs write the new pages
    if (m_pool_old)
    {
        context->CopySubresourceRegion(m_pool, 0, 0, 0, 0, m_pool_old, 0, nullptr);
        _RELEASE(m_pool_old);
    }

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
        cmd_list.set_c("gg_still", m_still[0], m_still[1], m_still[2], m_still[3]);
        cmd_list.set_CS_SRV(0, m_slots_in_srv);
        cmd_list.set_CS_SRV(1, m_tris_in_srv);
        cmd_list.set_CS_UAV(0, m_pool_uav);

        const DetailHeader& H = m_dm.dtH;
        for (const Job& job : m_jobs)
        {
            const u32 cx = job.cluster % m_cx, cz = job.cluster / m_cx;
            const float ox = float(int(cx * cluster_side) - H.offs_x) * DETAIL_SLOT_SIZE, oz = float(int(cz * cluster_side) - H.offs_z) * DETAIL_SLOT_SIZE;

            // Only the pages of the job: the groups past them do not exist
            float pages[cluster_pages];
            for (u32 p = 0; p < job.pages_n; ++p)
                pages[p] = float(job.pages[p]);

            cmd_list.set_c("gg_gen_origin", ox, oz, float(cx), float(cz));
            cmd_list.set_c("gg_gen_job", float(job.slot_first), float(job.rank_first), m_gen_slope, 1.f + 4.f * m_gen_fill);
            cmd_list.set_ConstantDirect(c_pages, pages, job.pages_n * sizeof(float));
            cmd_list.Dispatch(job.pages_n, 1, 1);
        }
        m_jobs_done = true;
    }
}

void DetailGPU::Cull(CBackend& cmd_list, ID3D11ShaderResourceView* depth, const u32 width, const u32 height)
{
    ZoneScoped;
    PIX_EVENT_CTX(cmd_list, DetailGPU_Cull);
    GPU_ZONE_STR(cmd_list, gpu_zone_grass_cull, "GRASS_CULL");

    auto* context = HW.get_context(cmd_list.context_id);
    grass_probe::types = u32(m_dm.objects.size());
    grass_probe::begin(context);
    struct ProbeCullEnd
    {
        ID3D11DeviceContext* c;
        ~ProbeCullEnd() { grass_probe::stamp(c, 1); }
    } probe_cull_end{context};

    context->CopyResource(m_args, m_args_empty);

    const u32 pages_n = m_vis_pages.size() / 2;
    const u32 tiles_w = (width + tile_size - 1) / tile_size, tiles_h = (height + tile_size - 1) / tile_size;
    if (tiles_w != m_tiles_w || tiles_h != m_tiles_h)
    {
        _RELEASE(m_tiles_srv);
        _RELEASE(m_tiles_uav);
        _RELEASE(m_tiles);
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = tiles_w;
        desc.Height = tiles_h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R32_FLOAT;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        if (SUCCEEDED(HW.pDevice->CreateTexture2D(&desc, nullptr, &m_tiles)))
        {
            HW.pDevice->CreateShaderResourceView(m_tiles, nullptr, &m_tiles_srv);
            HW.pDevice->CreateUnorderedAccessView(m_tiles, nullptr, &m_tiles_uav);
        }
        m_tiles_w = tiles_w;
        m_tiles_h = tiles_h;
    }
    if (!pages_n || !m_tiles_srv || !m_tiles_uav)
        return;

    {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(m_pages, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
            return;
        std::memcpy(mapped.pData, m_vis_pages.data(), m_vis_pages.size() * sizeof(u32));
        context->Unmap(m_pages, 0);
    }

    Fvector4 types[max_types]{}, lists[max_lists]{}, cabin[4]{};
    for (u32 t = 0; t < m_dm.objects.size(); ++t)
    {
        const CDetail& object = m_dm.objects[t];
        const float off_axis = _sqrt(_sqr(object.bv_sphere.P.x) + _sqr(object.bv_sphere.P.z));
        types[t].set(object.bv_sphere.P.y, object.bv_sphere.R + off_axis, object.m_fMinScale * 0.5f * ps_current_detail_scale,
                     object.m_fMaxScale * 0.9f * ps_current_detail_scale);
    }
    for (u32 l = 0; l < m_lists; ++l)
        lists[l].set(float(m_type_base[l]), float(m_type_count[l]), 0.f, 0.f);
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
    const float S = m_shadow_radius;

    // The farthest depth per tile: the depth target unbound to be read (phase_scene_begin binds it again)
    cmd_list.set_ZB(nullptr);
    cmd_list.set_CS(m_cs_tiles);
    cmd_list.set_Constants(&m_cs_tiles->constants);
    cmd_list.set_CS_SRV(0, depth);
    cmd_list.set_CS_UAV(0, m_tiles_uav);
    cmd_list.Dispatch(tiles_w, tiles_h, 1);

    static const shared_str c_planes{"gg_planes"}, c_types{"gg_types"}, c_lists{"gg_lists"}, c_cards{"gg_cards"}, c_cabin{"gg_cabin"};
    cmd_list.set_CS(m_cs_cull);
    cmd_list.set_Constants(&m_cs_cull->constants);
    cmd_list.set_c("gg_eye", m_eye.x, m_eye.y, m_eye.z, float(m_dm.objects.size()));
    cmd_list.set_ConstantDirect(c_planes, m_planes, sizeof m_planes);
    cmd_list.set_c("gg_thin", std::min(1.f, 1.f / (256.f * density * density)) * m_scale, _sqr(ps_r__grass_gpu_near), R, 1.f / (radius_fade * R));
    cmd_list.set_c("gg_cull_misc", float(m_planes_n), 1.f / shrink_width, ps_r__grass_gpu_falloff * 0.5f, 1.f / ps_r__grass_gpu_near);
    const Fmatrix& P = Device.mProject;
    cmd_list.set_c("gg_vp", Device.mFullTransform);
    cmd_list.set_c("gg_occ", float(tiles_w), float(tiles_h), ps_r__grass_gpu_widen, std::min(1.f / std::sqrt(m_scale), 2.f));
    cmd_list.set_c("gg_occ_depth", P._11 * 0.5f * float(width) / tile_size, P._22 * 0.5f * float(height) / tile_size, P._33, P._43);
    cmd_list.set_c("gg_shadow", S, S > 0.f ? 1.f / (shadow_fade * S) : 0.f, 0.f, 0.f);
    cmd_list.set_ConstantDirect(c_types, types, sizeof types);
    cmd_list.set_ConstantDirect(c_lists, lists, m_lists * sizeof(Fvector4));
    cmd_list.set_ConstantDirect(c_cards, m_card_d2, sizeof m_card_d2);
    cmd_list.set_ConstantDirect(c_cabin, cabin, sizeof cabin);
    cmd_list.set_CS_SRV(0, m_pool_srv);
    cmd_list.set_CS_SRV(1, m_pages_srv);
    cmd_list.set_CS_SRV(2, m_tiles_srv);
    cmd_list.set_CS_UAV(0, m_list_uav);
    cmd_list.set_CS_UAV(1, m_args_uav);
    cmd_list.Dispatch(pages_n, 1, 1);
    context->CopyResource(grass_probe::args[grass_probe::frame % grass_probe::N], m_args);
    grass_probe::counted[grass_probe::frame % grass_probe::N] = true;
}

void DetailGPU::Render(CBackend& cmd_list, const bool shadows, light* L)
{
    ZoneScoped;
    PIX_EVENT_CTX(cmd_list, DetailGPU_Render);

    // The sun shadows: their own lists (around the camera); the view and the lights: the view lists, then the cards
    const bool sun = shadows && !L;

    Fvector4 light_sphere{};
    if (L)
        light_sphere.set(L->position.x, L->position.y, L->position.z, _sqr(L->range) * 1.05f);

    auto* probe_ctx = HW.get_context(cmd_list.context_id);
    const bool probe_on = !shadows && grass_probe::used[grass_probe::frame % grass_probe::N];
    if (probe_on)
    {
        grass_probe::stamp(probe_ctx, 2);
        probe_ctx->Begin(grass_probe::pstats[grass_probe::frame % grass_probe::N][0]);
        probe_ctx->Begin(grass_probe::occl[grass_probe::frame % grass_probe::N][0]);
    }

    // The view: the G-buffer by the alpha test, one pass (a depth pass first costs a second pass of the geometry and of the same pixels,
    // more than the shading it spares); the shadows: the depth only
    const u32 types = u32(m_dm.objects.size());
    const u32 element = shadows ? depth_element : 0;
    const SPass* last_pass{};
    for (u32 i = 0; i < (sun ? 1 : 2) * types; ++i)
    {
        const u32 t = i % types, group = i / types; // the view, then the cards
        const bool cards = !sun && group == card_lists;
        const u32 list = (sun ? shadow_lists : group) * types + t;
        if (!m_type_count[list])
            continue;

        CDetail& object = m_dm.objects[t];
        if (ref_pass& pass = object.shader_gpu->E[element]->passes[0]; !last_pass || !pass->equal(*last_pass))
        {
            last_pass = pass._get();
            CDetailManager::SetupCBuffer(cmd_list, pass, shadows);
            // After the textures of the pass: they clear the VS stages above theirs
            cmd_list.SRVSManager.SetVSResource(vs_pool_slot, m_pool_srv);
            cmd_list.SRVSManager.SetVSResource(vs_list_slot, m_list_srv);
            // Fewer blades by the density scale: wider by its square root, the same ground covered
            cmd_list.set_c("gg_draw_eye", m_eye.x, m_eye.y, m_eye.z, std::min(1.f / std::sqrt(m_scale), 2.f));
            cmd_list.set_c("gg_light", light_sphere);
        }

        cmd_list.set_c("gg_draw", float(m_type_base[list]), float(m_type_count[list]), object.m_fMinScale * 0.5f * ps_current_detail_scale,
                       object.m_fMaxScale * 0.9f * ps_current_detail_scale);
        cmd_list.set_c("gg_draw_misc", float((object.m_Flags.is(DO_NO_WAVING) ? 1 : 0) | (cards ? 2 : 0)), 1.f / ps_r__grass_gpu_near,
                       ps_r__grass_gpu_widen, ps_r__grass_gpu_falloff * 0.5f);
        cmd_list.set_Geometry(cards ? m_card_geom : object.GeomGPU);
        cmd_list.RenderIndirect(m_args, list * args_stride);
    }

    // Unbound with the next draw: the pool and the list are written by the next frame's compute
    cmd_list.SRVSManager.SetVSResource(vs_pool_slot, nullptr);
    cmd_list.SRVSManager.SetVSResource(vs_list_slot, nullptr);

    if (probe_on)
    {
        probe_ctx->End(grass_probe::pstats[grass_probe::frame % grass_probe::N][0]);
        probe_ctx->End(grass_probe::occl[grass_probe::frame % grass_probe::N][0]);
        grass_probe::stamp(probe_ctx, 4);
        grass_probe::stamp(probe_ctx, 3);
        probe_ctx->End(grass_probe::disjoint[grass_probe::frame % grass_probe::N]);
        ++grass_probe::frame;
    }
}

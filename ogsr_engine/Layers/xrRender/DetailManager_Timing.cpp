#include "stdafx.h"

#include "DetailManager_Timing.h"

namespace detail_timing
{
int enabled{};

namespace
{
constexpr u32 frames_in_flight = 4; // read back 3 frames later
constexpr u32 max_zones = 64; // per frame: main + sun cascades + shadowed lights + compute
constexpr u32 report_ms = 2000;

struct frame_queries
{
    ID3D11Query* disjoint{};
    ID3D11Query* stamps[max_zones * 2]{};
    pass_id pass[max_zones]{};
    std::atomic<u32> used{};
    bool open{}; // disjoint begun, not ended
    bool pending{}; // ended, results not read yet
};

frame_queries frames[frames_in_flight];
bool created{};
u32 frame_index{};
u32 current{u32(-1)}; // the frame slot being recorded

u64 sum_ticks[pass_count]{};
u64 sum_frames{};
u32 last_report{};
float averaged_us[pass_count]{};
u32 averaged_frames{};

void create()
{
    D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    for (auto& f : frames)
    {
        desc.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        R_CHK(HW.pDevice->CreateQuery(&desc, &f.disjoint));
        desc.Query = D3D11_QUERY_TIMESTAMP;
        for (auto& q : f.stamps)
            R_CHK(HW.pDevice->CreateQuery(&desc, &q));
        f.used = 0;
        f.open = f.pending = false;
    }
    created = true;
    current = u32(-1);
}

// Results of a finished frame, if all of them are ready: false = not yet (try again later), true = consumed
bool read(frame_queries& f)
{
    auto* ctx = HW.get_context(CHW::IMM_CTX_ID);

    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    if (ctx->GetData(f.disjoint, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
        return false;

    const u32 n = std::min(f.used.load(), max_zones);
    u64 ticks[pass_count]{};
    for (u32 i = 0; i < n; ++i)
    {
        u64 t0{}, t1{};
        if (ctx->GetData(f.stamps[i * 2], &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            ctx->GetData(f.stamps[i * 2 + 1], &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
            return false;
        if (t1 > t0)
            ticks[f.pass[i]] += t1 - t0;
    }

    if (!dj.Disjoint && dj.Frequency)
    {
        for (u32 p = 0; p < pass_count; ++p)
            sum_ticks[p] += ticks[p] * 1000000ull / dj.Frequency; // microseconds from here on
        sum_frames++;
    }
    return true;
}

void report()
{
    if (sum_frames)
    {
        for (u32 p = 0; p < pass_count; ++p)
            averaged_us[p] = float(sum_ticks[p]) / float(sum_frames);
        averaged_frames = u32(sum_frames);

        Msg("* [grass timing] GPU us/frame: main %.0f, sun %.0f, lights %.0f, compute %.0f (%u frames)", averaged_us[pass_main],
            averaged_us[pass_sun], averaged_us[pass_lights], averaged_us[pass_compute], averaged_frames);
    }
    std::fill_n(sum_ticks, pass_count, 0ull);
    sum_frames = 0;
}
} // namespace

void frame_begin()
{
    if (!enabled)
    {
        if (created)
            destroy();
        return;
    }
    if (!created)
        create();

    auto* ctx = HW.get_context(CHW::IMM_CTX_ID);

    // close the frame recorded so far
    if (current != u32(-1))
    {
        auto& f = frames[current];
        if (f.open)
        {
            ctx->End(f.disjoint);
            f.open = false;
            f.pending = true;
        }
    }

    // read every finished frame that is ready (oldest first)
    for (u32 k = 1; k <= frames_in_flight; ++k)
    {
        auto& f = frames[(frame_index + k) % frames_in_flight];
        if (f.pending && read(f))
            f.pending = false;
    }

    // the next slot: if its results never came (a dropped command list), it is simply reused
    frame_index++;
    current = frame_index % frames_in_flight;
    auto& f = frames[current];
    f.pending = false;
    f.used = 0;
    ctx->Begin(f.disjoint);
    f.open = true;

    if (Device.dwTimeGlobal - last_report >= report_ms)
    {
        last_report = Device.dwTimeGlobal;
        report();
    }
}

void destroy()
{
    for (auto& f : frames)
    {
        _RELEASE(f.disjoint);
        for (auto& q : f.stamps)
            _RELEASE(q);
        f.used = 0;
        f.open = f.pending = false;
    }
    created = false;
    current = u32(-1);
    std::fill_n(sum_ticks, pass_count, 0ull);
    sum_frames = 0;
}

u32 begin(const u32 context_id)
{
    if (!enabled || !created || current == u32(-1))
        return u32(-1);

    auto& f = frames[current];
    const u32 zone = f.used.fetch_add(1);
    if (zone >= max_zones)
        return u32(-1);

    HW.get_context(context_id)->End(f.stamps[zone * 2]);
    return zone;
}

void end(const u32 context_id, const u32 zone, const pass_id pass)
{
    if (zone == u32(-1) || !created || current == u32(-1))
        return;

    auto& f = frames[current];
    f.pass[zone] = pass;
    HW.get_context(context_id)->End(f.stamps[zone * 2 + 1]);
}

const float* result_us() { return averaged_us; }
u32 result_frames() { return averaged_frames; }
} // namespace detail_timing

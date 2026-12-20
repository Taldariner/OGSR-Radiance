#pragma once

// GPU time of the grass passes in any build (the Tracy GPU zones exist only in TRACY_ENABLE builds).
// A pass is wrapped in two timestamp queries on whatever context records it: on a deferred context they run when its
// command list is executed. The results are read a few frames later without waiting; a frame whose queries are not
// ready yet (or a disjoint one) is just skipped. Shown by rs_stats and logged every 2 s while r__grass_timing is on.

namespace detail_timing
{
enum pass_id : u32
{
    pass_main, // G-buffer
    pass_sun, // all sun cascades
    pass_lights, // all shadowed lights
    pass_compute, // grass generation / culling
    pass_count
};

extern int enabled; // console r__grass_timing

// Main thread, once per frame, before any grass pass of the frame is recorded
void frame_begin();
void destroy();

// Any thread. begin() returns a zone id (u32(-1) = not measured), end() closes it
u32 begin(u32 context_id);
void end(u32 context_id, u32 zone, pass_id pass);

// Microseconds per frame, averaged over the last report interval
const float* result_us();
u32 result_frames();

class scope
{
public:
    scope(u32 context_id, pass_id pass) : ctx(context_id), id(pass), zone(begin(context_id)) {}
    ~scope() { end(ctx, zone, id); }

    scope(const scope&) = delete;
    scope& operator=(const scope&) = delete;

private:
    u32 ctx;
    pass_id id;
    u32 zone;
};
} // namespace detail_timing

#pragma once
#include "common.hpp"

namespace oldbox {

constexpr u64 sdl_frame_ns = 1'000'000'000ull / 60ull;

struct SdlGuestBatch {
    int frames_run = 0;
    int deferred_frames = 0;
};

// Run the guest portion of one frontend iteration. The step callback submits
// the audio for that frame and returns true to yield for presentation.
template <typename ServiceEvents, typename Running, typename Paused,
          typename Step, typename Clock>
SdlGuestBatch run_sdl_guest_frames(u64& next_frame, ServiceEvents service_events,
                                   Running running, Paused paused, Step step, Clock clock) {
    constexpr int max_frames = 3;
    SdlGuestBatch batch;
    for (;;) {
        // Poll before the first frame and before each due catch-up frame.
        service_events();
        if (!running()) return batch;
        if (paused()) {
            // Paused time must not become guest-time backlog on resume.
            next_frame = clock();
            return batch;
        }
        const bool present_now = step();
        ++batch.frames_run;
        next_frame += sdl_frame_ns;
        if (!running()) return batch;
        const u64 now = clock();
        if (!present_now && batch.frames_run < max_frames && now >= next_frame) continue;

        // A long stall (debugger, window drag) must not become a burst of
        // hundreds of fast-forwarded frames.
        if (now > next_frame + 500'000'000ull) {
            next_frame = now;
        } else if (present_now && now >= next_frame) {
            batch.deferred_frames = max_frames - batch.frames_run;
        }
        return batch;
    }
}

inline u64 pace_sdl_frame(u64& next_frame, u64 now, int deferred_frames) {
    if (next_frame > now) return next_frame - now;
    // An early presentation leaves the deadline behind by the unused steps
    // in the catch-up batch. Allow for those steps before discarding lag.
    const u64 lag_limit = 100'000'000ull + sdl_frame_ns * static_cast<u64>(deferred_frames);
    if (now - next_frame > lag_limit) next_frame = now;
    return 0;
}

} // namespace oldbox

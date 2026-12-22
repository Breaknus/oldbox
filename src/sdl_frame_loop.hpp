#pragma once
#include "common.hpp"

namespace oldbox {

constexpr u64 sdl_frame_ns = 1'000'000'000ull / 60ull;

// Run the guest portion of one frontend iteration. The step callback submits
// the audio for that frame and returns true to yield for presentation.
template <typename ServiceEvents, typename Running, typename Paused,
          typename Step, typename Clock>
int run_sdl_guest_frames(u64& next_frame, ServiceEvents service_events,
                         Running running, Paused paused, Step step, Clock clock) {
    constexpr int max_frames = 3;
    int frames_run = 0;
    u64 now;
    for (;;) {
        // Poll before the first frame and before each due catch-up frame.
        service_events();
        if (!running()) return frames_run;
        if (paused()) {
            // Paused time must not become guest-time backlog on resume.
            next_frame = clock();
            return frames_run;
        }
        const bool present_now = step();
        ++frames_run;
        next_frame += sdl_frame_ns;
        if (!running()) return frames_run;
        now = clock();
        if (present_now || frames_run == max_frames || now < next_frame) break;
    }
    // A long stall (debugger, window drag) must not become a burst of
    // hundreds of fast-forwarded frames.
    if (now > next_frame + 500'000'000ull) next_frame = now;
    return frames_run;
}

} // namespace oldbox

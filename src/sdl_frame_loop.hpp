#pragma once
#include "common.hpp"

namespace oldbox {

constexpr u64 sdl_frame_ns = 1'000'000'000ull / 60ull;

struct SdlGuestBatch {
    int frames_run = 0;
    int deferred_frames = 0;
    bool sample_s3_render = false;
};

enum class SdlGuestStep { S3, Voodoo, VoodooSwap };

// Track synchronous Voodoo submissions during one host iteration. Keep only
// revision numbers: the device owns the pixels, so overload cannot accumulate
// a queue or hold a frame across reset, source changes or console commands.
class SdlVoodooPresentation {
public:
    static constexpr unsigned max_inline_attempts = 2;
    struct Stats {
        u64 swaps = 0;
        u64 presented = 0;
        u64 dropped = 0;
        u64 failed_attempts = 0;
    };

    void begin_iteration() {
        inline_attempts_ = 0;
        presented_.reset();
        pending_.reset();
    }

    // Each revision represents the surface of one active swap. At most two
    // inline submissions plus the usual final present can block on vsync.
    template <typename Render>
    void swap(u64 revision, Render render) {
        if (pending_) ++stats_.dropped;
        pending_ = revision;
        ++stats_.swaps;
        if (inline_attempts_ == max_inline_attempts) return;
        ++inline_attempts_;
        if (render()) {
            presented_ = revision;
            pending_.reset();
            ++stats_.presented;
        } else {
            ++stats_.failed_attempts;
        }
    }

    // No Voodoo revision means S3 is selected; always draw that current
    // source. A failed or skipped latest swap is recovered only if its
    // borrowed surface is still current and the final render succeeds.
    template <typename Render>
    void finish(std::optional<u64> revision, bool running, Render render) {
        if (running && (!revision || presented_ != revision)) {
            const bool rendered = render();
            if (pending_ && pending_ == revision) {
                if (rendered) {
                    ++stats_.presented;
                    pending_.reset();
                } else {
                    ++stats_.failed_attempts;
                }
            }
        }
        if (pending_) ++stats_.dropped;
        pending_.reset();
    }

    [[nodiscard]] const Stats& stats() const { return stats_; }

private:
    unsigned inline_attempts_ = 0;
    std::optional<u64> presented_;
    std::optional<u64> pending_;
    Stats stats_;
};

// Run the guest portion of one frontend iteration. The step callback submits
// the audio for that frame and reports the active video output after the step.
template <typename ServiceEvents, typename Running, typename Paused,
          typename Step, typename Clock>
SdlGuestBatch run_sdl_guest_frames(u64& next_frame, u64 previous_s3_render_ns,
                                   ServiceEvents service_events,
                                   Running running, Paused paused, Step step, Clock clock) {
    constexpr int max_frames = 3;
    constexpr int max_s3_frames = 2;
    SdlGuestBatch batch;
    for (;;) {
        const u64 step_start = clock();
        // Poll before the first frame and before each due catch-up frame.
        service_events();
        if (!running()) return batch;
        if (paused()) {
            // Paused time must not become guest-time backlog on resume.
            next_frame = clock();
            return batch;
        }
        const auto display = step();
        ++batch.frames_run;
        next_frame += sdl_frame_ns;
        if (!running()) return batch;
        const u64 now = clock();
        const u64 step_ns = now - step_start;
        const bool long_stall = now > next_frame + 500'000'000ull;
        if (display != SdlGuestStep::S3) previous_s3_render_ns = 0;
        // If the guest step can fit in a frame period but the last S3 render
        // would exhaust its remaining budget, amortize this expensive render
        // over up to two due steps. Guest-bound lag still presents each step.
        const bool render_bound = step_ns < sdl_frame_ns &&
            previous_s3_render_ns > sdl_frame_ns - step_ns;
        const bool present_now = display == SdlGuestStep::VoodooSwap ||
            (display == SdlGuestStep::S3 &&
             (!render_bound || batch.frames_run >= max_s3_frames || long_stall));
        if (!present_now && batch.frames_run < max_frames && now >= next_frame) continue;

        // A long stall (debugger, window drag) must not become a burst of
        // hundreds of fast-forwarded frames.
        if (long_stall) {
            next_frame = now;
        } else if (present_now && now >= next_frame) {
            batch.deferred_frames = max_frames - batch.frames_run;
        }
        batch.sample_s3_render = display == SdlGuestStep::S3 && !long_stall;
        return batch;
    }
}

inline u64 pace_sdl_frame(u64& next_frame, u64 now, const SdlGuestBatch& batch,
                          u64 render_ns, u64& previous_s3_render_ns) {
    previous_s3_render_ns = batch.sample_s3_render ? render_ns : 0;
    if (next_frame > now) return next_frame - now;
    // An early presentation leaves the deadline behind by the unused steps
    // in the catch-up batch. Allow for those steps before discarding lag.
    const u64 lag_limit = 100'000'000ull + sdl_frame_ns * static_cast<u64>(batch.deferred_frames);
    if (now - next_frame > lag_limit) {
        next_frame = now;
        previous_s3_render_ns = 0;
    }
    return 0;
}

} // namespace oldbox

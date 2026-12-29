#pragma once
#include "common.hpp"
#include <algorithm>

namespace oldbox {

constexpr u64 sdl_frame_ns = 1'000'000'000ull / 60ull;
constexpr u64 sdl_max_recoverable_lag_ns = 1'000'000'000ull;

struct SdlFramePacing {
    u64 next_frame = 0;
    u64 carried_lag = 0; // Outstanding lag at the end of the previous iteration.
    bool audio_active = false; // A host audio stream receiving guest PCM.
};

struct SdlGuestBatch {
    int frames_run = 0;
    int deferred_frames = 0;
    u64 lag_before_render = 0;
    bool paused = false;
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
SdlGuestBatch run_sdl_guest_frames(SdlFramePacing& pacing, ServiceEvents service_events,
                                   Running running, Paused paused, Step step, Clock clock) {
    constexpr int max_frames = 3;
    constexpr int max_s3_frames = 2;
    auto& next_frame = pacing.next_frame;
    SdlGuestBatch batch;
    for (;;) {
        // Poll before the first frame and before each due catch-up frame.
        service_events();
        if (!running()) return batch;
        if (paused()) {
            // Paused time must not become guest-time backlog on resume.
            next_frame = clock();
            pacing.carried_lag = 0;
            batch.paused = true;
            return batch;
        }
        const auto display = step();
        ++batch.frames_run;
        next_frame += sdl_frame_ns;
        if (!running()) return batch;
        // Limit batching when S3 is displaying; recheck the output after
        // every step so that switching to Voodoo retains swap-driven pacing.
        const bool present_now = display == SdlGuestStep::VoodooSwap ||
            (display == SdlGuestStep::S3 && batch.frames_run >= max_s3_frames);
        const u64 now = clock();
        if (!present_now && batch.frames_run < max_frames && now >= next_frame) continue;

        // A long stall (debugger, window drag) must not become a burst of
        // catch-up frames. Without host audio, compare new lag with the debt
        // carried from earlier iterations so gradual overload can recover.
        const u64 lag = now > next_frame ? now - next_frame : 0;
        const u64 prior_lag = pacing.audio_active ? 0 : pacing.carried_lag;
        if (lag > prior_lag + 500'000'000ull) {
            next_frame = now;
            pacing.carried_lag = 0;
        } else {
            batch.lag_before_render = lag;
            if (present_now && now >= next_frame) {
                batch.deferred_frames = max_frames - batch.frames_run;
            }
        }
        return batch;
    }
}

inline u64 pace_sdl_frame(SdlFramePacing& pacing, u64 now, const SdlGuestBatch& batch) {
    auto& next_frame = pacing.next_frame;
    if (batch.paused) {
        next_frame = now;
        pacing.carried_lag = 0;
        return 0;
    }
    if (next_frame > now) {
        pacing.carried_lag = 0;
        return next_frame - now;
    }
    // An early presentation leaves the deadline behind by the unused steps
    // in the catch-up batch. Allow for those steps before discarding sudden
    // new lag. If the guest already recovered some debt, a long render must
    // still be able to trigger the single-stall limit.
    // With active audio, preserve the absolute lag limit so recovery cannot
    // submit accumulated guest PCM in a sustained burst.
    const u64 prior_lag = pacing.audio_active ? 0
        : std::min(pacing.carried_lag, batch.lag_before_render);
    const u64 lag_limit = 100'000'000ull + sdl_frame_ns * static_cast<u64>(batch.deferred_frames);
    const u64 lag = now - next_frame;
    if (lag > prior_lag + lag_limit) {
        next_frame = now;
        pacing.carried_lag = 0;
    } else if (!pacing.audio_active) {
        // Bound recovery to about 60 overdue steps during sustained overload,
        // dropping only the excess instead of repeatedly discarding all debt.
        pacing.carried_lag = std::min(lag, sdl_max_recoverable_lag_ns);
        next_frame = now - pacing.carried_lag;
    }
    return 0;
}

} // namespace oldbox

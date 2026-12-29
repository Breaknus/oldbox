#include "tests/test.hpp"
#include "sdl_frame_loop.hpp"

using namespace oldbox;

namespace {

enum class Event { KeyDown, MouseMotion, KeyUp, Pause, Quit };

struct GuestBatch {
    u64 next_frame = 0;
    u64 ticks = 0;
    u64 step_ns = 0;
    u64 previous_s3_render_ns = 0;
    u64 render_start = 0;
    int polls = 0;
    int audio_submissions = 0;
    bool running = true;
    bool paused = false;
    bool stop_on_first_step = false;
    std::size_t present_after_step = 0;
    SdlGuestStep default_display = SdlGuestStep::Voodoo;
    SdlGuestBatch result;
    std::vector<SdlGuestStep> step_displays;
    std::vector<Event> pending;
    std::vector<Event> arriving_during_first_step;
    std::vector<Event> arriving_during_second_step;
    std::vector<Event> dispatched;
    std::vector<std::vector<Event>> input_at_step;

    int run() {
        result = run_sdl_guest_frames(next_frame, previous_s3_render_ns,
            [&] {
                ++polls;
                for (const Event event : pending) {
                    if (event == Event::Pause) paused = true;
                    else if (event == Event::Quit) running = false;
                    else dispatched.push_back(event);
                }
                pending.clear();
            },
            [&] { return running; }, [&] { return paused; },
            [&] {
                input_at_step.push_back(dispatched);
                ++audio_submissions;
                ticks += step_ns;
                if (input_at_step.size() == 1) {
                    pending.swap(arriving_during_first_step);
                    if (stop_on_first_step) running = false;
                } else if (input_at_step.size() == 2) {
                    pending.swap(arriving_during_second_step);
                }
                if (input_at_step.size() == present_after_step) return SdlGuestStep::VoodooSwap;
                if (input_at_step.size() <= step_displays.size())
                    return step_displays[input_at_step.size() - 1];
                return default_display;
            },
            [&] { return ticks; });
        render_start = ticks;
        return result.frames_run;
    }

    u64 finish_render(u64 now) {
        return pace_sdl_frame(next_frame, now, result, now - render_start, previous_s3_render_ns);
    }
};

} // namespace

TEST(sdl_frame_loop_polls_once_when_on_time) {
    GuestBatch batch;
    batch.pending = {Event::KeyDown};
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 1);
    CHECK_EQ(batch.next_frame, sdl_frame_ns);
    CHECK_EQ(batch.finish_render(batch.ticks), sdl_frame_ns);
    CHECK(batch.input_at_step.front() == std::vector{Event::KeyDown});
}

TEST(sdl_frame_loop_catch_up_dispatches_input_in_order_before_next_step) {
    GuestBatch batch;
    batch.ticks = 4 * sdl_frame_ns;
    batch.arriving_during_first_step = {Event::KeyDown, Event::MouseMotion, Event::KeyUp};
    CHECK_EQ(batch.run(), 3);
    CHECK_EQ(batch.polls, 3);
    CHECK_EQ(batch.next_frame, 3 * sdl_frame_ns);
    CHECK(batch.input_at_step.front().empty());
    CHECK((batch.input_at_step.at(1) == std::vector{Event::KeyDown, Event::MouseMotion, Event::KeyUp}));
}

TEST(sdl_frame_loop_yields_after_swap_and_resumes_catch_up) {
    GuestBatch batch;
    batch.ticks = 4 * sdl_frame_ns;
    batch.present_after_step = 1;
    batch.arriving_during_first_step = {Event::KeyDown};
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 1);
    CHECK_EQ(batch.next_frame, sdl_frame_ns);
    CHECK(batch.input_at_step.front().empty());

    // The next iteration still services events before catching up.
    CHECK_EQ(batch.run(), 3);
    CHECK_EQ(batch.polls, 4);
    CHECK_EQ(batch.next_frame, 4 * sdl_frame_ns);
    CHECK(batch.input_at_step.at(1) == std::vector{Event::KeyDown});
}

TEST(sdl_frame_loop_yields_after_swap_in_a_catch_up_step) {
    GuestBatch batch;
    batch.ticks = 4 * sdl_frame_ns;
    batch.present_after_step = 2;
    batch.arriving_during_first_step = {Event::MouseMotion};
    CHECK_EQ(batch.run(), 2);
    CHECK_EQ(batch.polls, 2);
    CHECK_EQ(batch.next_frame, 2 * sdl_frame_ns);
    CHECK(batch.input_at_step.at(1) == std::vector{Event::MouseMotion});
}

TEST(sdl_frame_loop_preserves_recoverable_backlog_after_swap) {
    GuestBatch batch;
    batch.ticks = 130'000'000ull;
    batch.present_after_step = 1;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 1);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.next_frame, sdl_frame_ns);

    CHECK_EQ(batch.run(), 3);
    CHECK_EQ(batch.polls, 4);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.next_frame, 4 * sdl_frame_ns);
}

TEST(sdl_frame_loop_resyncs_ordinary_lag_after_three_steps) {
    GuestBatch batch;
    batch.ticks = 3 * sdl_frame_ns + 100'000'001ull;
    CHECK_EQ(batch.run(), 3);
    CHECK_EQ(batch.polls, 3);
    CHECK_EQ(batch.next_frame, 3 * sdl_frame_ns);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.next_frame, batch.ticks);
}

TEST(sdl_frame_loop_resyncs_excessive_lag_after_swap) {
    GuestBatch batch;
    batch.ticks = 3 * sdl_frame_ns + 100'000'001ull;
    batch.present_after_step = 1;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 1);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.next_frame, batch.ticks);
}

TEST(sdl_frame_loop_resyncs_render_lag_after_on_time_swap) {
    GuestBatch batch;
    batch.present_after_step = 1;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 1);

    const u64 after_render = sdl_frame_ns + 100'000'001ull;
    CHECK_EQ(batch.finish_render(after_render), 0u);
    CHECK_EQ(batch.next_frame, after_render);
}

TEST(sdl_frame_loop_resyncs_long_stall_before_rendering_at_swap) {
    GuestBatch batch;
    batch.ticks = sdl_frame_ns + 500'000'001ull;
    batch.present_after_step = 1;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 1);
    CHECK_EQ(batch.next_frame, batch.ticks);

    const u64 after_render = batch.ticks + 100'000'001ull;
    CHECK_EQ(batch.finish_render(after_render), 0u);
    CHECK_EQ(batch.next_frame, after_render);
}

TEST(sdl_frame_loop_s3_yields_after_every_step_and_returns_to_normal_pacing) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.ticks = 4 * sdl_frame_ns;
    for (int step = 1; step <= 4; ++step) {
        CHECK_EQ(batch.run(), 1);
        CHECK_EQ(batch.polls, step);
        CHECK_EQ(batch.input_at_step.size(), step);
        CHECK_EQ(batch.next_frame, step * sdl_frame_ns);
        CHECK_EQ(batch.result.deferred_frames, 2);
        CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    }

    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 5);
    CHECK_EQ(batch.input_at_step.size(), 5);
    CHECK_EQ(batch.result.deferred_frames, 0);
    CHECK_EQ(batch.finish_render(batch.ticks), sdl_frame_ns);
}

TEST(sdl_frame_loop_s3_keeps_guest_time_with_blocking_30hz_presents) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.arriving_during_first_step = {Event::KeyDown};
    batch.arriving_during_second_step = {Event::KeyUp};
    for (int present = 0; present < 30; ++present) {
        batch.run();
        batch.ticks += 2 * sdl_frame_ns;
        CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    }
    CHECK_EQ(batch.input_at_step.size(), 59u);
    CHECK_EQ(batch.polls, 59);
    CHECK_EQ(batch.audio_submissions, 59);
    CHECK(batch.input_at_step.at(1) == std::vector{Event::KeyDown});
    CHECK((batch.input_at_step.at(2) == std::vector{Event::KeyDown, Event::KeyUp}));
    CHECK_EQ(batch.next_frame, 59 * sdl_frame_ns);
}

TEST(sdl_frame_loop_s3_keeps_guest_time_when_step_and_render_exceed_budget) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    // A slower guest still fits within one frame period. On the 30 Hz display
    // the render time alone becomes less than one frame after a two-step batch.
    batch.step_ns = 13'000'000ull;
    for (int present = 0; present < 30; ++present) {
        batch.run();
        const u64 render_end = (present + 1) * 2 * sdl_frame_ns;
        CHECK(batch.ticks <= render_end);
        batch.ticks = render_end;
        CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    }
    CHECK_EQ(batch.input_at_step.size(), 59u);
    CHECK_EQ(batch.polls, 59);
    CHECK_EQ(batch.audio_submissions, 59);
    CHECK_EQ(batch.next_frame, 59 * sdl_frame_ns);
}

TEST(sdl_frame_loop_s3_keeps_single_step_with_60hz_presents) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.step_ns = 13'000'000ull;
    for (int present = 0; present < 60; ++present) {
        CHECK_EQ(batch.run(), 1);
        batch.ticks = (present + 1) * sdl_frame_ns;
        CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    }
    CHECK_EQ(batch.next_frame, 60 * sdl_frame_ns);
    CHECK_EQ(batch.polls, 60);
    CHECK_EQ(batch.audio_submissions, 60);
}

TEST(sdl_frame_loop_s3_keeps_single_step_for_guest_bound_lag_and_recovers) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.step_ns = 2 * sdl_frame_ns;
    for (int present = 0; present < 30; ++present) {
        CHECK_EQ(batch.run(), 1);
        batch.ticks += 1'000'000ull;
        CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    }
    // With fast presents, give each recovered guest step its own display,
    // even while it is catching up on the remaining guest-time backlog.
    batch.step_ns = 0;
    u64 delay = 0;
    for (int present = 0; present < 10 && !delay; ++present) {
        CHECK_EQ(batch.run(), 1);
        delay = batch.finish_render(batch.ticks);
    }
    CHECK(delay > 0);
    CHECK_EQ(batch.polls, batch.audio_submissions);
}

TEST(sdl_frame_loop_s3_does_not_keep_batching_after_a_transient_slow_render) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    CHECK_EQ(batch.run(), 1);
    batch.ticks += 4 * sdl_frame_ns;
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);

    CHECK_EQ(batch.run(), 2);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    // There is still backlog, but the latest render no longer blocks.
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.finish_render(batch.ticks), sdl_frame_ns);
}

TEST(sdl_frame_loop_s3_checks_current_guest_cost_after_a_slow_render) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    CHECK_EQ(batch.run(), 1);
    batch.ticks += 2 * sdl_frame_ns;
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);

    batch.step_ns = 2 * sdl_frame_ns;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.run(), 1);
}

TEST(sdl_frame_loop_s3_discards_render_timing_on_pause) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.arriving_during_first_step = {Event::Pause};
    CHECK_EQ(batch.run(), 1);
    batch.ticks += 2 * sdl_frame_ns;
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);

    CHECK_EQ(batch.run(), 0);
    batch.ticks += 2 * sdl_frame_ns;
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    batch.paused = false;
    CHECK_EQ(batch.run(), 1);
}

TEST(sdl_frame_loop_s3_discards_render_timing_on_display_switch) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.step_displays = {SdlGuestStep::S3, SdlGuestStep::VoodooSwap, SdlGuestStep::S3};
    CHECK_EQ(batch.run(), 1);
    batch.ticks += 2 * sdl_frame_ns;
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);

    // Even with render-bound lag, present the Voodoo swap immediately.
    CHECK_EQ(batch.run(), 1);
    batch.ticks += 2 * sdl_frame_ns;
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.run(), 1);
}

TEST(sdl_frame_loop_s3_discards_render_timing_on_long_stall) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    CHECK_EQ(batch.run(), 1);
    batch.ticks += 2 * sdl_frame_ns;
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);

    batch.ticks += 500'000'001ull;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.next_frame, batch.ticks);
    batch.ticks += 2 * sdl_frame_ns;
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.run(), 1);
}

TEST(sdl_frame_loop_s3_discards_render_timing_on_excessive_render_lag) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    CHECK_EQ(batch.run(), 1);
    batch.ticks += sdl_frame_ns + 100'000'001ull;
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.next_frame, batch.ticks);

    batch.ticks += 2 * sdl_frame_ns;
    CHECK_EQ(batch.run(), 1);
}

TEST(sdl_frame_loop_s3_preserves_recoverable_lag_after_early_presentation) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.ticks = 3 * sdl_frame_ns + 100'000'000ull;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.result.deferred_frames, 2);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.next_frame, sdl_frame_ns);
}

TEST(sdl_frame_loop_s3_resyncs_excessive_lag_after_early_presentation) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.ticks = 3 * sdl_frame_ns + 100'000'001ull;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.next_frame, batch.ticks);
}

TEST(sdl_frame_loop_s3_resyncs_render_lag_after_on_time_presentation) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.result.deferred_frames, 0);

    const u64 after_render = sdl_frame_ns + 100'000'001ull;
    CHECK_EQ(batch.finish_render(after_render), 0u);
    CHECK_EQ(batch.next_frame, after_render);
}

TEST(sdl_frame_loop_s3_resyncs_render_overrun_after_early_presentation) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.ticks = 4 * sdl_frame_ns;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.result.deferred_frames, 2);

    const u64 after_render = 3 * sdl_frame_ns + 100'000'001ull;
    CHECK_EQ(batch.finish_render(after_render), 0u);
    CHECK_EQ(batch.next_frame, after_render);

    batch.ticks = after_render;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.finish_render(batch.ticks), sdl_frame_ns);
}

TEST(sdl_frame_loop_s3_resyncs_long_stall_before_rendering) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.ticks = sdl_frame_ns + 500'000'001ull;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.next_frame, batch.ticks);
    CHECK_EQ(batch.result.deferred_frames, 0);

    const u64 after_render = batch.ticks + 100'000'001ull;
    CHECK_EQ(batch.finish_render(after_render), 0u);
    CHECK_EQ(batch.next_frame, after_render);
}

TEST(sdl_frame_loop_s3_delivers_key_edges_across_early_presentation) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.ticks = 4 * sdl_frame_ns;
    batch.arriving_during_first_step = {Event::KeyDown};
    batch.arriving_during_second_step = {Event::KeyUp};
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 1);
    CHECK(batch.input_at_step.front().empty());
    CHECK(batch.dispatched.empty());
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);

    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 2);
    CHECK(batch.input_at_step.at(1) == std::vector{Event::KeyDown});
    CHECK(batch.dispatched == std::vector{Event::KeyDown});
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);

    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 3);
    CHECK((batch.input_at_step.at(2) == std::vector{Event::KeyDown, Event::KeyUp}));
}

TEST(sdl_frame_loop_s3_to_voodoo_keeps_swap_driven_batching) {
    GuestBatch batch;
    batch.ticks = 6 * sdl_frame_ns;
    batch.step_displays = {SdlGuestStep::S3, SdlGuestStep::Voodoo, SdlGuestStep::VoodooSwap};
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 1);
    CHECK_EQ(batch.result.deferred_frames, 2);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);

    CHECK_EQ(batch.run(), 2);
    CHECK_EQ(batch.polls, 3);
    CHECK_EQ(batch.result.deferred_frames, 1);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);

    CHECK_EQ(batch.run(), 3);
    CHECK_EQ(batch.polls, 6);
    CHECK_EQ(batch.result.deferred_frames, 0);
}

TEST(sdl_frame_loop_s3_to_voodoo_yields_at_swap) {
    GuestBatch batch;
    batch.ticks = 4 * sdl_frame_ns;
    batch.step_displays = {SdlGuestStep::S3, SdlGuestStep::VoodooSwap};
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 1);
    CHECK_EQ(batch.result.deferred_frames, 2);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);

    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 2);
    CHECK_EQ(batch.result.deferred_frames, 2);
}

TEST(sdl_frame_loop_voodoo_to_s3_yields_then_respects_next_voodoo_swap) {
    GuestBatch batch;
    batch.ticks = 4 * sdl_frame_ns;
    batch.step_displays = {SdlGuestStep::Voodoo, SdlGuestStep::S3, SdlGuestStep::VoodooSwap};
    CHECK_EQ(batch.run(), 2);
    CHECK_EQ(batch.polls, 2);
    CHECK_EQ(batch.result.deferred_frames, 1);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 3);
    CHECK_EQ(batch.result.deferred_frames, 2);
}

TEST(sdl_frame_loop_s3_pause_after_early_presentation_discards_backlog) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.ticks = 4 * sdl_frame_ns;
    batch.arriving_during_first_step = {Event::Pause};
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 1);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.run(), 0);
    CHECK_EQ(batch.polls, 2);
    CHECK_EQ(batch.next_frame, batch.ticks);

    batch.ticks += 100 * sdl_frame_ns;
    CHECK_EQ(batch.run(), 0);
    batch.paused = false;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.finish_render(batch.ticks), sdl_frame_ns);
}

TEST(sdl_frame_loop_s3_quit_after_early_presentation_prevents_steps) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.ticks = 4 * sdl_frame_ns;
    batch.arriving_during_first_step = {Event::Quit};
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.polls, 1);
    CHECK_EQ(batch.finish_render(batch.ticks), 0u);
    CHECK_EQ(batch.run(), 0);
    CHECK_EQ(batch.polls, 2);
    CHECK_EQ(batch.next_frame, sdl_frame_ns);
}

TEST(sdl_frame_loop_s3_machine_stop_ends_batch_without_another_poll) {
    GuestBatch batch;
    batch.default_display = SdlGuestStep::S3;
    batch.ticks = 4 * sdl_frame_ns;
    batch.stop_on_first_step = true;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.next_frame, sdl_frame_ns);
    CHECK_EQ(batch.polls, 1);
    CHECK_EQ(batch.result.deferred_frames, 0);
}

TEST(sdl_frame_loop_quit_prevents_further_guest_steps) {
    GuestBatch initial;
    initial.pending = {Event::Quit};
    CHECK_EQ(initial.run(), 0);
    CHECK_EQ(initial.next_frame, 0u);

    GuestBatch catch_up;
    catch_up.ticks = 4 * sdl_frame_ns;
    catch_up.arriving_during_first_step = {Event::Quit};
    CHECK_EQ(catch_up.run(), 1);
    CHECK_EQ(catch_up.next_frame, sdl_frame_ns);
    CHECK_EQ(catch_up.polls, 2);
}

TEST(sdl_frame_loop_pause_discards_backlog) {
    GuestBatch batch;
    batch.ticks = 4 * sdl_frame_ns;
    batch.arriving_during_first_step = {Event::Pause};
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.next_frame, batch.ticks);
    batch.ticks += 3 * sdl_frame_ns;
    CHECK_EQ(batch.run(), 0);
    CHECK_EQ(batch.next_frame, batch.ticks);
    batch.paused = false;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.next_frame, batch.ticks + sdl_frame_ns);
}

TEST(sdl_frame_loop_machine_stop_ends_batch_without_another_poll) {
    GuestBatch batch;
    batch.ticks = 4 * sdl_frame_ns;
    batch.stop_on_first_step = true;
    CHECK_EQ(batch.run(), 1);
    CHECK_EQ(batch.next_frame, sdl_frame_ns);
    CHECK_EQ(batch.polls, 1);
}

TEST(sdl_voodoo_presentation_controls_and_source_changes) {
    SdlVoodooPresentation display;
    std::vector<int> shown;
    const auto render = [&](int image) { shown.push_back(image); return true; };
    display.begin_iteration();
    display.finish(1, true, [&] { return render(1); }); // No swap.
    display.begin_iteration();
    display.swap(2, [&] { return render(2); });
    display.finish(2, true, [&] { return render(2); }); // No duplicate.
    display.begin_iteration();
    display.swap(3, [&] { return render(3); });
    display.finish(4, true, [&] { return render(4); }); // Tick changed pixels.
    display.begin_iteration();
    display.swap(5, [&] { return render(5); });
    display.finish(std::nullopt, true, [&] { return render(6); }); // S3 selected.
    display.begin_iteration();
    display.finish(7, true, [&] { return render(7); }); // Restored/other state.
    display.begin_iteration();
    display.finish(7, false, [&] { return render(8); }); // Stopping.
    CHECK((shown == std::vector{1, 2, 3, 4, 5, 6, 7}));
    CHECK_EQ(display.stats().swaps, 3u);
    CHECK_EQ(display.stats().presented, 3u);
    CHECK_EQ(display.stats().dropped, 0u);
}

TEST(sdl_voodoo_presentation_bounds_overload_and_recovers_latest) {
    SdlVoodooPresentation display;
    std::vector<u64> shown;
    display.begin_iteration();
    for (u64 i = 1; i <= 100; ++i)
        display.swap(i, [&] { shown.push_back(i); return true; });
    display.finish(100, true, [&] { shown.push_back(100); return true; });
    CHECK((shown == std::vector<u64>{1, 2, 100}));
    CHECK_EQ(display.stats().swaps, 100u);
    CHECK_EQ(display.stats().presented, 3u);
    CHECK_EQ(display.stats().dropped, 97u);
    display.begin_iteration();
    display.swap(101, [&] { shown.push_back(101); return true; });
    display.finish(101, true, [&] { shown.push_back(101); return true; });
    CHECK_EQ(shown.size(), 4u);
    CHECK_EQ(shown.back(), 101u);
}

TEST(sdl_voodoo_presentation_failure_and_invalidation) {
    SdlVoodooPresentation display;
    display.begin_iteration();
    display.swap(1, [] { return false; });
    display.finish(1, true, [] { return true; }); // Recovery is not a drop.
    CHECK_EQ(display.stats().presented, 1u);
    CHECK_EQ(display.stats().dropped, 0u);
    display.begin_iteration();
    display.swap(2, [] { return false; });
    display.swap(3, [] { return false; });
    display.swap(4, [] { CHECK(false); return true; });
    display.finish(std::nullopt, true, [] { return true; }); // Switch to S3.
    CHECK_EQ(display.stats().dropped, 3u);
    display.begin_iteration();
    display.swap(5, [] { return false; });
    display.finish(5, true, [] { return false; });
    CHECK_EQ(display.stats().dropped, 4u);
    CHECK_EQ(display.stats().failed_attempts, 5u);
    display.begin_iteration();
    display.swap(6, [] { return false; });
    display.finish(6, false, [] { CHECK(false); return true; }); // Stop, no stale retry.
    CHECK_EQ(display.stats().swaps, 6u);
    CHECK_EQ(display.stats().presented, 1u);
    CHECK_EQ(display.stats().dropped, 5u);
}

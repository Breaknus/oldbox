#pragma once

// Scrollbar geometry shared by the launcher list views.  Pure pixel math, no
// renderer dependencies, so drawing and hit-testing always agree and the
// behaviour stays unit-testable in oldbox_tests.

namespace oldbox {
namespace ui {

struct ScrollThumb {
    float y = 0;  // thumb top, pixels from the widget origin
    float h = 0;  // thumb length, pixels; 0 when no scrollbar is needed
};

// Thumb rect for a list of TOTAL_ROWS entries with VISIBLE_ROWS on screen and
// SCROLL_ROWS rows scrolled off the top.  The track spans
// [track_y, track_y + track_h].  Every row visible means there is no
// scrollbar: h == 0.
ScrollThumb scroll_thumb(float track_y, float track_h, int total_rows, int visible_rows,
                         int scroll_rows, float min_thumb = 24.0f);

// Scroll position (in rows) for a press or drag at PY inside the track: the
// thumb centres on the pointer and is clamped to the track ends.  Returns 0
// when every row fits on screen.
int scroll_rows_for_track_y(float track_y, float track_h, int total_rows, int visible_rows,
                            float py, float min_thumb = 24.0f);

} // namespace ui
} // namespace oldbox

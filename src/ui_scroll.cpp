#include "ui_scroll.hpp"

#include <algorithm>

namespace oldbox {
namespace ui {

namespace {
// Thumb length for the given list: proportional to the visible fraction,
// never shorter than min_thumb.  Returns 0 when no scrollbar is needed.
float thumb_height(float track_h, int total_rows, int visible_rows, float min_thumb) {
    if (total_rows <= visible_rows || visible_rows <= 0 || track_h <= 0.0f) return 0.0f;
    return std::max(min_thumb, track_h * float(visible_rows) / float(total_rows));
}
} // namespace

ScrollThumb scroll_thumb(float track_y, float track_h, int total_rows, int visible_rows,
                         int scroll_rows, float min_thumb) {
    const float thumb_h = thumb_height(track_h, total_rows, visible_rows, min_thumb);
    if (thumb_h <= 0.0f) return ScrollThumb{};
    const float travel = track_h - thumb_h;
    const int max_scroll = total_rows - visible_rows;
    const float clamped = std::clamp(float(scroll_rows), 0.0f, float(max_scroll));
    return ScrollThumb{track_y + travel * clamped / float(max_scroll), thumb_h};
}

int scroll_rows_for_track_y(float track_y, float track_h, int total_rows, int visible_rows,
                            float py, float min_thumb) {
    const float thumb_h = thumb_height(track_h, total_rows, visible_rows, min_thumb);
    if (thumb_h <= 0.0f) return 0;
    const float travel = track_h - thumb_h;
    if (travel <= 0.0f) return 0;
    const int max_scroll = total_rows - visible_rows;
    // Centre the thumb on the pointer, clamped so the thumb stays inside the
    // track even when the press lands above or below it.
    const float centre = std::clamp(py - track_y - thumb_h * 0.5f, 0.0f, travel);
    const int rows = int(centre / travel * float(max_scroll) + 0.5f);
    return std::clamp(rows, 0, max_scroll);
}

} // namespace ui
} // namespace oldbox

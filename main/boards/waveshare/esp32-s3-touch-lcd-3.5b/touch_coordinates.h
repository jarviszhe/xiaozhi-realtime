#pragma once

#include <cstdint>

namespace waveshare_touch {
constexpr int kWidth = 480;
constexpr int kHeight = 320;

// Inverse of this board's LCD flush: panel_x = 319 - ui_y, panel_y = ui_x.
// The controller reports native portrait coordinates (320 x 480). Validate
// before subtracting so a bad sample cannot wrap a uint16_t off-screen.
inline bool Map(int raw_x, int raw_y, int& x, int& y) {
    if (raw_x < 0 || raw_x >= kHeight || raw_y < 0 || raw_y >= kWidth)
        return false;
    x = raw_y;
    y = kHeight - 1 - raw_x;
    return true;
}
}  // namespace waveshare_touch

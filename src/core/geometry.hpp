#pragma once

// Coordinates. The core works in one system: points, origin at the top left of
// the main display, y growing down, as the Accessibility API reports windows.
// AppKit's screens count y up from the bottom left; they are converted here.

#include "core/model.hpp"

namespace ssg {

// Converts a rectangle in AppKit's coordinates (origin at the bottom left of
// the main display, y up) to ssg's, given the main display's height.
constexpr Rect from_appkit(Rect r, double main_height) {
  return {r.x, main_height - (r.y + r.h), r.w, r.h};
}

}  // namespace ssg

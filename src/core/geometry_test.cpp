#include "core/geometry.hpp"

#include <doctest/doctest.h>

using namespace ssg;

TEST_CASE("AppKit rectangles flip to top-left coordinates") {
  // The main display, 1728 x 1117: the same rectangle in both systems.
  CHECK(from_appkit({0, 0, 1728, 1117}, 1117) == Rect{0, 0, 1728, 1117});
  // Its usable area, under a 33-point menu bar: AppKit starts it at the bottom.
  CHECK(from_appkit({0, 0, 1728, 1084}, 1117) == Rect{0, 33, 1728, 1084});
  // A display above the main one has negative y; one to the right keeps x.
  CHECK(from_appkit({0, 1117, 2560, 1440}, 1117) == Rect{0, -1440, 2560, 1440});
  CHECK(from_appkit({1728, 0, 1920, 1080}, 1117) == Rect{1728, 37, 1920, 1080});
}

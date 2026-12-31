#include "core/highlight.hpp"

#include <doctest/doctest.h>

#include <limits>

using namespace ssg;

TEST_CASE("the outline follows observed focus across windows, monitors and Desktops") {
  State s;
  s.caps.accessibility = true;
  s.apps.push_back({2, {"app", ""}});
  s.front = 2;
  s.focused[2] = 8;
  Screen main;
  main.frame = {0, 0, 1200, 900};
  main.space = 1;
  Screen upper;
  upper.frame = {-700, -700, 1000, 700};
  upper.space = 2;
  s.screens = {main, upper};
  Window w;
  w.pid = 2;
  w.id = 8;
  w.generation = 3;
  w.space = 1;
  w.frame = {20, 60, 640, 440};
  s.windows.push_back(w);
  auto target = [&] { return highlight_target(s, {}); };
  REQUIRE(target() == HighlightTarget{8, 3, {20, 400, 640, 440}, {}});
  SUBCASE("focus and frame changes") {
    ++w.id;
    w.frame = {-500, -700, 400, 300};
    w.space = 2;
    s.windows.push_back(w);
    s.focused[2] = 9;
    CHECK(target() == HighlightTarget{9, 3, {-500, 1300, 400, 300}, {}});
    s.windows.back().frame = {-500, -650, 350, 330};
    CHECK(target() == HighlightTarget{9, 3, {-500, 1220, 350, 330}, {}});
    s.screens.back().space = 3;
    CHECK_FALSE(target());
    s.screens.back().space = 0;
    CHECK(target());
    return;
  }
  SUBCASE("no grant") {
    s.caps.accessibility = false;
  }
  SUBCASE("no frontmost app") {
    s.front.reset();
  }
  SUBCASE("no focused window") {
    s.focused.clear();
  }
  SUBCASE("closed") {
    s.windows.clear();
  }
  SUBCASE("hidden") {
    s.apps.front().hidden = true;
  }
  SUBCASE("reused id") {
    s.windows.front().pid = 3;
  }
  SUBCASE("dialog") {
    s.windows.front().standard = false;
  }
  SUBCASE("full screen") {
    s.windows.front().fullscreen = true;
  }
  SUBCASE("minimized") {
    s.windows.front().minimized = true;
  }
  SUBCASE("screens unavailable") {
    s.screens.clear();
  }
  SUBCASE("wrong Desktop") {
    s.windows.front().space = 2;
  }
  SUBCASE("oversized window") {
    s.windows.front().frame.w = 1000000;
  }
  SUBCASE("offscreen") {
    s.windows.front().frame.y = 910;
  }
  SUBCASE("invalid frame") {
    s.windows.front().frame.w = std::numeric_limits<double>::infinity();
  }
  SUBCASE("empty frame") {
    s.windows.front().frame.h = 0;
  }
  CHECK_FALSE(target());
}

TEST_CASE("keyboard traffic and background inventories leave the outline alone") {
  State s;
  s.front = 2;
  CHECK_FALSE(may_change_highlight(s, KeyDown{}));
  CHECK_FALSE(may_change_highlight(s, PointerChanged{}));
  CHECK_FALSE(may_change_highlight(s, WindowsListed{3, {}, {}, {}}));
  CHECK_FALSE(may_change_highlight(s, WindowFocused{3, 1}));
  CHECK(may_change_highlight(s, WindowsListed{2, {}, {}, {}}));
  CHECK(may_change_highlight(s, WindowFocused{2, 0}));
  CHECK(may_change_highlight(s, ScreensChanged{}));
  CHECK(may_change_highlight(s, ConfigLoaded{}));
  s.front.reset();
  CHECK(may_change_highlight(s, AppTerminated{2}));
}

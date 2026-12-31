#include "daemon/desktop.hpp"

#include <doctest/doctest.h>

using namespace ssg;

namespace {
State desktop() {
  State s;
  s.caps.accessibility = s.caps.event_tap = s.caps.under_launchd = true;
  s.config.loaded = true;
  s.screens = {{1, "Main", {0, 0, 1440, 900}, {0, 30, 1440, 870}, 1},
               {42, "Left", {-1200, 0, 1200, 800}, {-1200, 30, 1200, 770}, 2}};
  s.apps = {{7, {"org.example", ""}}};
  s.front = 7;
  s.focused[7] = 100;
  s.windows = {{100, 7, "Example", {-1100, 50, 400, 400}}};
  return s;
}
}  // namespace

TEST_CASE("desktop menu shows the active display and layout without enabling blocked actions") {
  State s = desktop();
  config::TileStatus tiles{"bsp", 1, true, false, 42};
  auto status = [&] { return menu_state(s, s.caps, &tiles, false); };
  CHECK(status().desktop == "Left  ·  Split  ·  1 window");
  CHECK(status().notice.empty());
  CHECK(status().undo);
  CHECK_FALSE(status().redo);
  CHECK(status().inspect);
  CHECK_FALSE(status().foreground);
  // A detached terminal child may be reparented to launchd.
  s.caps.permission_owner = "Terminal (com.apple.Terminal)";
  CHECK(status().foreground);
  s.caps.permission_owner = "ssg";
  CHECK_FALSE(status().foreground);
  tiles.managed = 2;
  CHECK(status().desktop.ends_with("2 windows"));
  CHECK_FALSE(menu_state(s, s.caps, &tiles, true).editable);
  CHECK_FALSE(menu_state(s, s.caps, &tiles, true).inspect);
  CHECK(menu_state(s, s.caps, nullptr, false).layout.empty());
  s.paused = true;
  CHECK(status().notice == "Paused");
  CHECK_FALSE(status().editable);
  CHECK_FALSE(status().undo);
  CHECK(status().inspect);
  s.caps.accessibility = false;
  CHECK_FALSE(status().inspect);
  CHECK(status().notice == "Accessibility required");
  CHECK(status().layout.empty());
}

TEST_CASE("focused lookup can inspect ignored dialogs but never a stale owner") {
  State s = desktop();
  s.windows.front().standard = false;
  REQUIRE(focused_window(s));
  s.apps.front().hidden = true;
  CHECK_FALSE(focused_window(s));
  s.apps.front().hidden = false;
  s.windows.front().pid = 8;
  CHECK_FALSE(focused_window(s));
  s.front.reset();
  CHECK_FALSE(focused_window(s));
}

TEST_CASE("inspection explains a policy, including an overriding state or missing tiler") {
  State s = desktop();
  config::World world;
  world.read(s);
  auto inspect = [&](std::string_view policy) { return inspection(s.windows.front(), world, policy); };
  const auto rule = inspect(R"({"id":100,"mode":"float","reason":"rule","layout":"bsp","rule":3,"group":[3,4]})");
  CHECK(rule.bundle == "org.example");
  CHECK(rule.display == "Left");
  CHECK(rule.decision == "Floating");
  CHECK(rule.reason == "Rule 3 was the first match.");
  CHECK(describe_policy(R"({"mode":"float","reason":"rule","rule":3,"layout":"bsp"})") ==
        "Floating  ·  Split\nRule 3 was the first match.");
  CHECK(rule.layout == "Split");
  CHECK(rule.group_size == 2);
  CHECK(inspect(R"({"mode":"ignore","reason":"nonstandard"})").decision == "Ignored");
  CHECK(inspect(R"({"mode":"tile","reason":"standard","display":1})").display == "Main");
  const auto hidden = inspect(R"({"mode":"suspended","reason":"hidden","rule":1})");
  CHECK(hidden.reason.contains("hidden"));
  CHECK(hidden.reason.contains("Rule 1"));
  CHECK(inspect("null").decision == "Unmanaged");
  CHECK(inspect("{bad").decision == "Unmanaged");
}

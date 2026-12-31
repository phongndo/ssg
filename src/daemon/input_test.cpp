#include "daemon/input.hpp"

#include <doctest/doctest.h>

using namespace ssg;
using namespace std::chrono_literals;

TEST_CASE("tap recovery backs off, coalesces failures, and invalidates superseded timers") {
  TapRetry retry;
  const auto a = retry.failed(1s);
  REQUIRE(a);
  CHECK(a->at == 1500ms);
  CHECK_FALSE(retry.failed(1010ms));
  retry.reset();
  const auto b = retry.failed(3s);
  REQUIRE(b);
  CHECK(b->at == 3500ms);
  CHECK_FALSE(retry.take(a->ticket));
  CHECK(retry.take(b->ticket));
  CHECK_FALSE(retry.take(b->ticket));
  for (auto delay : {1s, 2s, 4s, 8s, 16s, 30s, 30s, 30s}) {
    const auto next = retry.failed(20s);
    REQUIRE(next);
    CHECK(next->at == 20s + delay);
    CHECK(retry.take(next->ticket));
  }
  retry.reset();
  CHECK(retry.failed(0ns)->at == 500ms);
}

TEST_CASE("a drag preview requires a translation within resize tolerance") {
  Rect home{0, 0, 400, 300};
  CHECK_FALSE(translating(home, home));
  CHECK_FALSE(translating({1, 2, 400, 300}, home));
  CHECK(translating({4, 2, 402, 298}, home));
  CHECK_FALSE(translating({4, 2, 403, 300}, home));
  CHECK_FALSE(translating({4, 2, 400, 297}, home));
}

TEST_CASE("white drop preview uses the source-first hit order and current window lifetimes") {
  State s;
  s.pointer_down = true;
  s.caps.accessibility = true;
  s.screens = {{1, "Main", {0, 0, 1440, 900}, {0, 30, 1440, 870}, 1},
               {2, "Left", {-1200, 0, 1200, 800}, {-1200, 30, 1200, 770}, 2}};
  Window source{7, 41, "source", {-850, 50, 600, 700}};
  source.space = 2;
  source.generation = 12;
  Window dest{8, 42, "target", {-600, 30, 590, 700}};
  dest.space = 2;
  dest.generation = 15;
  s.windows = {source, dest};
  s.homes[source.id] = {-1200, 30, 600, 700};
  DragPreview preview;
  preview.source = source.id;
  preview.generation = source.generation;
  const config::DropZone a{source.id, s.homes.at(source.id), source.generation};
  const config::DropZone b{dest.id, dest.frame, dest.generation};
  CHECK_FALSE(preview.prepare(s.screens, {b, a}));
  REQUIRE(preview.prepare(s.screens, {a, b}));
  CHECK_FALSE(preview.target(s, -601, 40));
  CHECK_FALSE(preview.target(s, -10, 100));
  CHECK_FALSE(preview.target(s, -599, 730));
  CHECK_FALSE(preview.target(s, 20, 200));
  CHECK(preview.target(s, -600, 30) == HighlightTarget{8, 15, {-600, 170, 590, 700}, {0xffffff, 2, 12}});
  SUBCASE("when constraints move the split, hit testing uses the current tile and the outline shows the landing") {
    auto adjusted = b;
    adjusted.landing = Rect{-760, 30, 750, 700};
    REQUIRE(preview.prepare(s.screens, {a, adjusted}));
    CHECK_FALSE(preview.target(s, -620, 50));
    CHECK(preview.target(s, -550, 50) == HighlightTarget{8, 15, {-760, 170, 750, 700}, {}});
    return;
  }
  SUBCASE("reused target") {
    ++s.windows.back().generation;
  }
  SUBCASE("reused source") {
    ++s.windows.front().generation;
  }
  SUBCASE("now resizing") {
    s.windows.front().frame.h -= 3;
  }
  SUBCASE("crossed display") {
    s.windows.front().frame.x = -100;
  }
  SUBCASE("off Space") {
    s.screens.back().space = 99;
  }
  SUBCASE("release") {
    s.pointer_down = false;
  }
  SUBCASE("pause") {
    s.paused = true;
  }
  SUBCASE("access removed") {
    s.caps.accessibility = false;
  }
  CHECK_FALSE(preview.target(s, -400, 100));
}

TEST_CASE("deferred hooks see only surviving generations and never replay a key") {
  State s;
  s.windows = {{11, 9, "old", {}}, {12, 9, "existing", {}}, {13, 9, "closing", {}}};
  for (auto& w : s.windows) w.generation = w.id;
  DeferredHooks delayed;
  const LuaFunction fn{1, 4};
  CHECK(delayed.keep(s, CallLua{fn, std::nullopt}));
  for (WindowId id : {11u, 12u, 13u}) REQUIRE(delayed.keep(s, CallLua{fn, id}));
  REQUIRE(delayed.keep(s, CallLua{fn, std::nullopt, Gone{s.windows.back(), {}, {}}}));
  s.windows.pop_back();
  ++s.windows.front().generation;
  std::vector<Effect> ready;
  delayed.flush(s, ready);
  REQUIRE(ready.size() == 2);
  CHECK(std::get<CallLua>(ready[0]).window == 12);
  CHECK(std::get<CallLua>(ready[1]).gone->window.title == "closing");
  delayed.flush(s, ready);
  CHECK(ready.size() == 2);
  REQUIRE(delayed.keep(s, CallLua{fn, 11}));
  delayed.clear();  // e.g. a config reload
  delayed.flush(s, ready);
  CHECK(ready.size() == 2);
  // A second Space gesture can interrupt the first on its last sample.
  const LuaFunction screen{1, 8};
  s.hooks.push_back({std::string(kScreenChanged), screen, "test"});
  CHECK(delayed.keep(s, CallLua{fn, std::nullopt}));
  CHECK(delayed.keep(s, CallLua{screen, std::nullopt}));
  delayed.flush(s, ready);
  REQUIRE(ready.size() == 3);
  CHECK(std::get<CallLua>(ready.back()).function == screen);
}

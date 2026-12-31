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

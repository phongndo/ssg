#include "daemon/lua_snapshots.hpp"

#include <doctest/doctest.h>

using namespace ssg;

TEST_CASE("a stalled Lua queue bounds event snapshots and releases capacity after the last hook finishes") {
  LuaSnapshots snapshots;
  std::vector<std::shared_ptr<const config::World>> jobs;
  std::size_t copies = 0;
  auto read = [&] {
    ++copies;
    return config::World{};
  };
  for (std::size_t n = 0; n < LuaSnapshots::capacity; ++n) {
    auto world = snapshots.capture(read);
    REQUIRE(world);
    jobs.push_back(world);
    jobs.push_back(world);  // two hooks for this event
  }
  jobs.pop_back();
  CHECK_FALSE(snapshots.capture(read));
  CHECK(copies == LuaSnapshots::capacity);
  jobs.pop_back();
  CHECK(snapshots.capture(read));
  CHECK(copies == LuaSnapshots::capacity + 1);
}

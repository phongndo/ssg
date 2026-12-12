#include "daemon/lua_snapshots.hpp"

#include <doctest/doctest.h>

#include <atomic>
#include <thread>

using namespace ssg;

TEST_CASE("a stalled Lua queue bounds event snapshots and releases capacity after the last hook finishes") {
  LuaSnapshots snapshots;
  std::vector<std::shared_ptr<const config::World>> jobs;
  std::size_t copies = 0;
  auto read = [&](config::World&) { ++copies; };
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

TEST_CASE("Lua snapshots stay isolated through reuse, cross-thread release and shutdown") {
  std::shared_ptr<const config::World> retained;
  {
    LuaSnapshots snapshots;
    State state;
    auto capture = [&] { return snapshots.capture([&](config::World& w) { w.read(state); }); };
    state.front = 1;
    state.apps = {{1, {"org.example.one", "/Applications/One.app"}}};
    state.windows = {{42, 1, "first", {1, 2, 3, 4}}};
    state.homes[42] = state.windows[0].frame;
    state.focused[1] = 42;
    state.screens = {{1, "main", {}, {}}};
    state.pointer_x = 50;
    state.pointer_y = 60;
    state.store["layout"] = "old";
    retained = capture();
    REQUIRE(retained);
    state.store["layout"] = "new";
    state.windows[0].title = "second";
    auto second = capture();
    REQUIRE(second);
    CHECK(second->windows.at(0).title == "second");
    CHECK(second->store.at("layout") == "new");
    std::thread release([job = std::move(second)]() mutable { job.reset(); });
    release.join();
    state = State{};
    auto empty = capture();
    REQUIRE(empty);
    CHECK_FALSE(empty->front);
    CHECK(empty->apps.empty());
    CHECK(empty->windows.empty());
    CHECK(empty->focused.empty());
    CHECK(empty->screens.empty());
    CHECK(empty->homes.empty());
    CHECK(empty->pointer_x == 0);
    CHECK(empty->pointer_y == 0);
    CHECK(empty->store.empty());
  }
  CHECK(retained->windows.at(0).title == "first");
  CHECK(retained->store.at("layout") == "old");
  CHECK(retained->pointer_x == 50);
  CHECK(retained->pointer_y == 60);
}

TEST_CASE("the Lua worker can read and release one snapshot while the main thread captures the next") {
  LuaSnapshots snapshots;
  std::shared_ptr<const config::World> job;
  // Synchronize just the handoff. Reading and releasing the snapshot
  // must be safe while the producer is already capturing the next one.
  std::atomic<bool> ready = false;
  constexpr int count = 500;
  bool intact = true;
  std::thread worker([&] {
    for (int i = 0; i < count; ++i) {
      ready.wait(false);
      auto current = std::move(job);
      ready = false;
      ready.notify_one();
      if (!current || current->front != i || current->windows.size() != 1 ||
          current->windows.front().title != std::to_string(i))
        intact = false;
    }
  });
  State state;
  for (int i = 0; i < count; ++i) {
    state.front = i;
    state.windows = {{42, i, std::to_string(i), {}}};
    ready.wait(true);
    job = snapshots.capture([&](config::World& w) { w.read(state); });
    ready = true;
    ready.notify_one();
  }
  worker.join();
  CHECK(intact);
}

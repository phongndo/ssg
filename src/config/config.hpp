#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "core/model.hpp"

namespace ssg::config {

// $SSG_CONFIG, else $XDG_CONFIG_HOME/ssg/init.lua, else ~/.config/ssg/init.lua.
std::string default_path();

// examples/init.lua, embedded at build time.
extern const std::string_view kStarterConfig;

// What Lua reads through ssg.front(), ssg.apps(), ssg.windows(),
// ssg.focused() and ssg.screens(): ssg's view when the call began.
struct World {
  std::optional<Pid> front;
  std::vector<RunningApp> apps;  // most recently active first
  std::vector<Window> windows;
  FlatMap<Pid, WindowId> focused;
  std::vector<Screen> screens;
  FlatMap<WindowId, Rect> homes;
  double pointer_x = 0;  // where the left button last came up
  double pointer_y = 0;
  std::map<std::string, std::string> store = {};  // what store.set kept

  // Refresh a snapshot only while the caller has exclusive ownership.
  // Assignment lets the vectors and their strings reuse their storage.
  void read(const State& state) {
    front = state.front;
    apps = state.apps;
    windows = state.windows;
    focused = state.focused;
    screens = state.screens;
    homes = state.homes;
    pointer_x = state.pointer_x;
    pointer_y = state.pointer_y;
    store = state.store;
  }
};

// What a config sets up: its key bindings and its event hooks.
struct Config {
  std::vector<Binding> bindings;
  std::vector<Hook> hooks;
};

// The config's Lua. It owns the Lua state the config ran in, so functions the
// config binds to keys keep their upvalues and run later. Not thread-safe:
// the daemon uses it from one serial queue.
//
// The Lua API:
//   ssg.bind(chord, method [, params])  bind a key to a command
//   ssg.bind(chord, function)           bind a key to a Lua function
//   ssg.on("window.created", function)  call function(window) for each window
//                                       that opens while ssg runs
//   ssg.on("window.changed", function)  call function(window) when you have
//                                       dragged or resized it with the mouse
//   ssg.on("window.closed", function)   call function(window), as last seen,
//                                       when a window closes or its app quits
//   ssg.on("window.state", function)    call function(window) when it is
//                                       minimized or restored, enters or leaves
//                                       full screen, changes Desktop, or its
//                                       app hides or shows
//   ssg.on("screen.changed", function)  call function() when ssg.screens() changes
//   ssg.summon(app)                     bundle id, or a table from front()/apps();
//                                       { bundle_id = ..., launch = false } never launches
//   ssg.run(method [, params])          any command a key can run, e.g.
//                                       ssg.run("window.frame", { id = w.id, x = 0, y = 0, w = 800, h = 600 })
//   ssg.front()                         { bundle_id, path, pid } or nil
//   ssg.apps()                          running apps, most recently active first
//   ssg.windows()                       windows on screen, by app recency; each
//                                       has a home: where ssg last put it
//   ssg.focused()                       the front app's focused window, or nil
//   ssg.screens()                       { id, name, frame, visible, space }, main first
//   ssg.pointer()                       { x, y }: where the left button last came up
//   ssg.store(key)                      the string store.set kept, or nil;
//                                       ssg.run("store.set", { key = k, value = v })
//   ssg.version
class Runtime {
 public:
  Runtime();
  ~Runtime();
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;

  // Runs the config at `path` in a fresh Lua state and returns the bindings and
  // hooks it makes. A config loads whole or fails with a message naming the file and
  // line; on failure the config loaded before stays. A config that runs
  // longer than `limit` is stopped, so a stray loop cannot hang the daemon.
  std::expected<Config, std::string> load(const std::string& path, const World& world = {},
                                          std::chrono::milliseconds limit = std::chrono::seconds(1));

  // Calls a function bound to a key or hook and returns the commands it
  // issued, in order. A window hook gets `window` as a table; if that
  // window is not in `world`, it has gone and nothing runs. A function from a
  // config that has since been replaced does nothing. A call that runs longer
  // than `limit` is stopped.
  std::expected<std::vector<Command>, std::string> call(
      LuaFunction function, const World& world, std::chrono::milliseconds limit = std::chrono::milliseconds(200),
      std::optional<WindowId> window = std::nullopt, const std::optional<Gone>& gone = std::nullopt);

 private:
  struct Lua;
  std::unique_ptr<Lua> lua_;
  std::uint64_t generation_ = 0;
};

}  // namespace ssg::config

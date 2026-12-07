#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/model.hpp"

namespace ssg::config {

// $SSG_CONFIG, else $XDG_CONFIG_HOME/ssg/init.lua, else ~/.config/ssg/init.lua.
std::string default_path();

// What Lua reads through ssg.front(), ssg.apps(), ssg.windows(),
// ssg.focused() and ssg.screens(): ssg's view when the call began.
struct World {
  std::optional<Pid> front;
  std::vector<RunningApp> apps;  // most recently active first
  std::vector<Window> windows;
  std::map<Pid, WindowId> focused;
  std::vector<Screen> screens;
};

// The config's Lua. It owns the Lua state the config ran in, so functions the
// config binds to keys keep their upvalues and run later. Not thread-safe:
// the daemon uses it from one serial queue.
//
// The Lua API:
//   ssg.bind(chord, method [, params])  bind a key to a command
//   ssg.bind(chord, function)           bind a key to a Lua function
//   ssg.summon(app)                     bundle id, or a table from front()/apps()
//   ssg.front()                         { bundle_id, path, pid } or nil
//   ssg.apps()                          running apps, most recently active first
//   ssg.windows()                       windows on screen, by app recency
//   ssg.focused()                       the front app's focused window, or nil
//   ssg.screens()                       { id, name, frame, visible }, main first
//   ssg.version
class Runtime {
 public:
  Runtime();
  ~Runtime();
  Runtime(const Runtime&) = delete;
  Runtime& operator=(const Runtime&) = delete;

  // Runs the config at `path` in a fresh Lua state and returns the bindings it
  // makes. A config loads whole or fails with a message naming the file and
  // line; on failure the config loaded before stays. A config that runs
  // longer than `limit` is stopped, so a stray loop cannot hang the daemon.
  std::expected<std::vector<Binding>, std::string> load(const std::string& path, const World& world = {},
                                                        std::chrono::milliseconds limit = std::chrono::seconds(1));

  // Calls a function bound to a key and returns the commands it issued, in
  // order. A function from a config that has since been replaced does
  // nothing. A call that runs longer than `limit` is stopped.
  std::expected<std::vector<Command>, std::string> call(
      LuaFunction function, const World& world, std::chrono::milliseconds limit = std::chrono::milliseconds(200));

 private:
  struct Lua;
  std::unique_ptr<Lua> lua_;
  std::uint64_t generation_ = 0;
};

}  // namespace ssg::config

#pragma once

#include <chrono>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/highlight.hpp"
#include "core/model.hpp"

namespace ssg::config {

// $SSG_CONFIG, else $XDG_CONFIG_HOME/ssg/init.lua, else ~/.config/ssg/init.lua.
std::string default_path();

// examples/init.lua, embedded at build time.
extern const std::string_view kStarterConfig;

using Lifetimes = std::vector<std::pair<WindowId, std::uint64_t>>;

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
  StringStore store = {};    // what store.set kept
  Lifetimes elsewhere = {};  // populated only for pause and reconciliation

  // Refresh a snapshot only while the caller has exclusive ownership.
  // Assignment lets the vectors and their strings reuse their storage.
  void read(const State& state) {
    elsewhere.clear();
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

  // A missing window is not closed just because its Desktop isn't showing.
  void read_for_reconcile(const State& state) {
    read(state);
    elsewhere.reserve(state.elsewhere.size());
    for (const auto& [id, window] : state.elsewhere) elsewhere.emplace_back(id, window.generation);
  }
};

// Pause only needs identity, including off-Desktop windows. The main
// queue retains this small snapshot until it accepts the resume commands.
Lifetimes lifetimes(const State& state);
Lifetimes lifetimes(const World& world);

// A successful reload replaces all settings together.
struct Config {
  std::vector<Binding> bindings;
  std::vector<Hook> hooks;
  std::optional<HighlightStyle> highlight;
};

// The config's Lua. It owns the Lua state the config ran in, so functions the
// config binds to keys keep their upvalues and run later. Not thread-safe:
// the daemon uses it from one serial queue.
//
// The Lua API:
//   ssg.highlight(true)                 outline the focused window, off by default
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
// Only repeated invocations of the same hook in one reducer step may
// coalesce layout work. Other hooks must observe normal command ordering.
std::size_t batch_size(std::span<const Effect> effects);

struct Batch {
  std::uint64_t id = 0;
  std::size_t index = 0;
  std::size_t count = 0;
};

struct TileStatus {
  std::string layout;
  std::size_t managed = 0;
  bool can_undo = false;
  bool can_redo = false;
  std::uint32_t display = 0;
};

struct DropZone {
  WindowId id;
  Rect frame;  // hit-test the current tile, before the swap
  std::uint64_t generation = 0;
  std::optional<Rect> landing = std::nullopt;  // when the source will land elsewhere
};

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
      std::optional<WindowId> window = std::nullopt, const std::optional<Gone>& gone = std::nullopt, Batch batch = {});

  // The optional layout projection is obtained on the same queue as hooks.
  std::expected<std::string, std::string> explain(WindowId id, const World& world);

  // Compute once per confirmed drag. Test zones in order. The source zone
  // comes first to reject drops on the dragged window and its group.
  std::expected<std::vector<DropZone>, std::string> drop_zones(WindowId id, const World& world);
  std::expected<std::optional<TileStatus>, std::string> tile_status(const World& world);
  std::expected<std::vector<Command>, std::string> tile_action(std::string_view action, const World& world);

  // The caller supplies the pause baseline explicitly. An ordinary
  // Desktop switch has none. Lua never carries it over to a later switch.
  std::expected<std::vector<Command>, std::string> reconcile(const World& world, const Lifetimes* before = nullptr);

 private:
  struct Lua;
  std::unique_ptr<Lua> lua_;
  std::uint64_t generation_ = 0;
};

}  // namespace ssg::config

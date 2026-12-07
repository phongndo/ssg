#include "config/config.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
// Lua is compiled as C++ (see CMakeLists.txt), so its headers are included
// without extern "C".
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>

#include <memory>
#include <utility>

#include "core/text.hpp"
#include "proto/proto.hpp"

namespace ssg::config {

extern const std::string_view kTileLua;  // lua/ssg/tile.lua, embedded at build time
namespace {

// Lua is built as C++, so its errors unwind as exceptions and destructors
// run. Functions Lua calls still finish their C++ work before raising an
// error, so they stay correct against a Lua built as C.

// Registry keys.
constexpr const char* kSessionKey = "ssg.session";
constexpr const char* kFunctionsKey = "ssg.functions";  // functions bound to keys, by LuaFunction::index

// A function bound to a key may issue at most this many commands per call.
constexpr std::size_t kMaxCommands = 256;  // a layout sets one frame per window

// One config's Lua state and what the functions ssg gives it need. Lua finds
// it through an upvalue, or the registry in the hook.
struct Session {
  std::uint64_t generation = 0;
  const World* world = nullptr;  // set while Lua runs
  // While the config loads: the bindings it makes.
  bool loading = false;
  std::vector<Binding> bindings;
  std::vector<Hook> hooks;
  // While a bound function runs: the commands it issues.
  std::vector<Command>* commands = nullptr;
  // While Lua runs: when to stop it, and what to say.
  bool timed = false;
  std::chrono::steady_clock::time_point deadline;
  std::string overtime;
  // Last, so the state closes first: finalizers that call into ssg still
  // find the members above.
  std::unique_ptr<lua_State, decltype(&lua_close)> state{nullptr, &lua_close};

  ~Session() { state.reset(); }
};

Session& session(lua_State* L) {
  return *static_cast<Session*>(lua_touserdata(L, lua_upvalueindex(1)));
}

// Raises a Lua error with the caller's position, or returns 0 when `err` is
// empty. Call it after any C++ objects are gone.
int finish(lua_State* L, const std::string& err) {
  if (err.empty()) return 0;
  luaL_where(L, 1);
  lua_pushlstring(L, err.data(), err.size());
  lua_concat(L, 2);
  return lua_error(L);
}

std::string quote(std::string_view text) {
  std::string out = "\"";
  for (char c : text) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\t': out += "\\t"; break;
      case '\r': out += "\\r"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          out += std::format("\\u{:04x}", c);
        } else {
          out += c;
        }
    }
  }
  return out + "\"";
}

// Writes the Lua value at `index` as JSON, or returns why it cannot.
std::string to_json(lua_State* L, int index, std::string& out, int depth = 0) {
  index = lua_absindex(L, index);
  switch (lua_type(L, index)) {
    case LUA_TNIL: out += "null"; return {};
    case LUA_TBOOLEAN: out += lua_toboolean(L, index) ? "true" : "false"; return {};
    case LUA_TNUMBER:
      if (lua_isinteger(L, index)) {
        out += std::to_string(lua_tointeger(L, index));
      } else {
        double value = lua_tonumber(L, index);
        if (!std::isfinite(value)) return "numbers must be finite";
        out += std::format("{}", value);
      }
      return {};
    case LUA_TSTRING: {
      std::size_t len = 0;
      const char* text = lua_tolstring(L, index, &len);
      out += quote({text, len});
      return {};
    }
    case LUA_TTABLE: {
      if (depth > 16) return "tables nest too deeply";
      // Each level pushes a key and a value; Lua promises only a few free slots.
      if (!lua_checkstack(L, 3)) return "tables nest too deeply";
      lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, index));
      if (n > 0) {
        out += '[';
        for (lua_Integer i = 1; i <= n; ++i) {
          if (i > 1) out += ',';
          lua_rawgeti(L, index, i);
          std::string err = to_json(L, -1, out, depth + 1);
          lua_pop(L, 1);
          if (!err.empty()) return err;
        }
        out += ']';
        return {};
      }
      out += '{';
      bool first = true;
      lua_pushnil(L);
      while (lua_next(L, index) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING) {
          lua_pop(L, 2);
          return "table keys must be strings";
        }
        if (!first) out += ',';
        first = false;
        out += quote(lua_tostring(L, -2));
        out += ':';
        std::string err = to_json(L, -1, out, depth + 1);
        lua_pop(L, 1);
        if (!err.empty()) {
          lua_pop(L, 1);
          return err;
        }
      }
      out += '}';
      return {};
    }
    default: return std::format("a {} cannot be a parameter", luaL_typename(L, index));
  }
}

std::string where(lua_State* L) {
  lua_Debug ar{};
  if (lua_getstack(L, 1, &ar) && lua_getinfo(L, "Sl", &ar) && ar.currentline > 0) {
    return std::format("{}:{}", std::filesystem::path(ar.short_src).filename().string(), ar.currentline);
  }
  return "?";
}

// Keeps the function at `index` in the registry, for calls after the config
// has loaded.
LuaFunction keep_function(lua_State* L, Session& s, int index) {
  lua_getfield(L, LUA_REGISTRYINDEX, kFunctionsKey);
  auto slot = static_cast<std::uint32_t>(lua_rawlen(L, -1) + 1);
  lua_pushvalue(L, index);
  lua_rawseti(L, -2, slot);
  lua_pop(L, 1);
  return LuaFunction{s.generation, slot};
}

// ssg.on(event, function): "window.created", "window.closed", "window.state"
// or "window.changed".
std::string on(lua_State* L, Session& s) {
  if (!s.loading) return "ssg.on works only while the config loads, at its top level";
  std::string_view event = lua_type(L, 1) == LUA_TSTRING ? lua_tostring(L, 1) : "";
  if (event != kWindowCreated && event != kWindowChanged && event != kWindowClosed && event != kWindowState) {
    return std::format("ssg.on needs an event first: \"{}\", \"{}\", \"{}\" or \"{}\"", kWindowCreated, kWindowClosed,
                       kWindowState, kWindowChanged);
  }
  if (lua_type(L, 2) != LUA_TFUNCTION) return "ssg.on needs a function second";
  s.hooks.push_back({std::string(event), keep_function(L, s, 2), where(L)});
  return {};
}

int l_on(lua_State* L) {
  return finish(L, on(L, session(L)));
}

// ssg.bind(chord, method [, params]) or ssg.bind(chord, function)
std::string bind(lua_State* L, Session& s) {
  if (!s.loading) return "ssg.bind works only while the config loads, at its top level";
  if (lua_type(L, 1) != LUA_TSTRING) return "ssg.bind needs a key chord such as \"alt-f\" first";
  int action = lua_type(L, 2);
  if (action != LUA_TSTRING && action != LUA_TFUNCTION) {
    return "ssg.bind needs a method name such as \"summon\", or a function, second";
  }
  int type = lua_type(L, 3);
  if (action == LUA_TFUNCTION && type != LUA_TNONE && type != LUA_TNIL) {
    return "ssg.bind takes no parameters with a function; the function has its own";
  }
  if (type != LUA_TNONE && type != LUA_TNIL && type != LUA_TTABLE) {
    return "ssg.bind takes its parameters as a table, such as { app = \"md.obsidian\" }";
  }

  auto chord = parse_chord(lua_tostring(L, 1));
  if (!chord) return chord.error();
  for (const auto& b : s.bindings) {
    if (b.chord == *chord) return std::format("{} is already bound at {}", format_chord(*chord), b.source);
  }

  if (action == LUA_TFUNCTION) {
    s.bindings.push_back({*chord, keep_function(L, s, 2), where(L)});
    return {};
  }

  std::string params = "{}";
  if (type == LUA_TTABLE) {
    params.clear();
    if (std::string err = to_json(L, 3, params); !err.empty()) return "parameters: " + err;
    if (params == "[]") params = "{}";
  }
  auto command = proto::parse_params(lua_tostring(L, 2), params);
  if (!command) return command.error().message;
  if (!keyable(*command)) return std::format("{} answers a client, so a key cannot run it", method_name(*command));
  s.bindings.push_back({*chord, std::move(*command), where(L)});
  return {};
}

int l_bind(lua_State* L) {
  return finish(L, bind(L, session(L)));
}

// Reads a string field of the table at `index`, or "" when it is missing.
std::string field(lua_State* L, int index, const char* name) {
  lua_getfield(L, index, name);
  std::string out;
  if (lua_type(L, -1) == LUA_TSTRING) {
    std::size_t len = 0;
    const char* text = lua_tolstring(L, -1, &len);
    out.assign(text, len);
  }
  lua_pop(L, 1);
  return out;
}

// Queues a command a key's function issued, up to kMaxCommands per call.
std::string issue(Session& s, Command command) {
  if (s.commands->size() >= kMaxCommands) {
    return std::format("a function bound to a key can issue at most {} commands", kMaxCommands);
  }
  s.commands->push_back(std::move(command));
  return {};
}

// ssg.summon(app): a bundle id, or a table with bundle_id (and path), such as
// ssg.front() returns. A table may say launch = false.
std::string summon(lua_State* L, Session& s) {
  if (!s.commands) return "ssg.summon runs inside a function bound to a key, not while the config loads";
  Summon command;
  if (lua_type(L, 1) == LUA_TSTRING) {
    std::size_t len = 0;
    const char* text = lua_tolstring(L, 1, &len);
    command.app.assign(text, len);
  } else if (lua_type(L, 1) == LUA_TTABLE) {
    command.app = field(L, 1, "bundle_id");
    command.path = field(L, 1, "path");
    lua_getfield(L, 1, "launch");
    if (lua_type(L, -1) == LUA_TBOOLEAN) command.launch = lua_toboolean(L, -1);
    lua_pop(L, 1);
  } else {
    return "ssg.summon needs a bundle id such as \"md.obsidian\", or an app from ssg.front() or ssg.apps()";
  }
  if (command.app.empty()) return "ssg.summon needs a bundle id such as \"md.obsidian\"";
  return issue(s, std::move(command));
}

int l_summon(lua_State* L) {
  return finish(L, summon(L, session(L)));
}

// ssg.run(method [, params]): any command a key could run, such as
// ssg.run("window.frame", { id = w.id, x = 0, y = 0, w = 800, h = 600 }).
std::string run(lua_State* L, Session& s) {
  if (!s.commands) return "ssg.run runs inside a function bound to a key, not while the config loads";
  if (lua_type(L, 1) != LUA_TSTRING) return "ssg.run needs a method name such as \"window.frame\"";
  std::string params = "{}";
  if (lua_type(L, 2) == LUA_TTABLE) {
    params.clear();
    if (std::string err = to_json(L, 2, params); !err.empty()) return "parameters: " + err;
    if (params == "[]") params = "{}";
  } else if (!lua_isnoneornil(L, 2)) {
    return "ssg.run's parameters are a table";
  }
  auto command = proto::parse_params(lua_tostring(L, 1), params);
  if (!command) return command.error().message;
  if (!keyable(*command)) return std::format("{} answers a client, so a function cannot run it", method_name(*command));
  return issue(s, std::move(*command));
}

int l_run(lua_State* L) {
  return finish(L, run(L, session(L)));
}

void push_app(lua_State* L, const RunningApp& app) {
  lua_createtable(L, 0, 3);
  lua_pushlstring(L, app.app.bundle_id.data(), app.app.bundle_id.size());
  lua_setfield(L, -2, "bundle_id");
  lua_pushlstring(L, app.app.path.data(), app.app.path.size());
  lua_setfield(L, -2, "path");
  lua_pushinteger(L, app.pid);
  lua_setfield(L, -2, "pid");
}

// ssg.front(): the front app, or nil.
int l_front(lua_State* L) {
  const World* world = session(L).world;
  if (world && world->front) {
    for (const auto& app : world->apps) {
      if (app.pid == *world->front) {
        push_app(L, app);
        return 1;
      }
    }
  }
  lua_pushnil(L);
  return 1;
}

// ssg.apps(): the running apps, most recently active first.
int l_apps(lua_State* L) {
  const World* world = session(L).world;
  std::size_t n = world ? world->apps.size() : 0;
  lua_createtable(L, static_cast<int>(n), 0);
  for (std::size_t i = 0; i < n; ++i) {
    push_app(L, world->apps[i]);
    lua_rawseti(L, -2, static_cast<lua_Integer>(i) + 1);
  }
  return 1;
}

void push_rect(lua_State* L, const Rect& r) {
  lua_createtable(L, 0, 4);
  for (auto [name, value] : {std::pair{"x", r.x}, std::pair{"y", r.y}, std::pair{"w", r.w}, std::pair{"h", r.h}}) {
    lua_pushnumber(L, value);
    lua_setfield(L, -2, name);
  }
}

void push_window(lua_State* L, const World& world, const Window& w) {
  lua_createtable(L, 0, 10);
  lua_pushinteger(L, w.id);
  lua_setfield(L, -2, "id");
  lua_pushinteger(L, w.pid);
  lua_setfield(L, -2, "pid");
  bool hidden = false;
  for (const auto& app : world.apps) {
    if (app.pid != w.pid) continue;
    lua_pushlstring(L, app.app.bundle_id.data(), app.app.bundle_id.size());
    lua_setfield(L, -2, "app");
    hidden = app.hidden;
  }
  lua_pushinteger(L, static_cast<lua_Integer>(w.space));
  lua_setfield(L, -2, "space");
  lua_pushlstring(L, w.title.data(), w.title.size());
  lua_setfield(L, -2, "title");
  push_rect(L, w.frame);
  lua_setfield(L, -2, "frame");
  if (auto home = world.homes.find(w.id); home != world.homes.end()) {
    push_rect(L, home->second);
    lua_setfield(L, -2, "home");
  }
  auto focused = world.focused.find(w.pid);
  for (auto [name, value] :
       {std::pair{"standard", w.standard}, std::pair{"minimized", w.minimized}, std::pair{"fullscreen", w.fullscreen},
        std::pair{"focused", focused != world.focused.end() && focused->second == w.id}, std::pair{"hidden", hidden}}) {
    lua_pushboolean(L, value);
    lua_setfield(L, -2, name);
  }
}

// ssg.windows(): windows on screen, the most recently active app's first.
int l_windows(lua_State* L) {
  const World* world = session(L).world;
  lua_newtable(L);
  if (!world) return 1;
  lua_Integer n = 0;
  for (const auto& app : world->apps) {
    for (const auto& w : world->windows) {
      if (w.pid != app.pid) continue;
      push_window(L, *world, w);
      lua_rawseti(L, -2, ++n);
    }
  }
  return 1;
}

// ssg.focused(): the front app's focused window, or nil.
int l_focused(lua_State* L) {
  const World* world = session(L).world;
  if (world && world->front) {
    if (auto it = world->focused.find(*world->front); it != world->focused.end()) {
      for (const auto& w : world->windows) {
        if (w.id != it->second) continue;
        push_window(L, *world, w);
        return 1;
      }
    }
  }
  lua_pushnil(L);
  return 1;
}

// ssg.screens(): the displays, the main one first.
int l_screens(lua_State* L) {
  const World* world = session(L).world;
  std::size_t n = world ? world->screens.size() : 0;
  lua_createtable(L, static_cast<int>(n), 0);
  for (std::size_t i = 0; i < n; ++i) {
    const Screen& s = world->screens[i];
    lua_createtable(L, 0, 4);
    lua_pushinteger(L, s.id);
    lua_setfield(L, -2, "id");
    lua_pushlstring(L, s.name.data(), s.name.size());
    lua_setfield(L, -2, "name");
    push_rect(L, s.frame);
    lua_setfield(L, -2, "frame");
    push_rect(L, s.visible);
    lua_setfield(L, -2, "visible");
    lua_pushinteger(L, static_cast<lua_Integer>(s.space));
    lua_setfield(L, -2, "space");
    lua_rawseti(L, -2, static_cast<lua_Integer>(i) + 1);
  }
  return 1;
}

// ssg.pointer(): { x, y }, where the left button last came up.
int l_pointer(lua_State* L) {
  const World* world = session(L).world;
  lua_createtable(L, 0, 2);
  lua_pushnumber(L, world ? world->pointer_x : 0);
  lua_setfield(L, -2, "x");
  lua_pushnumber(L, world ? world->pointer_y : 0);
  lua_setfield(L, -2, "y");
  return 1;
}

// ssg.store(key): the string store.set kept under key, or nil.
int l_store(lua_State* L) {
  const World* world = session(L).world;
  const char* key = luaL_checkstring(L, 1);
  if (world) {
    if (auto it = world->store.find(key); it != world->store.end()) {
      lua_pushlstring(L, it->second.data(), it->second.size());
      return 1;
    }
  }
  lua_pushnil(L);
  return 1;
}

void stop_slow_lua(lua_State* L, lua_Debug*) {
  lua_getfield(L, LUA_REGISTRYINDEX, kSessionKey);
  auto* s = static_cast<Session*>(lua_touserdata(L, -1));
  lua_pop(L, 1);
  if (s && s->timed && std::chrono::steady_clock::now() > s->deadline) {
    luaL_error(L, "%s", s->overtime.c_str());
  }
}

// Times Lua and shows it the world while it runs; forgets both after.
class Running {
 public:
  Running(Session& s, const World& world, std::chrono::milliseconds limit, std::string overtime) : s_(s) {
    s_.world = &world;
    s_.timed = true;
    s_.deadline = std::chrono::steady_clock::now() + limit;
    s_.overtime = std::move(overtime);
  }
  ~Running() {
    s_.world = nullptr;
    s_.timed = false;
  }
  Running(const Running&) = delete;
  Running& operator=(const Running&) = delete;

 private:
  Session& s_;
};

std::string pop_error(lua_State* L) {
  const char* message = lua_tostring(L, -1);
  std::string out = valid_utf8(message ? message : "Lua failed");
  lua_pop(L, 1);
  return out;
}

}  // namespace

std::string default_path() {
  if (const char* path = std::getenv("SSG_CONFIG"); path && *path) return path;
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) return std::format("{}/ssg/init.lua", xdg);
  const char* home = std::getenv("HOME");
  return std::format("{}/.config/ssg/init.lua", home ? home : "");
}

struct Runtime::Lua : Session {};

Runtime::Runtime() = default;
Runtime::~Runtime() = default;

std::expected<Config, std::string> Runtime::load(const std::string& path, const World& world,
                                                 std::chrono::milliseconds limit) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    return std::unexpected(std::format("{} does not exist; create it to bind keys", path));
  }

  auto next = std::make_unique<Lua>();
  next->generation = generation_ + 1;
  next->state.reset(luaL_newstate());
  if (!next->state) return std::unexpected(std::string("Lua could not start"));
  lua_State* L = next->state.get();
  luaL_openlibs(L);

  Session* s = next.get();
  lua_pushlightuserdata(L, s);
  lua_setfield(L, LUA_REGISTRYINDEX, kSessionKey);
  lua_newtable(L);
  lua_setfield(L, LUA_REGISTRYINDEX, kFunctionsKey);
  lua_sethook(L, &stop_slow_lua, LUA_MASKCOUNT, 10000);

  lua_newtable(L);
  for (auto [name, fn] :
       {std::pair{"bind", &l_bind}, std::pair{"on", &l_on}, std::pair{"summon", &l_summon}, std::pair{"run", &l_run},
        std::pair{"front", &l_front}, std::pair{"apps", &l_apps}, std::pair{"windows", &l_windows},
        std::pair{"focused", &l_focused}, std::pair{"screens", &l_screens}, std::pair{"pointer", &l_pointer},
        std::pair{"store", &l_store}}) {
    lua_pushlightuserdata(L, s);
    lua_pushcclosure(L, fn, 1);
    lua_setfield(L, -2, name);
  }
  lua_pushlstring(L, kVersion.data(), kVersion.size());
  lua_setfield(L, -2, "version");
  lua_setglobal(L, "ssg");

  // require("ssg.tile") gets the layouts that ship inside ssg, and require
  // finds a config's own modules beside it.
  lua_getglobal(L, "package");
  lua_getfield(L, -1, "preload");
  if (luaL_loadbufferx(L, kTileLua.data(), kTileLua.size(), "=ssg.tile", "t") == LUA_OK) {
    lua_setfield(L, -2, "ssg.tile");
  } else {
    lua_pop(L, 1);
  }
  lua_pop(L, 1);
  std::string dir = std::filesystem::path(path).parent_path().string();
  lua_getfield(L, -1, "path");
  std::string search = std::format("{0}/?.lua;{0}/?/init.lua;{1}", dir, lua_tostring(L, -1));
  lua_pop(L, 1);
  lua_pushlstring(L, search.data(), search.size());
  lua_setfield(L, -2, "path");
  lua_pop(L, 1);

  // Name the chunk by its file name: Lua shortens long paths to "...", and
  // doctor shows the full path anyway.
  std::ifstream file(path, std::ios::binary);
  std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  if (!file.good() && !file.eof()) return std::unexpected(std::format("cannot read {}", path));
  std::string chunk = "@" + std::filesystem::path(path).filename().string();

  s->loading = true;
  int status = LUA_OK;
  {
    Running running(*s, world, limit, "the config ran too long and was stopped; look for a loop that does not end");
    status = luaL_loadbufferx(L, source.data(), source.size(), chunk.c_str(), "t");
    if (status == LUA_OK) status = lua_pcall(L, 0, 0, 0);
  }
  s->loading = false;
  if (status != LUA_OK) return std::unexpected(pop_error(L));

  generation_ = next->generation;
  Config config{std::move(next->bindings), std::move(next->hooks)};
  next->bindings.clear();
  next->hooks.clear();
  lua_ = std::move(next);
  return config;
}

std::expected<std::vector<Command>, std::string> Runtime::call(LuaFunction function, const World& world,
                                                               std::chrono::milliseconds limit,
                                                               std::optional<WindowId> window,
                                                               const std::optional<Gone>& gone) {
  if (!lua_ || function.generation != lua_->generation) return {};
  // A window that has gone is read against what was known of it then: its
  // home and its app are no longer in `world`.
  World last_seen;
  if (gone) {
    if (gone->app) last_seen.apps = {*gone->app};
    if (gone->home) last_seen.homes = {{gone->window.id, *gone->home}};
  }
  const Window* about = gone ? &gone->window : nullptr;
  if (window && !gone) {
    auto it = std::ranges::find(world.windows, *window, &Window::id);
    if (it == world.windows.end()) return {};  // it closed before the call
    about = &*it;
  }
  lua_State* L = lua_->state.get();
  std::vector<Command> commands;
  int status = LUA_OK;
  {
    Running running(*lua_, world, limit,
                    std::format("a Lua function ran longer than {} ms and was stopped", limit.count()));
    lua_->commands = &commands;
    lua_getfield(L, LUA_REGISTRYINDEX, kFunctionsKey);
    lua_rawgeti(L, -1, function.index);
    lua_remove(L, -2);
    if (about) push_window(L, gone ? last_seen : world, *about);
    status = lua_pcall(L, about ? 1 : 0, 0, 0);
    lua_->commands = nullptr;
  }
  if (status != LUA_OK) return std::unexpected(pop_error(L));
  return commands;
}

}  // namespace ssg::config

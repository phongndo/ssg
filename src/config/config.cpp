#include "config/config.hpp"

#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
// Lua is compiled as C++ (see CMakeLists.txt), so its headers are included
// without extern "C". Internal table/GC headers are used to clone pre-built
// window/rect/screen template tables without hashing keys on every push.
#include <lauxlib.h>
#include <lgc.h>
#include <lmem.h>
#include <lobject.h>
#include <lstate.h>
#include <lstring.h>
#include <ltable.h>
#include <lua.h>
#include <lualib.h>

#include <cstring>
#include <memory>
#include <utility>

#include "core/plan.hpp"
#include "core/text.hpp"
#include "proto/proto.hpp"

namespace ssg::config {

extern const std::string_view kPlanLua;
extern const std::string_view kTileLua;  // lua/ssg/tile.lua, embedded at build time
namespace {

// Lua is built as C++, so its errors unwind as exceptions and destructors
// run. Functions Lua calls still finish their C++ work before raising an
// error, so they stay correct against a Lua built as C.

// Registry key tags for bound functions table and template tables.
constexpr char kFunctionsTag = 0;
constexpr char kTemplatesTag = 0;

struct RectTemplate {
  Table* table = nullptr;
  std::uint8_t x = 0, y = 0, w = 0, h = 0;
};

struct WindowTemplate {
  Table* table = nullptr;
  std::uint8_t id = 0, pid = 0, app = 0, space = 0, title = 0, frame = 0, home = 0;
  std::uint8_t standard = 0, minimized = 0, fullscreen = 0, focused = 0, hidden = 0;
  std::uint8_t generation = 0, subrole = 0, min_w = 0, min_h = 0, max_w = 0, max_h = 0;
};

struct ScreenTemplate {
  Table* table = nullptr;
  std::uint8_t id = 0, name = 0, frame = 0, visible = 0, space = 0, uuid = 0;
};

// A function bound to a key may issue at most this many commands per call.
// Leave room for a focus change and store.set after a full listing.
constexpr std::size_t kMaxLayoutWindows = 4 * kMaxWindowsPerApp;

// One config's Lua state and what the functions ssg gives it need. Stored in
// LUA_EXTRASPACE right before the lua_State pointer for O(1) access without
// registry or upvalue lookups.
struct Session {
  Batch batch;
  std::uint64_t generation = 0;
  const World* world = nullptr;  // set while Lua runs
  // Build once for large layouts. Small or single-window calls can scan
  // directly, without allocations or extra work on the main queue.
  using Location = std::pair<WindowId, std::size_t>;
  std::vector<Location> locations;
  std::uint64_t indexed_batch = 0;

  const Window* lookup(const World& view, WindowId id, bool many) {
    const auto& windows = view.windows;
    if (many && windows.size() >= 64 && locations.empty()) {
      locations.reserve(windows.size());
      for (std::size_t i = 0; i < windows.size(); ++i) locations.emplace_back(windows[i].id, i);
      std::ranges::sort(locations, {}, &Location::first);
    }
    if (!locations.empty()) {
      auto it = std::ranges::lower_bound(locations, id, {}, &Location::first);
      if (it != locations.end() && it->first == id && it->second < windows.size() && windows[it->second].id == id)
        return &windows[it->second];
    }
    auto it = std::ranges::find(windows, id, &Window::id);
    return it == windows.end() ? nullptr : &*it;
  }
  // Pre-built template tables (pinned in LUA_REGISTRYINDEX under kTemplatesTag)
  // for O(1) memcpy cloning of Rect, Window, and Screen tables.
  Table* functions_table = nullptr;
  RectTemplate rect_tmpl;
  WindowTemplate win_tmpl;
  ScreenTemplate screen_tmpl;
  // While the config loads: the bindings it makes.
  bool loading = false;
  std::vector<Binding> bindings;
  std::vector<Hook> hooks;
  std::optional<HighlightStyle> highlight;
  // While a bound function runs: the commands it issues.
  std::vector<Command>* commands = nullptr;
  // While Lua runs: when to stop it, and what to say (formatted lazily on overtime).
  bool timed = false;
  std::chrono::steady_clock::time_point deadline;
  std::chrono::milliseconds limit_ms{0};
  const char* overtime_literal = nullptr;
  // Last, so the state closes first: finalizers that call into ssg still
  // find the members above.
  std::unique_ptr<lua_State, decltype(&lua_close)> state{nullptr, &lua_close};

  ~Session() { state.reset(); }
};

Session& session(lua_State* L) {
  return **static_cast<Session**>(lua_getextraspace(L));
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
  lua_rawgetp(L, LUA_REGISTRYINDEX, &kFunctionsTag);
  auto slot = static_cast<std::uint32_t>(lua_rawlen(L, -1) + 1);
  lua_pushvalue(L, index);
  lua_rawseti(L, -2, slot);
  lua_pop(L, 1);
  return LuaFunction{s.generation, slot};
}

// Fast-path extraction of valid commands directly from a Lua table's hash nodes
// without serializing to JSON or invoking lua_next. Returns std::nullopt on any
// unrecognized key, wrong type or validation failure so the caller falls back
// to to_json + proto::parse_params and produces the exact same error message.
std::optional<Command> try_read_command_fast(lua_State* L, std::string_view method, int table_index) {
  Table* t = nullptr;
  if (table_index > 0) {
    StkId slot = L->ci->func.p + table_index;
    if (slot >= L->top.p || !ttistable(s2v(slot))) return std::nullopt;
    t = hvalue(s2v(slot));
    unsigned int asize = luaH_realasize(t);
    for (unsigned int i = 0; i < asize; ++i) {
      if (!isempty(&t->array[i])) return std::nullopt;
    }
  }

  auto read_u32 = [](const TValue* v, std::uint32_t& out) noexcept -> bool {
    if (!ttisinteger(v)) return false;
    lua_Integer iv = ivalue(v);
    if (iv < 0 || iv > std::numeric_limits<std::uint32_t>::max()) return false;
    out = static_cast<std::uint32_t>(iv);
    return true;
  };
  auto read_u64 = [](const TValue* v, std::uint64_t& out) noexcept {
    if (!ttisinteger(v) || ivalue(v) < 0) return false;
    out = static_cast<std::uint64_t>(ivalue(v));
    return true;
  };
  auto read_finite = [](const TValue* v, double& out) noexcept -> bool {
    double dv = 0;
    if (ttisinteger(v)) {
      dv = static_cast<double>(ivalue(v));
    } else if (ttisfloat(v)) {
      dv = fltvalue(v);
      if (!std::isfinite(dv)) return false;
    } else {
      return false;
    }
    out = dv;
    return true;
  };
  auto read_str = [](const TValue* v, std::string& out) -> bool {
    if (!ttisstring(v)) return false;
    const TString* ts = tsvalue(v);
    out.assign(getstr(ts), tsslen(ts));
    return true;
  };

  if (method == "window.frame") {
    if (!t) return std::nullopt;
    WindowFrame cmd;
    const std::size_t nsize = static_cast<std::size_t>(allocsizenode(t));
    for (std::size_t i = 0; i < nsize; ++i) {
      const Node* n = &t->node[i];
      const TValue* v = gval(n);
      if (isempty(v)) continue;
      if (!keyisshrstr(n)) return std::nullopt;
      const TString* ks = keystrval(n);
      std::string_view key(getstr(ks), ks->shrlen);
      bool ok = false;
      if (key == "id") {
        ok = read_u32(v, cmd.id);
      } else if (key == "generation") {
        ok = read_u64(v, cmd.generation);
      } else if (key == "x") {
        ok = read_finite(v, cmd.x);
      } else if (key == "y") {
        ok = read_finite(v, cmd.y);
      } else if (key == "w") {
        ok = read_finite(v, cmd.w);
      } else if (key == "h") {
        ok = read_finite(v, cmd.h);
      }
      if (!ok) return std::nullopt;
    }
    if (cmd.id == 0 || cmd.w < 1 || cmd.h < 1 || std::abs(cmd.x) > 100000 || std::abs(cmd.y) > 100000 ||
        std::abs(cmd.w) > 100000 || std::abs(cmd.h) > 100000) {
      return std::nullopt;
    }
    return Command{cmd};
  }

  if (method == "store.set") {
    if (!t) return std::nullopt;
    StoreSet cmd;
    const std::size_t nsize = static_cast<std::size_t>(allocsizenode(t));
    for (std::size_t i = 0; i < nsize; ++i) {
      const Node* n = &t->node[i];
      const TValue* v = gval(n);
      if (isempty(v)) continue;
      if (!keyisshrstr(n)) return std::nullopt;
      const TString* ks = keystrval(n);
      std::string_view key(getstr(ks), ks->shrlen);
      bool ok = false;
      if (key == "key") {
        ok = read_str(v, cmd.key);
      } else if (key == "value") {
        ok = read_str(v, cmd.value);
      }
      if (!ok) return std::nullopt;
    }
    if (cmd.key.empty() || cmd.key.size() > kMaxStoreKey || cmd.value.size() > kMaxStoreValue) return std::nullopt;
    return Command{std::move(cmd)};
  }

  if (method == "window.focus") {
    if (!t) return std::nullopt;
    WindowFocus cmd;
    const std::size_t nsize = static_cast<std::size_t>(allocsizenode(t));
    for (std::size_t i = 0; i < nsize; ++i) {
      const Node* n = &t->node[i];
      const TValue* v = gval(n);
      if (isempty(v)) continue;
      if (!keyisshrstr(n)) return std::nullopt;
      const TString* ks = keystrval(n);
      std::string_view key(getstr(ks), ks->shrlen);
      if (key == "id") {
        if (!read_u32(v, cmd.id)) return std::nullopt;
      } else if (key == "generation") {
        if (!read_u64(v, cmd.generation)) return std::nullopt;
      } else
        return std::nullopt;
    }
    if (cmd.id == 0) return std::nullopt;
    return Command{cmd};
  }

  if (method == "apply") {
    if (!t || !lua_checkstack(L, 3)) return std::nullopt;
    // Read the builder's dense array directly. Reuse the same checks as
    // window.frame and window.focus. Unusual inputs go through the normal
    // protocol parser for its field-specific diagnostics.
    Apply plan;
    auto row = [&](const TValue* value, std::string_view name) {
      setobj2s(L, L->top.p, value);
      ++L->top.p;
      auto command = try_read_command_fast(L, name, lua_gettop(L));
      lua_pop(L, 1);
      return command;
    };
    const auto size = static_cast<std::size_t>(allocsizenode(t));
    for (std::size_t i = 0; i < size; ++i) {
      const auto* n = &t->node[i];
      const auto* value = gval(n);
      if (isempty(value)) continue;
      if (!keyisshrstr(n)) return std::nullopt;
      const auto* key = keystrval(n);
      std::string_view field(getstr(key), key->shrlen);
      if (field == "revision") {
        if (!read_u64(value, plan.revision)) return std::nullopt;
      } else if (field == "dry_run" && ttisboolean(value)) {
        plan.dry_run = ttistrue(value);
      } else if (field == "focus" && ttistable(value)) {
        auto focus = row(value, "window.focus");
        if (!focus) return std::nullopt;
        plan.focus = std::get<WindowFocus>(*focus);
      } else if (field == "frames" && ttistable(value)) {
        auto* frames = hvalue(value);
        auto count = luaH_getn(frames);
        if (count > kMaxPlanFrames) return std::nullopt;
        // A canonical sequence has no fields beyond its array part.
        if (count > luaH_realasize(frames)) return std::nullopt;
        for (unsigned j = 0; j < allocsizenode(frames); ++j)
          if (!isempty(gval(&frames->node[j]))) return std::nullopt;
        plan.frames.reserve(count);
        for (unsigned j = 0; j < count; ++j) {
          if (!ttistable(&frames->array[j])) return std::nullopt;
          auto frame = row(&frames->array[j], "window.frame");
          if (!frame) return std::nullopt;
          plan.frames.push_back(std::get<WindowFrame>(*frame));
        }
      } else
        return std::nullopt;
    }
    if (plan.frames.empty() && !plan.focus) return std::nullopt;
    return Command{std::move(plan)};
  }

  if (method == "summon") {
    if (!t) return std::nullopt;
    Summon cmd;
    const std::size_t nsize = static_cast<std::size_t>(allocsizenode(t));
    for (std::size_t i = 0; i < nsize; ++i) {
      const Node* n = &t->node[i];
      const TValue* v = gval(n);
      if (isempty(v)) continue;
      if (!keyisshrstr(n)) return std::nullopt;
      const TString* ks = keystrval(n);
      std::string_view key(getstr(ks), ks->shrlen);
      bool ok = false;
      if (key == "app") {
        ok = read_str(v, cmd.app);
      } else if (key == "path") {
        ok = read_str(v, cmd.path);
      } else if (key == "launch") {
        if (ttisboolean(v)) {
          cmd.launch = !l_isfalse(v);
          ok = true;
        }
      }
      if (!ok) return std::nullopt;
    }
    if (cmd.app.empty()) return std::nullopt;
    return Command{std::move(cmd)};
  }

  if (method == "focus.previous" || method == "ping" || method == "reload" || method == "doctor") {
    if (t) {
      const std::size_t nsize = static_cast<std::size_t>(allocsizenode(t));
      for (std::size_t i = 0; i < nsize; ++i) {
        if (!isempty(gval(&t->node[i]))) return std::nullopt;
      }
    }
    if (method == "focus.previous") return Command{FocusPrevious{}};
    if (method == "ping") return Command{Ping{}};
    if (method == "reload") return Command{Reload{}};
    return Command{Doctor{}};
  }

  return std::nullopt;
}

// ssg.highlight(true | false | { color = "#ffffff", width = 2, radius = 12 })
std::string highlight(lua_State* L, Session& s) {
  if (!s.loading) return "ssg.highlight works only while the config loads, at its top level";
  if (lua_gettop(L) != 1) return "ssg.highlight takes one boolean or a table of options";
  if (lua_type(L, 1) == LUA_TBOOLEAN) {
    if (lua_toboolean(L, 1))
      s.highlight.emplace();
    else
      s.highlight.reset();
    return {};
  }
  if (lua_type(L, 1) != LUA_TTABLE) return "ssg.highlight needs a boolean or a table of options";
  HighlightStyle style;
  lua_pushnil(L);
  while (lua_next(L, 1)) {
    if (lua_type(L, -2) != LUA_TSTRING) return "ssg.highlight options need named keys";
    std::string_view key(lua_tostring(L, -2), lua_rawlen(L, -2));
    if (key == "color") {
      if (lua_type(L, -1) != LUA_TSTRING || lua_rawlen(L, -1) != 7) return "ssg.highlight color must be #RRGGBB";
      const char* color = lua_tostring(L, -1);
      auto result = std::from_chars(color + 1, color + 7, style.color, 16);
      if (*color != '#' || result.ec != std::errc{} || result.ptr != color + 7)
        return "ssg.highlight color must be #RRGGBB";
    } else if (key == "width" || key == "radius") {
      if (lua_type(L, -1) != LUA_TNUMBER) return std::format("ssg.highlight {} must be a number", key);
      double value = lua_tonumber(L, -1);
      if (key == "width") {
        if (!(value >= 0.5 && value <= 12)) return "ssg.highlight width must be between 0.5 and 12 points";
        style.width = value;
      } else {
        if (!(value >= 0 && value <= 64)) return "ssg.highlight radius must be between 0 and 64 points";
        style.radius = value;
      }
    } else {
      return std::format("unknown ssg.highlight option '{}'", key);
    }
    lua_pop(L, 1);
  }
  s.highlight = style;
  return {};
}

int l_highlight(lua_State* L) {
  return finish(L, highlight(L, session(L)));
}

// ssg.on(event, function)
std::string on(lua_State* L, Session& s) {
  if (!s.loading) return "ssg.on works only while the config loads, at its top level";
  std::string_view event = lua_type(L, 1) == LUA_TSTRING ? lua_tostring(L, 1) : "";
  if (event != kWindowCreated && event != kWindowChanged && event != kWindowClosed && event != kWindowState &&
      event != kScreenChanged) {
    return std::format("ssg.on needs an event first: \"{}\", \"{}\", \"{}\", \"{}\" or \"{}\"", kWindowCreated,
                       kWindowClosed, kWindowState, kWindowChanged, kScreenChanged);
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

  std::size_t mlen = 0;
  const char* mstr = lua_tolstring(L, 2, &mlen);
  std::string_view method(mstr, mlen);
  if (auto fast = try_read_command_fast(L, method, type == LUA_TTABLE ? 3 : 0)) {
    s.bindings.push_back({*chord, std::move(*fast), where(L)});
    return {};
  }

  std::string params = "{}";
  if (type == LUA_TTABLE) {
    params.clear();
    if (std::string err = to_json(L, 3, params); !err.empty()) return "parameters: " + err;
    if (params == "[]") params = "{}";
  }
  auto command = proto::parse_params(method, params);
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

// One bounded command per visible window, plus a focus and layout save.
std::string issue(Session& s, Command command) {
  const auto limit = std::clamp(s.world->windows.size(), kMaxWindowsPerApp, kMaxLayoutWindows) + 2;
  if (s.commands->size() >= limit) {
    return std::format("a function bound to a key can issue at most {} commands", limit);
  }
  // Commands may wait behind another callback. Bind IDs to this snapshot
  // before the main queue can reuse one for another app or lifetime.
  auto pin = [&](auto& c) {
    const Window* it = s.lookup(*s.world, c.id, s.commands->size() >= 8 || std::holds_alternative<Apply>(command));
    if (!it || (c.generation && c.generation != it->generation)) return false;
    c.generation = it->generation;
    return true;
  };
  if (auto* frame = std::get_if<WindowFrame>(&command); frame && !pin(*frame)) return "window.frame: stale window";
  if (auto* focus = std::get_if<WindowFocus>(&command); focus && !pin(*focus)) return "window.focus: stale window";
  if (auto* plan = std::get_if<Apply>(&command)) {
    if (!plan->revision) plan->revision = layout_revision(s.world->windows, s.world->screens, s.world->apps);
    for (auto& row : plan->frames)
      if (!pin(row)) return "apply: stale window";
    if (plan->focus && !pin(*plan->focus)) return "apply: stale focus";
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
  int ptype = lua_type(L, 2);
  if (ptype != LUA_TTABLE && ptype != LUA_TNONE && ptype != LUA_TNIL) return "ssg.run's parameters are a table";
  std::size_t mlen = 0;
  const char* mstr = lua_tolstring(L, 1, &mlen);
  std::string_view method(mstr, mlen);
  if (auto fast = try_read_command_fast(L, method, ptype == LUA_TTABLE ? 2 : 0)) {
    return issue(s, std::move(*fast));
  }
  std::string params = "{}";
  if (ptype == LUA_TTABLE) {
    params.clear();
    if (std::string err = to_json(L, 2, params); !err.empty()) return "parameters: " + err;
    if (params == "[]") params = "{}";
  }
  auto command = proto::parse_params(method, params);
  if (!command) return command.error().message;
  if (!keyable(*command)) return std::format("{} answers a client, so a function cannot run it", method_name(*command));
  return issue(s, std::move(*command));
}

int l_batch(lua_State* L) {
  const auto& b = session(L).batch;
  if (!b.id) return 0;
  lua_pushinteger(L, static_cast<lua_Integer>(b.id));
  lua_pushinteger(L, static_cast<lua_Integer>(b.index));
  lua_pushinteger(L, static_cast<lua_Integer>(b.count));
  return 3;
}

int l_revision(lua_State* L) {
  const auto* world = session(L).world;
  if (!world) return 0;
  lua_pushinteger(L, static_cast<lua_Integer>(layout_revision(world->windows, world->screens, world->apps)));
  return 1;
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

std::uint8_t find_slot(const Table* t, std::string_view key) {
  std::size_t n = static_cast<std::size_t>(sizenode(t));
  for (std::size_t i = 0; i < n; ++i) {
    const Node* node = gnode(t, i);
    if (keyisshrstr(node)) {
      const TString* ts = keystrval(node);
      if (tsslen(ts) == key.size() && std::memcmp(getstr(ts), key.data(), key.size()) == 0) {
        return static_cast<std::uint8_t>(i);
      }
    }
  }
  return 0;
}

void init_templates(lua_State* L, Session& s) {
  lua_createtable(L, 3, 0);  // pinned templates container

  // 1. Rect template: { x, y, w, h }
  lua_createtable(L, 0, 4);
  for (const char* k : {"x", "y", "w", "h"}) {
    lua_pushnumber(L, 0.0);
    lua_setfield(L, -2, k);
  }
  Table* rt = hvalue(s2v(L->top.p - 1));
  s.rect_tmpl = {rt, find_slot(rt, "x"), find_slot(rt, "y"), find_slot(rt, "w"), find_slot(rt, "h")};
  lua_rawseti(L, -2, 1);

  // 2. Window template: 18 keys
  lua_createtable(L, 0, 18);
  for (const char* k : {"id", "pid", "app", "space", "title", "frame", "home", "standard", "minimized", "fullscreen",
                        "focused", "hidden", "generation", "subrole", "min_w", "min_h", "max_w", "max_h"}) {
    lua_pushinteger(L, 0);
    lua_setfield(L, -2, k);
  }
  Table* wt = hvalue(s2v(L->top.p - 1));
  s.win_tmpl = {wt,
                find_slot(wt, "id"),
                find_slot(wt, "pid"),
                find_slot(wt, "app"),
                find_slot(wt, "space"),
                find_slot(wt, "title"),
                find_slot(wt, "frame"),
                find_slot(wt, "home"),
                find_slot(wt, "standard"),
                find_slot(wt, "minimized"),
                find_slot(wt, "fullscreen"),
                find_slot(wt, "focused"),
                find_slot(wt, "hidden"),
                find_slot(wt, "generation"),
                find_slot(wt, "subrole"),
                find_slot(wt, "min_w"),
                find_slot(wt, "min_h"),
                find_slot(wt, "max_w"),
                find_slot(wt, "max_h")};
  lua_rawseti(L, -2, 2);

  // 3. Screen template: 6 keys
  lua_createtable(L, 0, 6);
  for (const char* k : {"id", "name", "frame", "visible", "space", "uuid"}) {
    lua_pushinteger(L, 0);
    lua_setfield(L, -2, k);
  }
  Table* st = hvalue(s2v(L->top.p - 1));
  s.screen_tmpl = {st,
                   find_slot(st, "id"),
                   find_slot(st, "name"),
                   find_slot(st, "frame"),
                   find_slot(st, "visible"),
                   find_slot(st, "space"),
                   find_slot(st, "uuid")};
  lua_rawseti(L, -2, 3);

  lua_rawsetp(L, LUA_REGISTRYINDEX, &kTemplatesTag);
}

// Clones a template Table's hash part (including pre-hashed keys & collision
// chains) via memcpy, leaving the new independent Table pushed on Lua's stack
// so it is GC-rooted immediately.
Table* clone_table_push(lua_State* L, const Table* tmpl) {
  Table* t = luaH_new(L);
  sethvalue2s(L, L->top.p, t);
  L->top.p++;
  std::size_t n = static_cast<std::size_t>(sizenode(tmpl));
  Node* nodes = luaM_newvector(L, n, Node);
  std::memcpy(nodes, tmpl->node, n * sizeof(Node));
  t->node = nodes;
  t->lsizenode = tmpl->lsizenode;
  t->lastfree = tmpl->lastfree ? (nodes + (tmpl->lastfree - tmpl->node)) : nullptr;
  t->flags = tmpl->flags;
  if (isblack(obj2gco(t))) luaC_barrierback_(L, obj2gco(t));
  return t;
}

Table* push_rect_fast(lua_State* L, const RectTemplate& tmpl, const Rect& r) {
  Table* t = clone_table_push(L, tmpl.table);
  Node* nodes = t->node;
  setfltvalue(&nodes[tmpl.x].i_val, r.x);
  setfltvalue(&nodes[tmpl.y].i_val, r.y);
  setfltvalue(&nodes[tmpl.w].i_val, r.w);
  setfltvalue(&nodes[tmpl.h].i_val, r.h);
  return t;
}

inline void set_bool_val(TValue* v, bool b) noexcept {
  if (b) {
    setbtvalue(v);
  } else {
    setbfvalue(v);
  }
}

// Pushes a complete Window table onto the Lua stack using template cloning.
// If `app_ts` is non-null, it is an already-GC-rooted TString for app->bundle_id.
Table* push_window_fast(lua_State* L, const Session& s, const Window& w, const RunningApp* app, TString* app_ts,
                        const Rect* home, bool is_focused) {
  lua_checkstack(L, 6);
  const WindowTemplate& tmpl = s.win_tmpl;
  Table* t = clone_table_push(L, tmpl.table);                              // stack: [t]
  Table* frame_t = push_rect_fast(L, s.rect_tmpl, w.frame);                // stack: [t, frame]
  Table* home_t = home ? push_rect_fast(L, s.rect_tmpl, *home) : nullptr;  // stack: [t, frame, (home)]
  TString* title_ts = luaS_newlstr(L, w.title.data(), w.title.size());
  setsvalue2s(L, L->top.p, title_ts);
  L->top.p++;
  int pops = home ? 3 : 2;

  TString* resolved_app = app_ts;
  if (!resolved_app && app) {
    resolved_app = luaS_newlstr(L, app->app.bundle_id.data(), app->app.bundle_id.size());
    setsvalue2s(L, L->top.p, resolved_app);
    L->top.p++;
    ++pops;
  }

  TString* subrole = luaS_newlstr(L, w.subrole.data(), w.subrole.size());
  Node* nodes = t->node;
  setsvalue2n(L, &nodes[tmpl.subrole].i_val, subrole);
  setivalue(&nodes[tmpl.generation].i_val, static_cast<lua_Integer>(w.generation));
  setfltvalue(&nodes[tmpl.min_w].i_val, w.min_w);
  setfltvalue(&nodes[tmpl.min_h].i_val, w.min_h);
  setfltvalue(&nodes[tmpl.max_w].i_val, w.max_w);
  setfltvalue(&nodes[tmpl.max_h].i_val, w.max_h);
  setivalue(&nodes[tmpl.id].i_val, static_cast<lua_Integer>(w.id));
  setivalue(&nodes[tmpl.pid].i_val, static_cast<lua_Integer>(w.pid));
  if (resolved_app) {
    setsvalue2n(L, &nodes[tmpl.app].i_val, resolved_app);
  } else {
    setnilvalue(&nodes[tmpl.app].i_val);
  }
  setivalue(&nodes[tmpl.space].i_val, static_cast<lua_Integer>(w.space));
  setsvalue2n(L, &nodes[tmpl.title].i_val, title_ts);
  sethvalue(L, &nodes[tmpl.frame].i_val, frame_t);
  if (home_t) {
    sethvalue(L, &nodes[tmpl.home].i_val, home_t);
  } else {
    setnilvalue(&nodes[tmpl.home].i_val);
  }
  set_bool_val(&nodes[tmpl.standard].i_val, w.standard);
  set_bool_val(&nodes[tmpl.minimized].i_val, w.minimized);
  set_bool_val(&nodes[tmpl.fullscreen].i_val, w.fullscreen);
  set_bool_val(&nodes[tmpl.focused].i_val, is_focused);
  set_bool_val(&nodes[tmpl.hidden].i_val, app ? app->hidden : false);
  if (isblack(obj2gco(t))) luaC_barrierback_(L, obj2gco(t));

  L->top.p -= pops;  // leave only `t` on top of stack
  return t;
}

void push_window_fields(lua_State* L, const Window& w, const RunningApp* app, const Rect* home, bool is_focused) {
  (void)push_window_fast(L, session(L), w, app, nullptr, home, is_focused);
  luaC_checkGC(L);
}

const RunningApp* find_app(const World& world, Pid pid) {
  for (const auto& app : world.apps) {
    if (app.pid == pid) return &app;
  }
  return nullptr;
}

void push_window(lua_State* L, const World& world, const Window& w, const RunningApp* app = nullptr,
                 bool app_known = false) {
  if (!app_known) app = find_app(world, w.pid);
  const Rect* home = nullptr;
  if (auto it = world.homes.find(w.id); it != world.homes.end()) home = &it->second;
  auto focused = world.focused.find(w.pid);
  bool is_focused = focused != world.focused.end() && focused->second == w.id;
  push_window_fields(L, w, app, home, is_focused);
}

// ssg.windows(): windows on screen, the most recently active app's first.
int l_windows(lua_State* L) {
  Session& s = session(L);
  const World* world = s.world;
  if (!world || world->windows.empty()) {
    lua_newtable(L);
    return 1;
  }
  const std::size_t napps = world->apps.size();
  const std::size_t nwins = world->windows.size();
  lua_checkstack(L, 10);
  Table* out = luaH_new(L);
  sethvalue2s(L, L->top.p, out);
  L->top.p++;
  luaH_resizearray(L, out, static_cast<unsigned int>(nwins));

  // Bucket windows by app recency in O(A + W) instead of O(A * W), cloning
  // pre-hashed template tables and reusing app bundle_id TStrings per app.
  if (napps <= 64 && nwins <= 512) {
    constexpr std::size_t kPidCap = 128;
    struct PidRank {
      Pid pid;
      std::uint16_t rank;
    };
    std::array<PidRank, kPidCap> slots;
    std::array<std::uint64_t, 2> occ{};
    auto hash_pid = [](Pid pid) -> std::size_t {
      return static_cast<std::size_t>((static_cast<std::uint32_t>(pid) * 2654435761u) >> 25u);
    };
    for (std::size_t i = 0; i < napps; ++i) {
      std::size_t idx = hash_pid(world->apps[i].pid);
      while ((occ[idx >> 6] & (std::uint64_t{1} << (idx & 63))) != 0) idx = (idx + 1) & (kPidCap - 1);
      occ[idx >> 6] |= (std::uint64_t{1} << (idx & 63));
      slots[idx] = {world->apps[i].pid, static_cast<std::uint16_t>(i)};
    }
    std::array<std::uint16_t, 64> counts{};
    std::array<std::int16_t, 512> win_rank;
    for (std::size_t i = 0; i < nwins; ++i) {
      Pid pid = world->windows[i].pid;
      std::size_t idx = hash_pid(pid);
      std::int16_t r = -1;
      while ((occ[idx >> 6] & (std::uint64_t{1} << (idx & 63))) != 0) {
        if (slots[idx].pid == pid) {
          r = static_cast<std::int16_t>(slots[idx].rank);
          ++counts[static_cast<std::size_t>(r)];
          break;
        }
        idx = (idx + 1) & (kPidCap - 1);
      }
      win_rank[i] = r;
    }
    std::array<std::uint16_t, 64> offsets{};
    std::uint16_t total = 0;
    for (std::size_t a = 0; a < napps; ++a) {
      offsets[a] = total;
      total = static_cast<std::uint16_t>(total + counts[a]);
    }
    std::array<std::uint16_t, 512> order;
    for (std::size_t i = 0; i < nwins; ++i) {
      if (win_rank[i] >= 0) order[offsets[static_cast<std::size_t>(win_rank[i])]++] = static_cast<std::uint16_t>(i);
    }
    std::array<WindowId, 64> focused_by_rank{};
    for (std::size_t a = 0; a < napps; ++a) {
      if (counts[a] == 0) continue;
      if (auto it = world->focused.find(world->apps[a].pid); it != world->focused.end()) {
        focused_by_rank[a] = it->second;
      }
    }
    std::size_t prev_rank = napps;
    TString* app_ts = nullptr;
    bool app_pushed = false;
    for (std::uint16_t k = 0; k < total; ++k) {
      std::uint16_t wi = order[k];
      std::size_t rank = static_cast<std::size_t>(win_rank[wi]);
      const RunningApp& app = world->apps[rank];
      if (rank != prev_rank) {
        if (app_pushed) L->top.p--;
        app_ts = luaS_newlstr(L, app.app.bundle_id.data(), app.app.bundle_id.size());
        setsvalue2s(L, L->top.p, app_ts);
        L->top.p++;
        app_pushed = true;
        prev_rank = rank;
      }
      const Window& w = world->windows[wi];
      const Rect* home = nullptr;
      if (auto it = world->homes.find(w.id); it != world->homes.end()) home = &it->second;
      Table* wt = push_window_fast(L, s, w, &app, app_ts, home, focused_by_rank[rank] == w.id);
      sethvalue(L, &out->array[k], wt);
      L->top.p--;  // pop wt (now anchored in out->array)
    }
    if (app_pushed) L->top.p--;
    if (isblack(obj2gco(out))) luaC_barrierback_(L, obj2gco(out));
    luaC_checkGC(L);
    return 1;
  }

  std::size_t n = 0;
  for (const auto& app : world->apps) {
    TString* app_ts = luaS_newlstr(L, app.app.bundle_id.data(), app.app.bundle_id.size());
    setsvalue2s(L, L->top.p, app_ts);
    L->top.p++;
    auto focused = world->focused.find(app.pid);
    WindowId foc_id = focused != world->focused.end() ? focused->second : 0;
    for (const auto& w : world->windows) {
      if (w.pid != app.pid) continue;
      const Rect* home = nullptr;
      if (auto it = world->homes.find(w.id); it != world->homes.end()) home = &it->second;
      Table* wt = push_window_fast(L, s, w, &app, app_ts, home, foc_id == w.id);
      sethvalue(L, &out->array[n++], wt);
      L->top.p--;
    }
    L->top.p--;
  }
  if (isblack(obj2gco(out))) luaC_barrierback_(L, obj2gco(out));
  luaC_checkGC(L);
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
  Session& s = session(L);
  const World* world = s.world;
  std::size_t n = world ? world->screens.size() : 0;
  if (n == 0) {
    lua_newtable(L);
    return 1;
  }
  lua_checkstack(L, 8);
  Table* out = luaH_new(L);
  sethvalue2s(L, L->top.p, out);
  L->top.p++;
  luaH_resizearray(L, out, static_cast<unsigned int>(n));
  const ScreenTemplate& tmpl = s.screen_tmpl;
  for (std::size_t i = 0; i < n; ++i) {
    const Screen& sc = world->screens[i];
    Table* st = clone_table_push(L, tmpl.table);
    Table* frame_t = push_rect_fast(L, s.rect_tmpl, sc.frame);
    Table* vis_t = push_rect_fast(L, s.rect_tmpl, sc.visible);
    TString* name_ts = luaS_newlstr(L, sc.name.data(), sc.name.size());
    setsvalue2s(L, L->top.p, name_ts);
    L->top.p++;
    TString* uuid = luaS_newlstr(L, sc.uuid.data(), sc.uuid.size());
    Node* nodes = st->node;
    setsvalue2n(L, &nodes[tmpl.uuid].i_val, uuid);
    setivalue(&nodes[tmpl.id].i_val, static_cast<lua_Integer>(sc.id));
    setsvalue2n(L, &nodes[tmpl.name].i_val, name_ts);
    sethvalue(L, &nodes[tmpl.frame].i_val, frame_t);
    sethvalue(L, &nodes[tmpl.visible].i_val, vis_t);
    setivalue(&nodes[tmpl.space].i_val, static_cast<lua_Integer>(sc.space));
    if (isblack(obj2gco(st))) luaC_barrierback_(L, obj2gco(st));
    L->top.p -= 3;  // pop name, vis, frame
    sethvalue(L, &out->array[i], st);
    L->top.p--;  // pop st
  }
  if (isblack(obj2gco(out))) luaC_barrierback_(L, obj2gco(out));
  luaC_checkGC(L);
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
    if (const auto* value = world->store.get(key)) {
      lua_pushlstring(L, value->data(), value->size());
      return 1;
    }
  }
  lua_pushnil(L);
  return 1;
}

void stop_slow_lua(lua_State* L, lua_Debug*) {
  auto* s = *static_cast<Session**>(lua_getextraspace(L));
  if (s && s->timed && std::chrono::steady_clock::now() > s->deadline) {
    if (s->overtime_literal) {
      luaL_error(L, "%s", s->overtime_literal);
    } else {
      luaL_error(L, "a Lua function ran longer than %I ms and was stopped",
                 static_cast<lua_Integer>(s->limit_ms.count()));
    }
  }
}

// Pre-compiled bytecode for the built-in ssg.tile module (compiled once per
// process, preserving line numbers and debug info with strip=0).
const std::string& tile_bytecode() {
  static const std::string bytes = [] {
    std::string out;
    std::unique_ptr<lua_State, decltype(&lua_close)> L(luaL_newstate(), &lua_close);
    if (!L) return out;
    if (luaL_loadbufferx(L.get(), kTileLua.data(), kTileLua.size(), "=ssg.tile", "t") == LUA_OK) {
      auto writer = [](lua_State*, const void* p, std::size_t sz, void* ud) -> int {
        static_cast<std::string*>(ud)->append(static_cast<const char*>(p), sz);
        return 0;
      };
      if (lua_dump(L.get(), writer, &out, 0) != 0) out.clear();
    }
    return out;
  }();
  return bytes;
}

// Times Lua and shows it the world while it runs; forgets both after.
class Running {
 public:
  Running(Session& s, const World& world, std::chrono::milliseconds limit, const char* overtime_literal = nullptr)
      : s_(s) {
    s_.world = &world;
    s_.timed = true;
    s_.deadline = std::chrono::steady_clock::now() + limit;
    s_.limit_ms = limit;
    s_.overtime_literal = overtime_literal;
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

std::size_t batch_size(std::span<const Effect> effects) {
  if (effects.size() < 2) return 0;
  std::size_t count = 0;
  LuaFunction fn;
  for (const auto& effect : effects) {
    if (auto* call = std::get_if<CallLua>(&effect)) {
      if (count && call->function != fn) return 0;
      fn = call->function;
      ++count;
    }
  }
  return count > 1 ? count : 0;
}

struct Runtime::Lua : Session {};

Runtime::Runtime() = default;
Runtime::~Runtime() = default;

std::expected<Config, std::string> Runtime::load(const std::string& path, const World& world,
                                                 std::chrono::milliseconds limit) {
  struct stat st{};
  bool have_stat = (::stat(path.c_str(), &st) == 0);
  if (!have_stat && (errno == ENOENT || errno == ENOTDIR)) {
    return std::unexpected(std::format("{} does not exist; create it to bind keys", path));
  }

  auto next = std::make_unique<Lua>();
  next->generation = generation_ + 1;
  next->state.reset(luaL_newstate());
  if (!next->state) return std::unexpected(std::string("Lua could not start"));
  lua_State* L = next->state.get();
  luaL_openlibs(L);

  Session* s = next.get();
  *static_cast<Session**>(lua_getextraspace(L)) = s;
  lua_newtable(L);
  s->functions_table = hvalue(s2v(L->top.p - 1));
  lua_rawsetp(L, LUA_REGISTRYINDEX, &kFunctionsTag);
  init_templates(L, *s);
  lua_gc(L, LUA_GCGEN, 100, 200);
  lua_sethook(L, &stop_slow_lua, LUA_MASKCOUNT, 50000);

  lua_createtable(L, 0, 15);
  for (auto [name, fn] :
       {std::pair{"bind", &l_bind}, std::pair{"on", &l_on}, std::pair{"summon", &l_summon}, std::pair{"run", &l_run},
        std::pair{"front", &l_front}, std::pair{"apps", &l_apps}, std::pair{"windows", &l_windows},
        std::pair{"focused", &l_focused}, std::pair{"screens", &l_screens}, std::pair{"pointer", &l_pointer},
        std::pair{"batch", &l_batch}, std::pair{"revision", &l_revision}, std::pair{"store", &l_store},
        std::pair{"highlight", &l_highlight}}) {
    lua_pushcfunction(L, fn);
    lua_setfield(L, -2, name);
  }
  lua_pushlstring(L, kVersion.data(), kVersion.size());
  lua_setfield(L, -2, "version");
  lua_setglobal(L, "ssg");
  if (luaL_loadbufferx(L, kPlanLua.data(), kPlanLua.size(), "=ssg.plan", "t") != LUA_OK ||
      lua_pcall(L, 0, 0, 0) != LUA_OK)
    return std::unexpected(pop_error(L));

  // require("ssg.tile") gets the layouts that ship inside ssg, and require
  // finds a config's own modules beside it.
  lua_getglobal(L, "package");
  lua_getfield(L, -1, "preload");
  const std::string& bc = tile_bytecode();
  int tile_status = !bc.empty() ? luaL_loadbufferx(L, bc.data(), bc.size(), "=ssg.tile", "b")
                                : luaL_loadbufferx(L, kTileLua.data(), kTileLua.size(), "=ssg.tile", "t");
  if (tile_status == LUA_OK) {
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
  // doctor shows the full path anyway. Pre-size regular files; stream FIFOs /
  // process substitutions that cannot seek.
  std::ifstream file(path, std::ios::binary);
  if (!file) return std::unexpected(std::format("cannot read {}", path));
  std::string source;
  if (have_stat && S_ISREG(st.st_mode) && st.st_size >= 0) {
    if (st.st_size > 0) {
      source.resize(static_cast<std::size_t>(st.st_size));
      if (!file.read(source.data(), static_cast<std::streamsize>(st.st_size))) {
        return std::unexpected(std::format("cannot read {}", path));
      }
    }
  } else {
    source.assign((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (!file.good() && !file.eof()) return std::unexpected(std::format("cannot read {}", path));
  }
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
  Config config{std::move(next->bindings), std::move(next->hooks), next->highlight};
  next->bindings.clear();
  next->hooks.clear();
  lua_ = std::move(next);
  return config;
}

std::expected<std::vector<Command>, std::string> Runtime::call(LuaFunction function, const World& world,
                                                               std::chrono::milliseconds limit,
                                                               std::optional<WindowId> window,
                                                               const std::optional<Gone>& gone, Batch batch) {
  if (!lua_ || function.generation != lua_->generation) return {};
  if (!batch.id || batch.index <= 1 || lua_->indexed_batch != batch.id) lua_->locations.clear();
  lua_->indexed_batch = batch.id;
  const Window* about = gone ? &gone->window : nullptr;
  if (window && !gone) {
    about = lua_->lookup(world, *window, batch.count >= 8);
    if (!about) return {};  // it closed before the call
  }
  lua_State* L = lua_->state.get();
  std::vector<Command> commands;
  int status = LUA_OK;
  {
    Running running(*lua_, world, limit);
    lua_->batch = batch;
    lua_->commands = &commands;
    lua_checkstack(L, 4);
    const TValue* fn_val = luaH_getint(lua_->functions_table, static_cast<lua_Integer>(function.index));
    setobj2s(L, L->top.p, fn_val);
    L->top.p++;
    if (gone) {
      push_window_fields(L, gone->window, gone->app ? &*gone->app : nullptr, gone->home ? &*gone->home : nullptr,
                         false);
    } else if (about) {
      push_window(L, world, *about);
    }
    status = lua_pcall(L, about ? 1 : 0, 0, 0);
    lua_->commands = nullptr;
    lua_->batch = {};
  }
  if (status != LUA_OK) return std::unexpected(pop_error(L));
  return commands;
}

namespace {

// Calls into an already configured tiler. Read queries run with no command
// sink, and lookup never invokes a user-provided __index outside lua_pcall.
class TileCall {
 public:
  TileCall(Session& s, const World& world)
      : L(s.state.get()), s_(s), running_(s, world, std::chrono::milliseconds(200)), top_(lua_gettop(L)) {
    s_.locations.clear();
    s_.indexed_batch = 0;
  }
  ~TileCall() {
    s_.commands = nullptr;
    lua_settop(L, top_);
  }
  TileCall(const TileCall&) = delete;
  TileCall& operator=(const TileCall&) = delete;

  bool find(const char* method) const {
    lua_pushliteral(L, LUA_LOADED_TABLE);
    if (lua_rawget(L, LUA_REGISTRYINDEX) != LUA_TTABLE) return false;
    lua_pushliteral(L, "ssg.tile");
    if (lua_rawget(L, -2) != LUA_TTABLE) return false;
    lua_pushstring(L, method);
    return lua_rawget(L, -2) == LUA_TFUNCTION;
  }

  std::expected<void, std::string> invoke(int args, int results, std::vector<Command>* commands = nullptr) const {
    s_.commands = commands;
    int status = lua_pcall(L, args, results, 0);
    s_.commands = nullptr;
    if (status != LUA_OK) return std::unexpected(pop_error(L));
    return {};
  }

  lua_State* const L;

 private:
  Session& s_;
  Running running_;
  int top_;
};

}  // namespace

Lifetimes lifetimes(const State& state) {
  Lifetimes ids;
  ids.reserve(state.windows.size() + state.elsewhere.size());
  for (const auto& w : state.windows) ids.emplace_back(w.id, w.generation);
  for (const auto& [id, w] : state.elsewhere) ids.emplace_back(id, w.generation);
  return ids;
}

Lifetimes lifetimes(const World& world) {
  Lifetimes ids;
  ids.reserve(world.windows.size() + world.elsewhere.size());
  for (const auto& w : world.windows) ids.emplace_back(w.id, w.generation);
  ids.insert(ids.end(), world.elsewhere.begin(), world.elsewhere.end());
  return ids;
}

namespace {
void push_lifetimes(lua_State* L, const Lifetimes& ids) {
  lua_createtable(L, 0, static_cast<int>(ids.size()));
  for (const auto& [id, generation] : ids) {
    lua_pushinteger(L, static_cast<lua_Integer>(generation));
    lua_rawseti(L, -2, id);
  }
}

}  // namespace

std::expected<std::string, std::string> Runtime::explain(WindowId id, const World& world) {
  if (!lua_) return "null";
  TileCall tile(*lua_, world);
  if (!tile.find("explain")) return "null";
  lua_pushinteger(tile.L, id);
  if (auto result = tile.invoke(1, 1); !result) return std::unexpected(result.error());
  std::string policy;
  if (auto error = to_json(tile.L, -1, policy); !error.empty()) return std::unexpected(error);
  return valid_utf8(policy);
}

std::expected<std::vector<DropZone>, std::string> Runtime::drop_zones(WindowId id, const World& world) {
  if (!lua_ || !id) return {};
  TileCall tile(*lua_, world);
  if (!tile.find("_drop_zones")) return {};
  auto* L = tile.L;
  lua_pushinteger(L, id);
  if (auto result = tile.invoke(1, 1); !result) return std::unexpected(result.error());
  if (lua_isnil(L, -1)) return {};
  // Each row is (window, hit rectangle, landing rectangle). The former
  // uses unrounded tile edges and the latter matches a window.frame command.
  constexpr auto error = "invalid ssg.tile drop zones";
  constexpr std::size_t stride = 9;
  const auto n = lua_rawlen(L, -1);
  if (!lua_istable(L, -1) || n % stride || n / stride > std::min(world.windows.size(), kMaxLayoutWindows))
    return std::unexpected(error);
  std::vector<DropZone> zones;
  zones.reserve(n / stride);
  lua_Integer index = 0;
  auto read_rect = [&](Rect& r) {
    for (double* field : {&r.x, &r.y, &r.w, &r.h}) {
      if (lua_rawgeti(L, -1, ++index) != LUA_TNUMBER) return false;
      *field = lua_tonumber(L, -1);
      if (!std::isfinite(*field) || std::abs(*field) > 100000) return false;
      lua_pop(L, 1);
    }
    return r.w >= 1 && r.h >= 1;
  };
  while (zones.size() < n / stride) {
    lua_rawgeti(L, -1, ++index);
    const auto value = lua_tointeger(L, -1);
    if (!lua_isinteger(L, -1) || value <= 0 || value > std::numeric_limits<WindowId>::max() ||
        (zones.empty() && value != id))
      return std::unexpected(error);
    lua_pop(L, 1);
    DropZone zone{static_cast<WindowId>(value), {}};
    auto* window = lua_->lookup(world, zone.id, n / stride >= 8);
    if (!window) return std::unexpected(error);
    zone.generation = window->generation;
    Rect landing;
    if (!read_rect(zone.frame) || !read_rect(landing)) return std::unexpected(error);
    if (landing != zone.frame) zone.landing = landing;
    zones.push_back(zone);
  }
  return zones;
}

std::expected<std::optional<TileStatus>, std::string> Runtime::tile_status(const World& world) {
  if (!lua_) return std::nullopt;
  TileCall tile(*lua_, world);
  if (!tile.find("_status")) return std::nullopt;
  if (auto result = tile.invoke(0, 5); !result) return std::unexpected(result.error());
  auto* L = tile.L;
  if (lua_isnil(L, -5)) return std::nullopt;
  const auto count = lua_tointeger(L, -4);
  const auto display = lua_tointeger(L, -1);
  if (lua_type(L, -5) != LUA_TSTRING || !lua_isinteger(L, -4) || count < 0 ||
      static_cast<std::size_t>(count) > world.windows.size() || !lua_isboolean(L, -3) || !lua_isboolean(L, -2) ||
      !lua_isinteger(L, -1) || display < 0 || display > std::numeric_limits<std::uint32_t>::max())
    return std::unexpected("invalid ssg.tile status");
  return TileStatus{valid_utf8({lua_tostring(L, -5), lua_rawlen(L, -5)}), static_cast<std::size_t>(count),
                    lua_toboolean(L, -3) != 0, lua_toboolean(L, -2) != 0, static_cast<std::uint32_t>(display)};
}

std::expected<std::vector<Command>, std::string> Runtime::tile_action(std::string_view action, const World& world) {
  if (action != "undo" && action != "redo" && action != "stack" && action != "bsp" && action != "scroll")
    return std::unexpected("unknown tile action");
  if (!lua_) return std::unexpected("no config loaded");
  TileCall tile(*lua_, world);
  if (!tile.find("_action")) return std::unexpected("ssg.tile is not configured");
  lua_pushlstring(tile.L, action.data(), action.size());
  std::vector<Command> commands;
  if (auto result = tile.invoke(1, 0, &commands); !result) return std::unexpected(result.error());
  return commands;
}

std::expected<std::vector<Command>, std::string> Runtime::reconcile(const World& world, const Lifetimes* before) {
  if (world.screens.empty() || !lua_) return {};
  TileCall tile(*lua_, world);
  if (!tile.find("_reconcile")) return {};
  if (before)
    push_lifetimes(tile.L, *before);
  else
    lua_pushnil(tile.L);
  push_lifetimes(tile.L, lifetimes(world));
  std::vector<Command> commands;
  if (auto result = tile.invoke(2, 0, &commands); !result) return std::unexpected(result.error());
  return commands;
}

}  // namespace ssg::config

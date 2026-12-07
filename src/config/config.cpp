#include "config/config.hpp"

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
namespace {

// Lua is built as C++, so its errors unwind as exceptions and destructors
// run. Functions Lua calls still finish their C++ work before raising an
// error, so they stay correct against a Lua built as C.

struct Loader {
  std::vector<Binding> bindings;
  std::chrono::steady_clock::time_point deadline;
};

Loader& loader(lua_State* L) {
  return *static_cast<Loader*>(lua_touserdata(L, lua_upvalueindex(1)));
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

// ssg.bind(chord, method [, params])
std::string bind(lua_State* L) {
  if (lua_type(L, 1) != LUA_TSTRING) return "ssg.bind needs a key chord such as \"alt-f\" first";
  if (lua_type(L, 2) != LUA_TSTRING) return "ssg.bind needs a method name such as \"summon\" second";
  int type = lua_type(L, 3);
  if (type != LUA_TNONE && type != LUA_TNIL && type != LUA_TTABLE) {
    return "ssg.bind takes its parameters as a table, such as { app = \"md.obsidian\" }";
  }

  auto chord = parse_chord(lua_tostring(L, 1));
  if (!chord) return chord.error();

  std::string params = "{}";
  if (type == LUA_TTABLE) {
    params.clear();
    if (std::string err = to_json(L, 3, params); !err.empty()) return "parameters: " + err;
    if (params == "[]") params = "{}";
  }
  auto command = proto::parse_params(lua_tostring(L, 2), params);
  if (!command) return command.error().message;
  if (std::holds_alternative<WaitFront>(*command) || std::holds_alternative<QueryState>(*command)) {
    return std::format("{} answers a client, so a key cannot run it", method_name(*command));
  }

  auto& bindings = loader(L).bindings;
  for (const auto& b : bindings) {
    if (b.chord == *chord) return std::format("{} is already bound at {}", format_chord(*chord), b.source);
  }
  bindings.push_back({*chord, std::move(*command), where(L)});
  return {};
}

int l_bind(lua_State* L) {
  bool failed = false;
  {
    std::string err = bind(L);
    if (!err.empty()) {
      failed = true;
      luaL_where(L, 1);
      lua_pushlstring(L, err.data(), err.size());
      lua_concat(L, 2);
    }
  }
  if (failed) return lua_error(L);
  return 0;
}

void stop_slow_config(lua_State* L, lua_Debug*) {
  lua_getfield(L, LUA_REGISTRYINDEX, "ssg.loader");
  auto* state = static_cast<Loader*>(lua_touserdata(L, -1));
  lua_pop(L, 1);
  if (state && std::chrono::steady_clock::now() > state->deadline) {
    luaL_error(L, "the config ran too long and was stopped; look for a loop that does not end");
  }
}

}  // namespace

std::string default_path() {
  if (const char* path = std::getenv("SSG_CONFIG"); path && *path) return path;
  if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) return std::format("{}/ssg/init.lua", xdg);
  const char* home = std::getenv("HOME");
  return std::format("{}/.config/ssg/init.lua", home ? home : "");
}

std::expected<std::vector<Binding>, std::string> load(const std::string& path, std::chrono::milliseconds limit) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec)) {
    return std::unexpected(std::format("{} does not exist; create it to bind keys", path));
  }

  std::unique_ptr<lua_State, decltype(&lua_close)> owner(luaL_newstate(), &lua_close);
  if (!owner) return std::unexpected(std::string("Lua could not start"));
  lua_State* L = owner.get();
  luaL_openlibs(L);

  Loader state{{}, std::chrono::steady_clock::now() + limit};
  lua_pushlightuserdata(L, &state);
  lua_setfield(L, LUA_REGISTRYINDEX, "ssg.loader");
  lua_sethook(L, &stop_slow_config, LUA_MASKCOUNT, 10000);

  lua_newtable(L);
  lua_pushlightuserdata(L, &state);
  lua_pushcclosure(L, &l_bind, 1);
  lua_setfield(L, -2, "bind");
  lua_pushlstring(L, kVersion.data(), kVersion.size());
  lua_setfield(L, -2, "version");
  lua_setglobal(L, "ssg");

  // Name the chunk by its file name: Lua shortens long paths to "...", and
  // doctor shows the full path anyway.
  std::ifstream file(path, std::ios::binary);
  std::string source((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  if (!file.good() && !file.eof()) return std::unexpected(std::format("cannot read {}", path));
  std::string chunk = "@" + std::filesystem::path(path).filename().string();
  if (luaL_loadbufferx(L, source.data(), source.size(), chunk.c_str(), "t") != LUA_OK ||
      lua_pcall(L, 0, 0, 0) != LUA_OK) {
    const char* message = lua_tostring(L, -1);
    return std::unexpected(valid_utf8(message ? message : "the config failed"));
  }
  return std::move(state.bindings);
}

}  // namespace ssg::config

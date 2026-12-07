#include "config/config.hpp"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>

using namespace ssg;

namespace {

struct TempConfig {
  std::filesystem::path path;

  explicit TempConfig(std::string_view body) {
    path = std::filesystem::temp_directory_path() /
           std::format("ssg-config-test-{}.lua", std::hash<std::string_view>{}(body));
    std::ofstream(path) << body;
  }
  ~TempConfig() { std::filesystem::remove(path); }
  auto load(config::Runtime& lua, const config::World& world = {}) const {
    return lua.load(path.string(), world, std::chrono::milliseconds(200));
  }
  auto load() const {
    config::Runtime lua;
    return load(lua);
  }
};

}  // namespace

TEST_CASE("a config binds keys to commands") {
  TempConfig cfg(R"(
local apps = { f = "net.imput.helium", o = "md.obsidian" }
for key, app in pairs(apps) do
  ssg.bind("alt-" .. key, "summon", { app = app })
end
ssg.bind("alt-q", "focus.previous")
ssg.bind("alt-shift-m", "summon", { app = "md.obsidian" })
ssg.bind("alt-0x27", function() end)
)");
  auto bindings = cfg.load();
  REQUIRE_MESSAGE(bindings, bindings.error());
  REQUIRE(bindings->size() == 5);
  CHECK(std::get<Summon>(std::get<Command>(bindings->at(3).action)).app == "md.obsidian");
  CHECK(std::holds_alternative<LuaFunction>(bindings->back().action));
  CHECK(bindings->back().source.ends_with(".lua:8"));
}

namespace {

config::World world_with(Pid front) {
  config::World world;
  world.front = front;
  world.apps = {{10, {"a.one", "/Applications/One.app"}}, {20, {"b.two", ""}}};
  return world;
}

const config::World kWorld = world_with(10);

LuaFunction function_for(const std::vector<Binding>& bindings, std::string_view chord) {
  for (const auto& b : bindings) {
    if (format_chord(b.chord) == chord) return std::get<LuaFunction>(b.action);
  }
  FAIL("no binding for ", chord);
  return {};
}

}  // namespace

TEST_CASE("functions bound to keys read the world and issue commands") {
  TempConfig cfg(R"(
local marks = {}
ssg.bind("alt-shift-m", function() marks.default = ssg.front() end)
ssg.bind("alt-quote", function() if marks.default then ssg.summon(marks.default) end end)
ssg.bind("alt-p", function() ssg.summon(ssg.apps()[2].bundle_id) end)
)");
  config::Runtime lua;
  auto bindings = cfg.load(lua);
  REQUIRE_MESSAGE(bindings, bindings.error());
  LuaFunction set = function_for(*bindings, "alt-shift-m");
  LuaFunction jump = function_for(*bindings, "alt-quote");

  auto commands = lua.call(jump, kWorld);
  REQUIRE(commands);
  CHECK(commands->empty());  // nothing marked yet

  REQUIRE(lua.call(set, kWorld));
  commands = lua.call(jump, world_with(20));
  REQUIRE(commands);
  REQUIRE(commands->size() == 1);
  CHECK(std::get<Summon>(commands->front()).app == "a.one");
  CHECK(std::get<Summon>(commands->front()).path == "/Applications/One.app");

  commands = lua.call(function_for(*bindings, "alt-p"), kWorld);
  REQUIRE(commands);
  REQUIRE(commands->size() == 1);
  CHECK(std::get<Summon>(commands->front()).app == "b.two");
}

TEST_CASE("functions read windows and screens") {
  TempConfig cfg(R"(
ssg.bind("alt-w", function()
  local w = ssg.focused()
  local s = ssg.screens()[1]
  local all = ssg.windows()
  -- Summon the app of the second window, to report what Lua saw.
  ssg.summon(string.format("%s|%d|%s|%d|%d|%s|%d", w.app, w.id, w.title, w.frame.w, s.visible.y, all[2].app, #all))
end)
)");
  config::Runtime lua;
  auto bindings = cfg.load(lua);
  REQUIRE_MESSAGE(bindings, bindings.error());
  config::World world = kWorld;
  world.windows = {
      {7, 20, "notes", {0, 0, 300, 200}}, {5, 10, "doc", {0, 0, 800, 600}}, {6, 10, "other", {1, 2, 3, 4}}};
  world.focused = {{10, 5}};
  world.screens = {{1, "Built-in", {0, 0, 1728, 1117}, {0, 33, 1728, 1084}}};
  auto commands = lua.call(function_for(*bindings, "alt-w"), world);
  REQUIRE_MESSAGE(commands, commands.error());
  // Windows come in app recency order: pid 10 (front) before pid 20.
  CHECK(std::get<Summon>(commands->at(0)).app == "a.one|5|doc|800|33|a.one|3");
}

TEST_CASE("a function's errors are reported, and one that never returns is stopped") {
  TempConfig cfg(R"(
ssg.bind("alt-e", function() error("boom") end)
ssg.bind("alt-l", function() while true do end end)
ssg.bind("alt-b", function() ssg.bind("alt-z", "ping") end)
ssg.bind("alt-s", function() ssg.summon(42) end)
ssg.bind("alt-f", function() for i = 1, 100 do ssg.summon("a.one") end end)
)");
  config::Runtime lua;
  auto bindings = cfg.load(lua);
  REQUIRE_MESSAGE(bindings, bindings.error());
  auto error_of = [&](std::string_view chord) {
    auto result = lua.call(function_for(*bindings, chord), kWorld, std::chrono::milliseconds(50));
    REQUIRE_FALSE(result);
    return result.error();
  };
  CHECK(error_of("alt-e").find(".lua:2: boom") != std::string::npos);
  CHECK(error_of("alt-l").find("ran longer than 50 ms") != std::string::npos);
  CHECK(error_of("alt-b").find("only while the config loads") != std::string::npos);
  CHECK(error_of("alt-s").find("needs a bundle id") != std::string::npos);
  CHECK(error_of("alt-f").find("at most 64 commands") != std::string::npos);
  // Still usable after all that.
  CHECK(lua.call(function_for(*bindings, "alt-e"), kWorld).error().find("boom") != std::string::npos);
}

TEST_CASE("functions belong to the config that loaded them") {
  TempConfig first("ssg.bind('alt-a', function() ssg.summon('a.one') end)");
  TempConfig broken("ssg.bind('alt-a', function() end)\nerror('broken')");
  TempConfig second("ssg.bind('alt-a', function() ssg.summon('b.two') end)");
  config::Runtime lua;
  auto loaded = first.load(lua);
  REQUIRE(loaded);
  LuaFunction old = function_for(*loaded, "alt-a");

  // A failed reload keeps the config that last loaded, functions and all.
  REQUIRE_FALSE(broken.load(lua));
  auto commands = lua.call(old, kWorld);
  REQUIRE(commands);
  CHECK(std::get<Summon>(commands->at(0)).app == "a.one");

  // After a reload, the old config's functions do nothing.
  loaded = second.load(lua);
  REQUIRE(loaded);
  commands = lua.call(old, kWorld);
  REQUIRE(commands);
  CHECK(commands->empty());
  commands = lua.call(function_for(*loaded, "alt-a"), kWorld);
  REQUIRE(commands);
  CHECK(std::get<Summon>(commands->at(0)).app == "b.two");
}

TEST_CASE("ssg.summon belongs in functions, and functions take no parameters") {
  CHECK(TempConfig("ssg.summon('a.one')").load().error().find("inside a function bound to a key") != std::string::npos);
  CHECK(TempConfig("ssg.bind('alt-x', function() end, {})").load().error().find("no parameters") != std::string::npos);
  CHECK(TempConfig("ssg.bind('alt-x', 42)").load().error().find("or a function") != std::string::npos);
}

TEST_CASE("config errors name the line and keep nothing") {
  CHECK(TempConfig("ssg.bind('alt-nope', 'ping')").load().error().find(":1: 'nope'") != std::string::npos);
  CHECK(TempConfig("ssg.bind('alt-x', 'summon', { ap = 'x' })").load().error().find("unknown key at '\"ap\"") !=
        std::string::npos);
  CHECK(TempConfig("ssg.bind('alt-x', 'fly')").load().error().find("no method 'fly'") != std::string::npos);
  CHECK(TempConfig("ssg.bind('alt-x', 'ping')\nssg.bind('alt-x', 'doctor')").load().error().find("already bound at") !=
        std::string::npos);
  CHECK(TempConfig("ssg.bind('alt-x', 'state')").load().error().find("a key cannot run it") != std::string::npos);
  CHECK(TempConfig("this is not lua").load().error().find(":1:") != std::string::npos);
  CHECK(TempConfig("error('boom')").load().error().find("boom") != std::string::npos);
}

TEST_CASE("config errors are valid UTF-8 whatever bytes the config raises") {
  auto result = TempConfig("error('bad \\255\\254 bytes')").load();
  REQUIRE_FALSE(result);
  CHECK(result.error().find("bad \xEF\xBF\xBD\xEF\xBF\xBD bytes") != std::string::npos);
}

TEST_CASE("nested parameter tables stop at the depth limit without overrunning Lua's stack") {
  std::string deep = "x";
  for (int i = 0; i < 40; ++i) deep = "{ k = " + deep + " }";
  auto result = TempConfig("ssg.bind('alt-o', 'summon', { app = " + deep + " })").load();
  REQUIRE_FALSE(result);
  CHECK(result.error().find("nest too deeply") != std::string::npos);

  std::string list = "1";
  for (int i = 0; i < 16; ++i) list = "{ " + list + " }";
  result = TempConfig("ssg.bind('alt-o', 'summon', { app = " + list + " })").load();
  REQUIRE_FALSE(result);  // parsed, then refused as the wrong type
  CHECK(result.error().find("bad parameters") != std::string::npos);
}

TEST_CASE("a config that never finishes is stopped") {
  auto result = TempConfig("while true do end").load();
  REQUIRE_FALSE(result);
  CHECK(result.error().find("ran too long") != std::string::npos);
}

TEST_CASE("a missing config says how to fix it") {
  config::Runtime lua;
  auto result = lua.load("/nonexistent/ssg/init.lua");
  REQUIRE_FALSE(result);
  CHECK(result.error().find("create it") != std::string::npos);
}

TEST_CASE("the example config loads") {
  config::Runtime lua;
  auto bindings = lua.load(SSG_EXAMPLE_CONFIG);
  REQUIRE_MESSAGE(bindings, bindings.error());
  CHECK(bindings->size() == 13);
}

TEST_CASE("a config cannot load native code") {
  auto result = TempConfig("package.loadlib('/usr/lib/libSystem.B.dylib', '*')").load();
  REQUIRE(result);  // loadlib reports failure as a return value, not an error
  auto loaded = TempConfig("local f, err = package.loadlib('/usr/lib/libSystem.B.dylib', '*')\nassert(f, err)").load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().find("dynamic libraries not enabled") != std::string::npos);
}

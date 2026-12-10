#include "config/config.hpp"

#include <doctest/doctest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <thread>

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
  REQUIRE(bindings->bindings.size() == 5);
  CHECK(std::get<Summon>(std::get<Command>(bindings->bindings.at(3).action)).app == "md.obsidian");
  CHECK(std::holds_alternative<LuaFunction>(bindings->bindings.back().action));
  CHECK(bindings->bindings.back().source.ends_with(".lua:8"));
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
  LuaFunction set = function_for(bindings->bindings, "alt-shift-m");
  LuaFunction jump = function_for(bindings->bindings, "alt-quote");

  auto commands = lua.call(jump, kWorld);
  REQUIRE(commands);
  CHECK(commands->empty());  // nothing marked yet

  REQUIRE(lua.call(set, kWorld));
  commands = lua.call(jump, world_with(20));
  REQUIRE(commands);
  REQUIRE(commands->size() == 1);
  CHECK(std::get<Summon>(commands->front()).app == "a.one");
  CHECK(std::get<Summon>(commands->front()).path == "/Applications/One.app");

  commands = lua.call(function_for(bindings->bindings, "alt-p"), kWorld);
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
  auto commands = lua.call(function_for(bindings->bindings, "alt-w"), world);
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
ssg.bind("alt-f", function() for i = 1, 300 do ssg.summon("a.one") end end)
)");
  config::Runtime lua;
  auto bindings = cfg.load(lua);
  REQUIRE_MESSAGE(bindings, bindings.error());
  auto error_of = [&](std::string_view chord) {
    auto result = lua.call(function_for(bindings->bindings, chord), kWorld, std::chrono::milliseconds(50));
    REQUIRE_FALSE(result);
    return result.error();
  };
  CHECK(error_of("alt-e").find(".lua:2: boom") != std::string::npos);
  CHECK(error_of("alt-l").find("ran longer than 50 ms") != std::string::npos);
  CHECK(error_of("alt-b").find("only while the config loads") != std::string::npos);
  CHECK(error_of("alt-s").find("needs a bundle id") != std::string::npos);
  CHECK(error_of("alt-f").find("at most 256 commands") != std::string::npos);
  // Still usable after all that.
  CHECK(lua.call(function_for(bindings->bindings, "alt-e"), kWorld).error().find("boom") != std::string::npos);
}

TEST_CASE("functions belong to the config that loaded them") {
  TempConfig first("ssg.bind('alt-a', function() ssg.summon('a.one') end)");
  TempConfig broken("ssg.bind('alt-a', function() end)\nerror('broken')");
  TempConfig second("ssg.bind('alt-a', function() ssg.summon('b.two') end)");
  config::Runtime lua;
  auto loaded = first.load(lua);
  REQUIRE(loaded);
  LuaFunction old = function_for(loaded->bindings, "alt-a");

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
  commands = lua.call(function_for(loaded->bindings, "alt-a"), kWorld);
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
  for (int i = 0; i < 40; ++i) deep = std::format("{{ k = {} }}", deep);
  auto result = TempConfig("ssg.bind('alt-o', 'summon', { app = " + deep + " })").load();
  REQUIRE_FALSE(result);
  CHECK(result.error().find("nest too deeply") != std::string::npos);

  std::string list = "1";
  for (int i = 0; i < 16; ++i) list = std::format("{{ {} }}", list);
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

namespace {

// The window.frame commands among a call's commands: ssg.tile also saves its
// layouts with store.set.
std::vector<WindowFrame> frames(const std::vector<Command>& commands) {
  std::vector<WindowFrame> out;
  for (const auto& c : commands) {
    if (auto* f = std::get_if<WindowFrame>(&c)) out.push_back(*f);
  }
  return out;
}

}  // namespace

TEST_CASE("the example config loads") {
  config::Runtime lua;
  auto bindings = lua.load(SSG_EXAMPLE_CONFIG);
  REQUIRE_MESSAGE(bindings, bindings.error());
  CHECK(bindings->bindings.size() == 30);
  CHECK(bindings->hooks.size() == 4);  // ssg.tile's
}

TEST_CASE("the example config snaps the focused window with window.frame") {
  config::Runtime lua;
  auto bindings = lua.load(SSG_EXAMPLE_CONFIG);
  REQUIRE(bindings);
  auto function_for = [&](std::string_view chord) {
    for (const auto& b : bindings->bindings) {
      if (b.chord == *parse_chord(chord)) return std::get<LuaFunction>(b.action);
    }
    FAIL("no binding for ", chord);
    return LuaFunction{};
  };
  Window w;
  w.id = 7;
  w.pid = 1;
  w.frame = {100, 100, 400, 300};
  Screen screen;
  screen.frame = {0, 0, 1000, 800};
  screen.visible = {0, 30, 1000, 770};  // below the menu bar
  config::World world{1, {{1, {"a.b", ""}}}, {w}, {{1, 7}}, {screen}, {{7, w.frame}}};
  auto frame_of = [&](std::string_view chord) {
    auto commands = lua.call(function_for(chord), world);
    REQUIRE_MESSAGE(commands, commands.error());
    auto moved = frames(*commands);
    REQUIRE(moved.size() == 1);
    return moved.front();
  };
  // A 10-point gap at the edges and between the halves.
  auto left = frame_of("alt-shift-h");
  CHECK(left.id == 7);
  CHECK(left.x == 10);
  CHECK(left.y == 40);
  CHECK(left.w == doctest::Approx(485));
  CHECK(left.h == doctest::Approx(750));
  auto right = frame_of("alt-shift-l");
  CHECK(right.x == doctest::Approx(505));
  CHECK(right.x + right.w == doctest::Approx(990));
  // Zoom fills the screen, then puts the window back.
  auto zoomed = frame_of("alt-shift-f");
  CHECK(zoomed.w == doctest::Approx(980));
  auto back = frame_of("alt-shift-f");
  CHECK(back.x == 100);
  CHECK(back.w == 400);
  // Zoomed, then snapped to a half: zoom fills again, not back to before.
  CHECK(frame_of("alt-shift-f").w == doctest::Approx(980));
  CHECK(frame_of("alt-shift-k").h == doctest::Approx(370));
  auto again = frame_of("alt-shift-f");
  CHECK(again.w == doctest::Approx(980));
  CHECK(again.h == doctest::Approx(750));
}

TEST_CASE("the example config sends a dragged window home, unless it floats") {
  config::Runtime lua;
  auto loaded = lua.load(SSG_EXAMPLE_CONFIG);
  REQUIRE(loaded);
  auto hook = [&](std::string_view event) {
    for (const auto& h : loaded->hooks) {
      if (h.event == event) return h.function;
    }
    FAIL("no hook for ", event);
    return LuaFunction{};
  };
  auto key = [&](std::string_view chord) {
    for (const auto& b : loaded->bindings) {
      if (b.chord == *parse_chord(chord)) return std::get<LuaFunction>(b.action);
    }
    FAIL("no binding for ", chord);
    return LuaFunction{};
  };
  Window w;
  w.id = 7;
  w.pid = 1;
  w.frame = {300, 200, 400, 300};  // dragged away from home
  Screen screen;
  screen.frame = {0, 0, 1000, 800};
  screen.visible = {0, 30, 1000, 770};
  config::World world{1, {{1, {"a.b", ""}}}, {w}, {{1, 7}}, {screen}, {{7, Rect{10, 40, 980, 750}}}};
  auto changed = [&] {
    auto commands = lua.call(hook(kWindowChanged), world, std::chrono::milliseconds(200), WindowId{7});
    REQUIRE_MESSAGE(commands, commands.error());
    return frames(*commands);
  };

  auto home = changed();
  REQUIRE(home.size() == 1);
  auto f = home[0];
  CHECK((f.id == 7 && f.x == 10 && f.y == 40 && f.w == 980 && f.h == 750));

  // Floated: dragging it leaves it where it is.
  REQUIRE(lua.call(key("alt-shift-space"), world));
  CHECK(changed().empty());
  // Floated again: it goes home.
  auto back = lua.call(key("alt-shift-space"), world);
  REQUIRE(back);
  REQUIRE(frames(*back).size() == 1);
  CHECK(frames(*back).front().x == 10);
  CHECK(changed().size() == 1);

  // Apps that always float are never sent back, nor filled when they open.
  world.apps = {{1, {"com.apple.systempreferences", ""}}};
  CHECK(changed().empty());
  auto created = lua.call(hook(kWindowCreated), world, std::chrono::milliseconds(200), WindowId{7});
  REQUIRE(created);
  CHECK(frames(*created).empty());
}

TEST_CASE("ssg.on(\"window.created\") hooks get the window, unless it has gone") {
  config::Runtime lua;
  TempConfig config(R"(
ssg.on("window.created", function(w)
  if w.app == "md.obsidian" then ssg.run("window.frame", { id = w.id, x = 0, y = 0, w = 10, h = 10 }) end
end)
)");
  auto loaded = config.load(lua);
  REQUIRE_MESSAGE(loaded, loaded.error());
  CHECK(loaded->bindings.empty());
  REQUIRE(loaded->hooks.size() == 1);
  const Hook& hook = loaded->hooks[0];
  CHECK(hook.event == kWindowCreated);
  CHECK(hook.source.ends_with(".lua:2"));

  Window w;
  w.id = 9;
  w.pid = 1;
  config::World world{1, {{1, {"md.obsidian", ""}}}, {w}, {}, {}, {}};
  auto commands = lua.call(hook.function, world, std::chrono::milliseconds(200), WindowId{9});
  REQUIRE_MESSAGE(commands, commands.error());
  REQUIRE(commands->size() == 1);
  CHECK(std::get<WindowFrame>(commands->front()).id == 9);

  // Closed before the call ran: the function is not called.
  commands = lua.call(hook.function, world, std::chrono::milliseconds(200), WindowId{10});
  REQUIRE(commands);
  CHECK(commands->empty());
}

TEST_CASE("ssg.on rejects unknown events, non-functions and calls after load") {
  auto unknown = TempConfig(R"(ssg.on("window.moved", function() end))").load();
  REQUIRE_FALSE(unknown);
  CHECK(unknown.error().find("window.created") != std::string::npos);
  CHECK_FALSE(TempConfig(R"(ssg.on("window.created", "summon"))").load());

  config::Runtime lua;
  auto late = TempConfig(R"(ssg.bind("alt-a", function() ssg.on("window.created", function() end) end))").load(lua);
  REQUIRE(late);
  auto result = lua.call(std::get<LuaFunction>(late->bindings[0].action), kWorld);
  REQUIRE_FALSE(result);
  CHECK(result.error().find("only while the config loads") != std::string::npos);
}

TEST_CASE("a config cannot load native code") {
  auto result = TempConfig("package.loadlib('/usr/lib/libSystem.B.dylib', '*')").load();
  REQUIRE(result);  // loadlib reports failure as a return value, not an error
  auto loaded = TempConfig("local f, err = package.loadlib('/usr/lib/libSystem.B.dylib', '*')\nassert(f, err)").load();
  REQUIRE_FALSE(loaded);
  CHECK(loaded.error().find("dynamic libraries not enabled") != std::string::npos);
}

TEST_CASE("a config loads from a non-seekable FIFO") {
  auto fifo = std::filesystem::temp_directory_path() / std::format("ssg-config-fifo-{}.lua", getpid());
  std::filesystem::remove(fifo);
  REQUIRE(mkfifo(fifo.c_str(), 0600) == 0);
  std::thread writer([&] {
    std::ofstream out(fifo, std::ios::binary);
    out << "ssg.bind(\"alt-a\", \"ping\")\n";
  });
  config::Runtime lua;
  auto loaded = lua.load(fifo.string(), kWorld, std::chrono::milliseconds(500));
  writer.join();
  std::filesystem::remove(fifo);
  REQUIRE_MESSAGE(loaded, loaded.error());
  REQUIRE(loaded->bindings.size() == 1);
}

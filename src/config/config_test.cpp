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

TEST_CASE("a focus highlight is opt-in and reloads with the config") {
  config::Runtime lua;
  auto initial = TempConfig("").load(lua);
  REQUIRE(initial);
  CHECK_FALSE(initial->highlight);
  auto enabled = TempConfig("ssg.highlight(true)").load(lua);
  REQUIRE(enabled);
  REQUIRE(enabled->highlight);
  CHECK(*enabled->highlight == HighlightStyle{0xffffff, 2, 12});
  auto custom = TempConfig(R"(ssg.highlight { color = "#12aB0f", width = 1.5, radius = 0 })").load(lua);
  REQUIRE(custom);
  CHECK(custom->highlight == HighlightStyle{0x12ab0f, 1.5, 0});
  auto reset = TempConfig("ssg.highlight { width = 3 }").load(lua);
  REQUIRE(reset);
  CHECK(reset->highlight == HighlightStyle{0xffffff, 3, 12});
  auto disabled = TempConfig("ssg.highlight(true); ssg.highlight(false)").load(lua);
  REQUIRE(disabled);
  CHECK_FALSE(disabled->highlight);
  auto omitted = TempConfig("").load(lua);
  REQUIRE(omitted);
  CHECK_FALSE(omitted->highlight);
}

TEST_CASE("a malformed highlight fails config validation") {
  for (const char* arg : {"", "nil", "true, false", "42", "{ 1 }", "{ colour = 'white' }", "{ width = 0 }",
                          "{ width = '2' }", "{ radius = -1 }", "{ radius = 0/0 }", "{ width = math.huge }",
                          "{ color = '#abc' }", "{ color = '#12345g' }", "{ color = 'ffffff0' }"}) {
    CAPTURE(arg);
    auto result = TempConfig(std::format("ssg.highlight({})", arg)).load();
    REQUIRE_FALSE(result);
    CHECK(result.error().contains("ssg.highlight"));
  }
}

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
  CHECK(error_of("alt-f").find("at most 258 commands") != std::string::npos);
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
  CHECK(bindings->hooks.size() == 5);  // ssg.tile's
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

TEST_CASE("Lua plans capture revision and pin every target to its window lifetime") {
  TempConfig cfg(R"(
ssg.bind("alt-p", function()
  local w = assert(ssg.focused())
  assert(w.generation == 72 and w.subrole == "AXStandardWindow")
  assert(w.min_w == 122 and w.max_h == 777 and ssg.screens()[1].uuid == "unique")
  local plan = ssg.plan()
  plan:frame(w, {x=1,y=2,w=500,h=300}):focus(w.id):apply()
  ssg.run("window.focus", {id=w.id})
  ssg.run("window.frame", {id=w.id,x=1,y=2,w=500,h=300})
end)
ssg.bind("alt-k", function() ssg.run("window.focus", {id=999}) end)
)");
  config::Runtime runtime;
  auto world = kWorld;
  world.screens = {{1, "external", {0, 0, 1000, 800}, {0, 0, 1000, 800}, 5, "unique"}};
  world.windows = {{9, 10, "one", {5, 4, 400, 300}, true, false, false, 5, 72, 122, 0, 0, 777, "AXStandardWindow"}};
  world.focused[10] = 9;
  auto config = cfg.load(runtime, world);
  REQUIRE(config);
  auto commands = runtime.call(function_for(config->bindings, "alt-p"), world);
  REQUIRE_MESSAGE(commands, commands.error());
  REQUIRE(commands->size() == 3);
  auto& plan = std::get<Apply>(commands->at(0));
  CHECK(plan.revision != 0);
  REQUIRE(plan.frames.size() == 1);
  CHECK(plan.frames.front().generation == 72);
  REQUIRE(plan.focus);
  CHECK(plan.focus->generation == 72);
  CHECK(std::get<WindowFocus>(commands->at(1)).generation == 72);
  CHECK(std::get<WindowFrame>(commands->at(2)).generation == 72);
  CHECK_FALSE(runtime.call(function_for(config->bindings, "alt-k"), world));
  CHECK(runtime.explain(9, world).value() == "null");
}

TEST_CASE("only one hook per event can share a layout batch") {
  std::vector<Effect> effects{CallLua{{1, 2}, 4}, CallLua{{1, 2}, 5}, StartDeadline{}};
  CHECK(config::batch_size(effects) == 2);
  effects.emplace_back(CallLua{{1, 3}, 5});
  CHECK(config::batch_size(effects) == 0);
  effects.resize(1);
  CHECK(config::batch_size(effects) == 0);
}

TEST_CASE("the runtime explains the active tiler without issuing commands") {
  TempConfig cfg(R"(
local tile = require("ssg.tile")
tile.setup { layout="bsp",rules={{app="a.one",mode="ignore"}} }
)");
  auto world = kWorld;
  world.windows = {{9, 10, "notes", {0, 0, 100, 200}}};
  world.screens = {{1, "main", {0, 0, 1000, 800}, {0, 0, 1000, 800}}};
  config::Runtime runtime;
  REQUIRE(cfg.load(runtime, world));
  for (int i = 0; i < 25; ++i) {
    auto explanation = runtime.explain(9, world);
    REQUIRE_MESSAGE(explanation, explanation.error());
    CHECK(explanation->contains(R"("mode":"ignore")"));
  }
}

TEST_CASE("the reading setup resolves live app windows on each key press") {
  auto dir = std::filesystem::path(SSG_EXAMPLE_CONFIG).parent_path();
  TempConfig cfg(std::format(R"(package.path = [[{}/?.lua]]
ssg.bind("alt-r", (require("reading"))))",
                             dir.string()));
  config::Runtime runtime;
  config::World world;
  world.screens = {{1, "main", {0, 0, 1000, 640}, {0, 40, 1000, 600}, 1}};
  world.apps = {{10, {"com.apple.Preview", ""}}, {20, {"com.apple.Notes", ""}}};
  world.windows = {{4, 10, "", {0, 40, 300, 300}, true, false, false, 1, 33},
                   {9, 20, "", {0, 40, 300, 300}, true, false, false, 1, 44}};
  auto loaded = cfg.load(runtime, world);
  REQUIRE_MESSAGE(loaded, loaded.error());
  auto key = function_for(loaded->bindings, "alt-r");
  auto commands = runtime.call(key, world);
  REQUIRE_MESSAGE(commands, commands.error());
  REQUIRE(commands->size() == 1);
  auto& plan = std::get<Apply>(commands->front());
  REQUIRE(plan.frames.size() == 2);
  CHECK(plan.frames.front().w == 600);
  CHECK(plan.frames.back().x == 600);
  REQUIRE(plan.focus);
  CHECK(plan.focus->generation == 44);
  world.windows.pop_back();
  CHECK(runtime.call(key, world).value().empty());
}

TEST_CASE("native Lua plans support empty frame lists and reject stale rows and extra fields") {
  TempConfig cfg(R"(
ssg.bind("alt-a", function() ssg.run("apply", { frames = {}, focus = {id = 4, generation = 42} }) end)
ssg.bind("alt-b", function() ssg.run("window.frame", {id=4, generation=11, w=50,h=60}) end)
ssg.bind("alt-c", function() ssg.run("apply", { frames = {{id=4, generation=42, w=50,h=60,bad=true}} }) end)
ssg.bind("alt-d", function() ssg.run("apply", { frames = {{id=4, generation=11, w=50,h=60}} }) end)
ssg.bind("alt-e", function() ssg.run("apply", { frames = {{id=4, generation=42, w=50,h=60}},dry_run=true }) end)
)");
  config::Runtime runtime;
  auto world = kWorld;
  world.windows = {{4, 10, "", {0, 0, 500, 600}, true, false, false, 1, 42}};
  auto config = cfg.load(runtime, world);
  REQUIRE(config);
  auto run = [&](std::string_view key) { return runtime.call(function_for(config->bindings, key), world); };
  auto focused = run("alt-a");
  REQUIRE_MESSAGE(focused, focused.error());
  REQUIRE(focused->size() == 1);
  const auto& plan = std::get<Apply>(focused->front());
  CHECK(plan.frames.empty());
  REQUIRE(plan.focus);
  CHECK(plan.focus->generation == 42);
  CHECK_FALSE(run("alt-b"));
  CHECK_FALSE(run("alt-c"));
  CHECK_FALSE(run("alt-d"));
  auto preview = run("alt-e");
  REQUIRE(preview);
  CHECK(std::get<Apply>(preview->front()).dry_run);
}

TEST_CASE("tile projections and actions are unavailable without setup or an active screen") {
  config::Runtime runtime;
  auto world = kWorld;
  world.screens = {{1, "display", {0, 0, 900, 700}, {0, 30, 900, 670}}};
  CHECK_FALSE(runtime.tile_status(world).value());
  CHECK(runtime.drop_zones(1, world).value().empty());
  CHECK_FALSE(runtime.tile_action("bsp", world));
  REQUIRE(TempConfig("require('ssg.tile')").load(runtime, world));
  CHECK_FALSE(runtime.tile_status(world).value());
  CHECK_FALSE(runtime.tile_action("stack", world));
  CHECK_FALSE(TempConfig("require('ssg.tile').setup{drag_preview='false'}").load(runtime, world));
  REQUIRE(TempConfig("require('ssg.tile').setup()").load(runtime, world));
  CHECK_FALSE(runtime.tile_action("arbitrary", world));
  world.screens.clear();
  CHECK_FALSE(runtime.tile_status(world).value());
  CHECK_FALSE(runtime.tile_action("stack", world));
}

TEST_CASE("tile projection calls cannot issue commands or return invalid native geometry") {
  TempConfig cfg(R"(
local tile = require("ssg.tile").setup()
tile._status = function() ssg.run("focus.previous") end
tile._drop_zones = function(id) return { id, 0, 0, 400, 200, 0, 0/0, 400, 200 } end
ssg.bind("alt-q", function() ssg.run("focus.previous") end)
)");
  auto world = kWorld;
  world.windows = {{9, 10, "notes", {0, 0, 400, 200}}};
  config::Runtime runtime;
  auto config = cfg.load(runtime, world);
  REQUIRE(config);
  for (int i = 0; i < 10; ++i) {
    CHECK_FALSE(runtime.tile_status(world));
    CHECK_FALSE(runtime.drop_zones(9, world));
  }
  auto out = runtime.call(function_for(config->bindings, "alt-q"), world);
  REQUIRE(out);
  CHECK(out->size() == 1);
}

TEST_CASE("the pause baseline precedes the first load and survives a transient lack of displays") {
  config::Runtime runtime;
  State state;
  state.apps = kWorld.apps;
  state.front = 10;
  state.windows = {{9, 10, "original", {10, 10, 400, 300}, true, false, false, 0, 33}};
  state.elsewhere[11] = Window{11, 10, "elsewhere", {0, 0, 100, 100}, true, false, false, 5, 37};
  config::World world;
  world.read_for_reconcile(state);
  REQUIRE(world.elsewhere.size() == 1);
  CHECK(config::lifetimes(state) == config::lifetimes(world));
  CHECK(world.elsewhere.front().second == 37);
  const auto before = config::lifetimes(world);
  REQUIRE(TempConfig("require('ssg.tile').setup()").load(runtime, world));
  state.windows.push_back({12, 10, "new", {10, 20, 100, 100}, true, false, false, 0, 42});
  world.read_for_reconcile(state);
  CHECK(runtime.reconcile(world, &before).value().empty());
  state.screens = {{1, "display", {0, 0, 900, 700}, {0, 30, 900, 670}}};
  world.read_for_reconcile(state);
  auto commands = runtime.reconcile(world, &before);
  REQUIRE_MESSAGE(commands, commands.error());
  REQUIRE(commands->size() == 2);
  const auto& frame = std::get<WindowFrame>(commands->front());
  CHECK(frame.id == 12);
  CHECK(frame.generation == 42);
  world.read(state);
  CHECK(world.elsewhere.empty());
}

TEST_CASE("the pause baseline survives missing or failed tilers until reconciliation succeeds") {
  config::Runtime runtime;
  auto world = kWorld;
  world.screens = {{1, "display", {0, 0, 900, 700}, {0, 30, 900, 670}}};
  world.windows = {{1, 10, "untouched", {100, 100, 200, 200}, true, false, false, 0, 1}};
  const auto before = config::lifetimes(world);
  world.windows.push_back({2, 10, "new", {100, 100, 400, 300}, true, false, false, 0, 2});
  SUBCASE("before load") {
    CHECK(runtime.reconcile(world, &before).value().empty());
  }
  SUBCASE("no module loaded") {
    REQUIRE(TempConfig("").load(runtime, world));
    CHECK(runtime.reconcile(world, &before).value().empty());
  }
  SUBCASE("module without setup") {
    REQUIRE(TempConfig("require('ssg.tile')").load(runtime, world));
    CHECK(runtime.reconcile(world, &before).value().empty());
  }
  SUBCASE("failed callback") {
    REQUIRE(TempConfig("require('ssg.tile').setup()._reconcile = function() error('retry') end").load(runtime, world));
    CHECK_FALSE(runtime.reconcile(world, &before));
  }
  REQUIRE(TempConfig("require('ssg.tile').setup()").load(runtime, world));
  // The caller may also abandon the pause (e.g. on lost access). An
  // unrelated switch or a new config must not inherit those entrants.
  CHECK(runtime.reconcile(world).value().empty());
  auto commands = runtime.reconcile(world, &before);
  REQUIRE_MESSAGE(commands, commands.error());
  REQUIRE(commands->size() == 2);
  CHECK(std::get<WindowFrame>(commands->front()).id == 2);
}

TEST_CASE("keyable controls work as direct bindings and function commands, wait.front only answers clients") {
  for (const auto method : {"pause", "resume", "toggle", "reload", "ping", "doctor"}) {
    CAPTURE(method);
    config::Runtime runtime;
    TempConfig cfg(std::format("ssg.bind('alt-x','{0}')\nssg.bind('alt-y',function() ssg.run('{0}') end)", method));
    auto loaded = cfg.load(runtime);
    REQUIRE_MESSAGE(loaded, loaded.error());
    CHECK(method_name(std::get<Command>(loaded->bindings.front().action)) == method);
    auto commands = runtime.call(function_for(loaded->bindings, "alt-y"), kWorld);
    REQUIRE(commands);
    REQUIRE(commands->size() == 1);
    CHECK(method_name(commands->front()) == method);
  }
  CHECK_FALSE(TempConfig("ssg.bind('alt-x','wait.front',{app='a.one'})").load());
  config::Runtime runtime;
  auto loaded = TempConfig("ssg.bind('alt-y',function() ssg.run('wait.front',{app='a.one'}) end)").load(runtime);
  REQUIRE(loaded);
  CHECK_FALSE(runtime.call(function_for(loaded->bindings, "alt-y"), kWorld));
}

TEST_CASE("all optional starter bindings can be enabled alongside the defaults") {
  std::string starter(config::kStarterConfig);
  for (auto pos = starter.find("-- ssg.bind("); pos != std::string::npos; pos = starter.find("-- ssg.bind(", pos)) {
    starter.erase(pos, 3);
  }
  auto loaded = TempConfig(starter).load();
  REQUIRE_MESSAGE(loaded, loaded.error());
}

#include "record/record.hpp"

#include <doctest/doctest.h>

using namespace ssg;

namespace {

Window titled(WindowId id, Pid pid) {
  Window w;
  w.id = id;
  w.pid = pid;
  w.title = "a private title";
  w.frame = {1.5, 2, 300, 400};
  w.minimized = true;
  return w;
}

}  // namespace

TEST_CASE("every event type survives a recording, and titles do not") {
  const Time t{123456789};
  Capabilities caps;
  caps.accessibility = true;
  caps.permission_owner = "ssg";
  Screen screen;
  screen.id = 1;
  screen.name = "Built-in";
  screen.frame = {0, 0, 1728, 1117};
  screen.space = 9;
  Window on_desktop = titled(5, 10);
  on_desktop.space = 9;
  std::vector<Event> events = {
      Started{{{10, {"md.obsidian", "/Applications/Obsidian.app"}}}, Pid{10}, caps, "/cfg/init.lua", t},
      KeyDown{Chord{0x1F, kAlt}, true, t},
      AppLaunched{{20, {"a.b", ""}}, t},
      AppTerminated{20, t},
      AppActivated{10, t},
      WindowsListed{10, {on_desktop, titled(6, 10)}, WindowId{6}, t, {7}},
      WindowUpdated{titled(5, 10), t},
      WindowFocused{10, 5, t},
      WindowFramed{5, 7, titled(5, 10), "", t},
      WindowFramed{5, 8, std::nullopt, "refused", t},
      WindowRaised{5, 9, "", t},
      PointerChanged{false, true, t, 12.5, 40},
      ScreensChanged{{screen}, t},
      LaunchFailed{"a.b", "no", t},
      RequestReceived{{3, "\"x\""}, WindowFrame{5, 1, 2, 3, 4}, t},
      RequestReceived{{3, "7"}, Ping{}, t},
      RequestReceived{{3, "8"}, StoreSet{"ssg.tile", "{}"}, t},
      ScriptCommand{Summon{"md.obsidian", "", false}, t},
      ConfigLoaded{{{Chord{0x1F, kAlt}, Summon{"md.obsidian", "", true}, "init.lua:1"},
                    {Chord{0x04, kAlt | kShift}, LuaFunction{3, 2}, "init.lua:9"}},
                   {{std::string(kWindowChanged), LuaFunction{3, 4}, "init.lua:12"}},
                   t},
      ConfigFailed{"init.lua:3: boom", t},
      DeadlineFired{42, t},
      CapabilitiesChanged{caps, t},
      AppHidden{10, true, t},
  };
  std::set<std::size_t> kinds;
  for (const auto& event : events) {
    kinds.insert(event.index());
    std::string text = record::line(event);
    CAPTURE(text);
    CHECK(text.find("private") == std::string::npos);
    CHECK(text.find(std::format(R"("type":"{}")", event_name(event))) != std::string::npos);
    auto back = record::parse(text);
    REQUIRE_MESSAGE(back, back.error());
    CHECK(back->index() == event.index());
    CHECK(record::line(*back) == text);
  }
  CHECK(kinds.size() == std::variant_size_v<Event>);  // one of each

  // Fields that matter to a replay are written, not left to their defaults.
  CHECK(record::line(events[5]).find(R"("elsewhere":[7])") != std::string::npos);
  CHECK(record::line(events[5]).find(R"("space":9)") != std::string::npos);
  // Where you clicked is left out, as titles are.
  CHECK(record::line(events[11]).find("12.5") == std::string::npos);
  CHECK(record::line(events[12]).find(R"("space":9)") != std::string::npos);

  auto loaded = record::parse(record::line(events[18]));
  REQUIRE(loaded);
  const auto& config = std::get<ConfigLoaded>(*loaded);
  CHECK(std::get<Summon>(std::get<Command>(config.bindings[0].action)).app == "md.obsidian");
  CHECK(std::get<LuaFunction>(config.bindings[1].action) == LuaFunction{3, 2});
  CHECK(config.hooks[0].event == kWindowChanged);
}

TEST_CASE("a damaged line is an error, not a guess") {
  CHECK_FALSE(record::parse("{"));
  CHECK_FALSE(record::parse(R"({"type":"NoSuchEvent"})"));
  CHECK_FALSE(record::parse(
      R"({"type":"ConfigLoaded","bindings":[{"chord":{"keycode":1,"mods":0},"source":"x"}],"hooks":[],"at":0})"));
}

TEST_CASE("recordings redact store values from scripts, requests and bindings while preserving deletions") {
  for (const std::string value : {"a private title", ""}) {
    StoreSet set{"mark", value};
    const Binding binding{{0x1F, kAlt}, set, "init.lua:1"};
    for (const Event& event : std::vector<Event>{ScriptCommand{set, {}}, RequestReceived{{1, "1"}, set, {}},
                                                 ConfigLoaded{{binding}, {}, {}}}) {
      const std::string line = record::line(event);
      CHECK(line.find("a private title") == std::string::npos);
      auto back = record::parse(line);
      REQUIRE_MESSAGE(back, back.error());
      const Command* command = nullptr;
      if (auto* script = std::get_if<ScriptCommand>(&*back)) command = &script->command;
      if (auto* request = std::get_if<RequestReceived>(&*back)) command = &request->command;
      if (auto* config = std::get_if<ConfigLoaded>(&*back)) command = &std::get<Command>(config->bindings.at(0).action);
      REQUIRE(command);
      const auto& redacted = std::get<StoreSet>(*command);
      CHECK(redacted.key == set.key);
      CHECK(redacted.value.empty() == value.empty());
    }
  }
}

TEST_CASE("a recording escapes control characters and replays only named events") {
  const std::string message("a\0b\x01", 4);
  std::string text = record::line(ConfigFailed{message, Time{1}});
  CHECK(text.find('\0') == std::string::npos);
  auto back = record::parse(text);
  REQUIRE_MESSAGE(back, back.error());
  CHECK(std::get<ConfigFailed>(*back).error == message);

  CHECK_FALSE(record::parse("{}"));
  CHECK_FALSE(record::parse(R"({"pid":10,"at":1})"));
  CHECK_FALSE(record::parse(R"({"type":"NoSuchEvent","at":1})"));
  CHECK_FALSE(record::parse("[1,2]"));
  CHECK_FALSE(record::parse(R"({"type":"Ping")"));
  // Unknown fields are tolerated when valid JSON, rejected when malformed.
  CHECK(record::parse(R"({"type":"AppActivated","pid":10,"at":1,"future":[1,2]})").has_value());
  CHECK_FALSE(record::parse(R"({"type":"AppActivated","pid":10,"at":1,"bogus":[not JSON]})"));
  // Negative leading zeros are not valid JSON.
  CHECK_FALSE(record::parse(R"({"type":"AppActivated","pid":-01,"at":1})"));
  // Long integers in frame coordinates fall back safely without signed overflow.
  auto big = record::parse(
      R"({"type":"WindowUpdated","window":{"id":1,"pid":2,"title":"","frame":{"x":1234567890123456789012345,"y":0,"w":10,"h":10},"standard":true,"minimized":false,"fullscreen":false,"space":0},"at":1})");
  REQUIRE_MESSAGE(big, big.error());
  CHECK(std::get<WindowUpdated>(*big).window.frame.x > 1e24);
}

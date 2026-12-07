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
  auto load() const { return config::load(path.string(), std::chrono::milliseconds(200)); }
};

}  // namespace

TEST_CASE("a config binds keys to commands") {
  TempConfig cfg(R"(
local apps = { f = "net.imput.helium", o = "md.obsidian" }
for key, app in pairs(apps) do
  ssg.bind("alt-" .. key, "summon", { app = app })
end
ssg.bind("alt-q", "focus.previous")
ssg.bind("alt-shift-m", "mark.set", { name = "default" })
ssg.bind("alt-0x27", "mark.jump", {})
)");
  auto bindings = cfg.load();
  REQUIRE_MESSAGE(bindings, bindings.error());
  REQUIRE(bindings->size() == 5);
  CHECK(std::get<MarkJump>(bindings->back().command).name == "default");
  CHECK(bindings->back().source.ends_with(".lua:8"));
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
  auto result = config::load("/nonexistent/ssg/init.lua");
  REQUIRE_FALSE(result);
  CHECK(result.error().find("create it") != std::string::npos);
}

TEST_CASE("the example config loads") {
  auto bindings = config::load(SSG_EXAMPLE_CONFIG);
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

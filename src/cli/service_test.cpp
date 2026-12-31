#include <doctest/doctest.h>

#include "cli/cli.hpp"

using namespace ssg;

TEST_CASE("the launchd job names the program, the config and the options given") {
  DaemonOptions options;
  options.config_path = "/Users/a/.config/ssg/init.lua";
  options.socket_path = "/Users/a/ssg.sock";
  auto plain = cli::service_plist("/opt/homebrew/bin/ssg", options, "/Users/a/Library/Logs/ssg.log");
  REQUIRE(plain);
  CHECK(
      plain->contains("    <string>/opt/homebrew/bin/ssg</string>\n    <string>daemon</string>\n"
                      "    <string>--config</string>\n    <string>/Users/a/.config/ssg/init.lua</string>\n  </array>"));
  CHECK(plain->contains("<key>SSG_SOCKET</key><string>/Users/a/ssg.sock</string>"));

  options.prompt = false;
  options.menu = false;
  options.listen_only = true;
  options.record_path = "/tmp/events.jsonl";
  auto full = cli::service_plist("/opt/homebrew/bin/ssg", options, "/log");
  REQUIRE(full);
  CHECK(full->contains(
      "<string>--no-prompt</string>\n    <string>--no-menu</string>\n    <string>--listen-only</string>\n"
      "    <string>--record</string>\n    <string>/tmp/events.jsonl</string>\n"));
}

TEST_CASE("daemon and service start share the optional menu setting") {
  char flag[] = "--no-menu";
  char* args[] = {flag};
  for (auto command : {"daemon", "service start"}) {
    auto plain = cli::daemon_options(command, {});
    REQUIRE(plain);
    CHECK(plain->menu);
    auto hidden = cli::daemon_options(command, args);
    REQUIRE(hidden);
    CHECK_FALSE(hidden->menu);
    CHECK(hidden->prompt);
    CHECK_FALSE(hidden->listen_only);
  }
}

TEST_CASE("the launchd job escapes paths, and refuses one XML cannot hold") {
  DaemonOptions options;
  options.config_path = "/Users/a/R&D <x>/init.lua";
  auto plist = cli::service_plist("/ssg", options, "/log");
  REQUIRE(plist);
  CHECK(plist->contains("<string>/Users/a/R&amp;D &lt;x&gt;/init.lua</string>"));

  options.config_path = "/a\nb";
  CHECK_FALSE(cli::service_plist("/ssg", options, "/log"));
  options.config_path = "/a\xff";
  CHECK_FALSE(cli::service_plist("/ssg", options, "/log"));
}

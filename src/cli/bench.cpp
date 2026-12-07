// ssg bench: how long from asking to the app being in front, as ssg observes it.

#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <format>
#include <map>
#include <optional>
#include <print>
#include <vector>

#include "cli/cli.hpp"

extern char** environ;

namespace ssg::cli {
namespace {

struct Sample {
  double ms = 0;
  std::string via;
};

void report(std::string_view label, std::vector<Sample> samples) {
  if (samples.empty()) return;
  std::ranges::sort(samples, {}, &Sample::ms);
  auto at = [&](double q) {
    return samples[std::min(samples.size() - 1, static_cast<std::size_t>(q * static_cast<double>(samples.size())))].ms;
  };
  std::map<std::string, int> vias;
  for (const auto& s : samples) vias[s.via]++;
  std::string via_text;
  for (const auto& [via, n] : vias) via_text += std::format("{}{}={}", via_text.empty() ? "" : " ", via, n);
  std::println("{:<10} n={:<4} p50={:6.1f} ms  p90={:6.1f} ms  max={:6.1f} ms  {}", label, samples.size(), at(0.5),
               at(0.9), samples.back().ms, via_text);
}

int spawn_shell(const std::string& command) {
  pid_t pid = 0;
  const char* argv[] = {"/bin/sh", "-c", command.c_str(), nullptr};
  if (posix_spawn(&pid, "/bin/sh", nullptr, nullptr, const_cast<char**>(argv), environ) != 0) return -1;
  int status = 0;
  waitpid(pid, &status, 0);
  return status;
}

}  // namespace

int run_bench(std::span<char*> args) {
  std::vector<std::string> apps;
  int n = 20;
  std::string command;
  for (std::size_t i = 0; i < args.size(); ++i) {
    std::string_view arg = args[i];
    if (arg == "-n" && i + 1 < args.size()) {
      std::string_view value = args[++i];
      auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), n);
      if (ec != std::errc() || end != value.data() + value.size() || n < 1 || n > 10000) {
        std::println(stderr, "ssg bench: -n wants a count from 1 to 10000, not '{}'", value);
        return kUsage;
      }
    } else if (arg == "--command" && i + 1 < args.size()) {
      command = args[++i];
    } else if (!arg.starts_with('-')) {
      apps.emplace_back(arg);
    } else {
      apps.clear();
      break;
    }
  }
  if (apps.size() != 2) {
    std::println(stderr, "usage: ssg bench <bundle-id> <bundle-id> [-n N] [--command 'CMD {{}}']");
    std::println(stderr, "  Alternates between two apps N times and reports the time until each is in front.");
    std::println(stderr, "  --command runs CMD with {{}} replaced by the bundle id instead of summoning,");
    std::println(stderr, "  timed to the same point, so another tool can be compared with ssg.");
    return kUsage;
  }

  auto client = connect();
  if (!client) return client.error();

  // Remember the front app, to put it back afterwards.
  std::string home;
  if (auto state = call(*client, "state", "{}"); state && state->ok) {
    glz::generic v;
    if (!glz::read_json(v, state->result) && v["front"].is_number()) {
      auto front = v["front"].get<double>();
      for (auto& app : v["apps"].get_array()) {
        if (app["pid"].get<double>() == front) home = app["app"]["bundle_id"].get<std::string>();
      }
    }
  }

  auto bring = [&](const std::string& app) -> std::expected<Sample, std::string> {
    auto start = std::chrono::steady_clock::now();
    std::optional<proto::ClientReply> reply;
    std::string via;
    if (command.empty()) {
      auto r = call(*client, "summon", std::format(R"({{"app":{}}})", json_string(app)));
      if (!r) return std::unexpected(std::string("no reply"));
      reply = *r;
    } else {
      // Ask ssg to report when the app is in front, then ping on the same
      // connection: the pong proves the wait is registered before CMD runs.
      auto watcher = connect();
      if (!watcher) return std::unexpected(std::string("cannot connect"));
      std::string cmd = command;
      if (auto pos = cmd.find("{}"); pos != std::string::npos) cmd.replace(pos, 2, app);
      (void)watcher->send(
          proto::request_line(1, "wait.front", std::format(R"({{"app":{},"timeout_ms":5000}})", json_string(app))));
      (void)watcher->send(proto::request_line(2, "ping", "{}"));
      std::optional<std::string> waited;
      while (true) {
        auto line = watcher->receive(std::chrono::seconds(6));
        if (!line) return std::unexpected(line.error());
        if (line->find(R"("id":2,)") != std::string::npos) break;
        waited = *line;  // the app was already in front
      }
      start = std::chrono::steady_clock::now();
      if (!waited) {
        spawn_shell(cmd);
        auto line = watcher->receive(std::chrono::seconds(6));
        if (!line) return std::unexpected(line.error());
        waited = *line;
      }
      auto r = proto::parse_reply(*waited);
      if (!r) return std::unexpected(r.error());
      reply = *r;
      via = "command";
    }
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    if (!reply->ok) return std::unexpected(reply->message);
    if (via.empty()) {
      glz::generic v;
      if (!glz::read_json(v, reply->result)) via = text(v, "via");
    }
    return Sample{ms, via};
  };

  // One unmeasured round launches whichever app is not running.
  for (const auto& app : apps) {
    if (auto s = bring(app); !s) {
      std::println(stderr, "ssg: {}: {}", app, s.error());
      return kFailed;
    }
  }

  std::map<std::string, std::vector<Sample>> results;
  for (int i = 0; i < n; ++i) {
    for (const auto& app : apps) {
      auto s = bring(app);
      if (!s) {
        std::println(stderr, "ssg: {}: {}", app, s.error());
        continue;
      }
      results[app].push_back(*s);
    }
  }
  std::println("time from request until macOS reports the app active ({})",
               command.empty() ? "ssg summon" : std::format("command: {}", command));
  std::vector<Sample> all;
  for (const auto& [app, samples] : results) {
    report(app, samples);
    all.insert(all.end(), samples.begin(), samples.end());
  }
  report("all", all);

  if (!home.empty() && std::ranges::find(apps, home) == apps.end()) {
    (void)call(*client, "summon", std::format(R"({{"app":{}}})", json_string(home)));
  }
  return kOk;
}

}  // namespace ssg::cli

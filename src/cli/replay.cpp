// ssg replay: a recording through the reducer, with the invariants checked
// after every event. The same reducer, the same events: the same states the
// daemon was in, so a bug that broke something can be found here.

#include <cstdio>
#include <format>
#include <fstream>
#include <map>
#include <print>
#include <string>

#include "cli/cli.hpp"
#include "core/reduce.hpp"
#include "record/record.hpp"

namespace ssg::cli {

int run_replay(std::span<char*> args) {
  std::string path;
  bool trace = false;
  for (std::string_view arg : args) {
    if (arg == "--trace") {
      trace = true;
    } else if (!arg.starts_with('-') && path.empty()) {
      path = arg;
    } else {
      path.clear();
      break;
    }
  }
  if (path.empty()) {
    std::println(stderr, "usage: ssg replay <file> [--trace]");
    std::println(stderr, "  Runs a recording (ssg daemon --record FILE) through the reducer, checks ssg's");
    std::println(stderr, "  invariants after every event, and summarises it. --trace prints each event");
    std::println(stderr, "  and the effects it caused.");
    return kUsage;
  }
  std::ifstream in(path);
  if (!in) {
    std::println(stderr, "ssg: cannot read {}", path);
    return kFailed;
  }

  State state;
  InvariantChecker invariants;
  std::map<std::string_view, std::size_t> events;
  std::map<std::string_view, std::size_t> effects;
  std::size_t n = 0;
  Time first{};
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty()) continue;
    ++n;
    auto event = record::parse(line);
    if (!event) {
      std::println(stderr, "ssg: {} line {}: {}", path, n, event.error());
      return kFailed;
    }
    if (n == 1 && !std::holds_alternative<Started>(*event)) {
      std::println(stderr, "ssg: {} does not start at the daemon's start; replay needs the whole recording", path);
      return kFailed;
    }
    Time at = std::visit([](const auto& e) { return e.at; }, *event);
    if (n == 1) first = at;
    events[event_name(*event)]++;
    auto caused_effects = reduce_in_place(state, *event);
    std::string caused;
    for (const auto& effect : caused_effects) {
      std::string_view name = kEffectNames[effect.index()];
      effects[name]++;
      if (trace) caused += std::format("{}{}", caused.empty() ? " -> " : ", ", name);
    }
    if (trace) {
      std::println("#{:<6} {:>10.1f} ms  {}{}", n, std::chrono::duration<double, std::milli>(at - first).count(),
                   event_name(*event), caused);
    }
    if (auto broken = invariants.check(state)) {
      std::println(stderr, "ssg: invariant broken after event #{} ({}): {}", n, event_name(*event), *broken);
      return kFailed;
    }
  }
  if (n == 0) {
    std::println(stderr, "ssg: {} is empty", path);
    return kFailed;
  }

  auto list = [](const auto& counts) {
    std::string out;
    for (const auto& [name, count] : counts) out += std::format("{}{} {}", out.empty() ? "" : ", ", name, count);
    return out;
  };
  std::println("replayed {} events, invariants held after every one", n);
  std::println("  events:  {}", list(events));
  std::println("  effects: {}", list(effects));
  std::println("  at the end: {} apps, {} windows, {} bindings, {} hooks", state.apps.size(), state.windows.size(),
               state.bindings.size(), state.hooks.size());
  return kOk;
}

}  // namespace ssg::cli

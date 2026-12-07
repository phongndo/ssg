#include "core/reduce.hpp"

#include <doctest/doctest.h>

#include <algorithm>
#include <map>
#include <random>
#include <set>

using namespace ssg;
using namespace std::chrono_literals;

namespace {

const AppRef kNotion{"notion.id", "/Applications/Notion.app"};
const AppRef kSlack{"com.tinyspeck.slackmacgap", "/Applications/Slack.app"};
const AppRef kRex{"com.superlogical.rex", "/Applications/Rex.app"};

Window window(WindowId id, Pid pid) {
  Window w;
  w.id = id;
  w.pid = pid;
  return w;
}

// Drives the reducer like the daemon does and keeps the effects for checks.
struct Harness {
  State state;
  std::vector<Effect> effects;
  Time now{1s};

  Harness() {
    Capabilities caps;
    caps.accessibility = caps.event_tap = caps.skylight_front = true;
    feed(Started{{{10, kRex}, {20, kNotion}, {30, kSlack}}, Pid{10}, caps, "/cfg/init.lua", now});
    feed(ConfigLoaded{{}, now});
  }

  std::vector<Effect>& feed(const Event& event) {
    auto step = reduce(std::move(state), event);
    state = std::move(step.state);
    effects = std::move(step.effects);
    return effects;
  }

  std::vector<Effect>& request(Command command, std::string id = "1") {
    return feed(RequestReceived{{1, std::move(id)}, std::move(command), now});
  }

  Time advance(std::chrono::nanoseconds d) { return now += d; }

  template <class T>
  std::vector<T> all() const {
    std::vector<T> out;
    for (const auto& e : effects) {
      if (auto* t = std::get_if<T>(&e)) out.push_back(*t);
    }
    return out;
  }

  template <class T>
  T only() const {
    auto found = all<T>();
    REQUIRE(found.size() == 1);
    return found.front();
  }

  template <class R>
  R reply() const {
    auto r = only<Reply>();
    auto* response = std::get_if<R>(&r.response);
    REQUIRE(response);
    return *response;
  }
};

}  // namespace

TEST_CASE("start-up seeds the active-app order and loads the config") {
  auto step = reduce(State{}, Started{{{1, kSlack}, {2, kNotion}}, Pid{2}, {}, "/x/init.lua", 0ns});
  REQUIRE(step.state.apps.size() == 2);
  CHECK(step.state.apps.front().pid == 2);  // the front app moves first
  CHECK(step.state.front == 2);
  CHECK(std::get<LoadConfig>(step.effects.back()).path == "/x/init.lua");
}

TEST_CASE("summoning a running app activates it and replies once it is in front") {
  Harness h;
  h.request(Summon{kNotion.bundle_id, ""});
  CHECK(h.only<Activate>().pid == 20);
  auto deadline = h.only<StartDeadline>();
  CHECK(deadline.at == h.now + kActivateTimeout);

  h.advance(9ms);
  h.feed(AppActivated{20, h.now});
  auto done = h.reply<Summoned>();
  CHECK(done.app == kNotion.bundle_id);
  CHECK(done.via == "activate");
  CHECK(done.latency_ms == doctest::Approx(9.0));
  CHECK(h.state.front == 20);
  CHECK(h.state.apps.front().pid == 20);
  CHECK_FALSE(h.state.summon);

  // The deadline arriving later changes nothing.
  h.feed(DeadlineFired{deadline.id, h.now + 1s});
  CHECK(h.effects.empty());
}

TEST_CASE("summoning the front app answers at once") {
  Harness h;
  h.request(Summon{kRex.bundle_id, ""});
  auto done = h.reply<Summoned>();
  CHECK(done.via == "none");
  CHECK(h.all<Activate>().empty());
}

TEST_CASE("a summon that times out falls back to SkyLight, then fails") {
  Harness h;
  h.request(Summon{kSlack.bundle_id, ""});
  auto first = h.only<StartDeadline>();

  h.feed(DeadlineFired{first.id, first.at});
  CHECK(h.only<ForceFront>().pid == 30);
  auto second = h.only<StartDeadline>();
  CHECK(second.at == first.at + kForceTimeout);

  SUBCASE("SkyLight works") {
    h.feed(AppActivated{30, first.at + 1ms});
    CHECK(h.reply<Summoned>().via == "skylight");
  }
  SUBCASE("nothing works") {
    h.feed(DeadlineFired{second.id, second.at});
    CHECK(h.reply<Failure>().code == "timeout");
    CHECK_FALSE(h.state.summon);
  }
}

TEST_CASE("without SkyLight a timed-out summon fails straight away") {
  Harness h;
  h.state.caps.skylight_front = false;
  h.request(Summon{kSlack.bundle_id, ""});
  auto deadline = h.only<StartDeadline>();
  h.feed(DeadlineFired{deadline.id, deadline.at});
  CHECK(h.reply<Failure>().code == "timeout");
  CHECK(h.all<ForceFront>().empty());
}

TEST_CASE("summoning an app that is not running launches it") {
  Harness h;
  AppRef obsidian{"md.obsidian", "/Applications/Obsidian.app"};
  h.request(Summon{obsidian.bundle_id, obsidian.path});
  CHECK(h.only<Launch>().app == obsidian);

  h.advance(400ms);
  h.feed(AppLaunched{{40, obsidian}, h.now});
  CHECK(h.only<WatchWindows>().pid == 40);
  CHECK(h.all<Reply>().empty());
  h.advance(100ms);
  h.feed(AppActivated{40, h.now});
  auto done = h.reply<Summoned>();
  CHECK(done.via == "launch");
  CHECK(done.pid == 40);
  CHECK(done.latency_ms == doctest::Approx(500.0));
}

TEST_CASE("a launch that fails ends the summon at once") {
  Harness h;
  h.request(Summon{"com.example.gone", ""});
  h.feed(LaunchFailed{"com.example.gone", "no app has the bundle id com.example.gone", h.now});
  CHECK(h.reply<Failure>().code == "launch_failed");
  CHECK_FALSE(h.state.summon);
}

TEST_CASE("the latest summon wins") {
  Harness h;
  h.request(Summon{kNotion.bundle_id, ""}, "1");
  h.request(Summon{kSlack.bundle_id, ""}, "2");
  auto replies = h.all<Reply>();
  REQUIRE(replies.size() == 1);
  CHECK(replies[0].to.id == "1");
  CHECK(std::get<Failure>(replies[0].response).code == "superseded");
  CHECK(h.only<Activate>().pid == 30);

  // The first app arriving late does not complete the second summon.
  h.feed(AppActivated{20, h.now});
  CHECK(h.all<Reply>().empty());
  h.feed(AppActivated{30, h.now});
  CHECK(h.only<Reply>().to.id == "2");
}

TEST_CASE("summoning the front app while another summon is in flight still activates it") {
  Harness h;  // Rex (10) is in front
  h.request(Summon{kSlack.bundle_id, ""}, "1");
  h.request(Summon{kRex.bundle_id, ""}, "2");
  CHECK(h.only<Activate>().pid == 10);
  auto deadline = h.only<StartDeadline>();

  SUBCASE("Slack arrives, then Rex") {
    h.feed(AppActivated{30, h.now});
    CHECK(h.all<Reply>().empty());
    h.feed(AppActivated{10, h.now + 5ms});
    CHECK(h.only<Reply>().to.id == "2");
  }
  SUBCASE("Slack never came, so Rex stayed in front") {
    h.feed(DeadlineFired{deadline.id, deadline.at});
    CHECK(h.reply<Summoned>().app == kRex.bundle_id);
    CHECK(h.all<ForceFront>().empty());
  }
}

TEST_CASE("an app quitting mid-summon fails the summon") {
  Harness h;
  h.request(Summon{kSlack.bundle_id, ""});
  h.feed(AppTerminated{30, h.now});
  CHECK(h.reply<Failure>().code == "terminated");
  CHECK(std::ranges::none_of(h.state.apps, [](const RunningApp& a) { return a.pid == 30; }));
}

TEST_CASE("focus.previous summons the most recently active other app") {
  Harness h;
  h.feed(AppActivated{30, h.now});  // Slack, then Rex was before it
  h.request(FocusPrevious{});
  CHECK(h.only<Activate>().pid == 10);

  Harness alone;
  alone.state.apps.resize(1);
  alone.request(FocusPrevious{});
  CHECK(alone.reply<Failure>().code == "no_previous");
}

TEST_CASE("a key bound to a Lua function calls it, and its commands run like a key's") {
  Harness h;
  Chord alt_m{0x2E, kAlt};
  LuaFunction fn{3, 1};
  h.feed(ConfigLoaded{{{alt_m, fn, "init.lua:4"}}, h.now});

  h.feed(KeyDown{alt_m, true, h.now});
  CHECK(h.effects.empty());
  h.feed(KeyDown{alt_m, false, h.now});
  CHECK(h.only<CallLua>().function == fn);

  h.feed(ScriptCommand{Summon{kSlack.bundle_id, ""}, h.now});
  CHECK(h.only<Activate>().pid == 30);
  CHECK(h.all<Reply>().empty());  // nobody to answer
}

TEST_CASE("windows follow their apps, and late window events are ignored") {
  Harness h;
  Window a{1, 10, "a", {0, 0, 800, 600}};
  Window b{2, 10, "b", {10, 10, 400, 300}};
  h.feed(WindowsListed{10, {a, b}, WindowId{2}, h.now});
  REQUIRE(h.state.windows.size() == 2);
  CHECK(h.state.focused.at(10) == 2);

  Window moved = a;
  moved.frame = {100, 100, 800, 600};
  h.feed(WindowUpdated{moved, h.now});
  CHECK(h.state.windows[0].frame == Rect{100, 100, 800, 600});
  h.feed(WindowFocused{10, 1, h.now});
  CHECK(h.state.focused.at(10) == 1);

  // A listing replaces the app's windows: b closed.
  h.feed(WindowsListed{10, {moved}, WindowId{1}, h.now});
  CHECK(h.state.windows.size() == 1);

  // Updates for windows or apps ssg does not know change nothing.
  h.feed(WindowUpdated{b, h.now});
  h.feed(WindowFocused{10, 2, h.now});
  h.feed(WindowsListed{999, {window(3, 999)}, std::nullopt, h.now});
  CHECK(h.state.windows.size() == 1);
  CHECK(h.state.focused.at(10) == 1);
  // Another app cannot claim a window id that is taken.
  h.feed(WindowsListed{20, {window(1, 20)}, std::nullopt, h.now});
  CHECK(h.state.windows.size() == 1);

  h.feed(AppTerminated{10, h.now});
  CHECK(h.only<UnwatchWindows>().pid == 10);
  CHECK(h.state.windows.empty());
  CHECK(h.state.focused.empty());
}

TEST_CASE("an app keeps at most kMaxWindowsPerApp windows") {
  Harness h;
  std::vector<Window> many(kMaxWindowsPerApp + 10);
  for (std::size_t i = 0; i < many.size(); ++i) many[i] = window(static_cast<WindowId>(i + 1), 10);
  h.feed(WindowsListed{10, many, std::nullopt, h.now});
  CHECK(h.state.windows.size() == kMaxWindowsPerApp);
}

TEST_CASE("ssg watches the windows of every app it knows") {
  auto step = reduce(State{}, Started{{{1, kSlack}, {2, kNotion}}, Pid{2}, {}, "/x/init.lua", 0ns});
  std::set<Pid> watched;
  for (const auto& e : step.effects) {
    if (auto* w = std::get_if<WatchWindows>(&e)) watched.insert(w->pid);
  }
  CHECK(watched == std::set<Pid>{1, 2});
  step = reduce(std::move(step.state), AppLaunched{{3, kRex}, 0ns});
  REQUIRE(step.effects.size() == 1);
  CHECK(std::get<WatchWindows>(step.effects[0]).pid == 3);
}

TEST_CASE("a bound key runs its command; repeats and unbound keys do nothing") {
  Harness h;
  Chord alt_o{0x1F, kAlt};
  h.feed(ConfigLoaded{{{alt_o, Summon{kNotion.bundle_id, ""}, "init.lua:1"}}, h.now});
  REQUIRE(find_binding(h.state, alt_o));
  CHECK_FALSE(find_binding(h.state, Chord{0x1F, kCmd}));

  h.feed(KeyDown{alt_o, true, h.now});
  CHECK(h.effects.empty());
  h.feed(KeyDown{alt_o, false, h.now});
  CHECK(h.only<Activate>().pid == 20);
  CHECK(h.all<Reply>().empty());  // nobody to answer
}

TEST_CASE("wait.front answers now, on activation, or on timeout") {
  Harness h;
  h.request(WaitFront{kRex.bundle_id, 1000});
  CHECK(h.reply<Fronted>().latency_ms == 0);

  h.request(WaitFront{kSlack.bundle_id, 1000}, "w");
  auto deadline = h.only<StartDeadline>();
  h.advance(30ms);
  h.feed(AppActivated{30, h.now});
  CHECK(h.reply<Fronted>().latency_ms == doctest::Approx(30.0));
  h.feed(DeadlineFired{deadline.id, h.now});
  CHECK(h.effects.empty());

  h.request(WaitFront{kNotion.bundle_id, 50}, "t");
  deadline = h.only<StartDeadline>();
  h.feed(DeadlineFired{deadline.id, deadline.at});
  CHECK(h.reply<Failure>().code == "timeout");
}

TEST_CASE("wait.front refuses more waiters than kMaxWaits") {
  Harness h;
  for (std::size_t i = 0; i < kMaxWaits; ++i) {
    h.request(WaitFront{kNotion.bundle_id, 1000}, std::to_string(i));
    h.only<StartDeadline>();
  }
  h.request(WaitFront{kNotion.bundle_id, 1000}, "over");
  CHECK(h.reply<Failure>().code == "busy");
}

TEST_CASE("a failed reload keeps the bindings that last loaded") {
  Harness h;
  Chord alt_o{0x1F, kAlt};
  h.feed(ConfigLoaded{{{alt_o, Ping{}, "init.lua:1"}}, h.now});
  h.request(Reload{});
  CHECK(h.only<LoadConfig>().path == "/cfg/init.lua");
  h.feed(ConfigFailed{"init.lua:3: boom", h.now});
  CHECK(h.reply<Failure>().code == "config");
  CHECK(h.state.bindings.size() == 1);
  CHECK(h.state.config.error == "init.lua:3: boom");

  h.request(Reload{});
  h.feed(ConfigLoaded{{}, h.now});
  CHECK(h.reply<Reloaded>().bindings == 0);
  CHECK(h.state.config.error.empty());
}

TEST_CASE("doctor reports what needs attention") {
  Harness h;
  h.state.caps = {};
  h.request(Doctor{});
  auto report = h.reply<DoctorReport>();
  CHECK(report.findings.size() >= 3);
}

// Random event sequences, checking invariants after every step and that every
// request gets exactly one reply once outstanding deadlines have fired.
TEST_CASE("property: every request is answered exactly once and state stays consistent") {
  const std::vector<AppRef> apps = {kRex, kNotion, kSlack, {"md.obsidian", ""}, {"com.apple.finder", ""}};

  for (unsigned seed = 1; seed <= 300; ++seed) {
    std::mt19937 rng(seed);
    auto pick = [&](std::size_t n) { return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng); };

    State state;
    Time now{0};
    std::map<std::string, int> replies;
    std::set<std::string> requests;
    std::map<std::uint64_t, Time> deadlines;
    Pid next_pid = 100;
    int next_id = 0;

    auto apply = [&](this auto& self, const Event& event) -> void {
      auto step = reduce(std::move(state), event);
      state = std::move(step.state);
      for (const auto& effect : step.effects) {
        if (auto* r = std::get_if<Reply>(&effect)) ++replies[r->to.id];
        if (auto* d = std::get_if<StartDeadline>(&effect)) deadlines[d->id] = d->at;
        if (std::get_if<LoadConfig>(&effect)) self(ConfigLoaded{{}, now});
      }

      std::set<Pid> pids;
      for (const auto& a : state.apps) CHECK(pids.insert(a.pid).second);
      if (state.front && pids.contains(*state.front)) CHECK(state.apps.front().pid == *state.front);
      std::set<WindowId> ids;
      for (const auto& w : state.windows) {
        CHECK(ids.insert(w.id).second);
        CHECK(pids.contains(w.pid));
      }
      for (auto [pid, id] : state.focused) {
        CHECK(pids.contains(pid));
        CHECK(ids.contains(id));
      }
    };
    // Window ids are drawn from a small range so that apps collide.
    auto random_windows = [&](Pid pid) {
      std::vector<Window> out(pick(4));
      for (auto& w : out) w = {static_cast<WindowId>(1 + pick(12)), pid, "w", {0, 0, 100, 100}};
      return out;
    };
    auto any_pid = [&]() -> Pid {
      // Usually a running app, sometimes one that has quit.
      if (state.apps.empty() || pick(5) == 0) return next_pid - 1 - static_cast<Pid>(pick(3));
      return state.apps[pick(state.apps.size())].pid;
    };

    Capabilities caps;
    caps.skylight_front = seed % 2 == 0;
    apply(Started{{}, std::nullopt, caps, "/cfg", now});
    for (int i = 0; i < 60; ++i) {
      now += std::chrono::milliseconds(pick(200));
      switch (pick(9)) {
        case 0: apply(AppLaunched{{next_pid++, apps[pick(apps.size())]}, now}); break;
        case 1:
          if (!state.apps.empty()) apply(AppTerminated{state.apps[pick(state.apps.size())].pid, now});
          break;
        case 2:
          if (!state.apps.empty()) apply(AppActivated{state.apps[pick(state.apps.size())].pid, now});
          break;
        case 6: {
          Pid pid = any_pid();
          auto windows = random_windows(pid);
          std::optional<WindowId> focused;
          if (!windows.empty() && pick(2)) focused = windows[pick(windows.size())].id;
          apply(WindowsListed{pid, windows, focused, now});
          break;
        }
        case 7: {
          Pid pid = any_pid();
          apply(WindowUpdated{{static_cast<WindowId>(1 + pick(12)), pid, "moved", {10, 10, 50, 50}}, now});
          break;
        }
        case 8: apply(WindowFocused{any_pid(), static_cast<WindowId>(1 + pick(12)), now}); break;
        case 3: {
          // Fire every deadline that is due.
          std::vector<std::uint64_t> due;
          for (auto [id, at] : deadlines) {
            if (at <= now) due.push_back(id);
          }
          for (auto id : due) {
            deadlines.erase(id);
            apply(DeadlineFired{id, now});
          }
          break;
        }
        default: {
          std::string id = std::to_string(next_id++);
          requests.insert(id);
          Command commands[] = {Summon{apps[pick(apps.size())].bundle_id, ""}, FocusPrevious{},
                                WaitFront{apps[pick(apps.size())].bundle_id, 300}, Ping{}, Reload{}};
          apply(RequestReceived{{1, id}, commands[pick(std::size(commands))], now});
        }
      }
    }
    // Let every outstanding deadline fire.
    while (!deadlines.empty()) {
      auto [id, at] = *deadlines.begin();
      deadlines.erase(deadlines.begin());
      now = std::max(now, at);
      apply(DeadlineFired{id, now});
    }

    for (const auto& id : requests) {
      CHECK_MESSAGE(replies[id] == 1, "seed ", seed, " request ", id);
    }
    CHECK_FALSE(state.summon);
    CHECK(state.waits.empty());
  }
}

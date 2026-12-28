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

  // Three running apps, Rex in front; each shows one window unless
  // `windows` is false.
  explicit Harness(bool windows = true) {
    Capabilities caps;
    caps.accessibility = caps.event_tap = caps.skylight_front = true;
    feed(Started{{{10, kRex}, {20, kNotion}, {30, kSlack}}, Pid{10}, caps, "/cfg/init.lua", now});
    feed(ConfigLoaded{{}, {}, now});
    if (windows) {
      for (Pid pid : {10, 20, 30})
        feed(WindowsListed{pid, {window(static_cast<WindowId>(pid), pid)}, std::nullopt, now});
    }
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

TEST_CASE("only changed screen snapshots call the screen hook, without a window") {
  Harness h;
  LuaFunction fn{1, 2};
  h.feed(ConfigLoaded{{}, {{std::string(kScreenChanged), fn, "test"}}, h.now});
  Screen s{1, "Built-in", {0, 0, 1728, 1117}, {0, 33, 1728, 1084}, 4};
  h.feed(ScreensChanged{{s}, h.now});
  CHECK(h.only<CallLua>().function == fn);
  h.feed(ScreensChanged{{s}, h.now});
  CHECK(h.effects.empty());
  s.visible.h = 996;
  h.feed(ScreensChanged{{s}, h.now});
  CHECK_FALSE(h.only<CallLua>().window);
  CHECK(h.state.screens.front() == s);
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

TEST_CASE("a state request has just one synchronous reply, addressed to the caller") {
  Harness h;
  h.request(QueryState{}, R"("query")");
  REQUIRE(h.effects.size() == 1);
  CHECK(h.only<ReplyState>().to == ReplyTo{1, R"("query")"});
  CHECK(kEffectNames[h.effects.front().index()] == "Reply");
  h.feed(ScriptCommand{QueryState{}, h.now});
  CHECK(h.effects.empty());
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
  h.feed(ConfigLoaded{{{alt_m, fn, "init.lua:4"}}, {}, h.now});

  h.feed(KeyDown{alt_m, true, h.now});
  CHECK(h.effects.empty());
  h.feed(KeyDown{alt_m, false, h.now});
  CHECK(h.only<CallLua>().function == fn);

  h.feed(ScriptCommand{Summon{kSlack.bundle_id, ""}, h.now});
  CHECK(h.only<Activate>().pid == 30);
  CHECK(h.all<Reply>().empty());  // nobody to answer
}

TEST_CASE("windows follow their apps, and late window events are ignored") {
  Harness h(false);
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
  Harness h(false);
  std::vector<Window> many(kMaxWindowsPerApp + 10);
  for (std::size_t i = 0; i < many.size(); ++i) many[i] = window(static_cast<WindowId>(i + 1), 10);
  h.feed(WindowsListed{10, many, std::nullopt, h.now});
  CHECK(h.state.windows.size() == kMaxWindowsPerApp);
}

TEST_CASE("an app running without a window showing is reopened, as the Dock does") {
  Harness h;
  // Slack closed its window and runs in the background.
  h.feed(WindowsListed{30, {}, std::nullopt, h.now});
  h.request(Summon{kSlack.bundle_id, ""});
  CHECK(h.only<Reopen>().pid == 30);
  CHECK(h.all<Activate>().empty());
  h.advance(40ms);
  h.feed(AppActivated{30, h.now});
  CHECK(h.reply<Summoned>().via == "reopen");

  // In front without a window: not "already in front"; reopen, and finish
  // when the window shows, since no activation comes.
  h.feed(WindowsListed{30, {}, std::nullopt, h.now});
  h.request(Summon{kSlack.bundle_id, ""});
  CHECK(h.only<Reopen>().pid == 30);
  h.advance(60ms);
  h.feed(WindowsListed{30, {window(31, 30)}, WindowId{31}, h.now});
  auto done = h.reply<Summoned>();
  CHECK(done.via == "reopen");
  CHECK(done.latency_ms == doctest::Approx(60.0));

  // Only minimized windows count as none showing.
  Window minimized = window(31, 30);
  minimized.minimized = true;
  h.feed(WindowUpdated{minimized, h.now});
  h.request(Summon{kSlack.bundle_id, ""});
  CHECK(h.only<Reopen>().pid == 30);
}

TEST_CASE("launch = false summons a running app but never launches one") {
  Harness h;
  Summon notion{kNotion.bundle_id, "", false};
  h.request(notion);
  CHECK(h.only<Activate>().pid == 20);
  h.feed(AppActivated{20, h.now});

  h.request(Summon{"md.obsidian", "", false});
  CHECK(h.reply<Failure>().code == "not_running");
  CHECK(h.all<Launch>().empty());
}

TEST_CASE("window.frame sets a frame and replies with where it ended up") {
  Harness h;
  // Fractions round to whole points.
  h.request(WindowFrame{20, 0.4, 25.6, 800.2, 600});
  auto move = h.only<MoveWindow>();
  CHECK(move.pid == 20);
  CHECK(move.target == Rect{0, 26, 800, 600});
  h.advance(5ms);
  // Terminal-like apps snap to a grid: the reply has the frame they took.
  Window snapped = window(20, 20);
  snapped.frame = {0, 26, 796, 598};
  h.feed(WindowFramed{20, move.seq, snapped, "", h.now});
  auto done = h.reply<Framed>();
  CHECK(done.frame == snapped.frame);
  CHECK(done.via == "set");
  CHECK(done.latency_ms == doctest::Approx(5.0));
  CHECK(h.state.windows[1].frame == snapped.frame);
  CHECK(h.state.framing.empty());

  // Already there: no Accessibility call.
  h.request(WindowFrame{20, 0, 26, 796, 598});
  CHECK(h.reply<Framed>().via == "none");
  CHECK(h.all<MoveWindow>().empty());
}

TEST_CASE("window.frame: the latest target wins, and each request is answered once") {
  Harness h;
  h.request(WindowFrame{20, 0, 0, 500, 500}, "a");
  auto first = h.only<MoveWindow>();
  h.request(WindowFrame{20, 500, 0, 500, 500}, "b");
  CHECK(h.reply<Failure>().code == "superseded");
  auto second = h.only<MoveWindow>();
  // The platform drops the first set unrun; its answer changes nothing.
  h.feed(WindowFramed{20, first.seq, std::nullopt, "replaced", h.now});
  CHECK(h.all<Reply>().empty());
  // A request for the target in flight joins it rather than setting again.
  h.request(WindowFrame{20, 500, 0, 500, 500}, "c");
  CHECK(h.only<Reply>().to.id == "b");
  CHECK(h.all<MoveWindow>().empty());
  Window there = window(20, 20);
  there.frame = {500, 0, 500, 500};
  h.feed(WindowFramed{20, second.seq, there, "", h.now});
  CHECK(h.only<Reply>().to.id == "c");
}

TEST_CASE("an inconsistent frame acknowledgement cannot replace a different window or its home") {
  for (auto wrong : {window(30, 20), window(20, 30)}) {
    Harness h;
    wrong.frame = {10, 20, 300, 400};
    auto before = h.state.windows;
    auto homes = h.state.homes;
    h.request(WindowFrame{20, 10, 20, 300, 400});
    auto move = h.only<MoveWindow>();
    h.feed(WindowFramed{20, move.seq, wrong, "", h.now});
    CHECK(h.state.windows == before);
    CHECK(h.state.homes == homes);
    CHECK_FALSE(violation(h.state));
    CHECK(h.state.framing.empty());
    CHECK(h.reply<Failure>().code == "frame_failed");
    h.feed(DeadlineFired{move.seq, h.now});
    CHECK(h.effects.empty());
  }
}

TEST_CASE("window.frame fails cleanly: unknown, minimized, closed, quit, refused, hung") {
  Harness h;
  h.request(WindowFrame{99, 0, 0, 10, 10});
  CHECK(h.reply<Failure>().code == "no_window");

  Window minimized = window(20, 20);
  minimized.minimized = true;
  h.feed(WindowUpdated{minimized, h.now});
  h.request(WindowFrame{20, 0, 0, 10, 10});
  CHECK(h.reply<Failure>().code == "window_state");

  h.request(WindowFrame{30, 0, 0, 10, 10});
  h.feed(WindowsListed{30, {}, std::nullopt, h.now});
  CHECK(h.reply<Failure>().code == "window_closed");

  h.request(WindowFrame{10, 0, 0, 10, 10});
  h.feed(AppTerminated{10, h.now});
  CHECK(h.reply<Failure>().code == "window_closed");

  h.feed(WindowsListed{30, {window(30, 30)}, std::nullopt, h.now});
  h.request(WindowFrame{30, 0, 0, 10, 10});
  auto move = h.only<MoveWindow>();
  h.feed(WindowFramed{30, move.seq, window(30, 30), "the app refused (AXError -25200)", h.now});
  CHECK(h.reply<Failure>().code == "frame_failed");

  h.request(WindowFrame{30, 0, 0, 10, 10});
  auto hung = h.only<StartDeadline>();
  CHECK(hung.at == h.now + kFrameTimeout);
  h.advance(kFrameTimeout);
  h.feed(DeadlineFired{hung.id, h.now});
  CHECK(h.reply<Failure>().code == "timeout");
  CHECK(h.state.framing.empty());
}

TEST_CASE("window.focus raises the window, then brings its app forward") {
  Harness h;
  h.request(WindowFocus{20});
  auto raise = h.only<RaiseWindow>();
  CHECK(raise.id == 20);
  CHECK(h.all<Activate>().empty());  // not before the raise has landed
  h.feed(WindowRaised{20, raise.seq, "", h.now});
  CHECK(h.only<Activate>().pid == 20);
  h.feed(AppActivated{20, h.now});
  CHECK(h.reply<Summoned>().app == kNotion.bundle_id);

  h.request(WindowFocus{99});
  CHECK(h.reply<Failure>().code == "no_window");
}

TEST_CASE("window.focus reports a failed or hung raise, a closed window, and supersedes") {
  Harness h;
  h.request(WindowFocus{20});
  auto raise = h.only<RaiseWindow>();
  h.feed(WindowRaised{30, raise.seq, "", h.now});
  CHECK(h.effects.empty());
  REQUIRE(h.state.focusing);
  h.feed(WindowRaised{20, raise.seq, "the app refused (AXError -25204)", h.now});
  CHECK(h.reply<Failure>().code == "raise_failed");

  h.request(WindowFocus{20}, "a");
  auto first = h.only<RaiseWindow>();
  h.request(WindowFocus{30}, "b");
  CHECK(h.reply<Failure>().code == "superseded");
  auto second = h.only<RaiseWindow>();
  h.feed(WindowRaised{20, first.seq, "", h.now});  // the replaced one: ignored
  CHECK(h.effects.empty());

  h.feed(WindowsListed{30, {}, std::nullopt, h.now});  // closed while raising
  CHECK(h.reply<Failure>().code == "window_closed");
  h.feed(WindowRaised{30, second.seq, "", h.now});
  CHECK(h.effects.empty());

  h.request(WindowFocus{10});
  auto hung = h.only<RaiseWindow>();
  h.advance(kRaiseTimeout);
  h.feed(DeadlineFired{hung.seq, h.now});
  CHECK(h.reply<Failure>().code == "timeout");
  CHECK_FALSE(h.state.focusing);
}

namespace {
Window at(WindowId id, Pid pid, Rect frame) {
  Window w = window(id, pid);
  w.frame = frame;
  return w;
}
}  // namespace

TEST_CASE("window.changed runs as soon as a mouse drag away from home ends") {
  Harness h;
  LuaFunction fn{1, 2};
  h.feed(ConfigLoaded{{}, {{std::string(kWindowChanged), fn, "init.lua:9"}}, h.now});
  Rect home{0, 0, 0, 0};  // the harness's windows were listed at a zero frame
  CHECK(h.state.homes.at(20) == home);

  // Dragging: moves while the button is down, nothing runs yet.
  h.feed(PointerChanged{true, false, h.now});
  h.feed(WindowUpdated{at(20, 20, {50, 50, 0, 0}), h.now});
  h.feed(WindowUpdated{at(20, 20, {90, 70, 0, 0}), h.now});
  CHECK(h.all<CallLua>().empty());
  // Released: the hook at once, about that window, with no timer.
  h.feed(PointerChanged{false, true, h.now});
  CHECK(h.all<StartDeadline>().empty());
  auto call = h.only<CallLua>();
  CHECK(call.function == fn);
  CHECK(call.window == WindowId{20});
  // A late notification of the same drag runs nothing more.
  h.feed(WindowUpdated{at(20, 20, {100, 70, 0, 0}), h.now});
  CHECK(h.all<CallLua>().empty());

  // The hook sends it home: the set's result is the home, and the move
  // notifications it causes are not a drag.
  h.request(WindowFrame{20, 0, 0, 0, 0});  // home is at a zero size; any target works
  auto move = h.only<MoveWindow>();
  h.feed(WindowUpdated{at(20, 20, {0, 0, 0, 0}), h.now});
  h.feed(WindowFramed{20, move.seq, at(20, 20, {0, 0, 0, 0}), "", h.now});
  CHECK(h.state.homes.at(20) == home);
  CHECK(h.all<CallLua>().empty());
}

TEST_CASE("a drag's move reported just after the release still counts") {
  Harness h;
  h.feed(ConfigLoaded{{}, {{std::string(kWindowChanged), LuaFunction{1, 2}, "init.lua:9"}}, h.now});
  // A quick flick: the app reports the move after the button came up.
  h.feed(PointerChanged{true, false, h.now});
  h.feed(PointerChanged{false, true, h.now});
  CHECK(h.all<CallLua>().empty());
  h.now += kLateDrag - std::chrono::milliseconds(50);
  h.feed(WindowUpdated{at(20, 20, {50, 50, 0, 0}), h.now});
  CHECK(h.only<CallLua>().window == WindowId{20});
  h.feed(WindowUpdated{at(20, 20, {60, 50, 0, 0}), h.now});  // once per window
  CHECK(h.all<CallLua>().empty());
  // Too long after the release, a move is the app's own.
  h.now += kLateDrag;
  h.feed(WindowUpdated{at(30, 30, {50, 50, 0, 0}), h.now});
  CHECK(h.all<CallLua>().empty());
}

TEST_CASE("only mouse drags count: app moves, clicks, ssg's sets and new homes do not") {
  Harness h;
  h.feed(ConfigLoaded{{}, {{std::string(kWindowChanged), LuaFunction{1, 2}, "init.lua:9"}}, h.now});
  // The app moved itself, with no button down.
  h.feed(WindowUpdated{at(20, 20, {40, 40, 0, 0}), h.now});
  CHECK(h.state.dragged.empty());
  // A click, such as the zoom button: the window moves after the release.
  h.feed(PointerChanged{true, false, h.now});
  h.feed(PointerChanged{false, false, h.now});
  h.feed(WindowUpdated{at(10, 10, {0, 0, 800, 600}), h.now});
  CHECK(h.all<CallLua>().empty());
  // ssg is setting it while the user clicks elsewhere.
  h.feed(PointerChanged{true, false, h.now});
  h.request(WindowFrame{30, 500, 0, 400, 400});
  auto move = h.only<MoveWindow>();
  h.feed(WindowUpdated{at(30, 30, {500, 0, 0, 0}), h.now});  // half-way: position set, size not yet
  CHECK(h.state.dragged.empty());
  h.feed(WindowFramed{30, move.seq, at(30, 30, {500, 0, 400, 400}), "", h.now});
  CHECK(h.state.homes.at(30) == Rect{500, 0, 400, 400});
  h.feed(PointerChanged{false, true, h.now});
  CHECK(h.all<CallLua>().empty());
  // A key snap to where it already is makes that its home too.
  h.request(WindowFrame{20, 40, 40, 0, 0});
  CHECK(h.reply<Framed>().via == "none");
  CHECK(h.state.homes.at(20) == Rect{40, 40, 0, 0});
  // Dropped exactly at home: nothing to do.
  h.feed(PointerChanged{true, false, h.now});
  h.feed(WindowUpdated{at(20, 20, {7, 7, 0, 0}), h.now});
  h.feed(WindowUpdated{at(20, 20, {40, 40, 0, 0}), h.now});
  h.feed(PointerChanged{false, true, h.now});
  CHECK(h.all<CallLua>().empty());
}

namespace {
// A harness whose config has every window hook, each its own function.
struct Hooked : Harness {
  LuaFunction created{1, 1}, closed{1, 2}, state_fn{1, 3};
  Hooked() {
    feed(ConfigLoaded{{},
                      {{std::string(kWindowCreated), created, "a"},
                       {std::string(kWindowClosed), closed, "b"},
                       {std::string(kWindowState), state_fn, "c"}},
                      now});
  }
  std::vector<CallLua> calls(LuaFunction fn) const {
    std::vector<CallLua> out;
    for (const auto& c : all<CallLua>()) {
      if (c.function == fn) out.push_back(c);
    }
    return out;
  }
};
}  // namespace

TEST_CASE("a window on another Desktop is not closed, and comes back as it was") {
  Hooked h;
  h.feed(WindowsListed{20, {at(20, 20, {5, 5, 100, 100}), window(21, 20)}, std::nullopt, h.now});
  h.state.homes[20] = Rect{1, 2, 3, 4};  // where ssg put it
  // Another Desktop shows: macOS stops reporting window 20, which still exists.
  h.feed(WindowsListed{20, {window(21, 20)}, std::nullopt, h.now, {20}});
  CHECK(h.all<CallLua>().empty());
  CHECK_FALSE(std::ranges::contains(h.state.windows, WindowId{20}, &Window::id));
  CHECK(h.state.elsewhere.at(20).frame == Rect{5, 5, 100, 100});
  CHECK(h.state.homes.at(20) == Rect{1, 2, 3, 4});
  CHECK_FALSE(violation(h.state));
  // Still elsewhere on the next listing; then its Desktop shows again.
  h.feed(WindowsListed{20, {window(21, 20)}, std::nullopt, h.now, {20}});
  CHECK(h.state.elsewhere.contains(20));
  h.feed(WindowsListed{20, {at(20, 20, {5, 5, 100, 100}), window(21, 20)}, std::nullopt, h.now});
  CHECK(h.all<CallLua>().empty());  // not created again
  CHECK(h.state.elsewhere.empty());
  CHECK(h.state.homes.at(20) == Rect{1, 2, 3, 4});

  // Closed while elsewhere: window.closed, with the window as last seen.
  h.feed(WindowsListed{20, {window(21, 20)}, std::nullopt, h.now, {20}});
  h.feed(WindowsListed{20, {window(21, 20)}, std::nullopt, h.now});
  auto gone = h.calls(h.closed);
  REQUIRE(gone.size() == 1);
  REQUIRE(gone[0].gone);
  CHECK(gone[0].gone->window.id == 20);
  CHECK(gone[0].gone->window.frame == Rect{5, 5, 100, 100});
  CHECK_FALSE(h.state.homes.contains(20));
  CHECK_FALSE(violation(h.state));
}

TEST_CASE("a listing cannot steal an id on another Desktop or create the same window twice") {
  Hooked h;
  h.feed(WindowsListed{10, {}, std::nullopt, h.now, {10}});
  Window first = at(21, 20, {10, 20, 300, 400});
  h.feed(WindowsListed{
      20, {window(10, 20), window(30, 20), first, window(20, 20), window(21, 20), window(20, 20)}, 10, h.now});
  CHECK_FALSE(violation(h.state));
  CHECK_FALSE(h.state.focused.contains(20));
  CHECK(h.state.elsewhere.at(10).pid == 10);
  CHECK(h.state.homes.at(21) == first.frame);
  CHECK(h.state.windows == std::vector<Window>{window(30, 30), first, window(20, 20)});
  REQUIRE(h.all<CallLua>().size() == 1);
  CHECK(h.only<CallLua>().window == 21);
  CHECK(h.only<CallLua>().function == h.created);
}

TEST_CASE("window.closed runs for a window that closes and for each window of an app that quits") {
  Hooked h;
  h.feed(WindowsListed{30, {window(30, 30), window(31, 30)}, std::nullopt, h.now});
  CHECK(h.calls(h.created).size() == 1);
  h.feed(WindowsListed{30, {window(31, 30)}, std::nullopt, h.now});
  REQUIRE(h.calls(h.closed).size() == 1);
  CHECK(h.calls(h.closed)[0].gone->window.id == 30);
  h.feed(WindowsListed{30, {window(31, 30), window(32, 30)}, std::nullopt, h.now, {}});
  h.feed(WindowsListed{30, {window(31, 30)}, std::nullopt, h.now, {32}});  // 32 elsewhere
  h.feed(AppTerminated{30, h.now});
  std::set<WindowId> closed;
  for (const auto& c : h.calls(h.closed)) closed.insert(c.gone->window.id);
  CHECK(closed == std::set<WindowId>{31, 32});
  CHECK(h.state.elsewhere.empty());
  CHECK_FALSE(violation(h.state));
}

TEST_CASE("window.state runs when a window is minimized, goes full screen, changes Desktop, or its app hides") {
  Hooked h;
  auto w = window(20, 20);
  w.minimized = true;
  h.feed(WindowUpdated{w, h.now});
  CHECK(h.calls(h.state_fn).size() == 1);
  h.feed(WindowUpdated{w, h.now});  // nothing changed
  CHECK(h.calls(h.state_fn).empty());
  w.minimized = false;
  w.space = 7;
  h.feed(WindowsListed{20, {w}, std::nullopt, h.now});
  CHECK(h.calls(h.state_fn).size() == 1);
  h.feed(AppHidden{20, true, h.now});
  CHECK(h.calls(h.state_fn).size() == 1);
  CHECK(std::ranges::find(h.state.apps, Pid{20}, &RunningApp::pid)->hidden);
  h.feed(AppHidden{20, true, h.now});  // already hidden
  CHECK(h.calls(h.state_fn).empty());
}

TEST_CASE("store.set keeps strings for Lua, removes empty ones, and has a limit") {
  Harness h;
  h.request(StoreSet{"tile", "{1}"});
  CHECK(h.reply<Stored>().key == "tile");
  h.request(StoreSet{"tile", "{2}"});
  CHECK(h.state.store.at("tile") == "{2}");
  h.request(StoreSet{"tile", ""});
  CHECK(h.state.store.empty());
  for (std::size_t i = 0; i < kMaxStoreKeys; ++i) h.request(StoreSet{std::to_string(i), "x"});
  h.request(StoreSet{"one more", "x"});
  CHECK(h.reply<Failure>().code == "store_full");
  h.request(StoreSet{"0", "y"});  // replacing still works
  CHECK(h.state.store.at("0") == "y");
}

TEST_CASE("window.created hooks run for windows that open, not for those already open") {
  Harness h;  // Rex, Notion and Slack each listed one window at start: no calls
  LuaFunction fn{1, 1};
  h.feed(ConfigLoaded{{}, {{std::string(kWindowCreated), fn, "init.lua:3"}}, h.now});
  CHECK(h.all<CallLua>().empty());

  // Notion opens a second window: one call, about that window.
  h.feed(WindowsListed{20, {window(20, 20), window(21, 20)}, std::nullopt, h.now});
  auto call = h.only<CallLua>();
  CHECK(call.function == fn);
  CHECK(call.window == WindowId{21});
  // Listing again, moving or retitling: nothing new.
  h.feed(WindowsListed{20, {window(20, 20), window(21, 20)}, std::nullopt, h.now});
  CHECK(h.all<CallLua>().empty());
  h.feed(WindowUpdated{window(21, 20), h.now});
  CHECK(h.all<CallLua>().empty());

  // An app launched after the start: its first window counts.
  h.feed(AppLaunched{{40, {"md.obsidian", ""}}, h.now});
  h.feed(WindowsListed{40, {window(40, 40)}, std::nullopt, h.now});
  CHECK(h.only<CallLua>().window == WindowId{40});

  // A window that closes and opens again, as Spotify's does when reopened.
  h.feed(WindowsListed{30, {}, std::nullopt, h.now});
  h.feed(WindowsListed{30, {window(30, 30)}, std::nullopt, h.now});
  CHECK(h.only<CallLua>().window == WindowId{30});
}

TEST_CASE("an app activated before its launch is reported leads the recency order") {
  Harness h;  // found by the reducer fuzzer
  h.feed(AppActivated{40, h.now});
  h.feed(AppLaunched{{40, {"md.obsidian", ""}}, h.now});
  CHECK(h.state.apps.front().pid == 40);
  CHECK_FALSE(violation(h.state));
}

TEST_CASE("a restart runs no window.created hook") {
  State state;
  Capabilities caps;
  auto step = reduce(std::move(state), Started{{{10, kRex}, {20, kNotion}}, Pid{10}, caps, "/cfg", Time{}});
  step = reduce(std::move(step.state),
                ConfigLoaded{{}, {{std::string(kWindowCreated), LuaFunction{1, 1}, "init.lua:1"}}, Time{}});
  for (Pid pid : {10, 20}) {
    step = reduce(std::move(step.state),
                  WindowsListed{pid,
                                {window(static_cast<WindowId>(pid), pid), window(static_cast<WindowId>(pid + 1), pid)},
                                std::nullopt,
                                Time{}});
    for (const auto& effect : step.effects) CHECK_FALSE(std::holds_alternative<CallLua>(effect));
  }
}

TEST_CASE("a failed command from a key is logged, not lost") {
  Harness h;
  Chord alt_o{0x1F, kAlt};
  h.feed(ConfigLoaded{{{alt_o, Summon{"md.obsidian", "", false}, "init.lua:1"}}, {}, h.now});
  h.feed(KeyDown{alt_o, false, h.now});
  auto logs = h.all<Log>();
  REQUIRE(logs.size() == 1);
  CHECK(logs[0].level == Log::Level::Error);
  CHECK(logs[0].message == "not_running: md.obsidian is not running");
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
  h.feed(ConfigLoaded{{{alt_o, Summon{kNotion.bundle_id, ""}, "init.lua:1"}}, {}, h.now});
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
  h.feed(ConfigLoaded{{{alt_o, Ping{}, "init.lua:1"}}, {}, h.now});
  h.request(Reload{});
  CHECK(h.only<LoadConfig>().path == "/cfg/init.lua");
  h.feed(ConfigFailed{"init.lua:3: boom", h.now});
  CHECK(h.reply<Failure>().code == "config");
  CHECK(h.state.bindings.size() == 1);
  CHECK(h.state.config.error == "init.lua:3: boom");

  h.request(Reload{});
  h.feed(ConfigLoaded{{}, {}, h.now});
  CHECK(h.reply<Reloaded>().bindings == 0);
  CHECK(h.state.config.error.empty());
}

TEST_CASE("overlapping reloads are each answered by the load they started") {
  Harness h;
  h.request(Reload{}, "first");
  h.feed(ScriptCommand{Reload{}, h.now});  // from a key: nobody to answer
  h.request(Reload{}, "third");
  h.feed(ConfigLoaded{{}, {}, h.now});
  auto first = h.only<Reply>();
  CHECK(first.to.id == "first");
  CHECK(std::holds_alternative<Reloaded>(first.response));
  h.feed(ConfigFailed{"init.lua:3: boom", h.now});
  CHECK(h.all<Reply>().empty());
  h.feed(ConfigFailed{"init.lua:3: boom", h.now});
  auto third = h.only<Reply>();
  CHECK(third.to.id == "third");
  CHECK(std::get<Failure>(third.response).code == "config");
  CHECK(h.state.reloads.empty());
}

TEST_CASE("a stalled Lua queue refuses excess reloads and accepts more after a load finishes") {
  Harness h;
  for (std::size_t i = 0; i < kMaxPendingReloads; ++i) {
    h.request(Reload{}, std::to_string(i));
    h.only<LoadConfig>();
  }
  h.request(Reload{}, "over");
  CHECK(h.reply<Failure>().code == "busy");
  CHECK(h.only<Reply>().to.id == "over");
  CHECK(h.all<LoadConfig>().empty());
  h.feed(ConfigFailed{"failed", h.now});
  CHECK(h.only<Reply>().to.id == "0");
  h.request(Reload{}, "next");
  h.only<LoadConfig>();
  CHECK(h.state.reloads.size() == kMaxPendingReloads);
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

  int total_hook_calls = 0;
  int changed_calls = 0;
  for (unsigned seed = 1; seed <= 300; ++seed) {
    std::mt19937 rng(seed);
    auto pick = [&](std::size_t n) { return std::uniform_int_distribution<std::size_t>(0, n - 1)(rng); };

    State state;
    InvariantChecker invariants;
    Time now{0};
    std::map<std::string, int> replies;
    std::set<std::string> requests;
    std::map<std::uint64_t, Time> deadlines;
    std::vector<MoveWindow> moves;  // sets the platform has not answered
    int hook_calls = 0;
    std::vector<RaiseWindow> raises;  // raises the platform has not answered
    Pid next_pid = 100;
    int next_id = 0;

    auto apply = [&](this auto& self, const Event& event) -> void {
      auto effects = reduce_in_place(state, event);
      auto broken = invariants.check(state);
      CHECK_MESSAGE(!broken, "seed ", seed, ": ", broken.value_or(""));
      for (const auto& effect : effects) {
        if (auto* r = std::get_if<Reply>(&effect)) ++replies[r->to.id];
        if (auto* r = std::get_if<ReplyState>(&effect)) ++replies[r->to.id];
        if (auto* d = std::get_if<StartDeadline>(&effect)) deadlines[d->id] = d->at;
        if (auto* m = std::get_if<MoveWindow>(&effect)) moves.push_back(*m);
        if (auto* r = std::get_if<RaiseWindow>(&effect)) raises.push_back(*r);
        if (auto* c = std::get_if<CallLua>(&effect); c && c->window) {
          CHECK(std::ranges::contains(state.windows, *c->window, &Window::id));
          ++hook_calls;
          if (c->function.index == 2) ++changed_calls;
        }
        if (std::get_if<LoadConfig>(&effect)) {
          self(ConfigLoaded{{},
                            {{std::string(kWindowCreated), LuaFunction{1, 1}, "init.lua:1"},
                             {std::string(kWindowChanged), LuaFunction{1, 2}, "init.lua:2"}},
                            now});
        }
      }
    };
    // Window ids are drawn from a small range so that apps collide.
    auto random_windows = [&](Pid pid) {
      std::vector<Window> out(pick(4));
      for (auto& w : out) {
        w = {static_cast<WindowId>(1 + pick(12)), pid, "w", {0, 0, 100, 100}};
        w.space = pick(3);
        w.minimized = pick(6) == 0;
      }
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
      switch (pick(13)) {
        case 12: apply(AppHidden{any_pid(), pick(2) == 0, now}); break;
        case 10: apply(PointerChanged{pick(2) == 0, pick(2) == 0, now}); break;
        case 11: {
          if (raises.empty()) break;
          std::size_t at = pick(raises.size());
          RaiseWindow r = raises[at];
          raises.erase(raises.begin() + static_cast<std::ptrdiff_t>(at));
          apply(WindowRaised{r.id, r.seq, pick(4) == 0 ? "refused" : "", now});
          break;
        }
        case 9: {
          // The platform answers a set, at random: done, refused, or replaced.
          if (moves.empty()) break;
          std::size_t at = pick(moves.size());
          MoveWindow m = moves[at];
          moves.erase(moves.begin() + static_cast<std::ptrdiff_t>(at));
          Window w{m.id, m.pid, "w", m.target};
          switch (pick(3)) {
            case 0: apply(WindowFramed{m.id, m.seq, w, "", now}); break;
            case 1: apply(WindowFramed{m.id, m.seq, w, "refused", now}); break;
            default: apply(WindowFramed{m.id, m.seq, std::nullopt, "replaced", now});
          }
          break;
        }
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
          // Some windows it no longer lists are on a Desktop not showing.
          std::vector<WindowId> elsewhere;
          for (std::size_t k = pick(3); k > 0; --k) elsewhere.push_back(static_cast<WindowId>(1 + pick(12)));
          apply(WindowsListed{pid, windows, focused, now, elsewhere});
          break;
        }
        case 7: {
          Pid pid = any_pid();
          double x = static_cast<double>(pick(3)) * 10;
          if (!state.windows.empty() && pick(2) == 0) {
            Window w = state.windows[pick(state.windows.size())];  // a real window
            w.frame = {x, 10, 50, 50};
            apply(WindowUpdated{w, now});
          } else {
            apply(WindowUpdated{{static_cast<WindowId>(1 + pick(12)), pid, "moved", {x, 10, 50, 50}}, now});
          }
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
          auto some_window = static_cast<WindowId>(1 + pick(12));
          auto coord = [&] { return static_cast<double>(pick(3)) * 100.5; };
          Command commands[] = {Summon{apps[pick(apps.size())].bundle_id, ""},
                                FocusPrevious{},
                                WaitFront{apps[pick(apps.size())].bundle_id, 300},
                                Ping{},
                                Reload{},
                                WindowFocus{some_window},
                                WindowFrame{some_window, coord(), coord(), 1 + coord(), 1 + coord()},
                                WindowFrame{some_window, coord(), coord(), 1 + coord(), 1 + coord()},
                                StoreSet{std::to_string(pick(80)), pick(4) == 0 ? "" : "v"},
                                QueryState{}};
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
    CHECK(state.framing.empty());
    CHECK_FALSE(state.focusing);
    total_hook_calls += hook_calls;
  }
  CHECK(total_hook_calls > 100);  // the hooks path was exercised
  CHECK(changed_calls > 10);      // drags ended in window.changed
  MESSAGE("hook calls: ", total_hook_calls, ", of them window.changed: ", changed_calls);
}

TEST_CASE("window.focus brings forward the process that owns the window, not another of its app") {
  Harness h;
  h.feed(AppLaunched{{40, kNotion}, h.now});  // a second Notion
  h.feed(WindowsListed{40, {window(40, 40)}, std::nullopt, h.now});
  h.feed(AppActivated{20, h.now});  // the first Notion is the more recent
  h.feed(AppActivated{10, h.now});
  h.request(WindowFocus{40});
  auto raise = h.only<RaiseWindow>();
  h.feed(WindowRaised{40, raise.seq, "", h.now});
  CHECK(h.only<Activate>().pid == 40);
}

TEST_CASE("a later summon replaces a window.focus still raising") {
  Harness h;
  h.request(WindowFocus{20}, "focus");
  auto raise = h.only<RaiseWindow>();
  h.request(Summon{kSlack.bundle_id, ""}, "summon");
  auto replies = h.all<Reply>();
  REQUIRE(replies.size() == 1);
  CHECK(replies[0].to.id == "focus");
  CHECK(std::get<Failure>(replies[0].response).code == "superseded");
  CHECK(h.only<Activate>().pid == 30);
  // The raise lands late: it no longer takes focus back.
  h.feed(WindowRaised{20, raise.seq, "", h.now});
  CHECK(h.effects.empty());
}

TEST_CASE("an app whose windows are not listed yet is activated, not asked to reopen") {
  Harness h(false);  // nothing listed since start
  h.request(Summon{kNotion.bundle_id, ""});
  CHECK(h.only<Activate>().pid == 20);
  CHECK(h.all<Reopen>().empty());
}

TEST_CASE("reopening the app in front succeeds only if a window shows") {
  Harness h(false);
  h.feed(WindowsListed{10, {}, std::nullopt, h.now});  // Rex, in front, has no window
  h.request(Summon{kRex.bundle_id, ""});
  CHECK(h.only<Reopen>().pid == 10);
  auto deadline = h.only<StartDeadline>();
  h.feed(DeadlineFired{deadline.id, h.now});
  CHECK(h.reply<Failure>().code == "no_window");

  // A minimized window restored by the reopen completes it.
  Window minimized = window(11, 10);
  minimized.minimized = true;
  h.feed(WindowsListed{10, {minimized}, std::nullopt, h.now});
  h.request(Summon{kRex.bundle_id, ""});
  CHECK(h.only<Reopen>().pid == 10);
  h.feed(WindowUpdated{window(11, 10), h.now});
  CHECK(h.reply<Summoned>().via == "reopen");
}

TEST_CASE("window.closed hooks see the window's home and app, even when its app quit") {
  Hooked h;
  h.state.homes[20] = Rect{1, 2, 3, 4};
  h.feed(AppHidden{20, true, h.now});
  h.feed(AppTerminated{20, h.now});
  auto gone = h.calls(h.closed);
  REQUIRE(gone.size() == 1);
  REQUIRE(gone[0].gone->app);
  CHECK(gone[0].gone->app->app.bundle_id == kNotion.bundle_id);
  CHECK(gone[0].gone->app->hidden);
  CHECK(gone[0].gone->home == Rect{1, 2, 3, 4});
}

TEST_CASE("only frame changes are moves, and only a drag that travelled runs window.changed") {
  Harness h;
  h.feed(ConfigLoaded{{}, {{std::string(kWindowChanged), LuaFunction{1, 2}, "init.lua:9"}}, h.now});
  // The app moved its window away from home with no button down.
  h.feed(WindowUpdated{at(20, 20, {40, 40, 10, 10}), h.now});
  // A title change while you press elsewhere: the frame is the same.
  h.feed(PointerChanged{true, false, h.now});
  Window retitled = at(20, 20, {40, 40, 10, 10});
  retitled.title = "new";
  h.feed(WindowUpdated{retitled, h.now});
  CHECK(h.state.dragged.empty());
  h.feed(PointerChanged{false, true, h.now});
  CHECK(h.all<CallLua>().empty());
  // A double-click zoom moves the window while the button is down, but the
  // pointer does not travel: a click, not a drag.
  h.feed(PointerChanged{true, false, h.now});
  h.feed(WindowUpdated{at(20, 20, {0, 0, 800, 600}), h.now});
  h.feed(PointerChanged{false, false, h.now});
  CHECK(h.all<CallLua>().empty());
}

TEST_CASE("an app that reports no focused window loses its focused entry") {
  Harness h;
  REQUIRE(h.state.focused.contains(20) == false);
  h.feed(WindowFocused{20, 20, h.now});
  CHECK(h.state.focused.at(20) == 20);
  h.feed(WindowFocused{20, 0, h.now});
  CHECK_FALSE(h.state.focused.contains(20));
}

TEST_CASE("the invariant checker catches broken ownership and membership across desktop sizes") {
  for (WindowId count : {128u, 129u, 256u, 257u, 512u, 513u}) {
    CAPTURE(count);
    State s;
    for (WindowId id = 1; id <= count; ++id) {
      auto pid = static_cast<Pid>(1 + (id - 1) / 4);
      if ((id - 1) % 4 == 0) s.apps.push_back({pid, kRex});
      s.windows.push_back(window(id, pid));
      s.homes[id] = {};
      s.focused[pid] = id;
    }
    s.front = s.apps.front().pid;
    CHECK_FALSE(violation(s));
    std::swap(s.windows[0], s.windows[4]);
    CHECK(violation(s));
    std::swap(s.windows[0], s.windows[4]);
    std::ranges::reverse(s.windows);
    CHECK_FALSE(violation(s));
    auto last = s.windows.front();
    s.windows.front().pid = -1;
    CHECK(violation(s));
    s.windows.front() = s.windows.back();
    CHECK(violation(s));
    s.windows.front() = last;
    s.focused[last.pid] = 1;
    CHECK(violation(s));
    s.focused[last.pid] = last.id;
    s.elsewhere[last.id] = last;
    CHECK(violation(s));
    s.windows.erase(s.windows.begin());
    s.focused.erase(last.pid);
    CHECK_FALSE(violation(s));
    s.framing[last.id] = {};
    CHECK(violation(s));
    s.framing.clear();
    s.homes.erase(last.id);
    CHECK(violation(s));
    s.homes[last.id + 1] = {};
    CHECK(violation(s));
    s.homes.erase(last.id + 1);
    s.homes[last.id] = {};
    CHECK_FALSE(violation(s));
    s.apps.back().pid = *s.front;
    CHECK(violation(s));
  }
}

TEST_CASE("zero ids never alias an empty invariant checker slot") {
  State s;
  s.apps = {{0, kRex}};
  s.windows = {window(0, 0)};
  s.focused[0] = 0;
  s.homes[0] = {};
  CHECK_FALSE(violation(s));
  s.windows.push_back(window(0, 0));
  CHECK(violation(s));
  s.windows.clear();
  s.homes.clear();
  CHECK(violation(s));
  s.focused.clear();
  s.apps.clear();
  s.reloads.resize(kMaxPendingReloads + 1);
  CHECK(violation(s));
}

TEST_CASE("the stream checker verifies every key even when collection sizes stay the same") {
  Harness h;
  InvariantChecker checker;
  State s = h.state;
  auto check = [&](bool valid) {
    auto failure = checker.check(s);
    CHECK(failure == violation(s));
    CHECK(failure.has_value() == !valid);
  };
  check(true);
  check(true);
  s.windows[0].pid = 900;
  check(false);
  s = h.state;
  check(true);
  s.homes.erase(10);
  s.homes[99] = {};
  check(false);
  // An accidental key mutation leaves every id in the window index but
  // duplicates one home and drops another.
  s = h.state;
  check(true);
  s.homes.begin()->first = 20;
  check(false);
  s.elsewhere[30] = s.windows.back();
  s.windows.pop_back();
  check(false);
  s = h.state;
  check(true);
  s.windows[0].id = 20;
  check(false);
  s = h.state;
  check(true);
  s.apps[1].pid = 10;
  check(false);
  s = h.state;
  check(true);
  s.focused[10] = 20;
  check(false);
  s = h.state;
  s.framing[99] = {};
  check(false);
  s = h.state;
  s.dragged.insert(99);
  check(false);
  s = h.state;
  s.focusing = PendingFocus{99, std::nullopt};
  check(false);
  s = h.state;
  s.unlisted.insert(99);
  check(false);
  s = h.state;
  s.front = 20;
  check(false);
  s = h.state;
  s.elsewhere[10] = s.windows.front();
  check(false);
  s.windows.erase(s.windows.begin());
  check(true);
  s.elsewhere.at(10).pid = 99;
  check(false);
  s = h.state;
  check(true);
}

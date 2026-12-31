// libFuzzer target for the reducer: the fuzzer's bytes choose a sequence of
// events, and after every step the state must keep its invariants. At the
// end, once every deadline has fired, every request must have been answered
// exactly once and nothing may still be pending. The random property test in
// reduce_test.cpp checks the same with a fixed set of seeds.

#include <fuzzer/FuzzedDataProvider.h>

#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "core/reduce.hpp"

namespace {

using namespace ssg;

[[noreturn]] void fail(const std::string& what) {
  std::fprintf(stderr, "reduce_fuzz: %s\n", what.c_str());
  std::abort();
}

struct Run {
  explicit Run(FuzzedDataProvider& input) : in(input) {}
  FuzzedDataProvider& in;
  State state;
  Time now{0};
  std::map<std::string, int> replies;
  std::set<std::string> requests;
  std::map<std::uint64_t, Time> deadlines;
  std::vector<MoveWindow> moves;
  std::vector<RaiseWindow> raises;
  InvariantChecker invariants;

  void apply(const Event& event) {
    auto effects = reduce_in_place(state, event);
    if (auto broken = invariants.check(state)) fail("invariant: " + *broken);
    for (const auto& effect : effects) {
      if (auto* r = std::get_if<Reply>(&effect)) ++replies[r->to.id];
      if (auto* r = std::get_if<ReplyState>(&effect)) ++replies[r->to.id];
      if (auto* d = std::get_if<StartDeadline>(&effect)) deadlines[d->id] = d->at;
      if (auto* m = std::get_if<MoveWindow>(&effect)) moves.push_back(*m);
      if (auto* r = std::get_if<RaiseWindow>(&effect)) raises.push_back(*r);
      if (auto* c = std::get_if<CallLua>(&effect); c && c->window) {
        if (!std::ranges::contains(state.windows, *c->window, &Window::id)) fail("a hook names a window that is gone");
      }
      if (std::get_if<LoadConfig>(&effect)) {
        apply(ConfigLoaded{{},
                           {{std::string(kWindowCreated), LuaFunction{1, 1}, "f:1"},
                            {std::string(kWindowChanged), LuaFunction{1, 2}, "f:2"}},
                           now});
      }
    }
  }

  Pid pid() {
    if (!state.apps.empty() && in.ConsumeIntegralInRange(0, 4) != 0) {
      return state.apps[in.ConsumeIntegralInRange<std::size_t>(0, state.apps.size() - 1)].pid;
    }
    return in.ConsumeIntegralInRange<Pid>(100, 108);
  }
  WindowId id() { return in.ConsumeIntegralInRange<WindowId>(1, 12); }
  Rect rect() {
    auto v = [&] { return static_cast<double>(in.ConsumeIntegralInRange(-2, 4)) * 100.5; };
    return {v(), v(), v(), v()};
  }
  Window window(Pid owner) {
    Window w;
    w.id = id();
    w.pid = owner;
    w.frame = rect();
    w.standard = in.ConsumeBool();
    w.minimized = in.ConsumeIntegralInRange(0, 7) == 0;
    w.fullscreen = in.ConsumeIntegralInRange(0, 7) == 0;
    w.space = in.ConsumeIntegralInRange<std::uint64_t>(0, 2);
    return w;
  }
  std::string app() {
    static const char* kApps[] = {"a", "b", "c", "d"};
    return kApps[in.ConsumeIntegralInRange(0, 3)];
  }
  Command command() {
    switch (in.ConsumeIntegralInRange(0, 13)) {
      case 13: return Toggle{};
      case 12: return Resume{};
      case 11: return Pause{};
      case 10: {
        Apply plan{{{id(), 1, 1, 300, 200}}};
        if (in.ConsumeBool()) plan.frames.push_back({id(), 301, 1, 300, 200});
        if (in.ConsumeBool()) plan.focus = WindowFocus{id()};
        plan.dry_run = in.ConsumeBool();
        return plan;
      }
      case 9: return StoreSet{std::to_string(in.ConsumeIntegralInRange(0, 80)), in.ConsumeBool() ? "" : "v"};
      case 0: return Summon{app(), "", in.ConsumeBool()};
      case 1: return FocusPrevious{};
      case 2: return WaitFront{app(), in.ConsumeIntegralInRange<std::uint32_t>(0, 500)};
      case 3: return Ping{};
      case 4: return Reload{};
      case 5: return WindowFocus{id()};
      case 6: return QueryState{};
      case 7: return Doctor{};
      default: {
        Rect r = rect();
        return WindowFrame{id(), r.x, r.y, r.w, r.h};
      }
    }
  }

  void step(int& next_request) {
    now += std::chrono::milliseconds(in.ConsumeIntegralInRange(0, 300));
    switch (in.ConsumeIntegralInRange(0, 15)) {
      case 15: {
        auto caps = state.caps;
        caps.accessibility = in.ConsumeBool();
        caps.event_tap = caps.accessibility && in.ConsumeBool();
        apply(CapabilitiesChanged{caps, now});
        break;
      }
      case 13: apply(AppHidden{pid(), in.ConsumeBool(), now}); break;
      case 0: apply(AppLaunched{{in.ConsumeIntegralInRange<Pid>(100, 108), {app(), ""}}, now}); break;
      case 1: apply(AppTerminated{pid(), now}); break;
      case 2: apply(AppActivated{pid(), now}); break;
      case 3: {
        Pid owner = pid();
        std::vector<Window> windows(in.ConsumeIntegralInRange(0, 4));
        for (auto& w : windows) w = window(owner);
        std::optional<WindowId> focused;
        if (in.ConsumeBool()) focused = id();
        std::vector<WindowId> elsewhere(in.ConsumeIntegralInRange(0, 2));
        for (auto& e : elsewhere) e = id();
        apply(WindowsListed{owner, windows, focused, now, elsewhere});
        break;
      }
      case 4: apply(WindowUpdated{window(pid()), now}); break;
      case 5: apply(WindowFocused{pid(), id(), now}); break;
      case 6: apply(PointerChanged{in.ConsumeBool(), in.ConsumeBool(), now}); break;
      case 7: {
        if (moves.empty()) break;
        auto at = in.ConsumeIntegralInRange<std::size_t>(0, moves.size() - 1);
        MoveWindow m = moves[at];
        moves.erase(moves.begin() + static_cast<std::ptrdiff_t>(at));
        std::optional<Window> settled;
        if (in.ConsumeBool()) {
          settled = Window{m.id, m.pid, "", rect()};
          if (in.ConsumeIntegralInRange(0, 7) == 0) settled->id = id();
          if (in.ConsumeIntegralInRange(0, 7) == 0) settled->pid = pid();
        }
        apply(WindowFramed{m.id, m.seq, settled, in.ConsumeBool() ? "" : "refused", now});
        break;
      }
      case 8: {
        if (raises.empty()) break;
        auto at = in.ConsumeIntegralInRange<std::size_t>(0, raises.size() - 1);
        RaiseWindow r = raises[at];
        raises.erase(raises.begin() + static_cast<std::ptrdiff_t>(at));
        if (in.ConsumeIntegralInRange(0, 7) == 0) r.id = id();
        apply(WindowRaised{r.id, r.seq, in.ConsumeBool() ? "" : "refused", now});
        break;
      }
      case 9: {
        std::vector<std::uint64_t> due;
        for (auto [d, at] : deadlines) {
          if (at <= now) due.push_back(d);
        }
        for (auto d : due) {
          deadlines.erase(d);
          apply(DeadlineFired{d, now});
        }
        break;
      }
      case 10: apply(LaunchFailed{app(), "no", now}); break;
      case 11: apply(ScriptCommand{command(), now}); break;
      default: {
        std::string request = std::to_string(next_request++);
        requests.insert(request);
        apply(RequestReceived{{1, request}, command(), now});
      }
    }
  }
};

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  FuzzedDataProvider in(data, size);
  Run run{in};
  Capabilities caps;
  caps.accessibility = true;
  caps.skylight_front = in.ConsumeBool();
  std::vector<RunningApp> apps(in.ConsumeIntegralInRange(0, 3));
  for (std::size_t i = 0; i < apps.size(); ++i) apps[i] = {static_cast<Pid>(100 + i), {run.app(), ""}};
  run.apply(Started{apps, apps.empty() ? std::nullopt : std::optional(apps[0].pid), caps, "/cfg", run.now});
  int next_request = 0;
  while (in.remaining_bytes() > 0) run.step(next_request);

  // Let every deadline fire, then everything must be answered and settled.
  run.apply(PointerChanged{false, false, run.now});
  while (!run.deadlines.empty()) {
    auto [d, at] = *run.deadlines.begin();
    run.deadlines.erase(run.deadlines.begin());
    run.now = std::max(run.now, at);
    run.apply(DeadlineFired{d, run.now});
  }
  for (const auto& request : run.requests) {
    int n = run.replies[request];
    if (n != 1) fail("request " + request + " answered " + std::to_string(n) + " times");
  }
  // (dragged is not pending work: it lists windows already handled this drag.)
  if (!run.state.plans.empty() || run.state.summon || !run.state.waits.empty() || !run.state.framing.empty() ||
      run.state.focusing) {
    fail("something is still pending after every deadline fired");
  }
  return 0;
}

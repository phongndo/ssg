#include "core/reduce.hpp"

#include <algorithm>
#include <format>
#include <ranges>
#include <type_traits>
#include <utility>

namespace ssg {

std::string_view method_name(const Command& command) {
  struct Names {
    std::string_view operator()(const Summon&) const { return "summon"; }
    std::string_view operator()(const FocusPrevious&) const { return "focus.previous"; }
    std::string_view operator()(const WaitFront&) const { return "wait.front"; }
    std::string_view operator()(const Ping&) const { return "ping"; }
    std::string_view operator()(const QueryState&) const { return "state"; }
    std::string_view operator()(const Reload&) const { return "reload"; }
    std::string_view operator()(const Doctor&) const { return "doctor"; }
  };
  return std::visit(Names{}, command);
}

const Binding* find_binding(const State& state, Chord chord) {
  for (const auto& binding : state.bindings) {
    if (binding.chord == chord) return &binding;
  }
  return nullptr;
}

namespace {

using Phase = PendingSummon::Phase;

double to_ms(Time d) {
  return std::chrono::duration<double, std::milli>(d).count();
}

std::string_view via(Phase phase) {
  switch (phase) {
    case Phase::Activating: return "activate";
    case Phase::Forcing: return "skylight";
    case Phase::Launching: return "launch";
  }
  return "?";
}

// One reduction in progress: the state being changed, the effects collected
// and the time of the event being handled.
class Reducer {
 public:
  Reducer(State& state, std::vector<Effect>& effects, Time at) : s_(state), fx_(effects), at_(at) {}

  void operator()(const Started& e) {
    s_.apps = e.apps;
    s_.front = e.front;
    s_.caps = e.caps;
    s_.config.path = e.config_path;
    if (s_.front) touch(*s_.front);
    for (const auto& app : s_.apps) fx_.push_back(WatchWindows{app.pid});
    fx_.push_back(LoadConfig{s_.config.path});
  }

  void operator()(const KeyDown& e) {
    // A held key repeats; the tap swallows the repeats but they do nothing.
    if (e.repeat) return;
    const Binding* binding = find_binding(s_, e.chord);
    if (!binding) return;
    if (const auto* command = std::get_if<Command>(&binding->action)) {
      run(*command, std::nullopt);
    } else {
      fx_.push_back(CallLua{std::get<LuaFunction>(binding->action)});
    }
  }

  void operator()(const AppLaunched& e) {
    if (!find_pid(e.app.pid)) {
      s_.apps.push_back(e.app);
      fx_.push_back(WatchWindows{e.app.pid});
    }
    if (s_.summon && s_.summon->phase == Phase::Launching && s_.summon->app.bundle_id == e.app.app.bundle_id) {
      s_.summon->pid = e.app.pid;
    }
  }

  void operator()(const AppTerminated& e) {
    if (find_pid(e.pid)) fx_.push_back(UnwatchWindows{e.pid});
    std::erase_if(s_.apps, [&](const RunningApp& a) { return a.pid == e.pid; });
    std::erase_if(s_.windows, [&](const Window& w) { return w.pid == e.pid; });
    s_.focused.erase(e.pid);
    if (s_.front == e.pid) s_.front.reset();
    if (s_.summon && s_.summon->pid == e.pid) {
      fail_summon("terminated", std::format("{} quit before it came to the front", s_.summon->app.bundle_id));
    }
  }

  void operator()(const AppActivated& e) {
    s_.front = e.pid;
    touch(e.pid);
    const RunningApp* app = find_pid(e.pid);

    if (s_.summon) {
      const PendingSummon& p = *s_.summon;
      bool matches = p.pid == e.pid || (p.phase == Phase::Launching && app && app->app.bundle_id == p.app.bundle_id);
      if (matches) {
        reply(p.reply, Summoned{p.app.bundle_id, e.pid, std::string(via(p.phase)), to_ms(at_ - p.started)});
        s_.summon.reset();
      }
    }

    if (app) {
      auto done = [&](const PendingWait& w) {
        if (w.app != app->app.bundle_id) return false;
        reply(w.reply, Fronted{w.app, e.pid, to_ms(at_ - w.started)});
        return true;
      };
      std::erase_if(s_.waits, done);
    }
  }

  // Window events can arrive after their app quit or the window closed; those
  // are ignored.
  void operator()(const WindowsListed& e) {
    if (!find_pid(e.pid)) return;
    std::erase_if(s_.windows, [&](const Window& w) { return w.pid == e.pid; });
    std::size_t kept = 0;
    for (const auto& w : e.windows) {
      if (kept == kMaxWindowsPerApp) break;
      if (w.pid != e.pid || w.id == 0 || find_window(w.id)) continue;
      s_.windows.push_back(w);
      ++kept;
    }
    const Window* focused = e.focused ? find_window(*e.focused) : nullptr;
    if (focused && focused->pid == e.pid) {
      s_.focused[e.pid] = focused->id;
    } else {
      s_.focused.erase(e.pid);
    }
  }

  void operator()(const WindowUpdated& e) {
    Window* w = find_window(e.window.id);
    if (!w || w->pid != e.window.pid) return;
    *w = e.window;
  }

  void operator()(const WindowFocused& e) {
    const Window* w = find_window(e.id);
    if (w && w->pid == e.pid) s_.focused[e.pid] = e.id;
  }

  void operator()(const ScreensChanged& e) { s_.screens = e.screens; }

  void operator()(const LaunchFailed& e) {
    if (s_.summon && s_.summon->phase == Phase::Launching && s_.summon->app.bundle_id == e.bundle_id) {
      fail_summon("launch_failed", e.message);
    }
  }

  void operator()(const RequestReceived& e) { run(e.command, e.from); }

  void operator()(const ScriptCommand& e) { run(e.command, std::nullopt); }

  void operator()(const ConfigLoaded& e) {
    s_.bindings = e.bindings;
    s_.config.loaded = true;
    s_.config.error.clear();
    s_.config.bindings = s_.bindings.size();
    fx_.push_back(Log{Log::Level::Info, std::format("loaded {} bindings from {}", s_.bindings.size(), s_.config.path)});
    for (const auto& to : std::exchange(s_.reloads, {})) reply(to, Reloaded{s_.bindings.size()});
  }

  void operator()(const ConfigFailed& e) {
    // Keep running with the bindings that last loaded.
    s_.config.error = e.error;
    fx_.push_back(Log{Log::Level::Error, std::format("config not loaded: {}", e.error)});
    for (const auto& to : std::exchange(s_.reloads, {})) reply(to, Failure{"config", e.error});
  }

  void operator()(const DeadlineFired& e) {
    if (s_.summon && s_.summon->deadline == e.id) {
      PendingSummon& p = *s_.summon;
      if (p.pid != 0 && s_.front == p.pid) {
        // In front all along: macOS sends no activation for an app that
        // never stopped being active.
        reply(p.reply, Summoned{p.app.bundle_id, p.pid, std::string(via(p.phase)), to_ms(at_ - p.started)});
        s_.summon.reset();
      } else if (p.phase == Phase::Activating && s_.caps.skylight_front) {
        p.phase = Phase::Forcing;
        p.deadline = deadline(kForceTimeout);
        fx_.push_back(ForceFront{p.pid});
      } else {
        fail_summon("timeout", std::format("{} did not come to the front within {:.0f} ms", p.app.bundle_id,
                                           to_ms(at_ - p.started)));
      }
    }

    auto expired = [&](const PendingWait& w) {
      if (w.deadline != e.id) return false;
      reply(w.reply, Failure{"timeout", std::format("{} did not come to the front within {:.0f} ms", w.app,
                                                    to_ms(at_ - w.started))});
      return true;
    };
    std::erase_if(s_.waits, expired);
  }

  void operator()(const CapabilitiesChanged& e) { s_.caps = e.caps; }

 private:
  void run(const Command& command, const std::optional<ReplyTo>& from) {
    std::visit([&](const auto& c) { this->command(c, from); }, command);
  }

  void command(const Summon& c, const std::optional<ReplyTo>& from) { summon(AppRef{c.app, c.path}, from); }

  void command(const FocusPrevious&, const std::optional<ReplyTo>& from) {
    auto it = std::ranges::find_if(s_.apps, [&](const RunningApp& a) { return a.pid != s_.front; });
    if (it == s_.apps.end()) {
      reply(from, Failure{"no_previous", "no other app has been active"});
      return;
    }
    summon(it->app, from);
  }

  void command(const WaitFront& c, const std::optional<ReplyTo>& from) {
    if (!from) return;  // Only useful to someone waiting for the answer.
    const RunningApp* front = s_.front ? find_pid(*s_.front) : nullptr;
    if (front && front->app.bundle_id == c.app) {
      reply(from, Fronted{c.app, front->pid, 0});
      return;
    }
    if (s_.waits.size() >= kMaxWaits) {
      reply(from, Failure{"busy", std::format("{} wait.front requests are already waiting", kMaxWaits)});
      return;
    }
    s_.waits.push_back({*from, c.app, deadline(std::chrono::milliseconds(c.timeout_ms)), at_});
  }

  void command(const Ping&, const std::optional<ReplyTo>& from) { reply(from, Pong{std::string(kVersion)}); }

  void command(const QueryState&, const std::optional<ReplyTo>& from) {
    if (from) reply(from, Snapshot{s_});
  }

  void command(const Reload&, const std::optional<ReplyTo>& from) {
    if (from) s_.reloads.push_back(*from);
    fx_.push_back(LoadConfig{s_.config.path});
  }

  void command(const Doctor&, const std::optional<ReplyTo>& from) {
    reply(from, DoctorReport{s_.caps, s_.config, findings()});
  }

  void summon(const AppRef& target, const std::optional<ReplyTo>& from) {
    // The latest summon wins: a key pressed twice quickly ends on the second app.
    bool superseding = s_.summon.has_value();
    if (superseding) {
      reply(s_.summon->reply, Failure{"superseded", "a later summon replaced this one"});
      s_.summon.reset();
    }
    if (target.bundle_id.empty()) {
      reply(from, Failure{"invalid", "summon needs an app bundle id"});
      return;
    }

    auto running = std::ranges::find(s_.apps, target.bundle_id,
                                     [](const RunningApp& a) -> const std::string& { return a.app.bundle_id; });
    if (running != s_.apps.end()) {
      // An app already in front needs nothing, unless a summon it replaces
      // has already asked another app forward.
      if (s_.front == running->pid && !superseding) {
        reply(from, Summoned{target.bundle_id, running->pid, "none", 0});
        return;
      }
      fx_.push_back(Activate{running->pid});
      s_.summon = PendingSummon{from, running->app, running->pid, Phase::Activating, deadline(kActivateTimeout), at_};
      return;
    }

    fx_.push_back(Launch{target});
    s_.summon = PendingSummon{from, target, 0, Phase::Launching, deadline(kLaunchTimeout), at_};
  }

  void fail_summon(std::string code, std::string message) {
    reply(s_.summon->reply, Failure{std::move(code), std::move(message)});
    s_.summon.reset();
  }

  std::vector<std::string> findings() const {
    std::vector<std::string> out;
    const Capabilities& caps = s_.caps;
    if (!caps.accessibility) {
      out.emplace_back(
          "Accessibility is not granted. Add ssg in System Settings > Privacy & Security > "
          "Accessibility; hotkeys need it.");
    }
    if (!caps.event_tap) {
      out.emplace_back("The hotkey event tap could not be created, so key bindings do nothing.");
    }
    if (caps.secure_input) {
      out.emplace_back(
          "Secure Input is on (a password field, or a terminal's Secure Keyboard Entry), so macOS "
          "hides key presses from ssg until it turns off.");
    }
    if (!caps.under_launchd) {
      out.emplace_back(
          std::format("ssg is running under {} and uses its Accessibility grant. Started by launchd, ssg needs its "
                      "own grant.",
                      caps.permission_owner.empty() ? "a terminal" : caps.permission_owner));
    }
    if (!caps.skylight_front) {
      out.emplace_back(
          "The SkyLight fallback is unavailable, so summon relies on the public activation call "
          "alone.");
    }
    if (!s_.config.error.empty()) {
      out.emplace_back(std::format("Config: {}", s_.config.error));
    } else if (!s_.config.loaded) {
      out.emplace_back(std::format("Config: nothing loaded from {}", s_.config.path));
    }
    return out;
  }

  void reply(const std::optional<ReplyTo>& to, Response response) {
    if (to) fx_.push_back(Reply{*to, std::move(response)});
  }

  std::uint64_t deadline(std::chrono::milliseconds after) {
    std::uint64_t id = s_.next_deadline++;
    fx_.push_back(StartDeadline{id, at_ + after});
    return id;
  }

  // Move an app to the front of the most-recently-active list.
  void touch(Pid pid) {
    auto it = std::ranges::find(s_.apps, pid, &RunningApp::pid);
    if (it != s_.apps.end()) std::rotate(s_.apps.begin(), it, it + 1);
  }

  Window* find_window(WindowId id) {
    auto it = std::ranges::find(s_.windows, id, &Window::id);
    return it == s_.windows.end() ? nullptr : &*it;
  }

  const RunningApp* find_pid(Pid pid) const {
    auto it = std::ranges::find(s_.apps, pid, &RunningApp::pid);
    return it == s_.apps.end() ? nullptr : &*it;
  }

  State& s_;
  std::vector<Effect>& fx_;
  Time at_;
};

Time time_of(const Event& event) {
  return std::visit([](const auto& e) { return e.at; }, event);
}

}  // namespace

Step reduce(State state, const Event& event) {
  Step step{std::move(state), {}};
  std::visit(Reducer{step.state, step.effects, time_of(event)}, event);
  return step;
}

}  // namespace ssg

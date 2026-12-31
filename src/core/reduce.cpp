#include "core/reduce.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cmath>
#include <format>
#include <iterator>
#include <ranges>
#include <type_traits>
#include <utility>

#include "core/plan.hpp"

namespace ssg {

std::string_view method_name(const Command& command) {
  return kMethodNames[command.index()];
}

std::string_view event_name(const Event& event) {
  return kEventNames[event.index()];
}

std::span<const std::string_view> event_names() {
  return kEventNames;
}

bool keyable(const Command& command) {
  return !std::holds_alternative<WaitFront>(command) && !std::holds_alternative<QueryState>(command) &&
         !std::holds_alternative<Subscribe>(command) && !std::holds_alternative<Sync>(command) &&
         !std::holds_alternative<Explain>(command);
}

namespace {

struct WinPid {
  WindowId id;
  Pid pid;
};

std::optional<std::string> violation_general(const State& s) {
  if (s.reloads.size() > kMaxPendingReloads)
    return std::format("{} reloads, more than {}", s.reloads.size(), kMaxPendingReloads);
  std::vector<Pid> pids;
  pids.reserve(s.apps.size());
  for (const auto& a : s.apps) pids.push_back(a.pid);
  std::ranges::sort(pids);
  for (std::size_t i = 1; i < pids.size(); ++i) {
    if (pids[i] == pids[i - 1]) return std::format("app {} is listed twice", pids[i]);
  }
  auto has_pid = [&](Pid pid) { return std::ranges::binary_search(pids, pid); };

  if (s.front && has_pid(*s.front) && s.apps.front().pid != *s.front) {
    return std::format("the front app {} does not lead the recency order", *s.front);
  }

  std::vector<WinPid> wins;
  wins.reserve(s.windows.size());
  std::vector<bool> grouped(pids.size());
  for (const auto& w : s.windows) {
    if (wins.empty() || w.pid != wins.back().pid) {
      auto it = std::ranges::lower_bound(pids, w.pid);
      if (it == pids.end() || *it != w.pid) {
        return std::format("window {} belongs to app {}, which is not running", w.id, w.pid);
      }
      auto index = static_cast<std::size_t>(it - pids.begin());
      if (grouped[index]) return std::format("the windows of app {} are not grouped", w.pid);
      grouped[index] = true;
    }
    wins.push_back({w.id, w.pid});
  }
  std::ranges::sort(wins, {}, &WinPid::id);
  for (std::size_t i = 1; i < wins.size(); ++i) {
    if (wins[i].id == wins[i - 1].id) return std::format("window {} is listed twice", wins[i].id);
  }
  auto find_win = [&](WindowId id) -> const WinPid* {
    auto it = std::ranges::lower_bound(wins, id, {}, &WinPid::id);
    return (it != wins.end() && it->id == id) ? &*it : nullptr;
  };

  for (const auto& [id, w] : s.elsewhere) {
    if (w.id != id) return std::format("window {} is kept elsewhere under id {}", w.id, id);
    if (find_win(id)) return std::format("window {} is both on screen and elsewhere", id);
    if (!has_pid(w.pid)) return std::format("window {} elsewhere belongs to app {}, which is not running", id, w.pid);
  }

  std::size_t wi = 0;
  auto ei = s.elsewhere.begin();
  auto hi = s.homes.begin();
  while (wi < wins.size() || ei != s.elsewhere.end() || hi != s.homes.end()) {
    bool has_w = wi < wins.size();
    bool has_e = ei != s.elsewhere.end();
    if (!has_w && !has_e) return std::format("window {} has a home but is gone", hi->first);
    bool pick_w = has_w && (!has_e || wins[wi].id < ei->first);
    WindowId expected = pick_w ? wins[wi].id : ei->first;
    if (hi == s.homes.end() || expected < hi->first) {
      return pick_w ? std::format("window {} has no home", expected)
                    : std::format("window {} elsewhere has no home", expected);
    }
    if (hi->first < expected) return std::format("window {} has a home but is gone", hi->first);
    if (hi != s.homes.begin() && std::prev(hi)->first >= hi->first)
      return std::format("window homes are repeated or out of order at {}", hi->first);
    ++hi;
    if (pick_w) {
      ++wi;
    } else {
      ++ei;
    }
  }

  for (auto [pid, id] : s.focused) {
    const WinPid* wp = find_win(id);
    if (!wp || wp->pid != pid) return std::format("app {}'s focused window {} is not its own", pid, id);
  }
  for (const auto& [id, pending] : s.framing) {
    if (!find_win(id)) return std::format("a frame request waits on window {}, which is gone", id);
  }
  for (const auto& entry : s.frame_evidence) {
    if (!find_win(entry.first)) return std::format("frame evidence for window {}, which is gone", entry.first);
  }
  if (s.store.size() > kMaxStoreKeys) return std::format("{} store keys, more than {}", s.store.size(), kMaxStoreKeys);
  for (WindowId id : s.dragged) {
    if (!find_win(id)) return std::format("window {} is being dragged but is gone", id);
  }
  if (s.focusing && !find_win(s.focusing->id)) {
    return std::format("a window.focus waits on window {}, which is gone", s.focusing->id);
  }
  for (Pid pid : s.unlisted) {
    if (!has_pid(pid)) return std::format("app {} waits for its first listing but is not running", pid);
  }
  if (s.waits.size() > kMaxWaits) return std::format("{} waits, more than {}", s.waits.size(), kMaxWaits);
  if (s.summon && s.summon->phase != PendingSummon::Phase::Launching && !has_pid(s.summon->pid)) {
    return std::format("a summon waits on app {}, which is not running", s.summon->pid);
  }
  return std::nullopt;
}

}  // namespace

InvariantChecker::App& InvariantChecker::app(Pid pid) {
  App* table = apps_.data();
  std::size_t i = (static_cast<std::uint32_t>(pid) * 2654435761u) >> app_shift_;
  while (table[i].pid != 0 && table[i].pid != pid) i = (i + 1) & (apps_.size() - 1);
  return table[i];
}

InvariantChecker::Owner& InvariantChecker::window(WindowId id) {
  Owner* table = windows_.data();
  std::size_t i = (id * 2654435761u) >> win_shift_;
  while (table[i].id != 0 && table[i].id != id) i = (i + 1) & (windows_.size() - 1);
  return table[i];
}

bool InvariantChecker::matches(const State& s) {
  if (!valid_ || pids_.size() != s.apps.size() || owners_.size() != s.windows.size() ||
      elsewhere_.size() != s.elsewhere.size() || homes_.size() != s.homes.size())
    return false;

  // Activating an app rotates the recency list. An exact permutation of
  // the same unique pids leaves the window and home indexes valid.
  if (!std::ranges::equal(s.apps, pids_, {}, &RunningApp::pid)) {
    if (++app_epoch_ == 0) return false;
    for (const auto& a : s.apps) {
      auto& entry = app(a.pid);
      if (!a.pid || entry.pid != a.pid || entry.tag == app_epoch_) return false;
      entry.tag = app_epoch_;
    }
    for (std::size_t i = 0; i < pids_.size(); ++i) pids_[i] = s.apps[i].pid;
  }

  // OR the differing bits of every field. This allows vectorization and
  // still detects every change, including duplicate or reordered ids.
  std::uint32_t diff = 0;
  const auto* homes = s.homes.data();
  for (std::size_t i = 0; i < owners_.size(); ++i) {
    const auto& w = s.windows[i];
    diff |= (w.id ^ owners_[i].id) | static_cast<std::uint32_t>(w.pid ^ owners_[i].pid);
    diff |= homes[i].first ^ homes_[i];
  }
  for (std::size_t i = 0; i < elsewhere_.size(); ++i) {
    const auto& [id, w] = s.elsewhere.data()[i];
    const auto j = owners_.size() + i;
    diff |= (id ^ elsewhere_[i].id) | (w.id ^ id) | static_cast<std::uint32_t>(w.pid ^ elsewhere_[i].pid);
    diff |= homes[j].first ^ homes_[j];
  }
  return diff == 0;
}

bool InvariantChecker::index(const State& s) {
  valid_ = false;
  focused_.clear();
  if (s.homes.size() != s.windows.size() + s.elsewhere.size()) return false;

  // At most half full so every search can find an empty slot.
  const std::size_t app_slots = 2 * std::bit_ceil(s.apps.size());
  app_shift_ = 32u - static_cast<unsigned>(std::countr_zero(app_slots));
  apps_.assign(app_slots, App{});
  pids_.resize(s.apps.size());
  for (std::size_t i = 0; i < s.apps.size(); ++i) {
    Pid pid = s.apps[i].pid;
    auto& entry = app(pid);
    if (!pid || entry.pid) return false;
    entry.pid = pid;
    pids_[i] = pid;
  }
  app_epoch_ = 1;

  const std::size_t win_slots = 2 * std::bit_ceil(s.windows.size());
  win_shift_ = 32u - static_cast<unsigned>(std::countr_zero(win_slots));
  windows_.assign(win_slots, Owner{});
  owners_.resize(s.windows.size());
  Pid last = 0;
  for (std::size_t i = 0; i < s.windows.size(); ++i) {
    const auto& w = s.windows[i];
    if (last != w.pid) {
      auto& a = app(w.pid);
      if (!a.pid || a.tag == 1) return false;
      a.tag = 1;
      last = w.pid;
    }
    auto& entry = window(w.id);
    if (!w.pid || !w.id || entry.id) return false;
    owners_[i] = entry = {w.id, w.pid};
  }

  homes_.resize(s.homes.size());
  elsewhere_.resize(s.elsewhere.size());
  // Strict key order, equal counts and membership in the disjoint union
  // prove every window has exactly one home. Zero ids use the general check.
  WindowId previous = 0;
  if (s.elsewhere.empty()) {
    for (std::size_t i = 0; i < s.homes.size(); ++i) {
      WindowId id = s.homes.data()[i].first;
      if (id <= previous || !window(id).id) return false;
      previous = id;
      homes_[i] = id;
    }
  } else {
    const auto* away = s.elsewhere.data();
    const std::size_t away_n = s.elsewhere.size();
    std::size_t ei = 0;
    for (std::size_t i = 0; i < s.homes.size(); ++i) {
      WindowId id = s.homes.data()[i].first;
      if (id <= previous) return false;
      previous = id;
      homes_[i] = id;
      if (ei < away_n && away[ei].first == id) {
        const auto& w = away[ei].second;
        if (w.id != id || !w.pid || !app(w.pid).pid || window(id).id) return false;
        elsewhere_[ei] = {id, w.pid};
        ++ei;
      } else if (!window(id).id) {
        return false;
      }
    }
    if (ei != away_n) return false;
  }
  valid_ = true;
  return true;
}

std::optional<std::string> InvariantChecker::check(const State& s) {
  if (!s.plans.empty()) {
    if (auto error = plan_violation(s)) return error;
  }
  if (!matches(s) && !index(s)) return violation_general(s);

  if (s.front && !s.apps.empty() && s.apps.front().pid != *s.front && app(*s.front).pid) return violation_general(s);

  if (s.focused != focused_) {
    for (auto [pid, id] : s.focused) {
      if (window(id).pid != pid || !pid) return violation_general(s);
    }
    focused_ = s.focused;
  }
  for (const auto& [id, pending] : s.framing) {
    if (pending.window_hint < owners_.size() && owners_[pending.window_hint].id == id) continue;
    if (!window(id).id) return violation_general(s);
  }
  for (const auto& entry : s.frame_evidence) {
    if (!window(entry.first).id) return violation_general(s);
  }
  for (WindowId id : s.dragged) {
    if (!window(id).id) return violation_general(s);
  }
  for (Pid pid : s.unlisted) {
    if (!app(pid).pid) return violation_general(s);
  }
  if (s.focusing && !window(s.focusing->id).id) return violation_general(s);
  if (s.summon && s.summon->phase != PendingSummon::Phase::Launching && !app(s.summon->pid).pid)
    return violation_general(s);
  if (s.store.size() > kMaxStoreKeys || s.waits.size() > kMaxWaits || s.reloads.size() > kMaxPendingReloads)
    return violation_general(s);
  // In debug builds (including fuzzing), verify the fast answer independently
  // with the sorted lists, even when all the lookup tables were reused.
  // NOLINTNEXTLINE(misc-static-assert): the window state changes at runtime.
  assert(!violation_general(s));
  return std::nullopt;
}

std::optional<std::string> violation(const State& s) {
  InvariantChecker checker;
  return checker.check(s);
}

const Binding* find_binding(const State& state, Chord chord) {
  for (const auto& binding : state.bindings) {
    if (binding.chord == chord) return &binding;
  }
  return nullptr;
}

namespace {

using Phase = PendingSummon::Phase;
using FocusPhase = PendingFocus::Phase;

double to_ms(Time d) {
  return std::chrono::duration<double, std::milli>(d).count();
}

std::string_view via(Phase phase) {
  switch (phase) {
    case Phase::Activating: return "activate";
    case Phase::Reopening: return "reopen";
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
    for (const auto& app : s_.apps) {
      fx_.push_back(WatchWindows{app.pid});
      s_.unlisted.insert(app.pid);
    }
    s_.reloads.push_back(std::nullopt);
    fx_.push_back(LoadConfig{s_.config.path});
  }

  void operator()(const KeyDown& e) {
    // A held key repeats; the tap swallows the repeats but they do nothing.
    if (e.repeat || s_.paused) return;
    const Binding* binding = find_binding(s_, e.chord);
    if (!binding) return;
    if (const auto* command = std::get_if<Command>(&binding->action)) {
      run(*command, std::nullopt);
    } else {
      fx_.push_back(CallLua{std::get<LuaFunction>(binding->action), std::nullopt});
    }
  }

  void operator()(const AppLaunched& e) {
    if (!find_pid(e.app.pid)) {
      s_.apps.push_back(e.app);
      fx_.push_back(WatchWindows{e.app.pid});
      // An app reported active before its launch must still lead the
      // recency order (an event order the reducer fuzzer tried).
      if (s_.front == e.app.pid) touch(e.app.pid);
    }
    if (s_.summon && s_.summon->phase == Phase::Launching && s_.summon->app.bundle_id == e.app.app.bundle_id) {
      s_.summon->pid = e.app.pid;
    }
  }

  void operator()(const AppTerminated& e) {
    if (find_pid(e.pid)) fx_.push_back(UnwatchWindows{e.pid});
    std::array<WindowId, kMaxWindowsPerApp> gone_stack{};
    std::size_t gone_n = 0;
    std::vector<WindowId> gone_heap;
    auto add_gone = [&](WindowId id) {
      if (gone_heap.empty() && gone_n < gone_stack.size()) {
        gone_stack[gone_n++] = id;
      } else {
        if (gone_heap.empty()) gone_heap.assign(gone_stack.begin(), gone_stack.begin() + gone_n);
        gone_heap.push_back(id);
      }
    };
    for (const auto& w : s_.windows) {
      if (w.pid == e.pid) {
        closed(w);
        add_gone(w.id);
      }
    }
    for (const auto& [id, w] : s_.elsewhere) {
      if (w.pid == e.pid) {
        closed(w);
        add_gone(id);
      }
    }
    std::erase_if(s_.apps, [&](const RunningApp& a) { return a.pid == e.pid; });
    std::erase_if(s_.windows, [&](const Window& w) { return w.pid == e.pid; });
    s_.elsewhere.erase_if([&](const auto& entry) { return entry.second.pid == e.pid; });
    s_.unlisted.erase(e.pid);
    s_.contenders.erase_if([&](const auto& entry) { return entry.second == e.pid; });
    std::span<const WindowId> gone_span =
        gone_heap.empty() ? std::span<const WindowId>(gone_stack.data(), gone_n) : std::span<const WindowId>(gone_heap);
    forget_removed(gone_span, {});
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
      if (s_.focusing && (s_.focusing->phase == FocusPhase::Activating || s_.focusing->phase == FocusPhase::Forcing)) {
        const Window* w = find_window(s_.focusing->id);
        if (w && w->pid == e.pid) verify_focus(e.pid);
      }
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
    if (!s_.caps.accessibility || e.at < s_.access_since || !find_pid(e.pid)) return;

    if (!s_.contenders.empty()) {
      s_.contenders.erase_if([&](const auto& claim) {
        return claim.second == e.pid && !std::ranges::contains(e.windows, claim.first, &Window::id) &&
               !std::ranges::contains(e.unconfirmed, claim.first);
      });
    }
    // Windows of one app are grouped. Find its range once. Also account
    // for any windows it has on Desktops that aren't showing.
    auto first = std::ranges::find(s_.windows, e.pid, &Window::pid);
    auto last = std::find_if(first, s_.windows.end(), [&](const Window& w) { return w.pid != e.pid; });
    auto away_count = std::ranges::count_if(s_.elsewhere, [&](const auto& entry) { return entry.second.pid == e.pid; });
    auto current = std::span(first, last);
    bool seeding = !s_.unlisted.empty() && s_.unlisted.erase(e.pid) > 0;
    std::optional<WindowId> focused_match;
    auto finish = [&] {
      if (focused_match) {
        s_.focused[e.pid] = *focused_match;
        confirm_focus(e.pid, *focused_match);
      } else {
        s_.focused.erase(e.pid);
      }
      reopened(e.pid);
    };

    // A periodic resync usually has the same windows in the same order.
    if (away_count == 0 && current.size() <= kMaxWindowsPerApp &&
        std::ranges::equal(current, e.windows, [&](const Window& old, const Window& w) {
          return w.pid == e.pid && w.id != 0 && w.id == old.id && (!w.generation || w.generation == old.generation);
        })) {
      for (std::size_t i = 0; i < current.size(); ++i) {
        const auto& w = e.windows[i];
        if (e.focused == w.id) focused_match = w.id;
        observe(current[i], w);
      }
      finish();
      return;
    }

    // Move out the app's old windows, keeping their titles for close hooks.
    struct Previous {
      Window window;
      bool listed = false;
      bool elsewhere = false;
    };
    std::vector<Previous> before;
    before.reserve(current.size() + static_cast<std::size_t>(away_count));
    for (auto& w : current) before.push_back({std::move(w)});
    s_.windows.erase(first, last);
    s_.elsewhere.erase_if([&](auto& entry) {
      if (entry.second.pid != e.pid) return false;
      before.push_back({std::move(entry.second), false, true});
      return true;
    });
    auto by_id = [](const Previous& p) { return p.window.id; };
    std::ranges::sort(before, {}, by_id);

    // An incomplete listing reserves space for the visible windows it
    // cannot account for. Keep the normal per-app limit during replay too.
    std::size_t capacity = kMaxWindowsPerApp;
    if (!e.unconfirmed.empty()) {
      for (const auto& prior : before) {
        const auto id = prior.window.id;
        if (capacity && !prior.elsewhere && std::ranges::contains(e.unconfirmed, id) &&
            !std::ranges::contains(e.windows, id, &Window::id))
          --capacity;
      }
    }
    std::size_t listed_count = 0;
    s_.windows.reserve(s_.windows.size() + std::min(e.windows.size(), capacity));
    for (const auto& w : e.windows) {
      if (listed_count == capacity) break;
      if (w.pid != e.pid || w.id == 0) continue;
      auto old = std::ranges::lower_bound(before, w.id, {}, by_id);
      bool created = old == before.end() || old->window.id != w.id;
      if (created) {
        // Every window, even on another Desktop, has a home. An existing
        // home means another app owns this id or we just saw it twice.
        if (!s_.homes.try_emplace(w.id, w.frame).second) {
          const Window* owner = find_window(w.id);
          if (!owner && s_.elsewhere.contains(w.id)) owner = &s_.elsewhere.at(w.id);
          if (owner && owner->pid != e.pid) {
            // A number may have been reassigned between the old owner's
            // first and second misses. Verify the old owner now and ask
            // the contender for a new snapshot only after release.
            if (!s_.contenders.contains(w.id)) fx_.push_back(WatchWindows{owner->pid});
            s_.contenders[w.id] = e.pid;
          }
          continue;
        }
      } else {
        if (old->listed) continue;
        old->listed = true;
        if (w.generation && w.generation != old->window.generation) {
          // An id can be recycled before an ambiguous miss is confirmed.
          // Retire all work against the old lifetime before admitting it.
          closed(old->window);
          forget_removed(std::span(&w.id, 1), {});
          s_.homes.emplace(w.id, w.frame);
          created = true;
        }
      }
      if (e.focused && w.id == *e.focused) focused_match = w.id;
      ++listed_count;
      if (created) {
        auto& admitted = s_.windows.emplace_back(w);
        if (!admitted.generation)
          admitted.generation = s_.next_generation++;
        else
          s_.next_generation = std::max(s_.next_generation, admitted.generation + 1);
        if (!seeding) run_hooks(kWindowCreated, w.id);
      } else {
        auto& current_window = s_.windows.emplace_back(std::move(old->window));
        observe(current_window, w);
      }
    }

    // A window missing from the listing is on another Desktop, or closed.
    std::array<WindowId, kMaxWindowsPerApp> closed_buf{};
    std::size_t closed_n = 0;
    std::vector<WindowId> closed_heap;
    std::array<WindowId, kMaxWindowsPerApp> elsewhere_buf{};
    std::size_t elsewhere_n = 0;
    std::vector<WindowId> elsewhere_heap;
    auto push_id = [](std::array<WindowId, kMaxWindowsPerApp>& buf, std::size_t& n, std::vector<WindowId>& heap,
                      WindowId id) {
      if (heap.empty() && n < buf.size()) {
        buf[n++] = id;
      } else {
        if (heap.empty()) heap.assign(buf.begin(), buf.begin() + n);
        heap.push_back(id);
      }
    };
    for (auto& [w, listed, elsewhere] : before) {
      if (listed) continue;
      if (std::ranges::contains(e.unconfirmed, w.id)) {
        if (elsewhere) {
          s_.elsewhere.emplace(w.id, std::move(w));
        } else {
          // An ambiguous omission cannot confirm a pending focus.
          s_.windows.push_back(std::move(w));
        }
      } else if (std::ranges::contains(e.elsewhere, w.id)) {
        push_id(elsewhere_buf, elsewhere_n, elsewhere_heap, w.id);
        s_.elsewhere.emplace(w.id, std::move(w));
      } else {
        closed(w);
        push_id(closed_buf, closed_n, closed_heap, w.id);
      }
    }
    std::span<const WindowId> closed_span = closed_heap.empty() ? std::span<const WindowId>(closed_buf.data(), closed_n)
                                                                : std::span<const WindowId>(closed_heap);
    std::span<const WindowId> elsewhere_span = elsewhere_heap.empty()
                                                   ? std::span<const WindowId>(elsewhere_buf.data(), elsewhere_n)
                                                   : std::span<const WindowId>(elsewhere_heap);
    forget_removed(closed_span, elsewhere_span);
    finish();
  }

  void operator()(const WindowUpdated& e) {
    if (!s_.caps.accessibility || e.at < s_.access_since) return;
    Window* w = find_window(e.window.id);
    if (!w || w->pid != e.window.pid || (e.window.generation && w->generation != e.window.generation)) return;
    // On full-screen exit a resize can precede the window's return to
    // AXWindows. Confirm an unknown destination before the layout moves
    // its tile out of the original Desktop and loses the split.
    if (w->fullscreen && w->space && !e.window.fullscreen && !e.window.space) {
      fx_.push_back(WatchWindows{w->pid});
      return;
    }
    bool moved_now = !(w->frame == e.window.frame);
    observe(*w, e.window);
    // Title and other notifications come here too; only a new frame is a move.
    if (moved_now) moved(*w);
    reopened(e.window.pid);
  }

  void operator()(const WindowFocused& e) {
    if (!s_.caps.accessibility || e.at < s_.access_since) return;
    if (e.seq && (!s_.focusing || s_.focusing->phase != FocusPhase::Verifying || s_.focusing->seq != e.seq ||
                  at_ < s_.focusing->verifying_since))
      return;
    // Some AX apps finish activation before making the raised window
    // main. Only an explicit readback can schedule a recheck. Never
    // enqueue multiple reads behind a blocked app or extend the deadline.
    if (e.seq && e.id != s_.focusing->id && !s_.focusing->recheck && e.pid == s_.front) {
      using namespace std::chrono_literals;
      constexpr std::array delays{40ms, 120ms, 300ms, 400ms};
      auto& p = *s_.focusing;
      if (p.attempts < delays.size() && at_ + delays[p.attempts] < p.verifying_since + kVerifyFocusTimeout)
        p.recheck = deadline(delays[p.attempts++]);
    }
    if (e.id == 0) {
      s_.focused.erase(e.pid);
      return;
    }
    const Window* w = find_window(e.id);
    if (!w || w->pid != e.pid || (e.generation && e.generation != w->generation)) return;
    s_.focused[e.pid] = e.id;
    confirm_focus(e.pid, e.id);
  }

  void operator()(const WindowFramed& e) {
    auto it = s_.framing.find(e.id);
    if (it == s_.framing.end() || it->second.seq != e.seq) return;  // replaced or already resolved
    // A read after a set can only update that window, owned by that app.
    // A mismatched read cannot establish a new home, even with a valid seq.
    Window* w = nullptr;
    if (e.window && e.window->id == e.id) {
      const auto i = it->second.window_hint;
      w = i < s_.windows.size() && s_.windows[i].id == e.id ? &s_.windows[i] : find_window(e.id);
    }
    bool matched = w && w->pid == e.window->pid && (!e.window->generation || w->generation == e.window->generation);
    if (matched) {
      remember_frame(e.id, it->second.target, e.window->frame, !e.error.empty());
      observe(*w, *e.window);
    }
    if (!e.error.empty()) {
      end_frame(it, Failure{"frame_failed", std::format("window {}: {}", e.id, e.error)});
    } else if (matched) {
      s_.homes[e.id] = w->frame;
      end_frame(it, Framed{e.id, w->frame, "set", to_ms(at_ - it->second.started)});
    } else {
      end_frame(it, Failure{"frame_failed", std::format("window {} could not be read after the set", e.id)});
    }
  }

  void operator()(const WindowRaised& e) {
    if (!s_.focusing || s_.focusing->phase != FocusPhase::Raising || s_.focusing->seq != e.seq ||
        s_.focusing->id != e.id)
      return;
    const Window* w = find_window(e.id);
    if (!e.error.empty()) {
      fail_focus("raise_failed", std::format("window {}: {}", e.id, e.error));
    } else if (!w) {
      fail_focus("window_closed", std::format("window {} closed", e.id));
    } else if (s_.front == w->pid) {
      verify_focus(w->pid);
    } else {
      s_.focusing->phase = FocusPhase::Activating;
      s_.focusing->seq = deadline(kActivateTimeout);
      fx_.push_back(Activate{w->pid});
    }
  }

  void operator()(const PointerChanged& e) {
    if (s_.paused) return;
    if (!e.down && !s_.pointer_down) return;  // tap recovered or resumed mid-drag
    s_.pointer_down = e.down;
    s_.pointer_x = e.x;
    s_.pointer_y = e.y;
    if (e.down) {
      s_.dragged.clear();
      s_.released.reset();
      return;
    }
    // Released: window.changed at once for each window it dragged, as yabai
    // does. Later moves of those windows, until the next press, are left be.
    // A click (the pointer did not travel) is not a drag, even if the window
    // moved while the button was down, as a double-click zoom does.
    if (!e.travelled) return;
    for (WindowId id : s_.dragged) {
      if (away(id)) run_hooks(kWindowChanged, id);
    }
    s_.released = e.at;
  }

  void operator()(const ScreensChanged& e) {
    if (s_.screens == e.screens) return;
    // Release learned bounds before screen.changed plans the new layout.
    // Keep explicit AX size bounds.
    if (!s_.frame_evidence.empty()) {
      for (auto& w : s_.windows) {
        auto it = s_.frame_evidence.find(w.id);
        if (it == s_.frame_evidence.end()) continue;
        if (it->second.min_w > 0) w.min_w = 0;
        if (it->second.min_h > 0) w.min_h = 0;
        if (it->second.min_w > 0 || it->second.min_h > 0) run_hooks(kWindowState, w.id);
      }
      s_.frame_evidence.clear();
    }
    s_.screens = e.screens;
    run_hooks(kScreenChanged);
  }

  void operator()(const LaunchFailed& e) {
    if (s_.summon && s_.summon->phase == Phase::Launching && s_.summon->app.bundle_id == e.bundle_id) {
      fail_summon("launch_failed", e.message);
    }
  }

  void operator()(const RequestReceived& e) { run(e.command, e.from); }

  void operator()(const ScriptCommand& e) { run(e.command, std::nullopt); }

  void operator()(const ConfigLoaded& e) {
    s_.bindings = e.bindings;
    s_.hooks = e.hooks;
    s_.config.loaded = true;
    s_.config.error.clear();
    s_.config.bindings = s_.bindings.size();
    fx_.push_back(Log{Log::Level::Info, std::format("loaded {} bindings from {}", s_.bindings.size(), s_.config.path)});
    if (auto to = next_reload()) reply(to, Reloaded{s_.bindings.size()});
  }

  void operator()(const ConfigFailed& e) {
    // Keep running with the bindings that last loaded.
    s_.config.error = e.error;
    fx_.push_back(Log{Log::Level::Error, std::format("config not loaded: {}", e.error)});
    if (auto to = next_reload()) reply(to, Failure{"config", e.error});  // already logged
  }

  void operator()(const DeadlineFired& e) {
    if (s_.summon && s_.summon->deadline == e.id) {
      PendingSummon& p = *s_.summon;
      bool shown = p.phase != Phase::Reopening || showing(p.pid);
      if (p.pid != 0 && s_.front == p.pid && !shown) {
        // In front, but the reopen showed nothing: say so, not success.
        fail_summon("no_window", std::format("{} is in front but showed no window", p.app.bundle_id));
      } else if (p.pid != 0 && s_.front == p.pid) {
        // In front all along: macOS sends no activation for an app that
        // never stopped being active.
        reply(p.reply, Summoned{p.app.bundle_id, p.pid, std::string(via(p.phase)), to_ms(at_ - p.started)});
        s_.summon.reset();
      } else if ((p.phase == Phase::Activating || p.phase == Phase::Reopening) && s_.caps.skylight_front) {
        p.phase = Phase::Forcing;
        p.deadline = deadline(kForceTimeout);
        fx_.push_back(ForceFront{p.pid});
      } else {
        fail_summon("timeout", std::format("{} did not come to the front within {:.0f} ms", p.app.bundle_id,
                                           to_ms(at_ - p.started)));
      }
    }

    for (auto it = s_.framing.begin(); it != s_.framing.end(); ++it) {
      if (it->second.seq != e.id) continue;
      end_frame(it, Failure{"timeout", std::format("window {} did not answer within {:.0f} ms", it->first,
                                                   to_ms(at_ - it->second.started))});
      break;
    }

    if (s_.focusing && e.id && s_.focusing->recheck == e.id) {
      auto& p = *s_.focusing;
      p.recheck = 0;
      const Window* w = find_window(p.id);
      if (w && w->pid == s_.front && at_ < p.verifying_since + kVerifyFocusTimeout)
        fx_.push_back(VerifyFocus{w->pid, p.seq});
    }
    if (s_.focusing && s_.focusing->seq == e.id) {
      PendingFocus& p = *s_.focusing;
      const Window* w = find_window(p.id);
      if (p.phase == FocusPhase::Activating && s_.caps.skylight_front && w) {
        p.phase = FocusPhase::Forcing;
        p.seq = deadline(kForceTimeout);
        fx_.push_back(ForceFront{w->pid});
      } else {
        fail_focus("timeout",
                   std::format("window {} did not confirm focus within {:.0f} ms", p.id, to_ms(at_ - p.started)));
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

  void operator()(const CapabilitiesChanged& e) {
    if (s_.caps.accessibility != e.caps.accessibility) {
      // A fresh observer gives its windows new lifetimes. Seed the first
      // listing silently, as at startup, even for apps opened while denied.
      s_.unlisted.clear();
      for (const auto& app : s_.apps) s_.unlisted.insert(app.pid);
      if (e.caps.accessibility) {
        s_.access_since = e.at;
      } else {
        // Don't retain or publish private window data after revocation.
        // Pending requests must settle before their owners disappear.
        cancel_drag();
        stop_window_requests({"accessibility", "SSG lost Accessibility access"});
        s_.windows.clear();
        s_.elsewhere.clear();
        s_.focused.clear();
        s_.contenders.clear();
        s_.homes.clear();
        s_.frame_evidence.clear();
      }
    }
    if (s_.caps.event_tap && !e.caps.event_tap) cancel_drag();
    s_.caps = e.caps;
  }

  void operator()(const AppHidden& e) {
    auto it = std::ranges::find(s_.apps, e.pid, &RunningApp::pid);
    if (it == s_.apps.end() || it->hidden == e.hidden) return;
    it->hidden = e.hidden;
    for (const auto& w : s_.windows) {
      if (w.pid == e.pid) run_hooks(kWindowState, w.id);
    }
  }

 private:
  void cancel_drag() {
    s_.pointer_down = false;
    s_.dragged.clear();
    s_.released.reset();
  }

  void run(const Command& command, const std::optional<ReplyTo>& from) {
    const auto* plan = std::get_if<Apply>(&command);
    if (s_.paused && (std::holds_alternative<Summon>(command) || std::holds_alternative<FocusPrevious>(command) ||
                      std::holds_alternative<WindowFocus>(command) || std::holds_alternative<WindowFrame>(command) ||
                      (plan && !plan->dry_run))) {
      reply(from, Failure{"paused", "SSG is paused. Run `ssg resume` to manage windows again."});
      return;
    }
    std::visit([&](const auto& c) { this->command(c, from); }, command);
  }

  void stop_window_requests(const Failure& stopped) {
    if (s_.focusing) fail_focus(stopped.code, stopped.message);
    for (const auto& [id, frame] : s_.framing) {
      if (frame.reply) reply(frame.reply, stopped);
    }
    s_.framing.clear();
  }

  void set_paused(bool paused, const std::optional<ReplyTo>& from) {
    if (paused && !s_.paused) {
      cancel_drag();
      // Finish outstanding client requests now. In particular, a delayed
      // focus retry or a plan's deadline must not affect windows on resume.
      const Failure stopped{"paused", "SSG was paused"};
      if (s_.summon) fail_summon(stopped.code, stopped.message);
      stop_window_requests(stopped);
    }
    s_.paused = paused;
    reply(from, PauseStatus{paused});
  }
  void command(const Pause&, const std::optional<ReplyTo>& from) { set_paused(true, from); }
  void command(const Resume&, const std::optional<ReplyTo>& from) { set_paused(false, from); }
  void command(const Toggle&, const std::optional<ReplyTo>& from) { set_paused(!s_.paused, from); }

  void command(const Summon& c, const std::optional<ReplyTo>& from) { summon(AppRef{c.app, c.path}, from, c.launch); }

  void command(const FocusPrevious&, const std::optional<ReplyTo>& from) {
    auto it = std::ranges::find_if(s_.apps, [&](const RunningApp& a) { return a.pid != s_.front; });
    if (it == s_.apps.end()) {
      reply(from, Failure{"no_previous", "no other app has been active"});
      return;
    }
    summon(it->app, from, true, it->pid);
  }

  void command(const WindowFocus& c, const std::optional<ReplyTo>& from) {
    const Window* w = find_window(c.id);
    const RunningApp* app = w ? find_pid(w->pid) : nullptr;
    if (!app) {
      reply(from, Failure{"no_window", std::format("no window {}; `ssg state` lists them", c.id)});
      return;
    }
    if (c.generation && c.generation != w->generation) {
      reply(from, Failure{"stale_window", std::format("window {} has been replaced", c.id)});
      return;
    }
    if (s_.summon) fail_summon("superseded", "a later window.focus replaced this summon");
    if (s_.focusing) {
      reply(s_.focusing->reply, Failure{"superseded", "a later window.focus replaced this one"});
    }
    std::uint64_t seq = deadline(kRaiseTimeout);
    fx_.push_back(RaiseWindow{w->pid, w->id, seq, w->generation});
    s_.focusing = PendingFocus{w->id, from, seq, at_};
  }

  void command(const WindowFrame& c, const std::optional<ReplyTo>& from) {
    Window* w = find_window(c.id);
    if (!w) {
      reply(from, Failure{"no_window", std::format("no window {}; `ssg state` lists them", c.id)});
      return;
    }
    if (c.generation && c.generation != w->generation) {
      reply(from, Failure{"stale_window", std::format("window {} has been replaced", c.id)});
      return;
    }
    if (w->minimized || w->fullscreen) {
      reply(from, Failure{"window_state", std::format("window {} is {}; it has no frame to set", c.id,
                                                      w->minimized ? "minimized" : "full screen")});
      return;
    }
    // Whole points: apps report whole numbers, so fractions would never match.
    Rect target{std::round(c.x), std::round(c.y), std::round(c.w), std::round(c.h)};
    auto pending = s_.framing.find(c.id);
    if (pending != s_.framing.end()) {
      // The latest request wins; one already heading to the same frame
      // carries on and answers this request instead.
      reply(pending->second.reply, Failure{"superseded", "a later frame request replaced this one"});
      if (pending->second.target == target) {
        pending->second.reply = from;
        return;
      }
      s_.framing.erase(pending);
    } else if (w->frame == target) {
      s_.homes[c.id] = target;
      reply(from, Framed{c.id, target, "none", 0});
      return;
    } else if (auto it = s_.frame_evidence.find(c.id); it != s_.frame_evidence.end()) {
      auto& evidence = it->second;
      if (evidence.matches(target, w->frame, at_)) {
        if (evidence.refused) {
          reply(from, Failure{"frame_failed", std::format("window {} refused this frame twice", c.id)});
        } else {
          s_.homes[c.id] = w->frame;
          reply(from, Framed{c.id, w->frame, "cached", 0});
        }
        return;
      }
    }
    std::uint64_t seq = deadline(kFrameTimeout);
    fx_.push_back(MoveWindow{w->pid, w->id, target, seq, w->generation});
    s_.framing[c.id] = PendingFrame{target, from, seq, at_, static_cast<std::size_t>(w - s_.windows.data())};
  }

  void command(const Apply& c, const std::optional<ReplyTo>& from) {
    auto plan = prepare_plan(s_, c, at_);
    if (!plan) return reply(from, std::move(plan.error()));
    if (c.dry_run) return reply(from, std::move(*plan));
    // No other reducer event can interleave the accepted commands. Their
    // independent AX readbacks are collected by reply(), including timeouts.
    std::uint64_t id = 0;
    if (from) {
      if (s_.plans.size() >= kMaxPendingPlans) return reply(from, Failure{"busy", "too many pending plans"});
      id = s_.next_plan++;
      const auto count = plan->changes.size();
      s_.plans.emplace(id, PendingPlan{*from, std::move(*plan), count});
    }
    fx_.reserve(fx_.size() + 2 * c.frames.size() + (c.focus ? 2u : 0u));
    s_.framing.reserve(s_.framing.size() + c.frames.size());
    std::size_t row = 0;
    auto destination = [&]() -> std::optional<ReplyTo> {
      if (!from) return std::nullopt;
      return ReplyTo{0, {}, id, row++};
    };
    for (const auto& frame : c.frames) command(frame, destination());
    if (c.focus) command(*c.focus, destination());
  }

  void command(const Sync&, const std::optional<ReplyTo>& from) { command(QueryState{}, from); }
  // Live connections and the Lua runtime are owned by the daemon.
  void command(const Subscribe&, const std::optional<ReplyTo>& from) {
    reply(from, Failure{"unavailable", "subscriptions need a live connection"});
  }
  void command(const Explain&, const std::optional<ReplyTo>& from) {
    reply(from, Failure{"unavailable", "explain needs a running daemon"});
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
    if (from) fx_.push_back(ReplyState{*from});
  }

  void command(const Reload&, const std::optional<ReplyTo>& from) {
    if (s_.reloads.size() >= kMaxPendingReloads) {
      reply(from, Failure{"busy", "too many config reloads are waiting for Lua"});
      return;
    }
    s_.reloads.push_back(from);
    fx_.push_back(LoadConfig{s_.config.path});
  }

  void command(const Doctor&, const std::optional<ReplyTo>& from) {
    reply(from, DoctorReport{s_.caps, s_.config, findings(), s_.paused});
  }

  void command(const StoreSet& c, const std::optional<ReplyTo>& from) {
    if (c.value.empty()) {
      s_.store.erase(c.key);
    } else if (!s_.store.contains(c.key) && s_.store.size() >= kMaxStoreKeys) {
      reply(from, Failure{"store_full", std::format("the store holds {} keys already", kMaxStoreKeys)});
      return;
    } else {
      s_.store.set(c.key, c.value);
    }
    reply(from, Stored{c.key});
  }

  // Brings an app forward: the process `pid` if given, else the most
  // recently active one with the bundle id.
  void summon(const AppRef& target, const std::optional<ReplyTo>& from, bool launch = true,
              std::optional<Pid> pid = std::nullopt) {
    // The latest intent wins: a window.focus still raising would otherwise
    // take focus back from this app when its raise lands.
    bool superseding = s_.focusing.has_value() || s_.summon.has_value();
    if (s_.focusing) fail_focus("superseded", "a later summon replaced this window.focus");
    // The latest summon wins: a key pressed twice quickly ends on the second app.
    if (s_.summon) {
      reply(s_.summon->reply, Failure{"superseded", "a later summon replaced this one"});
      s_.summon.reset();
    }
    if (target.bundle_id.empty()) {
      reply(from, Failure{"invalid", "summon needs an app bundle id"});
      return;
    }

    auto running = pid ? std::ranges::find(s_.apps, *pid, &RunningApp::pid) : s_.apps.end();
    if (running == s_.apps.end()) {
      running = std::ranges::find(s_.apps, target.bundle_id,
                                  [](const RunningApp& a) -> const std::string& { return a.app.bundle_id; });
    }
    if (running != s_.apps.end()) {
      // Until an app's windows are listed, or without Accessibility, ssg does
      // not know it has none: activate it rather than ask it to reopen.
      bool shown = showing(running->pid) || s_.unlisted.contains(running->pid) || !s_.caps.accessibility;
      // An app in front with a window needs nothing, unless a summon it
      // replaces has already asked another app forward.
      if (s_.front == running->pid && shown && !superseding) {
        reply(from, Summoned{target.bundle_id, running->pid, "none", 0});
        return;
      }
      // Without a window showing, activating changes only the menu bar: ask
      // the app to reopen, as the Dock does.
      if (shown) {
        fx_.push_back(Activate{running->pid});
        s_.summon = PendingSummon{from, running->app, running->pid, Phase::Activating, deadline(kActivateTimeout), at_};
      } else {
        fx_.push_back(Reopen{running->pid});
        s_.summon = PendingSummon{from, running->app, running->pid, Phase::Reopening, deadline(kReopenTimeout), at_};
      }
      return;
    }

    if (!launch) {
      reply(from, Failure{"not_running", std::format("{} is not running", target.bundle_id)});
      return;
    }
    fx_.push_back(Launch{target});
    s_.summon = PendingSummon{from, target, 0, Phase::Launching, deadline(kLaunchTimeout), at_};
  }

  void end_frame(decltype(State::framing)::iterator it, Response response) {
    reply(it->second.reply, std::move(response));
    s_.framing.erase(it);
  }

  void end_frame(WindowId id, Response response) {
    auto it = s_.framing.find(id);
    if (it != s_.framing.end()) end_frame(it, std::move(response));
  }

  void run_hooks(std::string_view event, std::optional<WindowId> id = std::nullopt) {
    if (s_.paused) return;
    for (const auto& hook : s_.hooks) {
      if (hook.event == event) fx_.push_back(CallLua{hook.function, id});
    }
  }

  // A window closed: window.closed gets it as it was last seen.
  // Who asked for the load that just finished, and takes it off the queue.
  std::optional<ReplyTo> next_reload() {
    if (s_.reloads.empty()) return std::nullopt;
    std::optional<ReplyTo> to = s_.reloads.front();
    s_.reloads.pop_front();
    return to;
  }

  // A reopened app that was already in front sends no activation; a window
  // of it showing, listed or restored, completes the summon.
  void reopened(Pid pid) {
    if (s_.summon && s_.summon->pid == pid && s_.summon->phase == Phase::Reopening && s_.front == pid && showing(pid)) {
      const PendingSummon& p = *s_.summon;
      reply(p.reply, Summoned{p.app.bundle_id, p.pid, "reopen", to_ms(at_ - p.started)});
      s_.summon.reset();
    }
  }

  // Runs the window.closed hooks; call it while the window's home and app
  // are still known.
  void closed(const Window& w) {
    if (s_.paused) return;
    if (!std::ranges::any_of(s_.hooks, [](const Hook& h) { return h.event == kWindowClosed; })) return;
    Gone gone{w, std::nullopt, std::nullopt};
    if (auto home = s_.homes.find(w.id); home != s_.homes.end()) gone.home = home->second;
    if (const RunningApp* app = find_pid(w.pid)) gone.app = *app;
    for (const auto& hook : s_.hooks) {
      if (hook.event == kWindowClosed) fx_.push_back(CallLua{hook.function, std::nullopt, gone});
    }
  }

  // One transient failure, an out-of-date read or a small terminal grid
  // adjustment is not evidence of a minimum. Require two matching completed
  // writes that preserve an edge on each axis, with no shrink on either
  // axis. macOS may move the origin to hold the right or bottom edge.
  void remember_frame(WindowId id, const Rect& target, const Rect& observed, bool refused) {
    if (!refused && observed == target) {
      if (auto it = s_.frame_evidence.find(id); it != s_.frame_evidence.end()) {
        if (it->second.min_w == 0 && it->second.min_h == 0)
          s_.frame_evidence.erase(it);
        else {
          it->second.repeated = false;
          it->second.target.reset();
        }
      }
      return;
    }
    auto& last = s_.frame_evidence[id];
    bool repeat = last.target == target && last.observed == observed && last.refused == refused && at_ >= last.at &&
                  at_ - last.at < kFrameEvidenceTTL;
    last = {target, observed, refused, repeat, at_, last.min_w, last.min_h};
    if (!repeat || refused || s_.pointer_down || observed.w < target.w || observed.h < target.h) return;
    if (observed.x != target.x && observed.x + observed.w != target.x + target.w) return;
    if (observed.y != target.y && observed.y + observed.h != target.y + target.h) return;
    if (observed.w > target.w + 16) last.min_w = observed.w;
    if (observed.h > target.h + 16) last.min_h = observed.h;
  }

  void observe(Window& old, const Window& reported) {
    double min_w = reported.min_w;
    double min_h = reported.min_h;
    if (!s_.frame_evidence.empty()) {
      auto it = s_.frame_evidence.find(old.id);
      if (it != s_.frame_evidence.end()) {
        auto& evidence = it->second;
        if (old.space != reported.space || old.fullscreen != reported.fullscreen ||
            old.minimized != reported.minimized || old.subrole != reported.subrole || old.max_w != reported.max_w ||
            old.max_h != reported.max_h || (evidence.min_w == 0 && old.min_w != reported.min_w) ||
            (evidence.min_h == 0 && old.min_h != reported.min_h)) {
          s_.frame_evidence.erase(it);
        } else {
          // Only a refusal or identical adjustment expires. Keep an
          // established floor until an observation contradicts it.
          if (reported.frame != evidence.observed || (at_ >= evidence.at && at_ - evidence.at >= kFrameEvidenceTTL)) {
            evidence.repeated = false;
            evidence.target.reset();
          }
          if (reported.frame.w < evidence.min_w || min_w > 0) evidence.min_w = 0;
          if (reported.frame.h < evidence.min_h || min_h > 0) evidence.min_h = 0;
          min_w = std::max(min_w, evidence.min_w);
          min_h = std::max(min_h, evidence.min_h);
          if (!evidence.target && evidence.min_w == 0 && evidence.min_h == 0) s_.frame_evidence.erase(it);
        }
      }
    }
    bool changed = old.minimized != reported.minimized || old.fullscreen != reported.fullscreen ||
                   old.space != reported.space || old.standard != reported.standard ||
                   old.subrole != reported.subrole || old.min_w != min_w || old.min_h != min_h ||
                   old.max_w != reported.max_w || old.max_h != reported.max_h;
    auto generation = old.generation;
    old = reported;
    old.generation = generation;
    old.min_w = min_w;
    old.min_h = min_h;
    if (changed) run_hooks(kWindowState, old.id);
  }

  // Whether a window is somewhere other than its home.
  bool away(WindowId id) {
    const Window* w = find_window(id);
    auto home = s_.homes.find(id);
    return w && home != s_.homes.end() && w->frame != home->second;
  }

  // A window's frame changed. It counts as a drag only away from home, not
  // while ssg is setting the frame, and with the mouse button down or just
  // after a drag ended; an app or a keyboard shortcut moving it otherwise
  // is left alone, as is a click such as the zoom button.
  void moved(const Window& w) {
    auto home = s_.homes.find(w.id);
    if (home == s_.homes.end()) {
      s_.homes.emplace(w.id, w.frame);
      return;
    }
    if (w.frame == home->second) return;
    if ((!s_.framing.empty() && s_.framing.contains(w.id)) || (!s_.dragged.empty() && s_.dragged.contains(w.id)))
      return;
    if (s_.pointer_down) {
      s_.dragged.insert(w.id);
    } else if (s_.released && at_ - *s_.released <= kLateDrag) {
      // The drag's move, reported after the release.
      s_.dragged.insert(w.id);
      run_hooks(kWindowChanged, w.id);
    }
  }

  // Forgets what refers to windows that closed or moved elsewhere, and fails
  // their in-flight requests.
  void forget_removed(std::span<const WindowId> closed_ids, std::span<const WindowId> elsewhere_ids) {
    if (closed_ids.empty() && elsewhere_ids.empty()) return;
    if (!s_.framing.empty()) {
      std::vector<std::pair<WindowId, bool>> gone;
      for (const auto& [id, pending] : s_.framing) {
        if (std::ranges::contains(closed_ids, id)) {
          gone.emplace_back(id, false);
        } else if (std::ranges::contains(elsewhere_ids, id)) {
          gone.emplace_back(id, true);
        }
      }
      for (auto [id, is_elsewhere] : gone) {
        end_frame(id, is_elsewhere
                          ? Failure{"window_elsewhere", std::format("window {} is on a Desktop not showing", id)}
                          : Failure{"window_closed", std::format("window {} closed", id)});
      }
    }
    for (WindowId id : closed_ids) {
      s_.homes.erase(id);
      s_.frame_evidence.erase(id);
      if (auto pending = s_.contenders.find(id); pending != s_.contenders.end()) {
        fx_.push_back(WatchWindows{pending->second});
        s_.contenders.erase(pending);
      }
    }
    for (WindowId id : elsewhere_ids) s_.frame_evidence.erase(id);
    if (!s_.dragged.empty()) {
      for (WindowId id : closed_ids) s_.dragged.erase(id);
      for (WindowId id : elsewhere_ids) s_.dragged.erase(id);
    }
    if (s_.focusing &&
        (std::ranges::contains(closed_ids, s_.focusing->id) || std::ranges::contains(elsewhere_ids, s_.focusing->id))) {
      PendingFocus p = *std::exchange(s_.focusing, std::nullopt);
      reply(p.reply, Failure{"window_closed", std::format("window {} closed", p.id)});
    }
  }

  void fail_summon(std::string code, std::string message) {
    reply(s_.summon->reply, Failure{std::move(code), std::move(message)});
    s_.summon.reset();
  }

  void fail_focus(std::string code, std::string message) {
    reply(s_.focusing->reply, Failure{std::move(code), std::move(message)});
    s_.focusing.reset();
  }

  void verify_focus(Pid pid) {
    auto& p = *s_.focusing;
    p.phase = FocusPhase::Verifying;
    p.verifying_since = at_;
    p.seq = deadline(kVerifyFocusTimeout);
    fx_.push_back(VerifyFocus{pid, p.seq});
  }

  void confirm_focus(Pid pid, WindowId id) {
    if (!s_.focusing || s_.focusing->phase != FocusPhase::Verifying || s_.focusing->id != id ||
        at_ < s_.focusing->verifying_since || s_.front != pid)
      return;
    const RunningApp* app = find_pid(pid);
    if (!app) return;
    reply(s_.focusing->reply, Summoned{app->app.bundle_id, pid, "focus", to_ms(at_ - s_.focusing->started)});
    s_.focusing.reset();
  }

  std::vector<std::string> findings() const {
    std::vector<std::string> out;
    const Capabilities& caps = s_.caps;
    if (!caps.accessibility && caps.owns_permissions()) {
      out.emplace_back(
          "Turn on SSG in System Settings > Privacy & Security > Accessibility. "
          "If several copies appear, use “Missing or duplicate entries?” in SSG setup.");
    }
    if (caps.accessibility && !caps.event_tap) {
      out.emplace_back("The hotkey event tap is offline. SSG will retry automatically.");
    }
    if (caps.secure_input) {
      out.emplace_back(
          "Secure Input is on (a password field, or a terminal's Secure Keyboard Entry), so macOS "
          "hides key presses from ssg until it turns off.");
    }
    if (!caps.owns_permissions()) {
      out.emplace_back(
          std::format("SSG uses the Accessibility permissions of {}. To give SSG its own access, stop the foreground "
                      "daemon and run `ssg service start`.",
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

  // Answers a client. A command from a key or Lua has no one to answer, so
  // its failure goes to the log instead of vanishing.
  void reply(const std::optional<ReplyTo>& to, Response response) {
    if (to && to->plan) {
      if (auto result = settle_plan(s_, *to, response)) fx_.push_back(std::move(*result));
    } else if (to) {
      fx_.push_back(Reply{*to, std::move(response)});
    } else if (auto* failure = std::get_if<Failure>(&response); failure && failure->code != "superseded") {
      fx_.push_back(Log{Log::Level::Error, std::format("{}: {}", failure->code, failure->message)});
    }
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

  // Whether an app shows a window: one that is not minimized.
  bool showing(Pid pid) const {
    return std::ranges::any_of(s_.windows, [&](const Window& w) { return w.pid == pid && !w.minimized; });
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

}  // namespace

std::vector<Effect> reduce_in_place(State& state, const Event& event) {
  std::vector<Effect> effects;
  std::visit([&](const auto& e) { Reducer{state, effects, e.at}(e); }, event);
  return effects;
}

Step reduce(State state, const Event& event) {
  auto effects = reduce_in_place(state, event);
  return {std::move(state), std::move(effects)};
}

}  // namespace ssg

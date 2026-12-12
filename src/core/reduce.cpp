#include "core/reduce.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <ranges>
#include <type_traits>
#include <utility>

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
  return !std::holds_alternative<WaitFront>(command) && !std::holds_alternative<QueryState>(command);
}

namespace {

struct WinPid {
  WindowId id;
  Pid pid;
};

std::optional<std::string> violation_large(const State& s) {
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
  for (const auto& w : s.windows) {
    if (!has_pid(w.pid)) return std::format("window {} belongs to app {}, which is not running", w.id, w.pid);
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

template <std::size_t PidBits, std::size_t WinBits>
std::optional<std::string> violation_fast(const State& s) {
  constexpr std::size_t kPidCap = std::size_t{1} << PidBits;
  constexpr std::size_t kWinCap = std::size_t{1} << WinBits;

  auto hash32 = [](std::uint32_t x, std::size_t bits) noexcept -> std::size_t {
    return static_cast<std::size_t>((x * 2654435761u) >> (32u - bits));
  };

  std::array<Pid, kPidCap> pid_slots{};
  bool saw_zero_pid = false;
  for (const auto& a : s.apps) {
    if (a.pid == 0) [[unlikely]] {
      if (saw_zero_pid) return std::format("app {} is listed twice", a.pid);
      saw_zero_pid = true;
      continue;
    }
    std::size_t idx = hash32(static_cast<std::uint32_t>(a.pid), PidBits);
    while (pid_slots[idx] != 0) {
      if (pid_slots[idx] == a.pid) return std::format("app {} is listed twice", a.pid);
      idx = (idx + 1) & (kPidCap - 1);
    }
    pid_slots[idx] = a.pid;
  }
  auto has_pid = [&](Pid pid) noexcept -> bool {
    if (pid == 0) [[unlikely]]
      return saw_zero_pid;
    std::size_t idx = hash32(static_cast<std::uint32_t>(pid), PidBits);
    while (pid_slots[idx] != 0) {
      if (pid_slots[idx] == pid) return true;
      idx = (idx + 1) & (kPidCap - 1);
    }
    return false;
  };

  if (s.front && has_pid(*s.front) && s.apps.front().pid != *s.front) {
    return std::format("the front app {} does not lead the recency order", *s.front);
  }

  std::array<WinPid, kWinCap> win_slots{};
  bool saw_zero_win = false;
  WinPid zero_win{};

  const bool can_lockstep = s.elsewhere.empty() && s.homes.size() == s.windows.size();
  const auto* homes_ptr = s.homes.data();
  bool lockstep = can_lockstep;
  bool have_last_pid = false;
  Pid last_pid = 0;

  for (std::size_t i = 0; i < s.windows.size(); ++i) {
    const auto& w = s.windows[i];
    if (!have_last_pid || w.pid != last_pid) {
      if (!has_pid(w.pid)) return std::format("window {} belongs to app {}, which is not running", w.id, w.pid);
      last_pid = w.pid;
      have_last_pid = true;
    }
    if (lockstep) lockstep = (homes_ptr[i].first == w.id);
    if (w.id == 0) [[unlikely]] {
      if (saw_zero_win) return std::format("window {} is listed twice", w.id);
      saw_zero_win = true;
      zero_win = {0, w.pid};
      continue;
    }
    std::size_t idx = hash32(w.id, WinBits);
    while (win_slots[idx].id != 0) {
      if (win_slots[idx].id == w.id) return std::format("window {} is listed twice", w.id);
      idx = (idx + 1) & (kWinCap - 1);
    }
    win_slots[idx] = {w.id, w.pid};
  }
  auto find_win = [&](WindowId id) noexcept -> const WinPid* {
    if (id == 0) [[unlikely]]
      return saw_zero_win ? &zero_win : nullptr;
    std::size_t idx = hash32(id, WinBits);
    while (win_slots[idx].id != 0) {
      if (win_slots[idx].id == id) return &win_slots[idx];
      idx = (idx + 1) & (kWinCap - 1);
    }
    return nullptr;
  };

  if (!lockstep) {
    for (const auto& [id, w] : s.elsewhere) {
      if (w.id != id) return std::format("window {} is kept elsewhere under id {}", w.id, id);
      if (find_win(id)) return std::format("window {} is both on screen and elsewhere", id);
      if (!has_pid(w.pid)) return std::format("window {} elsewhere belongs to app {}, which is not running", id, w.pid);
    }

    // Exact set equality: s.homes keys == disjoint union (s.windows U s.elsewhere).
    std::size_t matched_wins = 0;
    std::size_t matched_elsewhere = 0;
    for (const auto& [id, home] : s.homes) {
      if (find_win(id)) {
        ++matched_wins;
      } else if (!s.elsewhere.empty() && s.elsewhere.contains(id)) {
        ++matched_elsewhere;
      } else {
        return std::format("window {} has a home but is gone", id);
      }
    }
    if (matched_elsewhere != s.elsewhere.size()) {
      for (const auto& [id, w] : s.elsewhere) {
        if (!s.homes.contains(id)) return std::format("window {} elsewhere has no home", id);
      }
    }
    if (matched_wins != s.windows.size()) {
      for (const auto& w : s.windows) {
        if (!s.homes.contains(w.id)) return std::format("window {} has no home", w.id);
      }
    }
  }

  for (auto [pid, id] : s.focused) {
    const WinPid* wp = find_win(id);
    if (!wp || wp->pid != pid) return std::format("app {}'s focused window {} is not its own", pid, id);
  }
  for (const auto& [id, pending] : s.framing) {
    if (!find_win(id)) return std::format("a frame request waits on window {}, which is gone", id);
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

std::optional<std::string> violation(const State& s) {
  if (s.apps.size() <= 32 && s.windows.size() <= 128) return violation_fast<6, 8>(s);
  if (s.apps.size() <= 64 && s.windows.size() <= 256) return violation_fast<7, 9>(s);
  return violation_large(s);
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
    if (e.repeat) return;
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

    // Fast in-place path: app has no windows elsewhere and reports the exact
    // same window IDs in the same order (the common case on periodic resyncs).
    // Updates windows in place without moving other apps' windows, sorting
    // other IDs, or allocating temporary vectors.
    bool has_elsewhere = false;
    for (const auto& [id, w] : s_.elsewhere) {
      if (w.pid == e.pid) {
        has_elsewhere = true;
        break;
      }
    }
    if (!has_elsewhere && e.windows.size() <= kMaxWindowsPerApp) {
      std::array<std::size_t, kMaxWindowsPerApp> old_idx{};
      std::size_t old_count = 0;
      for (std::size_t i = 0; i < s_.windows.size(); ++i) {
        if (s_.windows[i].pid == e.pid) {
          if (old_count < kMaxWindowsPerApp) old_idx[old_count] = i;
          ++old_count;
        }
      }
      if (old_count == e.windows.size()) {
        bool same_ids = true;
        for (std::size_t i = 0; i < old_count; ++i) {
          const Window& nw = e.windows[i];
          if (nw.pid != e.pid || nw.id == 0 || nw.id != s_.windows[old_idx[i]].id) {
            same_ids = false;
            break;
          }
        }
        if (same_ids) {
          if (!s_.unlisted.empty()) s_.unlisted.erase(e.pid);
          std::optional<WindowId> focused_match;
          for (std::size_t i = 0; i < old_count; ++i) {
            Window& cur = s_.windows[old_idx[i]];
            const Window& nw = e.windows[i];
            if (e.focused && nw.id == *e.focused) focused_match = nw.id;
            bool changed = state_changed(cur, nw);
            cur = nw;
            if (changed) run_hooks(kWindowState, nw.id);
          }
          if (focused_match) {
            s_.focused[e.pid] = *focused_match;
          } else {
            s_.focused.erase(e.pid);
          }
          reopened(e.pid);
          return;
        }
      }
    }

    // Move what this app had (on screen, and on Desktops not showing) out
    // without allocating a std::map or copying window titles.
    std::vector<Window> before;
    std::size_t write = 0;
    for (std::size_t read = 0; read < s_.windows.size(); ++read) {
      if (s_.windows[read].pid == e.pid) {
        before.push_back(std::move(s_.windows[read]));
      } else {
        if (write != read) s_.windows[write] = std::move(s_.windows[read]);
        ++write;
      }
    }
    s_.windows.resize(write);
    s_.elsewhere.erase_if([&](auto& entry) {
      if (entry.second.pid != e.pid) return false;
      before.push_back(std::move(entry.second));
      return true;
    });
    std::ranges::sort(before, {}, &Window::id);

    // Index remaining on-screen windows (from other apps) in an O(W) stack hash
    // set for O(1) duplicate rejection (sorting fallback only when > 256 windows).
    constexpr std::size_t kOtherBits = 9;
    constexpr std::size_t kOtherCap = std::size_t{1} << kOtherBits;
    std::array<WindowId, kOtherCap> other_ht{};
    std::vector<WindowId> other_sorted;
    const bool use_ht = s_.windows.size() <= kOtherCap / 2;
    auto hash_other = [](WindowId id) noexcept -> std::size_t {
      return static_cast<std::size_t>((id * 2654435761u) >> (32u - kOtherBits));
    };
    if (use_ht) {
      for (const auto& w : s_.windows) {
        if (w.id == 0) continue;
        std::size_t idx = hash_other(w.id);
        while (other_ht[idx] != 0) idx = (idx + 1) & (kOtherCap - 1);
        other_ht[idx] = w.id;
      }
    } else {
      other_sorted.reserve(s_.windows.size());
      for (const auto& w : s_.windows) other_sorted.push_back(w.id);
      std::ranges::sort(other_sorted);
    }
    auto in_other = [&](WindowId id) noexcept -> bool {
      if (use_ht) {
        std::size_t idx = hash_other(id);
        while (other_ht[idx] != 0) {
          if (other_ht[idx] == id) return true;
          idx = (idx + 1) & (kOtherCap - 1);
        }
        return false;
      }
      return std::ranges::binary_search(other_sorted, id);
    };

    bool seeding = !s_.unlisted.empty() && s_.unlisted.erase(e.pid) > 0;

    std::array<WindowId, kMaxWindowsPerApp> listed_buf{};
    std::size_t listed_count = 0;
    std::optional<WindowId> focused_match;
    s_.windows.reserve(s_.windows.size() + std::min(e.windows.size(), kMaxWindowsPerApp));
    for (const auto& w : e.windows) {
      if (listed_count == kMaxWindowsPerApp) break;
      if (w.pid != e.pid || w.id == 0) continue;
      bool dup = false;
      for (std::size_t i = 0; i < listed_count; ++i) {
        if (listed_buf[i] == w.id) {
          dup = true;
          break;
        }
      }
      if (dup || in_other(w.id) || (!s_.elsewhere.empty() && s_.elsewhere.contains(w.id))) {
        continue;
      }
      s_.windows.push_back(w);
      if (e.focused && w.id == *e.focused) focused_match = w.id;
      listed_buf[listed_count++] = w.id;
      auto old = std::ranges::lower_bound(before, w.id, {}, &Window::id);
      if (old == before.end() || old->id != w.id) {
        s_.homes.try_emplace(w.id, w.frame);
        if (!seeding) run_hooks(kWindowCreated, w.id);
      } else if (state_changed(*old, w)) {
        run_hooks(kWindowState, w.id);
      }
    }
    std::span<WindowId> listed(listed_buf.data(), listed_count);
    std::ranges::sort(listed);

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
    for (auto& w : before) {
      if (std::ranges::binary_search(listed, w.id)) continue;
      if (std::ranges::contains(e.elsewhere, w.id)) {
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
    if (focused_match) {
      s_.focused[e.pid] = *focused_match;
    } else {
      s_.focused.erase(e.pid);
    }
    reopened(e.pid);
  }

  void operator()(const WindowUpdated& e) {
    Window* w = find_window(e.window.id);
    if (!w || w->pid != e.window.pid) return;
    bool changed = state_changed(*w, e.window);
    bool moved_now = !(w->frame == e.window.frame);
    *w = e.window;
    if (changed) run_hooks(kWindowState, w->id);
    // Title and other notifications come here too; only a new frame is a move.
    if (moved_now) moved(*w);
    reopened(e.window.pid);
  }

  void operator()(const WindowFocused& e) {
    if (e.id == 0) {
      s_.focused.erase(e.pid);
      return;
    }
    const Window* w = find_window(e.id);
    if (w && w->pid == e.pid) s_.focused[e.pid] = e.id;
  }

  void operator()(const WindowFramed& e) {
    // A read after a set can only update that window, owned by that app.
    // A mismatched read cannot establish a new home, even with a valid seq.
    Window* w = e.window && e.window->id == e.id ? find_window(e.id) : nullptr;
    bool matched = w && w->pid == e.window->pid;
    if (matched) *w = *e.window;
    auto it = s_.framing.find(e.id);
    if (it == s_.framing.end() || it->second.seq != e.seq) return;  // replaced or already resolved
    if (!e.error.empty()) {
      end_frame(e.id, Failure{"frame_failed", std::format("window {}: {}", e.id, e.error)});
    } else if (matched) {
      s_.homes[e.id] = w->frame;
      end_frame(e.id, Framed{e.id, w->frame, "set", to_ms(at_ - it->second.started)});
    } else {
      end_frame(e.id, Failure{"frame_failed", std::format("window {} could not be read after the set", e.id)});
    }
  }

  void operator()(const WindowRaised& e) {
    if (!s_.focusing || s_.focusing->seq != e.seq || s_.focusing->id != e.id) return;
    PendingFocus p = *std::exchange(s_.focusing, std::nullopt);
    const Window* w = find_window(p.id);
    const RunningApp* app = w ? find_pid(w->pid) : nullptr;
    if (!e.error.empty()) {
      reply(p.reply, Failure{"raise_failed", std::format("window {}: {}", p.id, e.error)});
    } else if (!app) {
      reply(p.reply, Failure{"window_closed", std::format("window {} closed", p.id)});
    } else {
      summon(app->app, p.reply, false, app->pid);  // this process, not another of the same app
    }
  }

  void operator()(const PointerChanged& e) {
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
      end_frame(it->first, Failure{"timeout", std::format("window {} did not answer within {:.0f} ms", it->first,
                                                          to_ms(at_ - it->second.started))});
      break;
    }

    if (s_.focusing && s_.focusing->seq == e.id) {
      PendingFocus p = *std::exchange(s_.focusing, std::nullopt);
      reply(p.reply,
            Failure{"timeout", std::format("window {} did not raise within {:.0f} ms", p.id, to_ms(at_ - p.started))});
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

  void operator()(const AppHidden& e) {
    auto it = std::ranges::find(s_.apps, e.pid, &RunningApp::pid);
    if (it == s_.apps.end() || it->hidden == e.hidden) return;
    it->hidden = e.hidden;
    for (const auto& w : s_.windows) {
      if (w.pid == e.pid) run_hooks(kWindowState, w.id);
    }
  }

 private:
  void run(const Command& command, const std::optional<ReplyTo>& from) {
    std::visit([&](const auto& c) { this->command(c, from); }, command);
  }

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
    // Raise first and summon once the raise has landed, so the reply means
    // the window is in front, and a failed raise is reported.
    if (s_.focusing) {
      reply(s_.focusing->reply, Failure{"superseded", "a later window.focus replaced this one"});
    }
    std::uint64_t seq = deadline(kRaiseTimeout);
    fx_.push_back(RaiseWindow{w->pid, w->id, seq});
    s_.focusing = PendingFocus{w->id, from, seq, at_};
  }

  void command(const WindowFrame& c, const std::optional<ReplyTo>& from) {
    Window* w = find_window(c.id);
    if (!w) {
      reply(from, Failure{"no_window", std::format("no window {}; `ssg state` lists them", c.id)});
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
    }
    std::uint64_t seq = deadline(kFrameTimeout);
    fx_.push_back(MoveWindow{w->pid, w->id, target, seq});
    s_.framing[c.id] = PendingFrame{target, from, seq, at_};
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
    if (s_.reloads.size() >= kMaxPendingReloads) {
      reply(from, Failure{"busy", "too many config reloads are waiting for Lua"});
      return;
    }
    s_.reloads.push_back(from);
    fx_.push_back(LoadConfig{s_.config.path});
  }

  void command(const Doctor&, const std::optional<ReplyTo>& from) {
    reply(from, DoctorReport{s_.caps, s_.config, findings()});
  }

  void command(const StoreSet& c, const std::optional<ReplyTo>& from) {
    if (c.value.empty()) {
      s_.store.erase(c.key);
    } else if (!s_.store.contains(c.key) && s_.store.size() >= kMaxStoreKeys) {
      reply(from, Failure{"store_full", std::format("the store holds {} keys already", kMaxStoreKeys)});
      return;
    } else {
      s_.store[c.key] = c.value;
    }
    reply(from, Stored{c.key});
  }

  // Brings an app forward: the process `pid` if given, else the most
  // recently active one with the bundle id.
  void summon(const AppRef& target, const std::optional<ReplyTo>& from, bool launch = true,
              std::optional<Pid> pid = std::nullopt) {
    // The latest intent wins: a window.focus still raising would otherwise
    // take focus back from this app when its raise lands.
    if (s_.focusing) {
      reply(s_.focusing->reply, Failure{"superseded", "a later summon replaced this window.focus"});
      s_.focusing.reset();
    }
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

  // Answers and forgets the frame request for window `id`, if any.
  void end_frame(WindowId id, Response response) {
    auto it = s_.framing.find(id);
    if (it == s_.framing.end()) return;
    reply(it->second.reply, std::move(response));
    s_.framing.erase(it);
  }

  void run_hooks(std::string_view event, WindowId id) {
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
    if (!std::ranges::any_of(s_.hooks, [](const Hook& h) { return h.event == kWindowClosed; })) return;
    Gone gone{w, std::nullopt, std::nullopt};
    if (auto home = s_.homes.find(w.id); home != s_.homes.end()) gone.home = home->second;
    if (const RunningApp* app = find_pid(w.pid)) gone.app = *app;
    for (const auto& hook : s_.hooks) {
      if (hook.event == kWindowClosed) fx_.push_back(CallLua{hook.function, std::nullopt, gone});
    }
  }

  // Whether a window changed in a way a layout cares about, other than moving.
  static bool state_changed(const Window& a, const Window& b) {
    return a.minimized != b.minimized || a.fullscreen != b.fullscreen || a.space != b.space;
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
    for (WindowId id : closed_ids) s_.homes.erase(id);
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

  std::vector<std::string> findings() const {
    std::vector<std::string> out;
    const Capabilities& caps = s_.caps;
    if (!caps.accessibility) {
      out.emplace_back(
          "Accessibility is not granted. Turn on ssg in System Settings > Privacy & Security > "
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

  // Answers a client. A command from a key or Lua has no one to answer, so
  // its failure goes to the log instead of vanishing.
  void reply(const std::optional<ReplyTo>& to, Response response) {
    if (to) {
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

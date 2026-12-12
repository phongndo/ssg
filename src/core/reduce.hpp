#pragma once

#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <vector>

#include "core/model.hpp"

namespace ssg {

// How long each summon phase may take before the next one.
inline constexpr std::chrono::milliseconds kActivateTimeout{150};
inline constexpr std::chrono::milliseconds kForceTimeout{500};
// Reopening goes through LaunchServices and may create a window first.
inline constexpr std::chrono::milliseconds kReopenTimeout{500};
// A set is a few Accessibility calls, each limited to a second.
inline constexpr std::chrono::milliseconds kFrameTimeout{3000};
// Raising is one Accessibility call, limited to a second.
inline constexpr std::chrono::milliseconds kRaiseTimeout{1500};
// How long after a drag ends a window's move still counts as the drag's: the
// app reports a move after it makes it, sometimes after the release.
inline constexpr std::chrono::milliseconds kLateDrag{250};
inline constexpr std::chrono::milliseconds kLaunchTimeout{10000};

struct Step {
  State state;
  std::vector<Effect> effects;
};

// The same state and event always give the same step. When the caller
// owns the state, update it directly instead of moving it out and back.
[[nodiscard]] std::vector<Effect> reduce_in_place(State& state, const Event& event);
[[nodiscard]] Step reduce(State state, const Event& event);

// One per event stream. Reuse the app/window lookup tables only after
// comparing every key and owner with the entries that built them.
class InvariantChecker {
 public:
  [[nodiscard]] std::optional<std::string> check(const State& s);

 private:
  struct App {
    Pid pid;
    bool grouped;
  };
  struct Owner {
    WindowId id;
    Pid pid;
  };
  bool matches(const State& s) const;
  bool index(const State& s);
  App& app(Pid pid);
  Owner& window(WindowId id);

  static constexpr std::size_t kApps = 128;
  static constexpr std::size_t kWindows = 512;
  std::array<App, 2 * kApps> apps_;
  std::array<Owner, 2 * kWindows> windows_;
  std::array<Pid, kApps> pids_;
  std::array<Owner, kWindows> owners_;
  std::array<WindowId, kWindows> homes_;
  unsigned app_shift_ = 0;
  unsigned win_shift_ = 0;
  std::size_t app_count_ = 0;
  std::size_t window_count_ = 0;
  bool valid_ = false;
};

// The first broken invariant of a state, or nothing if it is consistent.
// Use InvariantChecker instead when checking a stream of successive states.
[[nodiscard]] std::optional<std::string> violation(const State& state);

// The binding a chord triggers, if any. Pure and allocation-free, so the event
// tap can call it to decide whether to swallow a key before any work happens.
[[nodiscard]] const Binding* find_binding(const State& state, Chord chord);

}  // namespace ssg

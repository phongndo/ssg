#pragma once

#include <chrono>
#include <cstdint>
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
inline constexpr std::chrono::milliseconds kVerifyFocusTimeout{1100};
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
    Pid pid = 0;
    std::uint32_t tag = 0;  // 1 marks a window group during indexing, later tags mark app reorders.
  };
  struct Owner {
    WindowId id = 0;
    Pid pid = 0;
  };
  bool matches(const State& s);
  bool index(const State& s);
  App& app(Pid pid);
  Owner& window(WindowId id);

  // Grow with the desktop and reuse the buffers across events.
  std::vector<App> apps_;
  std::vector<Owner> windows_;
  std::vector<Pid> pids_;
  std::vector<Owner> owners_;
  std::vector<Owner> elsewhere_;
  std::vector<WindowId> homes_;
  FlatMap<Pid, WindowId> focused_;

  unsigned app_shift_ = 0;
  unsigned win_shift_ = 0;
  std::uint32_t app_epoch_ = 1;
  bool valid_ = false;
};

// The first broken invariant of a state, or nothing if it is consistent.
// Use InvariantChecker instead when checking a stream of successive states.
[[nodiscard]] std::optional<std::string> violation(const State& state);

// The binding a chord triggers, if any. Pure and allocation-free, so the event
// tap can call it to decide whether to swallow a key before any work happens.
[[nodiscard]] const Binding* find_binding(const State& state, Chord chord);

}  // namespace ssg

#pragma once

#include <algorithm>
#include <chrono>
#include <optional>
#include <utility>
#include <vector>

#include "core/model.hpp"

namespace ssg {

// A failed tap gets one timer. Grant notifications and newer attempts
// supersede that timer, including when notifications arrive out of order.
class TapRetry {
 public:
  struct Retry {
    std::uint64_t ticket;
    Time at;
  };

  std::optional<Retry> failed(Time now) {
    if (waiting_) return {};
    waiting_ = true;
    auto wait = std::chrono::milliseconds(500 << std::min(attempts_, 6u));
    if (attempts_ < 6) ++attempts_;
    return Retry{++ticket_, now + std::min(wait, std::chrono::milliseconds(30000))};
  }

  bool take(std::uint64_t ticket) {
    if (!waiting_ || ticket != ticket_) return false;
    waiting_ = false;
    return true;
  }

  void reset() {
    waiting_ = false;
    attempts_ = 0;
  }

 private:
  unsigned attempts_ = 0;
  bool waiting_ = false;
  std::uint64_t ticket_ = 0;
};

// AX can publish refreshed windows before the corresponding display
// snapshot is ready. Delay those callbacks until both describe the same
// desktop. A key press is never replayed and a reused ID cannot inherit a
// callback. Bound storage if hardware keeps the desktop unsettled.
class DeferredHooks {
 public:
  bool keep(const State& s, const CallLua& hook) {
    // A second worker may detect motion while the previous screens
    // settle. Keep screen.changed too, but never queue a key binding.
    if (!hook.window && !hook.gone && !std::ranges::any_of(s.hooks, [&](const Hook& registered) {
          return registered.event == kScreenChanged && registered.function == hook.function;
        }))
      return true;
    if (pending_.size() == 4 * kMaxWindowsPerApp) return std::exchange(overflow_, true);
    std::uint64_t generation = 0;
    if (hook.window) {
      auto w = std::ranges::find(s.windows, *hook.window, &Window::id);
      if (w == s.windows.end()) return true;
      generation = w->generation;
    }
    pending_.push_back({hook, generation});
    return true;
  }

  void flush(const State& s, std::vector<Effect>& effects) {
    if (pending_.empty()) return;
    for (auto& [hook, generation] : pending_) {
      if (hook.window) {
        auto w = std::ranges::find(s.windows, *hook.window, &Window::id);
        if (w == s.windows.end() || w->generation != generation) continue;
      }
      effects.emplace_back(std::move(hook));
    }
    clear();
  }

  void clear() {
    pending_.clear();
    overflow_ = false;
  }

 private:
  struct Pending {
    CallLua hook;
    std::uint64_t generation;
  };
  std::vector<Pending> pending_;
  bool overflow_ = false;
};

}  // namespace ssg

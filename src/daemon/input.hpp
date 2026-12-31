#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <utility>
#include <vector>

#include "config/config.hpp"
#include "core/highlight.hpp"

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

// The gesture must actually translate a managed window. Selecting text,
// dragging a file or pulling on a resize handle must not show a swap target.
inline bool translating(Rect frame, Rect home) {
  return std::abs(frame.w - home.w) <= 2 && std::abs(frame.h - home.h) <= 2 &&
         (std::abs(frame.x - home.x) > 2 || std::abs(frame.y - home.y) > 2);
}

inline bool contains_point(Rect r, double x, double y) {
  return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

// The Lua arranger supplies the same ordered rectangles used at release.
// Pointer samples only hit-test numbers. Never keep a pointer into State.
struct DragPreview {
  WindowId source = 0;
  std::uint64_t generation = 0;
  std::uint64_t epoch = 0;
  std::vector<config::DropZone> zones;
  Rect display{};

  bool prepare(std::span<const Screen> screens, std::vector<config::DropZone> candidates) {
    if (candidates.size() < 2 || candidates.front().id != source || candidates.front().generation != generation)
      return false;
    auto origin = candidates.front().frame;
    auto screen = std::ranges::find_if(screens, [&](const Screen& s) {
      return contains_point(s.frame, origin.x + origin.w / 2, origin.y + origin.h / 2);
    });
    if (screen == screens.end()) return false;
    display = screen->frame;
    zones = std::move(candidates);
    return true;
  }

  std::optional<HighlightTarget> target(const State& s, double x, double y) const {
    if (zones.empty() || !s.pointer_down || !contains_point(display, x, y)) return {};
    auto src = std::ranges::find(s.windows, source, &Window::id);
    if (src == s.windows.end() || src->generation != generation || src->minimized || src->fullscreen) return {};
    const Rect& r = src->frame;
    auto home = s.homes.find(source);
    if (home == s.homes.end() || std::abs(r.w - home->second.w) > 2 || std::abs(r.h - home->second.h) > 2 ||
        !contains_point(display, r.x + r.w / 2, r.y + r.h / 2))
      return {};
    for (const auto& zone : zones) {
      if (!contains_point(zone.frame, x, y)) continue;
      if (zone.id == source) return {};
      auto w = std::ranges::find(s.windows, zone.id, &Window::id);
      if (w == s.windows.end() || w->generation != zone.generation || w->minimized || w->fullscreen) return {};
      return outline(s, *w, zone.landing.value_or(zone.frame), HighlightStyle{});
    }
    return {};
  }
};

}  // namespace ssg

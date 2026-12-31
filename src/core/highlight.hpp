#pragma once

#include <algorithm>
#include <cmath>
#include <optional>

#include "core/geometry.hpp"

namespace ssg {

struct HighlightStyle {
  std::uint32_t color = 0xffffff;
  double width = 2;
  double radius = 12;

  friend bool operator==(const HighlightStyle&, const HighlightStyle&) = default;
};

struct HighlightTarget {
  WindowId id;
  std::uint64_t generation;
  Rect frame;  // AppKit points, origin at bottom left of the main display
  HighlightStyle style;

  friend bool operator==(const HighlightTarget&, const HighlightTarget&) = default;
};

// Ignore keystrokes and other apps' inventories. Termination can clear
// front before this runs.
inline bool may_change_highlight(const State& s, const Event& event) {
  if (auto* e = std::get_if<WindowsListed>(&event)) return s.front == e->pid;
  if (auto* e = std::get_if<WindowFocused>(&event)) return s.front == e->pid;
  if (auto* e = std::get_if<WindowUpdated>(&event)) return s.front == e->window.pid;
  if (auto* e = std::get_if<AppHidden>(&event)) return s.front == e->pid;
  return std::holds_alternative<AppActivated>(event) || std::holds_alternative<AppTerminated>(event) ||
         std::holds_alternative<WindowFramed>(event) || std::holds_alternative<ScreensChanged>(event) ||
         std::holds_alternative<CapabilitiesChanged>(event) || std::holds_alternative<ConfigLoaded>(event);
}

// The inspector also needs to see dialogs, ignored windows and full screen
// windows. Always verify the focused number still belongs to the front app.
inline const Window* focused_window(const State& s) {
  if (!s.front) return nullptr;
  auto focus = s.focused.find(*s.front);
  if (focus == s.focused.end()) return nullptr;
  auto app = std::ranges::find(s.apps, *s.front, &RunningApp::pid);
  if (app == s.apps.end() || app->hidden) return nullptr;
  auto w = std::ranges::find(s.windows, focus->second, &Window::id);
  return w != s.windows.end() && w->id && w->pid == *s.front ? &*w : nullptr;
}

inline std::optional<HighlightTarget> outline(const State& s, const Window& w, Rect r, HighlightStyle style) {
  if (s.paused || !s.caps.accessibility || s.screens.empty()) return std::nullopt;
  if (!std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.w) || !std::isfinite(r.h) ||
      r.w <= 2 * style.width || r.h <= 2 * style.width)
    return std::nullopt;
  // Bound the backing store even if an app reports an absurd AX size.
  // Allow spans across displays and windows extending past an edge.
  double width = 0, height = 0;
  bool visible = false;
  for (const auto& screen : s.screens) {
    const auto& f = screen.frame;
    width += f.w;
    height += f.h;
    if (w.space && screen.space && w.space != screen.space) continue;
    if (r.x < f.x + f.w && r.x + r.w > f.x && r.y < f.y + f.h && r.y + r.h > f.y) visible = true;
  }
  if (!visible || r.w > 2 * width || r.h > 2 * height) return std::nullopt;
  // Flipping the vertical axis is its own inverse.
  return HighlightTarget{w.id, w.generation, from_appkit(r, s.screens.front().frame.h), style};
}

// Use only confirmed focus and geometry. A requested focus change or a
// proposed tile frame may never be accepted by the app.
inline std::optional<HighlightTarget> highlight_target(const State& s, HighlightStyle style) {
  const Window* w = focused_window(s);
  if (!w || !w->standard || w->minimized || w->fullscreen) return std::nullopt;
  return outline(s, *w, w->frame, style);
}

}  // namespace ssg

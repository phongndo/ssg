#include "daemon/desktop.hpp"

#include <algorithm>
#include <format>
#include <glaze/glaze.hpp>

namespace ssg {
struct WindowPolicy {
  std::string mode;
  std::string reason;
  std::string layout;
  std::optional<unsigned> rule;
  std::optional<std::uint32_t> display;
  std::vector<WindowId> group;
};

namespace {

std::string layout_name(const std::string& layout) {
  if (layout == "stack") return "Stack";
  if (layout == "bsp") return "Split";
  if (layout == "scroll") return "Scroll";
  return layout;
}

const Screen* display_for(const std::vector<Screen>& screens, std::optional<std::uint32_t> id, const Window* window) {
  if (screens.empty()) return nullptr;
  if (id) {
    auto selected = std::ranges::find(screens, *id, &Screen::id);
    if (selected != screens.end()) return &*selected;
  }
  if (!window) return &screens.front();
  const auto& r = window->frame;
  for (const auto& s : screens) {
    const auto& f = s.frame;
    if (r.x + r.w / 2 >= f.x && r.x + r.w / 2 < f.x + f.w && r.y + r.h / 2 >= f.y && r.y + r.h / 2 < f.y + f.h)
      return &s;
  }
  return nullptr;
}

std::string reason(const WindowPolicy& policy) {
  if (policy.reason == "rule" && policy.rule) return std::format("Rule {} was the first match.", *policy.rule);
  if (policy.reason == "app") return "This app is on the floating list.";
  if (policy.reason == "manual") return "This window was floated manually.";
  if (policy.reason == "nonstandard") return "SSG leaves panels, dialogs and sheets alone by default.";
  if (policy.reason == "minimized") return "The window is minimized.";
  if (policy.reason == "fullscreen") return "The window is in full screen.";
  if (policy.reason == "hidden") return "The app is hidden.";
  if (policy.reason == "standard") return "Standard window. No rule overrides the default.";
  return "The current configuration supplies no tiling decision.";
}

}  // namespace

// The inspector needs to see dialogs, ignored windows and full screen
// windows. Always verify the focused number still belongs to the front app.
const Window* focused_window(const State& s) {
  if (!s.front) return nullptr;
  auto focus = s.focused.find(*s.front);
  if (focus == s.focused.end()) return nullptr;
  auto app = std::ranges::find(s.apps, *s.front, &RunningApp::pid);
  if (app == s.apps.end() || app->hidden) return nullptr;
  auto w = std::ranges::find(s.windows, focus->second, &Window::id);
  return w != s.windows.end() && w->id && w->pid == *s.front ? &*w : nullptr;
}

platform::MenuState menu_state(const State& state, const Capabilities& caps, const config::TileStatus* tiles,
                               bool transitioning) {
  platform::MenuState status;
  status.foreground = !caps.owns_permissions();
  status.access = caps.accessibility;
  status.paused = state.paused;
  status.inspect = caps.accessibility && !transitioning && focused_window(state);
  status.editable = caps.accessibility && !state.paused && !transitioning;
  if (!caps.accessibility)
    status.notice = "Accessibility required";
  else if (!state.config.error.empty())
    status.notice = "Configuration error";
  else if (!state.config.loaded)
    status.notice = "Loading configuration…";
  else if (state.paused)
    status.notice = "SSG paused";
  else if (transitioning)
    status.notice = "Switching desktops…";
  else if (!caps.event_tap)
    status.notice = "Reconnecting shortcuts…";
  else if (caps.secure_input)
    status.notice = "Secure Input is blocking shortcuts";

  const Screen* display =
      display_for(state.screens, tiles ? std::optional{tiles->display} : std::nullopt, focused_window(state));
  if (display) status.desktop = display->name;
  if (tiles && caps.accessibility) {
    status.layout = tiles->layout;
    if (!status.desktop.empty()) status.desktop += "  ·  ";
    status.desktop += std::format("{}  ·  {} {}", layout_name(tiles->layout), tiles->managed,
                                  tiles->managed == 1 ? "window" : "windows");
    status.undo = status.editable && tiles->can_undo;
    status.redo = status.editable && tiles->can_redo;
  }
  return status;
}

namespace {

WindowPolicy read_policy(std::string_view policy) {
  WindowPolicy result;
  constexpr auto opts = glz::opts{.null_terminated = false, .error_on_unknown_keys = false};
  if (policy == "null" || glz::read<opts>(result, policy)) return {};
  return result;
}

std::string decision(const WindowPolicy& result) {
  if (result.mode == "tile") return "Tiled";
  if (result.mode == "ignore") return "Ignored";
  if (result.mode == "float") return "Floating";
  if (result.mode == "suspended") return "Suspended";
  return "Unmanaged";
}

std::string explanation(const WindowPolicy& result) {
  auto message = reason(result);
  if (result.rule && result.reason != "rule") message += std::format(" Rule {} also matches.", *result.rule);
  return message;
}

}  // namespace

std::string describe_policy(std::string_view policy) {
  const auto result = read_policy(policy);
  auto output = decision(result);
  if (!result.layout.empty()) output += "  ·  " + layout_name(result.layout);
  return output + "\n" + explanation(result);
}

platform::Inspection inspection(const Window& window, const config::World& world, std::string_view policy) {
  platform::Inspection info;
  info.window = window;
  auto app = std::ranges::find(world.apps, window.pid, &RunningApp::pid);
  if (app != world.apps.end()) info.bundle = app->app.bundle_id;
  const auto result = read_policy(policy);
  if (const auto* display = display_for(world.screens, result.display, &window)) info.display = display->name;
  info.layout = layout_name(result.layout);
  info.group_size = result.group.size();
  info.decision = decision(result);
  info.reason = explanation(result);
  return info;
}

}  // namespace ssg

#include "daemon/subscriptions.hpp"

#include <algorithm>
#include <glaze/glaze.hpp>

#include "core/json_write.hpp"
#include "core/plan.hpp"
#include "core/reduce.hpp"
#include "core/text.hpp"

namespace ssg {
namespace {

constexpr unsigned kFocus = 1;
constexpr unsigned kApps = 2;
constexpr unsigned kScreens = 4;
constexpr unsigned kWindows = 8;
constexpr unsigned kAll = kFocus | kApps | kScreens | kWindows;

unsigned mask_for(std::string_view name) {
  if (name == "focus") return kFocus;
  if (name == "windows") return kWindows;
  if (name == "apps") return kApps;
  if (name == "screens") return kScreens;
  if (name == "all") return kAll;
  return 0;
}

bool same_app(const RunningApp& a, const RunningApp& b) {
  return a.pid == b.pid && a.app == b.app && a.hidden == b.hidden;
}

}  // namespace

unsigned Subscriptions::prune() {
  std::erase_if(listeners_, [](const auto& item) { return item.second.connection.expired(); });
  unsigned mask = 0;
  for (const auto& [id, listener] : listeners_) mask |= listener.mask;
  if (!(mask & kWindows)) {
    windows_.clear();
    order_.clear();
  }
  if (!(mask & (kApps | kWindows))) apps_.clear();
  if (!(mask & kScreens)) screens_.clear();
  if (!(mask & kFocus)) focus_.reset();
  return mask;
}

Subscriptions::Focus Subscriptions::current(const State& state) {
  Focus focus;
  if (!state.front) return focus;
  focus.pid = *state.front;
  if (auto it = state.focused.find(focus.pid); it != state.focused.end()) {
    focus.id = it->second;
    auto window = std::ranges::find(state.windows, focus.id, &Window::id);
    if (window != state.windows.end()) focus.generation = window->generation;
  }
  return focus;
}

// Upserts replace rows by id, even when a native id was reused. An order
// vector accompanies membership and ordering changes. Losing a row means
// leaving the visible inventory, including moves to another Desktop.
std::string Subscriptions::changed_windows(const State& state, bool snapshot, bool apps_changed, bool snapshot_only) {
  JsonWriter json(snapshot ? 2 + state.windows.size() * 400 : 512);
  const RunningApp* owner = nullptr;
  auto write = [&](const Window& window) {
    // Windows belonging to one process are normally adjacent.
    if (!owner || owner->pid != window.pid) {
      auto it = std::ranges::find(state.apps, window.pid, &RunningApp::pid);
      owner = it == state.apps.end() ? nullptr : &*it;
    }
    proto::write_state_window(json, state, window, owner);
  };
  auto finish = [&] {
    auto result = json.take();
    if (json.has_invalid_utf8()) [[unlikely]]
      ensure_valid_utf8(result);
    return result;
  };
  if (snapshot_only) {
    json.ch('[');
    for (const auto& window : state.windows) {
      if (&window != state.windows.data()) json.ch(',');
      write(window);
    }
    json.ch(']');
    return finish();
  }
  // App recency can change without any window data changing. Only re-emit
  // rows whose owning app appeared, vanished or changed.
  std::unordered_map<Pid, const RunningApp*> changed_owners;
  if (apps_changed && !snapshot) {
    changed_owners.reserve(apps_.size());
    for (const auto& app : apps_) changed_owners.emplace(app.pid, &app);
    for (const auto& app : state.apps) {
      auto [prior, added] = changed_owners.emplace(app.pid, &app);
      if (!added && same_app(*prior->second, app)) changed_owners.erase(prior);
    }
  }
  const bool reordered = !std::ranges::equal(state.windows, order_, {}, &Window::id);
  if (reordered) order_.clear();
  bool wrote = false;
  for (const auto& window : state.windows) {
    if (reordered) order_.push_back(window.id);
    auto& row = windows_[window.id];
    std::optional<Rect> home;
    if (auto it = state.homes.find(window.id); it != state.homes.end()) home = it->second;
    auto focused = state.focused.find(window.pid);
    bool selected = focused != state.focused.end() && focused->second == window.id && state.front == window.pid;
    row.seen = true;
    if (!snapshot && !changed_owners.contains(window.pid) && row.focused == selected && row.home == home &&
        row.window == window)
      continue;
    if (!wrote)
      json.raw(snapshot ? "[" : R"({"upsert":[)");
    else
      json.ch(',');
    wrote = true;
    write(window);
    row.window = window;
    row.focused = selected;
    row.home = home;
  }
  if (snapshot) {
    if (!wrote) json.ch('[');
    json.ch(']');
  } else if (wrote || reordered) {
    if (!wrote) json.lit(R"({"upsert":[)");
    json.lit(R"(],"removed":[)");
  }
  bool removed = false;
  for (auto it = windows_.begin(); it != windows_.end();) {
    if (it->second.seen) {
      it->second.seen = false;
      ++it;
      continue;
    }
    if (!snapshot) {
      if (removed) json.ch(',');
      json.integer(it->first);
      removed = true;
    }
    it = windows_.erase(it);
  }
  if (!snapshot) {
    if (!wrote && !reordered) return {};
    json.ch(']');
    if (reordered) {
      json.lit(R"(,"order":)");
      json.raw(*glz::write_json(order_));
    }
    json.ch('}');
  }
  return finish();
}

void Subscriptions::start(ipc::Server& server, std::uint64_t client, std::string_view request_id,
                          std::string_view channel, const State& state, bool snapshot_only) {
  if (request_id.empty()) return;
  unsigned mask = mask_for(channel);
  if (!mask) {
    server.send(client, proto::error_line(request_id, proto::kInvalidParams, "unknown subscription channel"));
    return;
  }
  if (snapshot_only) return broadcast(server, state, request_id, client, mask);
  auto connection = server.lifetime(client);
  if (connection.expired()) return;
  prune();
  // Register and send in the same reducer turn. No update can land between
  // capturing the baseline and beginning delivery.
  listeners_[client] = {std::move(connection), mask, 0};
  broadcast(server, state, request_id, client);
}

void Subscriptions::publish(ipc::Server& server, const State& state, const Event& event) {
  if (listeners_.empty()) return;
  if (std::holds_alternative<PointerChanged>(event) || std::holds_alternative<ConfigLoaded>(event) ||
      std::holds_alternative<ConfigFailed>(event) ||
      (std::holds_alternative<CapabilitiesChanged>(event) && state.caps.accessibility) ||
      std::holds_alternative<DeadlineFired>(event) || std::holds_alternative<LaunchFailed>(event) ||
      std::holds_alternative<WindowRaised>(event))
    return;
  // Most commands enqueue effects. The only synchronous projection change
  // is setting a home when a frame is already settled.
  auto can_change_home = [&](const Command& command) {
    if (const auto* frame = std::get_if<WindowFrame>(&command)) return !state.framing.contains(frame->id);
    auto* apply = std::get_if<Apply>(&command);
    return apply && !apply->dry_run && !apply->frames.empty();
  };
  if (auto* r = std::get_if<RequestReceived>(&event); r && !can_change_home(r->command)) return;
  if (auto* s = std::get_if<ScriptCommand>(&event); s && !can_change_home(s->command)) return;
  if (auto* key = std::get_if<KeyDown>(&event)) {
    if (key->repeat) return;
    auto* binding = find_binding(state, key->chord);
    auto* command = binding ? std::get_if<Command>(&binding->action) : nullptr;
    if (!command || !can_change_home(*command)) return;
  }
  broadcast(server, state, {}, 0);
}

void Subscriptions::broadcast(ipc::Server& server, const State& state, std::string_view request_id,
                              std::uint64_t client, unsigned once) {
  const bool snapshot = !request_id.empty();
  unsigned mask = once ? once : (snapshot ? listeners_.at(client).mask : prune());
  if (!mask) return;
  // Compute each requested channel once per step. No clients means no
  // snapshot copies, string construction or socket locks.
  std::string apps, screens, focus, windows;
  bool apps_changed = false;
  if (mask & (kApps | kWindows)) {
    apps_changed = !once && !std::ranges::equal(state.apps, apps_, same_app);
    if (mask & kApps && (snapshot || apps_changed)) {
      apps = *glz::write_json(state.apps);
      ensure_valid_utf8(apps);
    }
  }
  if (mask & kScreens && (snapshot || state.screens != screens_)) {
    if (!once) screens_ = state.screens;
    screens = *glz::write_json(state.screens);
    ensure_valid_utf8(screens);
  }
  if (mask & kFocus) {
    auto next = current(state);
    if (snapshot || next != focus_) {
      if (!once) focus_ = next;
      focus = *glz::write_json(next);
    }
  }
  if (mask & kWindows) windows = changed_windows(state, snapshot, apps_changed, once != 0);
  if (apps_changed) apps_ = state.apps;
  if (apps.empty() && screens.empty() && focus.empty() && windows.empty()) return;
  const auto revision = layout_revision(state);
  struct Channel {
    unsigned flag;
    std::string_view name;
    std::string_view value;
  };
  const Channel channels[] = {
      {kFocus, "focus", focus}, {kApps, "apps", apps}, {kScreens, "screens", screens}, {kWindows, "windows", windows}};
  auto send = [&](std::uint64_t id, Listener& listener) {
    std::size_t size = 0;
    for (const auto& channel : channels) {
      if (listener.mask & channel.flag) size += channel.value.size();
    }
    if (!size) return;
    JsonWriter out(192 + request_id.size() + size);
    if (snapshot) {
      out.lit(R"({"jsonrpc":"2.0","id":)");
      out.raw_checked(request_id);
      out.lit(R"(,"result":{"type":"snapshot","seq":)");
    } else {
      out.lit(R"({"jsonrpc":"2.0","method":"event","params":{"type":"delta","seq":)");
    }
    out.integer(listener.seq++);
    out.lit(R"(,"revision":)");
    out.integer(revision);
    for (const auto& [flag, key, value] : channels) {
      if (!(listener.mask & flag) || value.empty()) continue;
      out.ch(',');
      out.ascii_string(key);
      out.ch(':');
      out.raw(value);
    }
    out.lit("}}");
    auto line = out.take();
    if (out.has_invalid_utf8()) [[unlikely]]
      ensure_valid_utf8(line);
    server.send(id, std::move(line));
  };
  if (once) {
    Listener one_shot{{}, once, 0};
    send(client, one_shot);
  } else if (snapshot) {
    send(client, listeners_.at(client));
  } else {
    for (auto& [id, listener] : listeners_) send(id, listener);
  }
}

}  // namespace ssg

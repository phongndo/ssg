#include "core/plan.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <format>

namespace ssg {

std::uint64_t layout_revision(std::span<const Window> windows, std::span<const Screen> screens,
                              std::span<const RunningApp> apps) {
  // A content version, independent of reducer step numbers and app recency.
  // Keep it exactly representable by JSON consumers using IEEE doubles.
  std::uint64_t hash = 1;
  // Mix sign and exponent into the retained bits, including for the
  // last dimension in a row. Normalize negative zero.
  auto mix = [&](std::uint64_t part) { hash = std::rotl(hash ^ part, 27) * 1099511628211ULL; };
  auto rect = [&](const Rect& r) {
    for (double v : {r.x, r.y, r.w, r.h}) mix(std::bit_cast<std::uint64_t>(v == 0 ? 0.0 : v));
  };
  for (const auto& screen : screens) {
    mix(screen.id);
    mix(screen.space);
    for (auto c : screen.uuid) mix(static_cast<unsigned char>(c));
    rect(screen.frame);
    rect(screen.visible);
  }
  // Focusing a window can reorder an app's listing. Only the set of
  // window records matters here. Display order still selects the main one.
  const auto topology = hash;
  std::uint64_t records = 0;
  for (const auto& w : windows) {
    hash = 1;
    mix(w.id);
    mix(w.pid);
    mix(w.generation);
    mix(w.space);
    mix(w.minimized);
    mix(w.fullscreen);
    mix(w.standard);
    for (auto c : w.subrole) mix(static_cast<unsigned char>(c));
    rect(w.frame);
    rect({w.min_w, w.min_h, w.max_w, w.max_h});
    records += hash ^ (hash >> 29);
  }
  hash = topology;
  mix(records);
  std::uint64_t hidden = 0;
  for (const auto& app : apps)
    if (app.hidden) hidden ^= static_cast<std::uint64_t>(app.pid) * 11400714819323198485ULL;
  mix(hidden);
  return 1 + ((hash ^ (hash >> 32)) & ((1ULL << 52) - 1));
}

std::uint64_t layout_revision(const State& state) {
  return layout_revision(state.windows, state.screens, state.apps);
}

std::expected<Applied, Failure> prepare_plan(const State& state, const Apply& request, Time now) {
  const auto revision = layout_revision(state);
  if (request.revision && request.revision != revision)
    return std::unexpected(Failure{"stale_revision", "the layout changed since the plan was read"});
  if (request.frames.size() > kMaxPlanFrames || (request.frames.empty() && !request.focus))
    return std::unexpected(Failure{"invalid_plan", "provide up to 256 frames or a focus target"});
  if (state.pointer_down) return std::unexpected(Failure{"busy", "the pointer button is down"});

  Applied result{revision, request.dry_run};
  result.changes.reserve(request.frames.size() + 1);
  auto resolve = [&](WindowId id, std::uint64_t generation) -> std::expected<const Window*, Failure> {
    auto w = std::ranges::find(state.windows, id, &Window::id);
    if (!id || w == state.windows.end()) return std::unexpected(Failure{"no_window", std::format("no window {}", id)});
    if (generation && generation != w->generation)
      return std::unexpected(Failure{"stale_window", std::format("window {} was replaced", id)});
    auto app = std::ranges::find(state.apps, w->pid, &RunningApp::pid);
    if (app == state.apps.end() || app->hidden || w->minimized || w->fullscreen)
      return std::unexpected(Failure{"window_state", std::format("window {} is not available for a layout", id)});
    if (w->space && !state.screens.empty() &&
        std::ranges::all_of(state.screens, [&](const Screen& s) { return s.space && s.space != w->space; }))
      return std::unexpected(Failure{"window_state", std::format("window {} is on another Desktop", id)});
    return &*w;
  };

  if (request.expected_focus) {
    if (state.focusing || state.summon) return std::unexpected(Failure{"busy", "another focus change is in progress"});
    const auto& expected = *request.expected_focus;
    if (!request.focus || !expected.generation)
      return std::unexpected(Failure{"invalid_plan", "expected_focus requires a generation and focus target"});
    auto current = resolve(expected.id, expected.generation);
    if (!current || state.front != (*current)->pid || !state.focused.contains((*current)->pid) ||
        state.focused.at((*current)->pid) != expected.id)
      return std::unexpected(Failure{"stale_focus", "focus changed before restore"});
  }

  FlatSet<WindowId> seen;
  seen.reserve(request.frames.size());
  for (const auto& frame : request.frames) {
    auto window = resolve(frame.id, frame.generation);
    if (!window) return std::unexpected(window.error());
    const auto& w = **window;
    if (!seen.insert(w.id).second)
      return std::unexpected(Failure{"duplicate_window", std::format("window {} occurs twice", w.id)});
    for (auto v : {frame.x, frame.y, frame.w, frame.h})
      if (!std::isfinite(v) || std::abs(v) > kMaxFramePoint)
        return std::unexpected(Failure{"invalid_frame", "coordinates must be finite points within 100000"});
    Rect target{std::round(frame.x), std::round(frame.y), std::round(frame.w), std::round(frame.h)};
    if (frame.w < 1 || frame.h < 1 || target.w < w.min_w || target.h < w.min_h || (w.max_w > 0 && target.w > w.max_w) ||
        (w.max_h > 0 && target.h > w.max_h))
      return std::unexpected(Failure{"size_constraint", std::format("window {} cannot fit the requested size", w.id)});
    if (!state.framing.contains(w.id)) {
      auto evidence = state.frame_evidence.find(w.id);
      if (evidence != state.frame_evidence.end() && evidence->second.refused &&
          evidence->second.matches(target, w.frame, now))
        return std::unexpected(Failure{"frame_failed", std::format("window {} refused this frame twice", w.id)});
    }
    auto action = w.frame == target && !state.framing.contains(w.id)
                      ? "unchanged"
                      : (target.w == w.frame.w && target.h == w.frame.h ? "move" : "resize");
    result.changes.push_back({w.id, w.generation, action, "planned", target});
  }
  if (request.focus) {
    auto window = resolve(request.focus->id, request.focus->generation);
    if (!window) return std::unexpected(window.error());
    if (state.front && !state.focusing && !state.summon) {
      const auto selected = state.focused.find(*state.front);
      if (selected != state.focused.end()) {
        const auto prior = std::ranges::find(state.windows, selected->second, &Window::id);
        if (prior != state.windows.end() && prior->pid == *state.front && prior->generation)
          result.previous_focus = WindowFocus{prior->id, prior->generation};
      }
    }
    result.changes.push_back({(*window)->id, (*window)->generation, "focus", "planned"});
  }
  return result;
}

std::optional<std::string> plan_violation(const State& state) {
  if (state.plans.size() > kMaxPendingPlans) return "too many pending plans";
  for (const auto& [id, pending] : state.plans) {
    // Each pending reply already gives its exact row. On a large plan
    // match them in one pass instead of looking up each window again.
    const auto& changes = pending.result.changes;
    std::array<WindowId, kMaxPlanFrames + 1> frames{};
    const bool scan = changes.size() <= frames.size() && state.framing.size() <= changes.size() * 2;
    if (scan) {
      for (const auto& [wid, frame] : state.framing) {
        if (frame.reply && frame.reply->plan == id && frame.reply->row < changes.size()) frames[frame.reply->row] = wid;
      }
    }
    std::size_t remaining = 0;
    for (std::size_t i = 0; i < changes.size(); ++i) {
      const auto& row = changes[i];
      if (row.status != "planned") continue;
      ++remaining;
      const ReplyTo* slot = nullptr;
      if (row.action == "focus") {
        if (state.focusing && state.focusing->id == row.id && state.focusing->reply) slot = &*state.focusing->reply;
      } else {
        if (scan && row.id && frames[i] == row.id) continue;
        auto f = state.framing.find(row.id);
        if (f != state.framing.end() && f->second.reply) slot = &*f->second.reply;
      }
      if (!slot || slot->plan != id || slot->row != i)
        return std::format("plan {} lost the reply for window {}", id, row.id);
    }
    if (!remaining || remaining != pending.remaining)
      return std::format("plan {} miscounted its outstanding replies", id);
  }
  return {};
}

std::optional<Reply> settle_plan(State& state, const ReplyTo& slot, const Response& outcome) {
  auto it = state.plans.find(slot.plan);
  if (it == state.plans.end() || slot.row >= it->second.result.changes.size()) return {};
  auto& pending = it->second;
  auto& row = pending.result.changes[slot.row];
  if (row.status != "planned") return {};
  if (auto* failure = std::get_if<Failure>(&outcome)) {
    row.status = failure->code;
    pending.result.complete = false;
  } else if (auto* framed = std::get_if<Framed>(&outcome)) {
    row.actual = framed->frame;
    row.status = row.actual == row.target ? "settled" : "adjusted";
  } else {
    row.status = "focused";
  }
  if (--pending.remaining != 0) return {};
  Reply reply{std::move(pending.destination), std::move(pending.result)};
  state.plans.erase(it);
  return reply;
}
}  // namespace ssg

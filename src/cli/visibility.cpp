#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <format>
#include <map>

#include "cli/automation.hpp"

namespace ssg::cli {
namespace {
using Pieces = std::vector<Rect>;

Rect clip(Rect a, Rect b) {
  auto x = std::max(a.x, b.x), y = std::max(a.y, b.y);
  return {x, y, std::max(0., std::min(a.x + a.w, b.x + b.w) - x), std::max(0., std::min(a.y + a.h, b.y + b.h) - y)};
}

double area(Rect r) {
  return r.w * r.h;
}

// Keep a disjoint set. Overlapping panels and mirrored screens must never
// contribute the same square point twice. Bound pathological fragmentation.
bool subtract(Pieces& pieces, Rect cover) {
  Pieces next;
  for (Rect r : pieces) {
    auto c = clip(r, cover);
    if (area(c) == 0) {
      next.push_back(r);
      continue;
    }
    auto add = [&](Rect piece) {
      if (piece.w > 0 && piece.h > 0) next.push_back(piece);
    };
    add({r.x, r.y, r.w, c.y - r.y});
    add({r.x, c.y + c.h, r.w, r.y + r.h - (c.y + c.h)});
    add({r.x, c.y, c.x - r.x, c.h});
    add({c.x + c.w, c.y, r.x + r.w - (c.x + c.w), c.h});
    if (next.size() > 4096) return false;
  }
  pieces.swap(next);
  return true;
}

bool contains(Rect r, double x, double y) {
  return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}
}  // namespace

void coverage(Json& view, const Json& state, const Json& params, std::span<const platform::Layer> layers) {
  std::map<std::uint64_t, const Json*> inventory;
  for (const auto& w : state["windows"].get_array())
    if (w.contains("id") && w["id"].is_uint64()) inventory.emplace(w["id"].get<std::uint64_t>(), &w);
  auto owner = [&](const platform::Layer& layer) -> const Json* {
    auto it = inventory.find(layer.id);
    if (it == inventory.end()) return nullptr;
    const auto& w = *it->second;
    return w.contains("pid") && w["pid"].is_uint64() && w["pid"].as<Pid>() == layer.pid ? &w : nullptr;
  };
  if (!params.contains("point") && !params.contains("unobscured") && !params.contains("min_visible")) {
    for (auto& screen : view["screens"].get_array()) {
      Pieces free{*bounds(screen, "visible")};
      // Background surfaces do not occupy usable space. Keep foreground
      // panels (including system UI) as conservative barriers to clicks.
      if (!std::ranges::all_of(layers, [&](const auto& layer) {
            return (layer.background && !owner(layer)) || subtract(free, layer.frame);
          }))
        continue;
      std::ranges::sort(free, std::greater<>{}, area);
      Json::array_t regions;
      for (auto r : free) regions.emplace_back(Json{{"x", r.x}, {"y", r.y}, {"w", r.w}, {"h", r.h}});
      screen["free_regions"] = Json(std::move(regions));
    }
  }
  auto annotate = [&](Json& w) {
    auto it = std::ranges::find(layers, w["id"].as<WindowId>(), &platform::Layer::id);
    if (it == layers.end() || !owner(*it) || !w["visible"].get_boolean()) return;
    Rect frame = it->frame;
    // A stale AX frame must never authorize a point on a different window.
    if (frame != bounds(w, "frame") || area(frame) <= 0) return;
    w["z_index"] = static_cast<std::uint64_t>(it - layers.begin());
    Pieces pieces;
    for (const auto& s : state["screens"].get_array()) {
      const auto display_frame = bounds(s, "frame");
      if (!display_frame) return;
      if (!subtract(pieces, *display_frame)) return;
      auto part = clip(frame, *display_frame);
      if (area(part) > 0) pieces.push_back(part);
    }
    Json::array_t covers;
    for (auto above = layers.begin(); above != it; ++above) {
      if (area(clip(above->frame, frame)) == 0) continue;
      if (!subtract(pieces, above->frame)) return;
      Json panel{{"id", above->id}};
      auto* row = owner(*above);
      if (row && row->contains("generation") && (*row)["generation"].is_uint64() &&
          (*row)["generation"].as<std::uint64_t>())
        panel["ref"] = std::format("{}@{}", above->id, (*row)["generation"].as<std::uint64_t>());
      covers.push_back(std::move(panel));
    }
    double remaining = 0;
    for (auto r : pieces) remaining += area(r);
    w["covered_by"] = Json(std::move(covers));
    w["visible_percent"] = std::clamp(remaining / area(frame) * 100, 0., 100.);
    w["unobscured"] = remaining >= area(frame) && w["covered_by"].empty();
    if (params.contains("point")) {
      const auto& point = params["point"];
      w["point_clear"] = std::ranges::any_of(
          pieces, [&](Rect r) { return contains(r, point["x"].as<double>(), point["y"].as<double>()); });
    }
  };
  for (auto& w : view["windows"].get_array()) annotate(w);
}

AutomationResult inspect(const Json& state, const Json& params, bool check) {
  Json filter = check ? Json{{"ref", params["ref"]}} : params;
  if (params.contains("revision")) filter["revision"] = params["revision"];
  auto view = space(state, filter, false);
  if (!view) return view;
#ifdef __APPLE__
  // A custom socket can represent a different login session or a test desktop.
  const auto* custom = std::getenv("SSG_SOCKET");
  if ((!custom || !*custom) &&
      (!check || params.contains("point") || params.contains("unobscured") || params.contains("min_visible"))) {
    if (auto layers = platform::window_layers()) coverage(*view, state, params, *layers);
  }
#endif
  if (check) return verify(*view, params);
  return view;
}
}  // namespace ssg::cli

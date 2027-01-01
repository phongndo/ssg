// Only expose the fields needed to pick a window. Names of documents,
// app paths, key bindings and config stay out.
#include <algorithm>
#include <cmath>
#include <format>
#include <print>
#include <set>

#include "cli/automation.hpp"

namespace ssg::cli {
namespace {

std::unexpected<AutomationError> problem(std::string code, std::string message) {
  return std::unexpected(AutomationError{std::move(message), std::move(code)});
}

std::uint64_t integer(const Json& obj, std::string_view key) {
  return obj.contains(key) && obj[key].is_uint64() ? obj[key].get<std::uint64_t>() : 0;
}

bool flag(const Json& obj, std::string_view key) {
  return obj.contains(key) && obj[key].is_boolean() && obj[key].get_boolean();
}

}  // namespace

std::optional<Rect> bounds(const Json& row, std::string_view key) {
  if (!row.contains(key)) return {};
  const auto& r = row[key];
  for (auto field : {"x", "y", "w", "h"}) {
    if (!r.contains(field) || !r[field].is_number() || !std::isfinite(r[field].as<double>())) return {};
  }
  return Rect{r["x"].as<double>(), r["y"].as<double>(), r["w"].as<double>(), r["h"].as<double>()};
}

std::uint64_t display(const Json::array_t& screens, Rect frame) {
  double best = 0;
  std::uint64_t chosen = 0;
  for (const auto& screen : screens) {
    const auto s = bounds(screen, "frame");
    if (!s) continue;
    const double w = std::min(s->x + s->w, frame.x + frame.w) - std::max(s->x, frame.x);
    const double h = std::min(s->y + s->h, frame.y + frame.h) - std::max(s->y, frame.y);
    if (w > 0 && h > 0 && w * h > best) {
      best = w * h;
      chosen = integer(screen, "id");
    }
  }
  return chosen;
}

namespace {
bool other_desktop(const Json& window, const Json::array_t& screens) {
  const auto space = integer(window, "space");
  return space && !screens.empty() && std::ranges::all_of(screens, [&](const Json& s) {
           return integer(s, "space") && integer(s, "space") != space;
         });
}

std::string_view blocked(const Json& window, const Json::array_t& screens) {
  if (!integer(window, "generation")) return "unknown_generation";
  if (!flag(window, "standard")) return "nonstandard";
  for (auto key : {"hidden", "minimized", "fullscreen"})
    if (flag(window, key)) return key;
  if (other_desktop(window, screens)) return "other_desktop";
  return {};
}

struct Span {
  double low = 1;
  double high = kMaxFramePoint;
  double weight = 1;
};

Span limits(const Json& w, bool horizontal) {
  auto low = horizontal ? "min_w" : "min_h", high = horizontal ? "max_w" : "max_h";
  Span span;
  if (w.contains(low)) span.low = std::max(1., std::ceil(w[low].as<double>()));
  if (w.contains(high)) span.high = std::min(span.high, std::floor(w[high].as<double>()));
  return span;
}

// Constrained proportional split. Solve sum(clamp(weight * scale)) = available,
// then round shared boundaries so no pixel is lost between adjacent cells.
using Split = std::expected<std::vector<double>, AutomationError>;
Split split(const std::vector<Span>& spans, double available, bool horizontal) {
  double minimum = 0;
  for (auto span : spans) {
    if (span.low > span.high)
      return problem("size_constraint", "conflicting minimum and maximum size, omit this window");
    minimum += span.low;
  }
  if (minimum > available)
    return problem(
        "size_constraint",
        std::format("need {} points of {}, have {} after gaps. Reduce gap, use the full screen or {}", minimum,
                    horizontal ? "width" : "height", available, horizontal ? "use fewer columns" : "use fewer rows"));
  auto size = [](Span span, double scale) { return std::clamp(span.weight * scale, span.low, span.high); };
  double lo = 0, hi = available;
  for (int i = 0; i < 64; ++i) {
    double mid = (lo + hi) * 0.5, total = 0;
    for (auto span : spans) total += size(span, mid);
    if (total < available)
      lo = mid;
    else
      hi = mid;
  }
  std::vector<double> result;
  double end = 0;
  for (auto span : spans) {
    const auto start = std::round(end + 1e-8);
    end += size(span, hi);
    result.push_back(std::round(end + 1e-8) - start);
  }
  return result;
}

using Group = std::vector<const Json*>;
AutomationResult pack(const Json& layout, Rect area, const Group& matches) {
  auto gap = static_cast<double>(integer(layout, "gap"));
  const bool master = layout.contains("layout") && layout["layout"].get_string() == "master-stack";
  if (master && layout.contains("cols")) return problem("invalid_plan", "master-stack does not take cols");
  auto cols = master                    ? std::min<std::size_t>(matches.size(), 2)
              : layout.contains("cols") ? integer(layout, "cols")
                                        : matches.size();
  if (!cols || cols > matches.size()) return problem("invalid_plan", "cols must fit the number of targets");
  std::vector<double> weights(cols, 1);
  if (master && cols == 2) weights = {3, 2};
  if (layout.contains("weights")) {
    const auto& list = layout["weights"].get_array();
    if (list.size() != cols) return problem("invalid_plan", "give one weight per column");
    for (std::size_t i = 0; i < cols; ++i) weights[i] = list[i].as<double>();
  }
  const auto region = layout.contains("region") ? std::string_view(layout["region"].get_string()) : "full";
  auto half = [](double& origin, double& length, bool second) {
    double middle = std::floor(origin + length / 2);
    length = second ? origin + length - middle : middle - origin;
    if (second) origin = middle;
  };
  if (region == "left" || region == "right") half(area.x, area.w, region == "right");
  if (region == "top" || region == "bottom") half(area.y, area.h, region == "bottom");
  const double x = std::ceil(area.x) + gap, y = std::ceil(area.y) + gap;
  const double width = std::floor(area.x + area.w) - gap - x, height = std::floor(area.y + area.h) - gap - y;
  // A grid partitions into rows. A master-stack transposes the two axes and
  // partitions into a single master column and a column of stacked windows.
  std::vector<Group> groups(master ? cols : (matches.size() + cols - 1) / cols);
  for (std::size_t i = 0; i < matches.size(); ++i)
    groups[master ? std::min<std::size_t>(1, i) : i / cols].push_back(matches[i]);
  std::vector<Span> outer;
  for (const auto& group : groups) {
    Span shared{1, 0, master ? weights[outer.size()] : 1};
    for (auto* w : group) {
      auto limit = limits(*w, master);
      if (limit.high < limit.low)
        return problem("size_constraint", "window has conflicting size limits, omit this window");
      shared.low = std::max(shared.low, limit.low);
      shared.high = std::max(shared.high, limit.high);
    }
    outer.push_back(shared);
  }
  auto sizes = split(outer, (master ? width : height) - gap * static_cast<double>(groups.size() - 1), master);
  if (!sizes) return std::unexpected(sizes.error());
  Json::array_t frames;
  double start = master ? x : y;
  for (std::size_t i = 0; i < groups.size(); ++i) {
    const auto& group = groups[i];
    std::vector<Span> inner;
    for (auto* w : group) {
      auto limit = limits(*w, !master);
      if (!master) limit.weight = weights[inner.size()];
      inner.push_back(limit);
    }
    auto cells = split(inner, (master ? height : width) - gap * static_cast<double>(group.size() - 1), !master);
    if (!cells) return std::unexpected(cells.error());
    double offset = master ? y : x;
    for (std::size_t j = 0; j < group.size(); ++j) {
      const auto& w = *group[j];
      auto length = std::min((*sizes)[i], limits(w, master).high);
      frames.emplace_back(Json{{"id", w["id"]},
                               {"generation", w["generation"]},
                               {"x", master ? start : offset},
                               {"y", master ? offset : start},
                               {"w", master ? length : (*cells)[j]},
                               {"h", master ? (*cells)[j] : length}});
      offset += (*cells)[j] + gap;
    }
    start += (*sizes)[i] + gap;
  }
  return Json(std::move(frames));
}

AutomationResult arrange(const Json& view, const Json& params) {
  std::set<std::uint64_t> seen, displays;
  Json::array_t frames;
  std::vector<const Json*> layouts{&params};
  if (params.contains("also"))
    for (auto& layout : params["also"].get_array()) layouts.push_back(&layout);
  for (auto* layout : layouts) {
    const auto screen = integer(*layout, "screen");
    std::optional<Rect> area;
    for (const auto& row : view["screens"].get_array())
      if (integer(row, "id") == screen) area = bounds(row, "visible");
    if (!area) return problem("no_screen", "use a screen id from ssg space");
    if (!displays.insert(screen).second) return problem("duplicate_screen", "one layout per screen");
    const auto& targets = (*layout)["targets"].get_array();
    if (targets.empty() || frames.size() + targets.size() > kMaxPlanFrames)
      return problem("invalid_plan", "give 1 to 256 targets across all displays");
    Group matches;
    for (const auto& arg : targets) {
      std::string_view selector = arg.get_string();
      const bool app = selector.starts_with("app=");
      if (app) selector.remove_prefix(4);
      const Json* match = nullptr;
      for (const auto& row : view["windows"].get_array()) {
        const auto key = app ? "app" : "ref";
        if (selector.empty() || !row.contains(key) || row[key].get_string() != selector) continue;
        if (match) return problem("ambiguous_window", std::format("multiple windows for {}, use ID@GEN", selector));
        match = &row;
      }
      if (!match)
        return problem(app ? "no_window" : "stale_window",
                       std::format("no match for {}, read ssg space again", selector));
      if (match->contains("blocked"))
        return problem("window_state", std::format("{} is {}", selector, (*match)["blocked"].get_string()));
      if (!seen.insert(integer(*match, "id")).second) return problem("duplicate_window", "a window was selected twice");

      matches.push_back(match);
    }
    auto group = pack(*layout, *area, matches);
    if (!group) return group;
    for (auto& frame : group->get_array()) frames.push_back(std::move(frame));
  }
  Json result{{"revision", view["revision"]}, {"frames", std::move(frames)}};
  if (params.contains("focus")) {
    auto focus = window_ref(params["focus"].get_string());
    if (!focus || !std::ranges::any_of(result["frames"].get_array(), [&](const Json& frame) {
          return integer(frame, "id") == focus->id && integer(frame, "generation") == focus->generation;
        }))
      return problem("invalid_plan", "focus must identify one of the tiled windows");
    result["focus"] = Json{{"id", focus->id}, {"generation", focus->generation}};
  }
  return result;
}

}  // namespace

AutomationResult space(const Json& state, const Json& params, bool plan) {
  if (!integer(state, "revision") || !state.contains("paused") || !state["paused"].is_boolean() ||
      !state.contains("windows") || !state["windows"].is_array() || !state.contains("screens") ||
      !state["screens"].is_array())
    return problem("transport", "incomplete space snapshot");
  if (params.contains("revision") && integer(params, "revision") != integer(state, "revision"))
    return problem("stale_revision", "layout changed, read ssg space again");
  const auto& screens = state["screens"].get_array();
  const auto chosen = integer(params, "screen");
  std::optional<Rect> area;
  Json::array_t displays, windows;
  for (const auto& s : screens) {
    if (!plan && chosen && integer(s, "id") != chosen) continue;
    area = bounds(s, "visible");
    if (!area || !bounds(s, "frame")) return problem("transport", "missing display bounds");
    Json item = Json::object_t{};
    item["primary"] = &s == &screens.front();
    for (auto key : {"id", "name", "space", "visible", "frame"})
      if (s.contains(key)) item[key] = s[key];
    displays.push_back(std::move(item));
  }
  if (chosen && !area) return problem("no_screen", "use a screen id from ssg space");
  const auto filter = params.contains("ref") ? window_ref(params["ref"].get_string()) : std::nullopt;
  for (const auto& w : state["windows"].get_array()) {
    if (filter && (integer(w, "id") != filter->id || integer(w, "generation") != filter->generation)) continue;
    const auto frame = bounds(w, "frame");
    if (!integer(w, "id") || !frame) return problem("transport", "incomplete window record");
    const auto screen = display(screens, *frame);
    // In a plan, screen is the destination, not a filter on the sources.
    if (!plan && chosen && screen != chosen) continue;
    if (params.contains("app") &&
        (!w.contains("app") || !w["app"].is_string() || w["app"].get_string() != params["app"].get_string()))
      continue;
    if (params.contains("focused") && flag(w, "focused") != flag(params, "focused")) continue;
    Json row{{"id", w["id"]},
             {"generation", integer(w, "generation")},
             {"screen", screen},
             {"space", integer(w, "space")},
             {"focused", flag(w, "focused")},
             {"visible", screen != 0 && !flag(w, "minimized") && !flag(w, "hidden") && !other_desktop(w, screens)},
             {"frame", w["frame"]}};
    for (auto key : {"min_w", "min_h", "max_w", "max_h"})
      if (w.contains(key) && w[key].is_number() && w[key].as<double>() > 0) row[key] = w[key];
    if (w.contains("app") && w["app"].is_string()) row["app"] = w["app"];
    if (auto reason = blocked(w, screens); !reason.empty()) row["blocked"] = reason;
    if (integer(w, "generation")) row["ref"] = std::format("{}@{}", integer(w, "id"), integer(w, "generation"));
    windows.push_back(std::move(row));
  }
  Json view{{"revision", state["revision"]},
            {"paused", state["paused"]},
            {"screens", std::move(displays)},
            {"windows", std::move(windows)}};
  if (plan) return arrange(view, params);
  return view;
}

bool frame_matches(const Json& frame, const Json& target, double tolerance) {
  for (auto key : {"x", "y", "w", "h"})
    if (!frame.contains(key) || !frame[key].is_number() || !target.contains(key) || !target[key].is_number() ||
        std::abs(frame[key].as<double>() - target[key].as<double>()) > tolerance)
      return false;
  return true;
}

AutomationResult verify(const Json& view, const Json& params) {
  const auto& windows = view["windows"].get_array();
  const auto wanted = window_ref(params["ref"].get_string());
  const auto found = std::ranges::find_if(windows, [&](const Json& w) {
    return wanted && integer(w, "id") == wanted->id && integer(w, "generation") == wanted->generation;
  });
  if (found == windows.end()) return problem("stale_window", "the requested window is gone or was replaced");
  const auto& row = *found;
  Json::array_t mismatches;
  for (auto key : {"focused", "visible"})
    if (params.contains(key) && flag(params, key) != flag(row, key)) mismatches.emplace_back(std::string(key));
  if (params.contains("unobscured") &&
      (!row.contains("unobscured") || flag(params, "unobscured") != flag(row, "unobscured")))
    mismatches.emplace_back("unobscured");
  if (params.contains("point") && !flag(row, "point_clear")) mismatches.emplace_back("point");
  if (params.contains("min_visible") &&
      (!row.contains("visible_percent") || row["visible_percent"].as<double>() < params["min_visible"].as<double>()))
    mismatches.emplace_back("min_visible");
  if (params.contains("screen") && integer(params, "screen") != integer(row, "screen"))
    mismatches.emplace_back("screen");
  if (params.contains("frame") &&
      !frame_matches(row["frame"], params["frame"], static_cast<double>(integer(params, "tolerance"))))
    mismatches.emplace_back("frame");
  return Json{{"complete", mismatches.empty()},
              {"mismatches", std::move(mismatches)},
              {"actual", row},
              {"revision", view["revision"]}};
}

void print_space(const Json& view) {
  auto label = [](const Json& row, std::string_view key) {
    if (!row.contains(key) || !row[key].is_string()) return std::string("-");
    // Display names and bundle IDs can include terminal control characters.
    auto quoted = json_string(row[key].get_string());
    return quoted.substr(1, quoted.size() - 2);
  };
  auto geometry = [](const Json& row, std::string_view key) {
    auto r = bounds(row, key).value_or(Rect{});
    return std::format("{}x{} at {},{}", r.w, r.h, r.x, r.y);
  };
  std::println("SSG {}   revision {}", flag(view, "paused") ? "paused" : "active", integer(view, "revision"));
  for (const auto& s : view["screens"].get_array()) {
    std::println("Screen {}   {}   {}   Space {}", integer(s, "id"), label(s, "name"), geometry(s, "visible"),
                 integer(s, "space"));
  }
  if (view["windows"].empty()) return std::println("\nNo matching windows");
  std::println("\n  {:<7} {:<24} {:<22} {}", "SCREEN", "WINDOW", "FRAME", "APP");
  for (const auto& w : view["windows"].get_array()) {
    std::println("{} {:<7} {:<24} {:<22} {}{}", flag(w, "focused") ? "*" : " ", integer(w, "screen"), label(w, "ref"),
                 geometry(w, "frame"), label(w, "app"), w.contains("blocked") ? "  (" + label(w, "blocked") + ")" : "");
  }
}

}  // namespace ssg::cli

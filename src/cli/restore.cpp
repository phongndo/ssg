// A restore point is an ordinary JSON value, never a mutable global "last layout".
// The matching apply receipt limits the inverse to operations that really finished.
#include <sys/stat.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <map>
#include <set>

#include "cli/automation.hpp"
#include "core/plan.hpp"

namespace ssg::cli {
namespace {
std::unexpected<AutomationError> conflict(std::string code, std::string message) {
  return std::unexpected(AutomationError{std::move(message), std::move(code)});
}

using Index = std::map<std::string, const Json*>;
Index index_windows(const Json& snapshot) {
  Index index;
  for (const auto& row : snapshot["windows"].get_array()) index.emplace(row["ref"].get_string(), &row["frame"]);
  return index;
}
}  // namespace

std::string daemon_session(const std::string& socket) {
  // Generations are scoped to a daemon lifetime. A newly bound socket starts
  // a new session even when the native ids and generation counter line up.
  struct stat st{};
  if (::stat(socket.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode)) return {};
#ifdef __APPLE__
  const auto stamp = st.st_ctimespec;
#else
  const auto stamp = st.st_ctim;
#endif
  return std::format("{}-{}-{}-{}", st.st_dev, st.st_ino, stamp.tv_sec, stamp.tv_nsec);
}

AutomationResult save_space(const Json& state, const std::string& socket) {
  auto view = space(state, Json::object_t{}, false);
  if (!view) return view;
  auto session = daemon_session(socket);
  if (session.empty()) return conflict("transport", "cannot identify the running daemon");
  std::vector<Screen> screens;
  auto encoded = glz::write_json(state["screens"]);
  if (!encoded || glz::read_json(screens, *encoded) || screens.empty())
    return conflict("no_screen", "cannot save a layout without valid displays");
  Json result{{"revision", state["revision"]}, {"session", session}, {"displays", layout_revision({}, screens, {})}};
  Json::array_t topology;
  for (std::size_t i = 0; i < screens.size(); ++i) {
    auto revision = layout_revision({}, std::span(&screens[i], 1), {});
    topology.emplace_back(Json{{"id", static_cast<std::uint64_t>(screens[i].id)},
                               {"revision", revision},
                               {"frame", state["screens"].get_array()[i]["frame"]}});
  }
  result["screens"] = Json(std::move(topology));
  Json::array_t windows;
  for (const auto& w : (*view)["windows"].get_array()) {
    if (!w.contains("ref") || w.contains("blocked")) continue;
    const auto& frame = w["frame"];
    // A transient zero-sized or off-range AX window must not poison an
    // otherwise usable restore point.
    if (frame["w"].as<double>() < 1 || frame["h"].as<double>() < 1 ||
        std::ranges::any_of(std::array{"x", "y", "w", "h"},
                            [&](const char* key) { return std::abs(frame[key].as<double>()) > kMaxFramePoint; }))
      continue;
    windows.emplace_back(Json{{"ref", w["ref"]}, {"frame", frame}});
    if (w["focused"].get_boolean()) result["focus"] = w["ref"];
  }
  result["windows"] = Json(std::move(windows));
  return result;
}

AutomationResult restore_plan(const Json& state, const std::string& socket, const Json& params) {
  const auto& before = params["before"];
  const auto& after = params["after"];
  auto now = save_space(state, socket);
  if (!now) return now;
  if (before["session"].get_string() != (*now)["session"].get_string())
    return conflict("stale_session", "the daemon changed since save");
  if (before["revision"].get<std::uint64_t>() != after["revision"].get<std::uint64_t>())
    return conflict("stale_revision", "save and apply must start from the same layout");
  // A change on an unrelated display needn't invalidate a task. Check
  // every intersecting screen, even for a window straddling two displays.
  Json::array_t changed;
  if (before["displays"].get<std::uint64_t>() != (*now)["displays"].get<std::uint64_t>()) {
    if (before.contains("screens")) {
      auto differences = [&](const Json& a, const Json& b) {
        for (const auto& screen : a["screens"].get_array()) {
          if (std::ranges::none_of(b["screens"].get_array(), [&](const Json& other) {
                return screen["id"].as<std::uint64_t>() == other["id"].as<std::uint64_t>() &&
                       screen["revision"].as<std::uint64_t>() == other["revision"].as<std::uint64_t>();
              }))
            changed.push_back(screen);
        }
      };
      differences(before, *now);
      differences(*now, before);
    }
    if (changed.empty()) return conflict("stale_displays", "cannot verify display geometry or active Desktop");
  }
  const double tolerance = params.contains("tolerance") ? params["tolerance"].as<double>() : 0.;
  auto affected = [&](const Json& frame) {
    if (changed.empty()) return false;
    Rect r{frame["x"].as<double>(), frame["y"].as<double>(), frame["w"].as<double>(), frame["h"].as<double>()};
    return display(changed, r) != 0 || !display(before["screens"].get_array(), r) ||
           !display((*now)["screens"].get_array(), r);
  };
  const auto saved = index_windows(before), current = index_windows(*now);
  if (saved.size() != before["windows"].get_array().size())
    return conflict("invalid_snapshot", "duplicate saved window");
  Json plan{{"revision", state["revision"]}, {"dry_run", params["dry_run"]}};
  Json::array_t frames, skipped;
  std::set<std::uint64_t> seen;
  bool saw_focus = false, unconfirmed = false;
  for (const auto& change : after["changes"].get_array()) {
    const auto id = change["id"].get<std::uint64_t>();
    const auto generation = change["generation"].get<std::uint64_t>();
    const auto ref = std::format("{}@{}", id, generation);
    const auto& action = change["action"].get_string();
    const auto& status = change["status"].get_string();
    auto skip = [&](std::string reason) { skipped.emplace_back(Json{{"ref", ref}, {"reason", std::move(reason)}}); };
    if (action == "focus" ? status != "focused" : (status != "settled" && status != "adjusted")) {
      skip("apply_incomplete");
      unconfirmed = true;
      continue;
    }
    if (action == "focus") {
      if (saw_focus) return conflict("invalid_receipt", "multiple focus rows");
      saw_focus = true;
      // Do not undo a user focus change between save and apply. Older
      // daemons cannot prove the previous focus, so leave it alone.
      if (!after.contains("previous_focus")) {
        skip("previous_focus_unknown");
        continue;
      }
      const auto& prior = after["previous_focus"];
      const auto displaced =
          std::format("{}@{}", prior["id"].get<std::uint64_t>(), prior["generation"].get<std::uint64_t>());
      if (displaced == ref) continue;
      if (!before.contains("focus") || !current.contains(before["focus"].get_string())) {
        skip("original_focus_unavailable");
      } else if (before["focus"].get_string() != displaced) {
        skip("focus_changed_before_apply");
      } else if (now->contains("focus") && (*now)["focus"].get_string() == displaced) {
        // Already restored, e.g. after a lost response. Do not issue a new focus request.
        continue;
      } else if (!now->contains("focus") || (*now)["focus"].get_string() != ref) {
        skip("focus_changed");
      } else if (before["focus"].get_string() != ref) {
        const auto original = window_ref(before["focus"].get_string());
        if (!original || !saved.contains(before["focus"].get_string()))
          return conflict("invalid_snapshot", "missing saved focus");
        if (affected(*saved.at(before["focus"].get_string())) || affected(*current.at(before["focus"].get_string())) ||
            !current.contains(ref) || affected(*current.at(ref))) {
          skip("display_changed");
          continue;
        }
        plan["focus"] = Json{{"id", original->id}, {"generation", original->generation}};
        plan["expected_focus"] = Json{{"id", id}, {"generation", generation}};
      }
      continue;
    }
    if (!seen.insert(id).second) return conflict("invalid_receipt", "duplicate frame row");
    if (!change.contains("actual") || !change.contains("target"))
      return conflict("invalid_receipt", "missing frame readback");
    if (!saved.contains(ref) || !current.contains(ref)) {
      skip("unavailable");
      continue;
    }
    if (frame_matches(*saved.at(ref), change["actual"], 0)) continue;
    if (affected(*saved.at(ref)) || affected(change["actual"]) || affected(*current.at(ref))) {
      skip("display_changed");
      continue;
    }
    if (frame_matches(*current.at(ref), *saved.at(ref), 0)) continue;
    if (!frame_matches(*current.at(ref), change["actual"], tolerance)) {
      skip("frame_changed");
      continue;
    }
    auto frame = *saved.at(ref);
    frame["id"] = id;
    frame["generation"] = generation;
    frames.push_back(std::move(frame));
  }
  if (incomplete(after) && !unconfirmed) skipped.emplace_back(Json{{"reason", "apply_incomplete"}});
  plan["frames"] = Json(std::move(frames));
  return Json{{"plan", std::move(plan)}, {"skipped", std::move(skipped)}};
}
}  // namespace ssg::cli

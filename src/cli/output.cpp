// How each method's result prints for people. --json prints it raw instead.

#include <format>
#include <print>

#include "cli/cli.hpp"
#include "daemon/desktop.hpp"

namespace ssg::cli {

double number(const glz::generic& v, std::string_view key) {
  return v.contains(key) && v[key].is_number() ? v[key].get<double>() : 0.0;
}
std::string text(const glz::generic& v, std::string_view key) {
  return v.contains(key) && v[key].is_string() ? v[key].get<std::string>() : std::string();
}

// Prints a result for people. Anything without a custom form prints as JSON.
void print_result(std::string_view method, const std::string& result) {
  glz::generic v;
  if (glz::read_json(v, result)) {
    std::println("{}", result);
    return;
  }
  if (method == "ping") {
    std::println("ssg {} is running", text(v, "version"));
  } else if ((method == "pause" || method == "resume" || method == "toggle") && v.contains("paused") &&
             v["paused"].is_boolean()) {
    if (v["paused"].get_boolean())
      std::println("ssg is paused until you run `ssg resume` or restart the daemon");
    else
      std::println("ssg is active");
  } else if (method == "explain" && v.contains("window") && v["window"].is_object() && v.contains("policy")) {
    const auto& window = v["window"];
    auto policy = glz::write_json(v["policy"]);
    if (!policy) return std::println("{}", result);
    std::println("Window {}  ·  {}", number(window, "id"), describe_policy(*policy));
  } else if (method == "summon" || method == "focus.previous") {
    if (text(v, "via") == "none") {
      std::println("{} is already in front", text(v, "app"));
    } else {
      std::println("{} in front in {:.1f} ms (via {})", text(v, "app"), number(v, "latency_ms"), text(v, "via"));
    }
  } else if (method == "window.focus") {
    std::println("{} in front in {:.1f} ms (via {})", text(v, "app"), number(v, "latency_ms"), text(v, "via"));
  } else if (method == "window.frame") {
    auto& f = v["frame"];
    std::println("window {} at {},{} {}x{} in {:.1f} ms (via {})", number(v, "id"), number(f, "x"), number(f, "y"),
                 number(f, "w"), number(f, "h"), number(v, "latency_ms"), text(v, "via"));
  } else if (method == "wait.front") {
    std::println("{} in front after {:.1f} ms", text(v, "app"), number(v, "latency_ms"));
  } else if (method == "reload") {
    std::println("loaded {} bindings", number(v, "bindings"));
  } else if (method == "doctor") {
    auto& caps = v["caps"];
    auto line = [](bool ok, std::string_view what) { std::println("  {} {}", ok ? "ok  " : "FAIL", what); };
    std::string_view mode;
    if (v.contains("paused") && v["paused"].is_boolean())
      mode = v["paused"].get_boolean() ? " (paused until resume or restart)" : " (active)";
    std::println("ssg {}{}", text(v, "version"), mode);
    bool granted = caps["accessibility"].get<bool>();
    bool tap = caps["event_tap"].get<bool>();
    bool listen_only =
        caps.contains("listen_only") && caps["listen_only"].is_boolean() && caps["listen_only"].get_boolean();
    line(granted, granted ? "Accessibility granted" : "Accessibility needed");
    if (tap)
      line(true, listen_only ? "keyboard event tap running in listen-only mode" : "keyboard event tap running");
    else if (granted)
      line(false, "keyboard event tap unavailable");
    else
      std::println("       keyboard event tap unavailable");
    line(!caps["secure_input"].get<bool>(), "Secure Input off");
    line(caps["skylight_front"].get<bool>(), "SkyLight front-process fallback available");
    line(caps.contains("spaces") && caps["spaces"].get<bool>(), "SkyLight says which Desktop each window is on");
    auto owner = text(caps, "permission_owner");
    line(caps["under_launchd"].get<bool>() && (owner.empty() || owner == "ssg"),
         std::format("permission owner: {}", owner.empty() ? "unknown" : owner));
    auto& cfg = v["config"];
    line(cfg["loaded"].get<bool>() && text(cfg, "error").empty(),
         std::format("config {} ({} bindings)", text(cfg, "path"), number(cfg, "bindings")));
    auto& findings = v["findings"].get_array();
    if (!findings.empty()) std::println("");
    for (auto& f : findings) std::println("- {}", f.get<std::string>());
    if (text(v, "version") != kVersion) {
      std::println("- This is ssg {}, but the daemon still runs {}; `ssg service restart` moves it to this one.",
                   kVersion, text(v, "version"));
    }
  } else {
    std::println("{}", proto::pretty(result));
  }
}

}  // namespace ssg::cli

#include "cli/automation.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <format>
#include <fstream>
#include <iostream>
#include <limits>
#include <print>
#include <set>
#include <thread>

#include "core/text.hpp"

namespace ssg::cli {
namespace {

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

struct JsonOptions : glz::opts {
  constexpr JsonOptions() { null_terminated = false; }
  bool validate_trailing_whitespace = true;
};
constexpr JsonOptions kOptions{};

std::unexpected<AutomationError> usage(std::string message) {
  return std::unexpected(AutomationError{std::move(message), "invalid_params", kUsage, proto::kInvalidParams});
}

std::unexpected<AutomationError> failed(std::string reason, std::string code = "transport") {
  return std::unexpected(AutomationError{std::move(reason), std::move(code)});
}

bool is_unsigned(const Json& obj, std::string_view key) {
  return obj.contains(key) && obj[key].is_uint64();
}

std::optional<std::uint64_t> unsigned_integer(std::string_view arg) {
  std::uint64_t value = 0;
  auto [end, err] = std::from_chars(arg.data(), arg.data() + arg.size(), value);
  if (err != std::errc() || end != arg.data() + arg.size()) return {};
  return value;
}

AutomationResult request(ipc::Client& client, std::string_view method, const Json& arguments,
                         std::chrono::milliseconds timeout = 75s) {
  auto encoded = glz::write_json(arguments);
  if (!encoded) return usage("cannot encode arguments");
  auto line = proto::request_line(1, method, *encoded);
  if (line.size() > (1 << 20)) return usage("request exceeds the 1 MiB limit");
  auto reply = client.call(line, timeout);
  if (!reply) return failed(reply.error());
  auto result = proto::parse_reply(*reply);
  if (!result) return failed(result.error());
  if (!result->ok && result->code == proto::kInvalidParams) return usage(result->message);
  if (!result->ok)
    return std::unexpected(AutomationError{result->message, result->data_code.empty() ? "rpc_error" : result->data_code,
                                           kFailed, result->code});
  auto json = read_object(result->result);
  if (!json) return failed("invalid result from ssg");
  return std::move(*json);
}

// The snapshot is the subscribe reply itself. Subsequent messages are
// notifications with contiguous sequence numbers on this connection.
AutomationResult next_event(ipc::Client& client, std::uint64_t expected_seq, std::chrono::milliseconds timeout) {
  auto line = client.receive(timeout);
  if (!line) return failed(line.error(), line.error() == ipc::Client::kTimeout ? "timeout" : "transport");
  auto event = read_object(*line);
  if (!event || !event->contains("method") || !(*event)["method"].is_string() ||
      (*event)["method"].get_string() != "event" || !event->contains("params"))
    return failed("invalid event from ssg");
  auto& params = (*event)["params"];
  if (!is_unsigned(params, "seq") || params["seq"].get<std::uint64_t>() != expected_seq)
    return failed("missing event in subscription", "resync");
  return std::move(params);
}

AutomationResult subscribe(ipc::Client& client, std::string_view channel, std::chrono::milliseconds timeout,
                           bool snapshot_only = false) {
  Json args{{"channel", std::string(channel)}};
  if (snapshot_only) args["snapshot_only"] = true;
  auto snapshot = request(client, "subscribe", args, timeout);
  if (!snapshot) return snapshot;
  if (!is_unsigned(*snapshot, "seq") || (*snapshot)["seq"].get<std::uint64_t>() != 0 || !snapshot->contains("type") ||
      !(*snapshot)["type"].is_string() || (*snapshot)["type"].get_string() != "snapshot")
    return failed("invalid subscription snapshot");
  return snapshot;
}

// The subscription carries complete replacement rows, including focus changes.
// Keep only the requested lifetime. A new generation cannot satisfy this wait.
AutomationResult wait_ready(ipc::Client& client, const Json& params, Clock::time_point deadline) {
  const auto quiet =
      std::chrono::milliseconds(params.contains("quiet_ms") ? params["quiet_ms"].as<std::uint64_t>() : 150);
  auto remaining = [](Clock::time_point until) {
    return std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now());
  };
  const auto wanted = *window_ref(params["ref"].get_string());
  auto matches = [&](const Json& w) { return is_unsigned(w, "id") && w["id"].get<std::uint64_t>() == wanted.id; };
  auto event = subscribe(client, "all", remaining(deadline));
  std::optional<Clock::time_point> stable;
  Json state{{"paused", false}, {"windows", Json::array_t{}}};
  Json last;
  std::optional<bool> focused;
  std::uint64_t seq = 0;
  while (event) {
    auto& update = *event;
    if (!is_unsigned(update, "revision")) return failed("missing layout revision");
    state["revision"] = update["revision"];
    if (update.contains("screens")) state["screens"] = std::move(update["screens"]);
    auto& rows = state["windows"].get_array();
    if (update.contains("windows")) {
      const auto& windows = update["windows"];
      if (seq && (!windows.contains("removed") || !windows["removed"].is_array() || !windows.contains("upsert")))
        return failed("invalid window update");
      if (seq)
        for (const auto& id : windows["removed"].get_array()) {
          if (id.is_uint64() && id.get<std::uint64_t>() == wanted.id) rows.clear();
        }
      const auto& upsert = seq ? windows["upsert"] : windows;
      if (!upsert.is_array()) return failed("invalid windows in subscription");
      for (const auto& row : upsert.get_array())
        if (matches(row)) rows.assign(1, row);
    }
    if (update.contains("focus")) {
      const auto& focus = update["focus"];
      focused = matches(focus) && is_unsigned(focus, "generation") &&
                focus["generation"].as<std::uint64_t>() == wanted.generation;
    }
    if (focused.has_value() && !rows.empty()) rows.front()["focused"] = *focused;
    auto result = inspect(state, params, true);
    if (!result) return result;
    const auto& row = (*result)["actual"];
    if (incomplete(*result))
      stable.reset();
    else if (!stable || !frame_matches(row["frame"], last, 0)) {
      stable = Clock::now() + quiet;
      last = row["frame"];
    }
    const auto until = stable ? std::min(deadline, *stable) : deadline;
    do {
      auto left = remaining(until);
      if (left <= 0ms) {
        if (!stable || *stable > deadline) return failed("wait timed out", "timeout");
        (*result)["condition"] = "ready";
        (*result)["ref"] = std::format("{}@{}", wanted.id, wanted.generation);
        (*result)["seq"] = seq;
        return result;
      }
      event = next_event(client, seq + 1, left);
    } while (!event && event.error().code == "timeout");
    ++seq;
  }
  return event;
}

AutomationResult wait_single(ipc::Client& client, const Json& params, Clock::time_point deadline) {
  const auto& condition = params["condition"].get_string();
  const bool focus = condition == "focus", settled = condition == "settled";
  const bool by_app = params.contains("app");
  const bool fresh = by_app && params.contains("new") && params["new"].get_boolean();
  auto number = [](const Json& row, std::string_view key, std::uint64_t fallback = 0) {
    return is_unsigned(row, key) ? row[key].get<std::uint64_t>() : fallback;
  };
  const auto id = number(params, "id"), generation = number(params, "generation");
  if ((!id && !settled && !by_app) || id > std::numeric_limits<WindowId>::max() ||
      (params.contains("generation") && !generation))
    return usage("expected a positive window id and generation");
  const auto quiet = std::chrono::milliseconds(number(params, "quiet_ms", 150));
  const auto timeout = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
  auto event = subscribe(client, focus ? "focus" : (settled && !id ? "all" : "windows"), timeout);
  std::uint64_t next = 1, revision = 0;
  std::set<std::pair<std::uint64_t, std::uint64_t>> baseline;
  std::optional<Clock::time_point> stable;
  Json last_frame;
  Json result{{"condition", condition}};
  auto identify = [&](std::uint64_t wid, std::uint64_t gen) {
    result["id"] = wid;
    if (gen) {
      result["generation"] = gen;
      result["ref"] = std::format("{}@{}", wid, gen);
    }
  };
  if (id) identify(id, generation);
  while (event) {
    const auto& row = *event;
    const auto now = Clock::now();
    result["seq"] = row["seq"];
    bool done = false;
    if (focus) {
      done = row.contains("focus") && number(row["focus"], "id") == id &&
             (!generation || number(row["focus"], "generation") == generation);
    } else if (settled && !id) {
      const auto observed = number(row, "revision");
      if (!observed) return failed("missing layout revision");
      if (revision != observed) stable = now + quiet;
      result["revision"] = revision = observed;
    } else if (row.contains("windows")) {
      const auto& windows = row["windows"];
      const bool initial = windows.is_array();
      bool gone = initial;
      if (!initial && windows.contains("removed") && windows["removed"].is_array())
        gone = std::ranges::any_of(windows["removed"].get_array(),
                                   [&](const Json& wid) { return wid.is_uint64() && wid.get<std::uint64_t>() == id; });
      auto observe = [&](const Json& w) {
        const auto wid = number(w, "id"), gen = number(w, "generation");
        if (by_app) {
          if (!wid || !gen) return;
          if (initial && fresh) baseline.emplace(wid, gen);
          if (!w.contains("app") || !w["app"].is_string() || w["app"].get_string() != params["app"].get_string())
            return;
          if (baseline.contains({wid, gen}) || done) return;
          identify(wid, gen);
          done = true;
          return;
        }
        if (wid != id) return;
        // A reused native id can arrive as a single upsert without removal.
        gone = generation && gen != generation;
        if (gone) return;
        if (condition == "window") done = true;
        if (condition == "frame" && w.contains("frame") &&
            frame_matches(w["frame"], params["frame"], static_cast<double>(number(params, "tolerance")))) {
          result["actual"] = w["frame"];
          done = true;
        }
        if (settled && w.contains("frame") && (!stable || !frame_matches(w["frame"], last_frame, 0))) {
          stable = now + quiet;
          last_frame = w["frame"];
          result["actual"] = last_frame;
        }
      };
      if (initial)
        for (const auto& w : windows.get_array()) observe(w);
      else if (windows.contains("upsert") && windows["upsert"].is_array())
        for (const auto& w : windows["upsert"].get_array()) observe(w);
      if (condition == "absent") done = gone;
      if ((settled || condition == "frame") && gone)
        return failed("window disappeared or was replaced", "stale_window");
    }
    if (done) return result;
    const auto until = stable ? std::min(deadline, *stable) : deadline;
    // A socket timeout can be early. Keep the same sequence and the
    // same absolute deadline until a full notification arrives.
    for (;;) {
      const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(until - Clock::now());
      if (remaining <= 0ms) {
        if (stable && *stable <= deadline) return result;
        return failed("wait timed out", "timeout");
      }
      event = next_event(client, next, remaining);
      if (event || event.error().code != "timeout") break;
    }
    ++next;
  }
  return event;
}

AutomationResult wait_for(const std::string& socket, const Json& params) {
  const auto deadline =
      Clock::now() +
      std::chrono::milliseconds(params.contains("timeout_ms") ? params["timeout_ms"].as<std::uint64_t>() : 2000);
  const auto session = daemon_session(socket);
  const bool ready = params["condition"].get_string() == "ready";
  // A fresh snapshot cannot identify which app windows were new or
  // whether a bare native window number was reused during the gap.
  const bool can_restart = !(params.contains("new") && params["new"].get_boolean()) &&
                           (!params.contains("id") || params.contains("generation"));
  for (std::uint64_t retries = 0; Clock::now() < deadline; ++retries) {
    auto client = ipc::Client::connect(socket);
    if (!client) return std::unexpected(AutomationError{client.error(), "not_running", kNotRunning});
    if (session.empty() || daemon_session(socket) != session)
      return failed("daemon changed during wait", "stale_session");
    if (Clock::now() >= deadline) break;
    auto result = ready ? wait_ready(*client, params, deadline) : wait_single(*client, params, deadline);
    if (result) {
      if (ready || retries) (*result)["resyncs"] = retries;
      return result;
    }
    if (result.error().message == ipc::Client::kTimeout) break;
    if (!can_restart || retries >= 3 || (result.error().code != "resync" && result.error().code != "transport"))
      return result;
    // Rebuild the snapshot and restart quiet timing within the same deadline.
  }
  return failed("wait timed out", "timeout");
}

AutomationResult read_plan(std::string_view path, bool preview, std::string_view task) {
  auto params = path == "-" ? read_input(std::cin) : read_file(path);
  if (!params) return params;
  if (!task.empty()) {
    if (params->contains("task")) return usage("task supplied twice");
    (*params)["task"] = std::string(task);
  }
  // The direct CLI historically commits by default. Honor an explicit
  // dry_run in the file, and let --plan force a preview in all cases.
  if (preview || !params->contains("dry_run")) (*params)["dry_run"] = preview;
  return run_operation(ipc::default_socket_path(), "apply", std::move(*params));
}

AutomationResult list_argument(std::string_view key, std::string_view value) {
  Json::array_t items;
  for (;;) {
    auto comma = value.find(',');
    auto part = value.substr(0, comma);
    if (key == "weights") {
      auto n = unsigned_integer(part);
      if (!n || !*n || items.size() >= kMaxPlanFrames) return usage("expected positive comma-separated weights");
      items.emplace_back(*n);
    } else {
      double number = 0;
      if (part.empty() || glz::read<kOptions>(number, part) || items.size() >= 4)
        return usage("expected frame=X,Y,W,H");
      items.emplace_back(number);
    }
    if (comma == value.npos) break;
    value.remove_prefix(comma + 1);
  }
  if (key == "weights") return Json(std::move(items));
  if (key == "point") {
    if (items.size() != 2) return usage("expected point=X,Y");
    return Json{{"x", items[0]}, {"y", items[1]}};
  }
  if (items.size() != 4) return usage("expected frame=X,Y,W,H");
  return Json{{"x", items[0]}, {"y", items[1]}, {"w", items[2]}, {"h", items[3]}};
}

AutomationResult arguments(std::string_view command, std::span<char*> args) {
  auto socket = ipc::default_socket_path();
  if (command == "api") return api_arguments(args, socket);
  Json params = Json::object_t{};
  Json::array_t extra;
  std::string_view path, task;
  std::vector<std::string_view> receipts;
  bool need_task = false;
  bool preview = false;
  for (std::string_view arg : args) {
    if (arg == "--json") continue;
    if (command == "apply") {
      if (need_task) {
        if (arg.empty() || arg.starts_with('-')) return usage("expected a task name");
        task = arg;
        need_task = false;
      } else if (arg == "--task" && task.empty())
        need_task = true;
      else if (arg == "--plan")
        preview = true;
      else if (path.empty() && (arg == "-" || !arg.starts_with('-')))
        path = arg;
      else
        return usage("usage: ssg apply [--plan] FILE [--json]");
      continue;
    }
    if ((command == "save" || command == "forget") && !params.contains("name") && !arg.contains('=')) {
      params["name"] = std::string(arg);
      continue;
    }
    if (command == "restore" && !arg.starts_with("tolerance=")) {
      if (arg == "--apply" && !params.contains("dry_run"))
        params["dry_run"] = false;
      else if (receipts.size() < 2 && (!arg.starts_with('-') || arg == "-"))
        receipts.push_back(arg);
      else
        return usage("usage: ssg restore NAME | BEFORE RESULT [tolerance=N] [--apply]");
      continue;
    }
    if ((command == "wait" || command == "verify") && !arg.contains('=')) {
      if (command == "wait" && !params.contains("condition") && !window_ref(arg) && !arg.starts_with("--"))
        params["condition"] = std::string(arg);
      else if (window_ref(arg) && !params.contains("ref"))
        params["ref"] = std::string(arg);
      else if ((arg == "--focused" || arg == "--visible" || arg == "--unobscured") && !params.contains(arg.substr(2)))
        params[arg.substr(2)] = true;
      else if (auto n = unsigned_integer(arg); n && command == "wait" && !params.contains("id"))
        params["id"] = *n;
      else
        return usage(std::format("expected one window reference, see ssg {} --help", command));
      continue;
    }
    const auto eq = arg.find('=');
    auto key = arg.substr(0, eq);
    if (command == "tile" && (key == "targets" || key == "also"))
      return usage("pass targets as ID@GEN or app=BUNDLE and repeat screen=N for other displays");
    if (command == "tile" && key == "screen" && params.contains("screen")) extra.emplace_back(Json::object_t{});
    Json& fields = extra.empty() || key == "revision" || key == "focus" ? params : extra.back();
    if (command == "tile" && (arg.starts_with("app=") || window_ref(arg))) {
      if (!fields.contains("targets")) fields["targets"] = Json::array_t{};
      fields["targets"].get_array().emplace_back(std::string(arg));
      continue;
    }
    if (eq == arg.npos || fields.contains(key)) return usage("expected distinct key=value arguments");
    const auto value = arg.substr(eq + 1);
    if (key == "app" || key == "ref" || key == "focus" || key == "region" || key == "layout" || key == "name")
      fields[key] = std::string(value);
    else if ((key == "focused" || key == "visible" || key == "new" || key == "unobscured") &&
             (value == "true" || value == "false"))
      fields[key] = value == "true";
    else if (key == "weights" || key == "frame" || key == "point") {
      auto list = list_argument(key, value);
      if (!list) return list;
      fields[key] = std::move(*list);
    } else if (auto n = unsigned_integer(value))
      fields[key] = *n;
    else
      return usage(std::format("invalid {} argument '{}'", command, arg));
  }
  if (command == "apply") {
    if (path.empty() || need_task) return usage("usage: ssg apply [--plan] [--task NAME] FILE [--json]");
    return read_plan(path, preview, task);
  }
  if (command == "restore") {
    if (receipts.size() == 1)
      params["name"] = std::string(receipts.front());
    else
      for (auto input : receipts) {
        auto obj = input == "-" ? read_input(std::cin) : read_file(input);
        if (!obj) return obj;
        params[params.contains("before") ? "after" : "before"] = std::move(*obj);
      }
  }
  if (command == "wait" && params.contains("ref") && !params.contains("condition")) params["condition"] = "ready";
  if (!extra.empty()) params["also"] = Json(std::move(extra));
  return run_operation(socket, command, std::move(params));
}

}  // namespace

AutomationResult read_file(std::string_view path) {
  std::ifstream file{std::string(path)};
  if (!file) return usage(std::format("cannot open {}", path));
  return read_input(file);
}

AutomationResult read_input(std::istream& source) {
  std::string input((1 << 20) + 1, '\0');
  source.read(input.data(), static_cast<std::streamsize>(input.size()));
  if (source.bad()) return usage("cannot read JSON input");
  if (source.gcount() > (1 << 20)) return usage("JSON input exceeds the 1 MiB limit");
  input.resize(static_cast<std::size_t>(source.gcount()));
  auto params = read_object(input);
  if (!params) return usage(params.error());
  return std::move(*params);
}

std::optional<WindowFocus> window_ref(std::string_view value) {
  const auto at = value.find('@');
  if (at == value.npos) return {};
  auto id = unsigned_integer(value.substr(0, at));
  auto generation = unsigned_integer(value.substr(at + 1));
  if (!id || !*id || *id > std::numeric_limits<WindowId>::max() || !generation || !*generation) return {};
  return WindowFocus{static_cast<WindowId>(*id), *generation};
}

std::expected<Json, std::string> read_object(std::string_view input) {
  Json value;
  if (!is_valid_utf8(input) || glz::read<kOptions>(value, input) || !value.is_object())
    return std::unexpected("expected a UTF-8 JSON object");
  return value;
}

AutomationResult filter_windows(Json snapshot, const Json& filter) {
  if (!snapshot.contains("windows") || !snapshot["windows"].is_array()) return failed("missing window snapshot");
  if (!filter.is_object()) return usage("expected window filters");
  for (const auto& [key, value] : filter.get_object()) {
    if (key == "app" && value.is_string()) continue;
    if (key == "focused" && value.is_boolean()) continue;
    if ((key == "id" || key == "pid" || key == "space") && value.is_uint64()) continue;
    return usage(std::format("unknown or invalid window filter '{}'", key));
  }
  auto& windows = snapshot["windows"].get_array();
  std::erase_if(windows, [&](const Json& w) {
    for (const auto& [key, value] : filter.get_object()) {
      if (!w.contains(key)) return true;
      const auto& field = w[key];
      if (value.is_string() && (!field.is_string() || field.get_string() != value.get_string())) return true;
      if (value.is_boolean() && (!field.is_boolean() || field.get_boolean() != value.get_boolean())) return true;
      if (value.is_uint64() && (!field.is_uint64() || field.get<std::uint64_t>() != value.get<std::uint64_t>()))
        return true;
    }
    return false;
  });
  return Json{{"revision", snapshot["revision"]}, {"windows", std::move(snapshot["windows"])}};
}

AutomationResult invoke_at(const std::string& socket, std::string_view method, const Json& params) {
  if (method == "forget" || params.contains("task") ||
      ((method == "save" || method == "restore") && params.contains("name")))
    return named_task(socket, method, params);
  if (method == "wait") return wait_for(socket, params);
  auto client = ipc::Client::connect(socket);
  if (!client) return std::unexpected(AutomationError{client.error(), "not_running", kNotRunning});
  return connected(*client, socket, method, params);
}

AutomationResult connected(ipc::Client& client, const std::string& socket, std::string_view method,
                           const Json& params) {
  if (method == "space" || method == "tile" || method == "verify" || method == "save" || method == "restore") {
    auto state = request(client, "state", Json::object_t{});
    if (!state) return state;
    if (method == "save") return save_space(*state, socket);
    if (method == "verify" || method == "space") return inspect(*state, params, method == "verify");
    if (method == "restore") {
      auto inverse = restore_plan(*state, socket, params);
      if (!inverse) return inverse;
      const auto& plan = (*inverse)["plan"];
      AutomationResult result = Json{{"dry_run", plan["dry_run"]},
                                     {"revision", plan["revision"]},
                                     {"complete", true},
                                     {"changes", Json::array_t{}}};
      if (!plan["frames"].empty() || plan.contains("focus")) result = request(client, "apply", plan);
      if (!result) return result;
      (*result)["skipped"] = std::move((*inverse)["skipped"]);
      if (!(*result)["skipped"].empty()) (*result)["complete"] = false;
      if (result->contains("changes") && (*result)["changes"].is_array())
        for (const auto& change : (*result)["changes"].get_array())
          if (change.contains("status") && change["status"].is_string() && change["status"].get_string() == "adjusted")
            (*result)["complete"] = false;
      return result;
    }
    auto result = space(*state, params, true);
    if (!result) return result;
    // The daemon owns size bounds, busy state and other eligibility checks.
    // Only the returned plan can be committed by a separate, explicit apply.
    (*result)["dry_run"] = true;
    auto checked = request(client, "apply", *result);
    if (!checked) return checked;
    result->get_object().erase("dry_run");
    return result;
  }
  if (method == "windows") {
    auto snapshot = subscribe(client, "windows", 5s, true);
    if (!snapshot) return snapshot;
    return filter_windows(std::move(*snapshot), params);
  }
  if (method == "desktop")
    return params.empty() ? subscribe(client, "all", 5s, true) : usage("desktop takes no arguments");
  if (method == "capabilities") {
    if (!params.empty()) return usage("capabilities takes no arguments");
    auto report = request(client, "doctor", params);
    if (!report) return report;
    Json status{{"caps", (*report)["caps"]}, {"version", (*report)["version"]}};
    // Earlier daemons did not expose a pause state.
    if (report->contains("paused")) status["paused"] = (*report)["paused"];
    return status;
  }
  return request(client, method, params);
}

int report_error(std::FILE* json_output, const AutomationError& error) {
  if (json_output)
    write_line(json_output, proto::error_line("null", error.rpc_code, error.message, error.code));
  else
    std::fprintf(stderr, "ssg: %s\n", error.message.c_str());
  return error.exit_code;
}

int run_automation(std::string_view command, std::span<char*> args) {
  const bool help =
      std::ranges::contains(args, std::string_view("--help")) || std::ranges::contains(args, std::string_view("-h"));
  if (command == "api" && (args.empty() || help)) {
    std::println("{}", R"(Discover operations and exchange JSON with SSG.

  ssg api list
  ssg api describe tile
  ssg api call space '{"focused":true}'
  ssg api call tile '{"screen":2,"targets":["42@7","56@9"],"gap":10}'
  ssg api call apply -           read one JSON object from stdin
  ssg api call apply @desk.json  preview a saved plan

List and describe work offline. Calls return JSON, including errors.
The apply operation previews unless you explicitly pass dry_run=false.
Pass a window ref to window.focus, window.frame or wait to guard its lifetime.)");
    return kOk;
  }
  bool json = command == "api" || std::ranges::contains(args, std::string_view("--json"));
  auto result = arguments(command, args);
  if (!result) return report_error(json ? stdout : nullptr, result.error());
  if (!json && command == "space" && result->contains("screens")) {
    print_space(*result);
    return kOk;
  }
  auto line = *glz::write_json(*result);
  if (!write_line(stdout, json ? line : proto::pretty(line))) return kFailed;
  return incomplete(*result) ? kFailed : kOk;
}

bool write_line(std::FILE* output, std::string_view line) {
  return std::fwrite(line.data(), 1, line.size(), output) == line.size() && std::fputc('\n', output) != EOF &&
         std::fflush(output) == 0;
}

int run_subscribe(std::span<char*> args, const std::string& socket, std::FILE* output) {
  auto* json_output = std::ranges::contains(args, std::string_view("--json")) ? output : nullptr;
  bool reconnect = false;
  std::string_view channel;
  for (std::string_view arg : args) {
    if (arg == "--reconnect") {
      reconnect = true;
      continue;
    }
    if (arg == "--json") continue;
    if (arg.starts_with("channel=")) arg.remove_prefix(8);
    if (channel.empty() && (arg == "all" || arg == "focus" || arg == "windows" || arg == "screens" || arg == "apps"))
      channel = arg;
    else {
      return report_error(
          json_output, usage("usage: ssg subscribe [all|focus|windows|screens|apps] [--reconnect] [--json]").error());
    }
  }
  if (channel.empty()) channel = "all";
  std::chrono::milliseconds delay{250};
  bool retry = false;
  for (;;) {
    if (retry) {
      std::this_thread::sleep_for(delay);
      delay = std::min(5000ms, delay * 2);
    }
    retry = reconnect;
    auto client = ipc::Client::connect(socket);
    if (!client) {
      if (reconnect) continue;
      return report_error(json_output, {client.error(), "not_running", kNotRunning});
    }
    auto event = subscribe(*client, channel, 5s);
    if (!event) {
      if (reconnect && event.error().code == "transport") continue;
      return report_error(json_output, event.error());
    }
    delay = 250ms;
    std::uint64_t next = 1;
    while (event) {
      if (!write_line(output, *glz::write_json(*event))) return kFailed;
      do {
        event = next_event(*client, next, 1h);
      } while (!event && event.error().code == "timeout");
      ++next;
    }
    if (!reconnect) return report_error(json_output, event.error());
    std::fprintf(stderr, "ssg: %s\n", event.error().message.c_str());
    if (!write_line(output, R"({"type":"resync"})")) return kFailed;
  }
}

}  // namespace ssg::cli

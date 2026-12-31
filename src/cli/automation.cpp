#include "cli/automation.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <format>
#include <fstream>
#include <iostream>
#include <limits>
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

AutomationResult wait_for(const std::string& socket, const Json& params, const std::stop_token& stop) {
  if (!params.contains("condition") || !params["condition"].is_string() || !is_unsigned(params, "id") ||
      !params["id"].get<std::uint64_t>() || params["id"].get<std::uint64_t>() > std::numeric_limits<WindowId>::max())
    return usage("wait requires a condition and a positive window id");
  auto condition = params["condition"].get_string();
  bool focus = condition == "focus";
  if (!focus && condition != "window" && condition != "absent") return usage("wait expects focus, window or absent");
  const auto id = params["id"].get<std::uint64_t>();
  std::uint64_t generation = 0;
  if (params.contains("generation")) {
    if (!is_unsigned(params, "generation") || !params["generation"].get<std::uint64_t>())
      return usage("generation must be a positive integer");
    generation = params["generation"].get<std::uint64_t>();
  }
  std::uint64_t ms = 2000;
  if (params.contains("timeout_ms")) {
    if (!is_unsigned(params, "timeout_ms")) return usage("timeout_ms must be an integer");
    ms = params["timeout_ms"].get<std::uint64_t>();
    if (ms < 1 || ms > 60000) return usage("timeout_ms must be between 1 and 60000");
  }
  if (params.get_object().size() != 2U + params.contains("timeout_ms") + params.contains("generation"))
    return usage("unknown wait parameter");
  auto id_match = [id](const Json& value) { return value.is_uint64() && value.get<std::uint64_t>() == id; };
  auto same_id = [&](const Json& window) { return window.contains("id") && id_match(window["id"]); };
  auto matches = [&](const Json& window) {
    return same_id(window) && (!generation || (is_unsigned(window, "generation") &&
                                               window["generation"].get<std::uint64_t>() == generation));
  };
  auto client = ipc::Client::connect(socket);
  if (!client) return std::unexpected(AutomationError{client.error(), "not_running", kNotRunning});
  std::stop_callback interrupt(stop, [&] { client->interrupt(); });
  const auto deadline = Clock::now() + std::chrono::milliseconds(ms);
  auto event = subscribe(*client, focus ? "focus" : "windows", std::chrono::milliseconds(ms));
  std::uint64_t next = 1;
  while (event) {
    auto& row = *event;
    bool done = false;
    if (focus) {
      done = row.contains("focus") && matches(row["focus"]);
    } else if (row.contains("windows")) {
      auto& windows = row["windows"];
      if (windows.is_array()) {
        done = std::ranges::any_of(windows.get_array(), matches) == (condition == "window");
      } else if (condition == "window") {
        done = windows.contains("upsert") && windows["upsert"].is_array() &&
               std::ranges::any_of(windows["upsert"].get_array(), matches);
      } else {
        done = windows.contains("removed") && windows["removed"].is_array() &&
               std::ranges::any_of(windows["removed"].get_array(), id_match);
        // A replacement observed in one listing only has an upsert. It
        // ends the old generation while the id itself remains present.
        if (!done && generation && windows.contains("upsert") && windows["upsert"].is_array())
          done = std::ranges::any_of(windows["upsert"].get_array(), [&](const Json& w) {
            return same_id(w) && is_unsigned(w, "generation") && w["generation"].get<std::uint64_t>() != generation;
          });
      }
    }
    if (done) {
      Json result{{"condition", condition}, {"id", id}, {"seq", row["seq"]}};
      if (generation) result["generation"] = generation;
      return result;
    }
    auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
    if (remaining <= 0ms) return failed("wait timed out", "timeout");
    event = next_event(*client, next++, remaining);
  }
  if (event.error().message == ipc::Client::kTimeout) return failed("wait timed out", "timeout");
  return event;
}

AutomationResult read_plan(std::string_view path, bool preview) {
  std::ifstream file;
  if (path != "-") {
    file.open(std::string(path));
    if (!file) return usage(std::format("cannot open {}", path));
  }
  std::istream& source = path == "-" ? std::cin : file;
  std::string input((1 << 20) + 1, '\0');
  source.read(input.data(), static_cast<std::streamsize>(input.size()));
  if (source.bad()) return usage("cannot read plan");
  if (source.gcount() > (1 << 20)) return usage("plan exceeds the 1 MiB limit");
  input.resize(static_cast<std::size_t>(source.gcount()));
  auto params = read_object(input);
  if (!params) return usage(params.error());
  if (preview) (*params)["dry_run"] = true;
  return invoke("apply", *params);
}

AutomationResult arguments(std::string_view command, std::span<char*> args) {
  Json params = Json::object_t{};
  std::string_view path;
  bool preview = false;
  for (std::string_view arg : args) {
    if (arg == "--json") continue;
    if (command == "apply") {
      if (arg == "--plan")
        preview = true;
      else if (path.empty() && (arg == "-" || !arg.starts_with('-')))
        path = arg;
      else
        return usage("usage: ssg apply [--plan] FILE [--json]");
      continue;
    }
    if (command == "wait" && !arg.contains('=')) {
      if (!params.contains("condition"))
        params["condition"] = std::string(arg);
      else if (auto id = unsigned_integer(arg); id && !params.contains("id"))
        params["id"] = *id;
      else
        return usage("usage: ssg wait focus|window|absent ID [generation=N] [timeout_ms=N] [--json]");
      continue;
    }
    auto eq = arg.find('=');
    auto key = arg.substr(0, eq);
    if (eq == std::string_view::npos || params.contains(key)) return usage("expected distinct key=value arguments");
    auto value = arg.substr(eq + 1);
    if (command == "windows" && key == "app")
      params[key] = std::string(value);
    else if (command == "windows" && key == "focused" && (value == "true" || value == "false"))
      params[key] = value == "true";
    else if (auto n = unsigned_integer(value);
             n && ((command == "wait" && (key == "timeout_ms" || key == "generation")) ||
                   (command == "windows" && (key == "id" || key == "pid" || key == "space"))))
      params[key] = *n;
    else
      return usage(std::format("invalid {} argument '{}'", command, arg));
  }
  if (command == "apply") {
    if (path.empty()) return usage("usage: ssg apply [--plan] FILE [--json]");
    return read_plan(path, preview);
  }
  return invoke(command, params);
}

}  // namespace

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

AutomationResult invoke_at(const std::string& socket, std::string_view method, const Json& params,
                           const std::stop_token& stop) {
  if (method == "wait") return wait_for(socket, params, stop);
  auto client = ipc::Client::connect(socket);
  if (!client) return std::unexpected(AutomationError{client.error(), "not_running", kNotRunning});
  std::stop_callback interrupt(stop, [&] { client->interrupt(); });
  if (method == "windows") {
    auto snapshot = subscribe(*client, "windows", 5s, true);
    if (!snapshot) return snapshot;
    return filter_windows(std::move(*snapshot), params);
  }
  if (method == "desktop")
    return params.empty() ? subscribe(*client, "all", 5s, true) : usage("desktop takes no arguments");
  if (method == "capabilities") {
    if (!params.empty()) return usage("capabilities takes no arguments");
    auto report = request(*client, "doctor", params);
    if (!report) return report;
    Json status{{"caps", (*report)["caps"]}, {"version", (*report)["version"]}};
    // Earlier daemons did not expose a pause state.
    if (report->contains("paused")) status["paused"] = (*report)["paused"];
    return status;
  }
  return request(*client, method, params);
}

int report_error(std::FILE* json_output, const AutomationError& error) {
  if (json_output)
    write_line(json_output, proto::error_line("null", error.rpc_code, error.message, error.code));
  else
    std::fprintf(stderr, "ssg: %s\n", error.message.c_str());
  return error.exit_code;
}

int run_automation(std::string_view command, std::span<char*> args) {
  bool json = std::ranges::contains(args, std::string_view("--json"));
  auto result = arguments(command, args);
  if (!result) return report_error(json ? stdout : nullptr, result.error());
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

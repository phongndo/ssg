// The ssg command line: the daemon and its client in one binary.
//
//   ssg service start|stop|restart|status|log
//   ssg daemon [--config PATH] [--no-prompt] [--no-menu] [--listen-only] [--record FILE]
//   ssg <method> [VALUE] [key=value ...] [--json]
//   ssg call <method> [JSON]
//   ssg bench <app> <app> [-n N] [--command 'CMD {}']
//   ssg replay <file> [--trace]
//   ssg check [PATH]

#include "cli/cli.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <expected>
#include <format>
#include <print>
#include <ranges>
#include <vector>

#include "cli/automation.hpp"
#include "config/config.hpp"
#include "daemon/daemon.hpp"
#include "ssg/ssg.hpp"

namespace ssg::cli {

std::string json_string(std::string_view text) {
  std::string out;
  (void)glz::write_json(text, out);
  return out;
}

std::expected<ipc::Client, int> connect(const std::string& socket, std::FILE* json_output) {
  auto client = ipc::Client::connect(socket);
  if (!client) {
    return std::unexpected(report_error(json_output, {client.error(), "not_running", kNotRunning}));
  }
  return std::move(*client);
}

std::expected<proto::ClientReply, int> call(ipc::Client& client, std::string_view method, std::string_view params,
                                            std::FILE* json_output) {
  static std::uint64_t next_id = 1;
  auto line = client.call(proto::request_line(next_id++, method, params));
  if (!line) {
    return std::unexpected(report_error(json_output, {line.error(), "transport"}));
  }
  auto reply = proto::parse_reply(*line);
  if (!reply) {
    return std::unexpected(report_error(json_output, {"unreadable reply: " + reply.error(), "transport"}));
  }
  return *reply;
}

namespace {

struct TaskCommand {
  std::string_view name, arguments, help;
};
constexpr TaskCommand kTasks[] = {
    {"space", "[app=BUNDLE] [screen=N] [ref=ID@GEN] [focused=true|false]",
     "Inspect displays, usable bounds, pause state, layout revision and windows without titles.\n"
     "Use the exact window refs and screen IDs from this snapshot with tile and verify."},
    {"tile",
     "screen=N TARGET... [layout=grid|master-stack] [region=full|left|right|top|bottom] [gap=N] [cols=N] [weights=3,2] "
     "[focus=ID@GEN] [revision=N]",
     "Print a checked plan without moving windows. A target is ID@GEN or app=BUNDLE for a unique window.\n"
     "Repeat screen=N TARGET... for other displays. Gap is inner and outer spacing in points.\n"
     "Weights set column proportions within size limits. Master-stack puts the first window on the left.\n"
     "  ssg tile screen=2 42@7 43@9 weights=3,2 gap=10 screen=1 51@3 --json > desk.json"},
    {"apply", "[--plan] [--task NAME] FILE",
     "Commit a JSON arrangement. Use --plan to force a preview or - for stdin.\n"
     "Use --task to track this step with a named save. Otherwise keep the result for restore.\n"
     "  ssg apply desk.json --json > result.json"},
    {"wait",
     "ID@GEN [--focused] [--visible] [screen=N] [frame=X,Y,W,H] [quiet_ms=N] [timeout_ms=N]\n  ssg wait "
     "focus|window|absent ID[@GEN] [timeout_ms=N]\n  ssg wait window app=BUNDLE [new=true]\n"
     "  ssg wait settled [ID@GEN] [quiet_ms=N]\n  ssg wait frame ID@GEN frame=X,Y,W,H [tolerance=N]",
     "Wait on events for up to timeout_ms (1..60000, default 2000). new=true ignores initial windows.\n"
     "Wait by ref for all checks together and a stable frame. Settled waits for a stable frame or layout. Use quiet_ms "
     "(default 150) < "
     "timeout_ms."},
    {"verify",
     "ID@GEN [--focused] [--visible] [screen=N] [frame=X,Y,W,H] [tolerance=N] [revision=N] [--unobscured] "
     "[min_visible=0..100] [point=X,Y]",
     "Assert all supplied fields in one snapshot. Also accepts focused=true|false and visible=true|false.\n"
     "Visible windows intersect a display but can be covered. Frame tolerance is per field in points.\n"
     "Point checks frontmost window geometry in global points. Unknown coverage fails coverage checks. A mismatch "
     "exits 1."},
    {"save", "[NAME]",
     "Capture eligible positions and focus. Use a unique NAME to track multiple apply --task NAME steps.\n"
     "  ssg save --json > before.json"},
    {"forget", "NAME", "Remove the local named save without moving windows."},
    {"restore", "(NAME | BEFORE RESULT) [tolerance=N] [--apply]",
     "Preview a named task or one pair of save and apply results. Use --apply to commit. Tolerance defaults to zero.\n"
     "Use - for one input on stdin. Skips moved or replaced windows and preserves subsequent focus changes.\n"
     "  ssg restore before.json result.json --apply"},
};

void usage(std::FILE* out) {
  std::println(out, "ssg {}: a keyboard-driven window manager for macOS\n", kVersion);
  std::println(out, "Usage:");
  std::println(out, "  ssg service start                 run ssg now and at login; takes the options of ssg daemon");
  std::println(out, "  ssg service stop|restart|status|log");
  std::println(out, "  ssg daemon [--config PATH] [--no-prompt] [--no-menu] [--listen-only] [--record FILE]");
  std::println(out, "  ssg <method> [VALUE] [key=value ...] [--json]");
  std::println(out, "  ssg api list|describe|call         discover and call operations with JSON");
  std::println(out, "  ssg call <method> [JSON-PARAMS]");
  for (const auto& task : kTasks)
    std::println(out, "  ssg {}{}{} [--json]", task.name, task.arguments.empty() ? "" : " ", task.arguments);
  std::println(out, "  ssg subscribe [all|windows|focus|screens|apps] [--reconnect] [--json]");
  std::println(out, "  ssg windows [id=N] [pid=N] [app=BUNDLE] [space=N] [focused=true|false] [--json]");
  std::println(out, "  ssg capabilities [--json]");
  std::println(out, "  ssg pause|resume|toggle [--json]");
  std::println(out, "  ssg explain focused|ID [--json]");
  std::println(out, "  ssg window.focus ID@GEN [--json]   focus the exact window returned by space");
  std::println(out, "  ssg skill install [--auto|--all|--agent NAME]   choose which agents get the skill");
  std::println(out, "  ssg skill status|remove|show        inspect, remove or read the agent guide");
  std::println(out, "  ssg bench <bundle-id> <bundle-id> [-n N] [--command 'CMD {{}}']");
  std::println(out, "  ssg replay <file> [--trace]       replay a recording, checking ssg's invariants");
  std::println(out, "  ssg check [PATH]                  load a config as the daemon would, without one running\n");
  std::println(out, "Methods:");
  for (const auto& m : proto::methods()) std::println(out, "  {:<15} {}", m.name, m.summary);
  std::println(out, "\nThe config is {}; the socket is {}.", config::default_path(), ipc::default_socket_path());
}

// Whether `name` is one of the space-separated words in `list`.
bool listed(std::string_view list, std::string_view name) {
  for (auto word : std::views::split(list, ' ')) {
    if (std::string_view(word.begin(), word.end()) == name) return true;
  }
  return false;
}

// key=value becomes a JSON member typed as the method declares: a number
// only if the whole value is one, true/false for flags, else a string, as
// typed. "1password.test" stays a string, and so does value=123.
std::expected<std::string, std::string> json_value(const proto::MethodInfo& info, std::string_view key,
                                                   std::string_view value) {
  if (listed(info.numbers, key)) {
    // Keep integer generations exact even when outside double's integer range.
    std::uint64_t integer = 0;
    auto parsed = std::from_chars(value.data(), value.data() + value.size(), integer);
    if (parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size()) return std::to_string(integer);
    // std::from_chars for doubles needs macOS 26; strtod, checked to use the
    // whole value, does the same here.
    std::string text(value);
    char* end = nullptr;
    errno = 0;
    double number =
        text.empty() || std::isspace(static_cast<unsigned char>(text[0])) ? 0 : std::strtod(text.c_str(), &end);
    if (text.empty() || end != text.c_str() + text.size() || errno != 0 || !std::isfinite(number)) {
      return std::unexpected(std::format("{} needs a number, not '{}'", key, value));
    }
    return std::format("{}", number);  // as JSON writes it: "1." and "01" are not JSON
  }
  if (listed(info.flags, key)) {
    if (value == "true" || value == "false") return std::string(value);
    return std::unexpected(std::format("{} needs true or false, not '{}'", key, value));
  }
  return json_string(value);
}

}  // namespace

int run_method(std::string_view method, std::span<char*> args, const std::string& socket, std::FILE* output) {
  auto* json_output = std::ranges::contains(args, std::string_view("--json")) ? output : nullptr;
  auto invalid = [&](std::string message) {
    return report_error(json_output, {std::move(message), "invalid_params", kUsage, proto::kInvalidParams});
  };
  const proto::MethodInfo* info = nullptr;
  for (const auto& m : proto::methods()) {
    if (m.name == method) info = &m;
  }
  if (!info) {
    return report_error(json_output, {std::format("no method '{}', see 'ssg help'", method), "method_not_found", kUsage,
                                      proto::kMethodNotFound});
  }

  std::vector<std::string> members;
  const bool single_window = method == "window.focus" || method == "window.frame";
  bool has_id = false;
  bool has_generation = false;
  auto add = [&](std::string_view key, std::string_view value) {
    if (single_window) {
      if ((key == "id" && has_id) || (key == "generation" && has_generation)) {
        invalid("give one window id and generation");
        return false;
      }
      has_id |= key == "id";
      has_generation |= key == "generation";
    }
    auto json = json_value(*info, key, value);
    if (!json) {
      invalid(std::format("{}: {}", method, json.error()));
      return false;
    }
    members.push_back(std::format("{}:{}", json_string(key), *json));
    return true;
  };
  for (std::string_view arg : args) {
    if (arg == "--json") {
      continue;
    } else if (method == "explain" && arg == "focused") {
      if (!add("focused", "true")) return kUsage;
    } else if (single_window && (arg.starts_with("ref=") || (!arg.contains('=') && arg.contains('@')))) {
      if (arg.starts_with("ref=")) arg.remove_prefix(4);
      auto ref = window_ref(arg);
      if (!ref) return invalid("expected a window reference ID@GEN from ssg space");
      if (!add("id", std::to_string(ref->id)) || !add("generation", std::to_string(ref->generation))) return kUsage;
    } else if (auto eq = arg.find('='); eq != std::string_view::npos && !arg.starts_with('-')) {
      if (!add(arg.substr(0, eq), arg.substr(eq + 1))) return kUsage;
    } else if (!info->positional.empty() && !arg.starts_with('-')) {
      if (!add(info->positional, arg)) return kUsage;
    } else {
      return invalid(std::format("{} does not take '{}'", method, arg));
    }
  }
  std::string params = "{";
  for (std::size_t i = 0; i < members.size(); ++i) params += (i ? "," : "") + members[i];
  params += "}";

  if (method == "explain" && (members.size() != 1 || !proto::parse_params(method, params))) {
    return invalid("usage: ssg explain focused|ID [--json]");
  }
  if ((method == "pause" || method == "resume" || method == "toggle") && !members.empty()) {
    return invalid(std::format("usage: ssg {} [--json]", method));
  }

  auto client = connect(socket, json_output);
  if (!client) return client.error();
  auto reply = call(*client, method, params, json_output);
  if (!reply) return reply.error();
  if (!reply->ok) {
    if (reply->code == proto::kInvalidParams) return invalid(reply->message);
    return report_error(json_output, {reply->message, reply->data_code, kFailed, reply->code});
  }
  if (json_output) return write_line(json_output, reply->result) ? kOk : kFailed;
  print_result(method, reply->result);
  return kOk;
}

namespace {

int run_call(std::span<char*> args) {
  if (args.empty() || args.size() > 2) {
    std::println(stderr, "usage: ssg call <method> [JSON-PARAMS]");
    return kUsage;
  }
  auto client = connect();
  if (!client) return client.error();
  auto line = client->call(proto::request_line(1, args[0], args.size() == 2 ? args[1] : "{}"));
  if (!line) {
    std::println(stderr, "ssg: {}", line.error());
    return kFailed;
  }
  std::println("{}", *line);
  auto reply = proto::parse_reply(*line);
  return reply && reply->ok ? kOk : kFailed;
}

// Loads the config in a Lua state of its own, as the daemon would, and says
// whether it loads: `ssg-mode update` runs it before restarting, so a config
// the new build cannot load never costs the keys that work now.
int run_check(std::span<char*> args) {
  if (args.size() > 1) {
    std::println(stderr, "usage: ssg check [PATH]");
    return kUsage;
  }
  std::string path = args.empty() ? config::default_path() : std::string(args[0]);
  config::Runtime lua;
  auto loaded = lua.load(path);
  if (!loaded) {
    std::println(stderr, "ssg: {} does not load: {}", path, loaded.error());
    return kFailed;
  }
  std::println("{} loads: {} bindings, {} hooks", path, loaded->bindings.size(), loaded->hooks.size());
  return kOk;
}

}  // namespace

std::expected<DaemonOptions, int> daemon_options(std::string_view command, std::span<char*> args) {
  DaemonOptions options;
  options.config_path = config::default_path();
  options.socket_path = ipc::default_socket_path();
  for (std::size_t i = 0; i < args.size(); ++i) {
    std::string_view arg = args[i];
    if (arg == "--config" && i + 1 < args.size()) {
      options.config_path = args[++i];
    } else if (arg == "--no-prompt") {
      options.prompt = false;
    } else if (arg == "--no-menu") {
      options.menu = false;
    } else if (arg == "--listen-only") {
      options.listen_only = true;
    } else if (arg == "--record" && i + 1 < args.size()) {
      options.record_path = args[++i];
    } else {
      std::println(stderr, "ssg {}: unknown option '{}'", command, arg);
      return std::unexpected(kUsage);
    }
  }
  return options;
}

}  // namespace ssg::cli

int ssg::run(int argc, char** argv) {
  using namespace ssg::cli;
  std::span<char*> args(argv + 1, static_cast<std::size_t>(argc - 1));
  if (args.empty()) {
    usage(stderr);
    return kUsage;
  }
  std::string_view command = args[0];
  auto rest = args.subspan(1);
  if (command == "help" || command == "--help" || command == "-h") {
    usage(stdout);
    return kOk;
  }
  if (command == "--version" || command == "version") {
    std::println("ssg {}", kVersion);
    return kOk;
  }
  if (command == "service") return run_service(rest);
  if (command == "skill") return run_skill(rest);
  if (command == "daemon") {
    auto options = daemon_options("daemon", rest);
    return options ? run_daemon(*options) : options.error();
  }
  if (command == "call") return run_call(rest);
  if (command == "subscribe") return run_subscribe(rest, ipc::default_socket_path(), stdout);
  for (const auto& task : kTasks) {
    if (command != task.name) continue;
    if (std::ranges::contains(rest, std::string_view("--help")) ||
        std::ranges::contains(rest, std::string_view("-h"))) {
      std::println("  ssg {}{}{} [--json]\n\n{}\n\nSee ssg api describe {} for JSON input.", task.name,
                   task.arguments.empty() ? "" : " ", task.arguments, task.help, task.name);
      return kOk;
    }
    return run_automation(command, rest);
  }
  if (command == "api" || command == "windows" || command == "capabilities") return run_automation(command, rest);
  if (command == "bench") return run_bench(rest);
  if (command == "replay") return run_replay(rest);
  if (command == "check") return run_check(rest);
  return run_method(command, rest, ipc::default_socket_path(), stdout);
}

// The ssg command line: the daemon and its client in one binary.
//
//   ssg service start|stop|restart|status|log
//   ssg daemon [--config PATH] [--no-prompt] [--listen-only] [--record FILE]
//   ssg <method> [VALUE] [key=value ...] [--json]
//   ssg call <method> [JSON]
//   ssg bench <app> <app> [-n N] [--command 'CMD {}']
//   ssg replay <file> [--trace]
//   ssg check [PATH]

#include "cli/cli.hpp"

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

#include "config/config.hpp"
#include "daemon/daemon.hpp"
#include "ssg/ssg.hpp"

namespace ssg::cli {

std::string json_string(std::string_view text) {
  std::string out;
  (void)glz::write_json(text, out);
  return out;
}

std::expected<ipc::Client, int> connect() {
  auto client = ipc::Client::connect(ipc::default_socket_path());
  if (!client) {
    std::println(stderr, "ssg: {}", client.error());
    return std::unexpected(kNotRunning);
  }
  return std::move(*client);
}

std::expected<proto::ClientReply, int> call(ipc::Client& client, std::string_view method, std::string_view params) {
  static std::uint64_t next_id = 1;
  auto line = client.call(proto::request_line(next_id++, method, params));
  if (!line) {
    std::println(stderr, "ssg: {}", line.error());
    return std::unexpected(kFailed);
  }
  auto reply = proto::parse_reply(*line);
  if (!reply) {
    std::println(stderr, "ssg: unreadable reply: {}", reply.error());
    return std::unexpected(kFailed);
  }
  return *reply;
}

namespace {

void usage(std::FILE* out) {
  std::println(out, "ssg {}: a keyboard-driven window manager for macOS\n", kVersion);
  std::println(out, "Usage:");
  std::println(out, "  ssg service start                 run ssg now and at login; takes the options of ssg daemon");
  std::println(out, "  ssg service stop|restart|status|log");
  std::println(out, "  ssg daemon [--config PATH] [--no-prompt] [--listen-only] [--record FILE]");
  std::println(out, "  ssg <method> [VALUE] [key=value ...] [--json]");
  std::println(out, "  ssg call <method> [JSON-PARAMS]");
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

int run_method(std::string_view method, std::span<char*> args) {
  const proto::MethodInfo* info = nullptr;
  for (const auto& m : proto::methods()) {
    if (m.name == method) info = &m;
  }
  if (!info) {
    std::println(stderr, "ssg: no method '{}'; `ssg help` lists them", method);
    return kUsage;
  }

  bool as_json = false;
  std::vector<std::string> members;
  auto add = [&](std::string_view key, std::string_view value) {
    auto json = json_value(*info, key, value);
    if (!json) {
      std::println(stderr, "ssg: {}: {}", method, json.error());
      return false;
    }
    members.push_back(std::format("{}:{}", json_string(key), *json));
    return true;
  };
  for (std::string_view arg : args) {
    if (arg == "--json") {
      as_json = true;
    } else if (auto eq = arg.find('='); eq != std::string_view::npos && !arg.starts_with('-')) {
      if (!add(arg.substr(0, eq), arg.substr(eq + 1))) return kUsage;
    } else if (!info->positional.empty() && !arg.starts_with('-')) {
      if (!add(info->positional, arg)) return kUsage;
    } else {
      std::println(stderr, "ssg: {} does not take '{}'", method, arg);
      return kUsage;
    }
  }
  std::string params = "{";
  for (std::size_t i = 0; i < members.size(); ++i) params += (i ? "," : "") + members[i];
  params += "}";

  auto client = connect();
  if (!client) return client.error();
  auto reply = call(*client, method, params);
  if (!reply) return reply.error();
  if (!reply->ok) {
    if (as_json) {
      std::println("{}", proto::error_line("null", reply->code, reply->message, reply->data_code));
    } else {
      std::println(stderr, "ssg: {}", reply->message);
    }
    return kFailed;
  }
  if (as_json) {
    std::println("{}", reply->result);
  } else {
    print_result(method, reply->result);
  }
  return kOk;
}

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
  if (command == "daemon") {
    auto options = daemon_options("daemon", rest);
    return options ? run_daemon(*options) : options.error();
  }
  if (command == "call") return run_call(rest);
  if (command == "bench") return run_bench(rest);
  if (command == "replay") return run_replay(rest);
  if (command == "check") return run_check(rest);
  return run_method(command, rest);
}

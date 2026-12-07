// The ssg command line: the daemon and its client in one binary.
//
//   ssg daemon [--config PATH] [--no-prompt] [--listen-only]
//   ssg <method> [VALUE] [key=value ...] [--json]
//   ssg call <method> [JSON]
//   ssg bench <app> <app> [-n N] [--command 'CMD {}']

#include "cli/cli.hpp"

#include <charconv>
#include <cstdio>
#include <format>
#include <print>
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
  std::println(out, "  ssg daemon [--config PATH] [--no-prompt] [--listen-only]");
  std::println(out, "  ssg <method> [VALUE] [key=value ...] [--json]");
  std::println(out, "  ssg call <method> [JSON-PARAMS]");
  std::println(out, "  ssg bench <bundle-id> <bundle-id> [-n N] [--command 'CMD {{}}']\n");
  std::println(out, "Methods:");
  for (const auto& m : proto::methods()) std::println(out, "  {:<15} {}", m.name, m.summary);
  std::println(out, "\nThe config is {}; the socket is {}.", config::default_path(), ipc::default_socket_path());
}

// key=value becomes a JSON member. Integers and true/false keep their type.
std::string json_value(std::string_view value) {
  if (value == "true" || value == "false") return std::string(value);
  long long number = 0;
  auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), number);
  if (ec == std::errc{} && end == value.data() + value.size()) return std::string(value);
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
  for (std::string_view arg : args) {
    if (arg == "--json") {
      as_json = true;
    } else if (auto eq = arg.find('='); eq != std::string_view::npos && !arg.starts_with('-')) {
      members.push_back(std::format("{}:{}", json_string(arg.substr(0, eq)), json_value(arg.substr(eq + 1))));
    } else if (!info->positional.empty() && !arg.starts_with('-')) {
      members.push_back(std::format("{}:{}", json_string(info->positional), json_string(arg)));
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

int run_daemon_command(std::span<char*> args) {
  DaemonOptions options{config::default_path(), ipc::default_socket_path()};
  for (std::size_t i = 0; i < args.size(); ++i) {
    std::string_view arg = args[i];
    if (arg == "--config" && i + 1 < args.size()) {
      options.config_path = args[++i];
    } else if (arg == "--no-prompt") {
      options.prompt = false;
    } else if (arg == "--listen-only") {
      options.listen_only = true;
    } else {
      std::println(stderr, "ssg daemon: unknown option '{}'", arg);
      return kUsage;
    }
  }
  return run_daemon(options);
}

}  // namespace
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
  if (command == "daemon") return run_daemon_command(rest);
  if (command == "call") return run_call(rest);
  if (command == "bench") return run_bench(rest);
  return run_method(command, rest);
}

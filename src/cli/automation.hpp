#pragma once

#include <cstdio>
#include <expected>
#include <functional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>

#include "cli/cli.hpp"

namespace ssg::cli {

// Preserve full integer identifiers when an arrangement travels through
// the client or the stdio bridge.
using Json = glz::generic_u64;

struct AutomationError {
  std::string message;
  std::string code;
  int exit_code = kFailed;
  int rpc_code = proto::kCommandFailed;
};

using AutomationResult = std::expected<Json, AutomationError>;

// An apply may finish with a mix of successes and failures. Keep all the
// outcomes available even when returning an error to the caller.
inline bool incomplete(const Json& result) {
  return result.contains("complete") && result["complete"].is_boolean() && !result["complete"].get_boolean();
}

// Reads one local CLI or MCP argument object, including the trailing end.
std::expected<Json, std::string> read_object(std::string_view input);
AutomationResult invoke_at(const std::string& socket, std::string_view method, const Json& params,
                           const std::stop_token& stop = {});
inline AutomationResult invoke(std::string_view method, const Json& params) {
  return invoke_at(ipc::default_socket_path(), method, params);
}
AutomationResult filter_windows(Json snapshot, const Json& filter);
bool write_line(std::FILE* output, std::string_view line);
// A null JSON stream sends the human-readable error to stderr.
int report_error(std::FILE* json_output, const AutomationError& error);
int run_automation(std::string_view command, std::span<char*> args);
int run_subscribe(std::span<char*> args, const std::string& socket, std::FILE* output);
int run_method(std::string_view method, std::span<char*> args, const std::string& socket, std::FILE* output);

// A single stdio connection. Notifications intentionally return no reply.
class McpSession {
 public:
  using Call = AutomationResult (*)(std::string_view, const Json&);
  using Dispatch = std::function<std::string(std::string, const Json&)>;
  using Cancel = std::function<void(std::string_view)>;
  std::string handle(std::string_view line, Call call = invoke, const Dispatch& dispatch = {},
                     const Cancel& cancel = {});

 private:
  enum class Phase { Initial, Starting, Ready };
  Phase phase_ = Phase::Initial;
};

int serve_mcp(int input, std::FILE* output, const std::string& socket);
int run_mcp(std::span<char*> args);

}  // namespace ssg::cli

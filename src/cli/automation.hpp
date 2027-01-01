#pragma once

#include <cstdio>
#include <expected>
#include <iosfwd>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "cli/cli.hpp"
#include "platform/layers.hpp"

namespace ssg::cli {

// Preserve full integer identifiers when an arrangement travels through
// the CLI.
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

// Reads one local CLI argument object, including the trailing end.
std::expected<Json, std::string> read_object(std::string_view input);
AutomationResult named_task(const std::string& socket, std::string_view method, const Json& params);
AutomationResult connected(ipc::Client& client, const std::string& socket, std::string_view method, const Json& params);
AutomationResult validate_restore(Json params);
AutomationResult invoke_at(const std::string& socket, std::string_view method, const Json& params);
inline AutomationResult invoke(std::string_view method, const Json& params) {
  return invoke_at(ipc::default_socket_path(), method, params);
}
AutomationResult filter_windows(Json snapshot, const Json& filter);
std::optional<WindowFocus> window_ref(std::string_view value);
AutomationResult space(const Json& state, const Json& params, bool plan);
std::uint64_t display(const Json::array_t& screens, Rect frame);
std::optional<Rect> bounds(const Json& row, std::string_view key);
void coverage(Json& view, const Json& state, const Json& params, std::span<const platform::Layer> layers);
AutomationResult inspect(const Json& state, const Json& params, bool check);
AutomationResult verify(const Json& view, const Json& params);
std::string daemon_session(const std::string& socket);
AutomationResult save_space(const Json& state, const std::string& socket);
AutomationResult restore_plan(const Json& state, const std::string& socket, const Json& params);
bool frame_matches(const Json& frame, const Json& target, double tolerance);
AutomationResult run_operation(const std::string& socket, std::string_view name, Json params);
void print_space(const Json& view);
bool write_line(std::FILE* output, std::string_view line);
// A null JSON stream sends the human-readable error to stderr.
int report_error(std::FILE* json_output, const AutomationError& error);
int run_automation(std::string_view command, std::span<char*> args);
int run_subscribe(std::span<char*> args, const std::string& socket, std::FILE* output);
int run_method(std::string_view method, std::span<char*> args, const std::string& socket, std::FILE* output);

AutomationResult api_arguments(std::span<char*> args, const std::string& socket);
AutomationResult read_input(std::istream& source);
AutomationResult read_file(std::string_view path);

}  // namespace ssg::cli

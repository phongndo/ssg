#pragma once

// ssg's wire protocol: newline-delimited JSON-RPC 2.0 over a unix socket.
// Every way of giving ssg a command (the CLI, scripts, agents and Lua key
// bindings) goes through parse_params, so they all accept the same methods
// and parameters.

#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "core/model.hpp"

namespace ssg {
class JsonWriter;
}
namespace ssg::proto {

void write_state_window(JsonWriter& w, const State& state, const Window& window, const RunningApp* owner);
std::string state_window_json(const State& state, const Window& window);

// JSON-RPC error codes.
inline constexpr int kParseError = -32700;
inline constexpr int kInvalidRequest = -32600;
inline constexpr int kMethodNotFound = -32601;
inline constexpr int kInvalidParams = -32602;
// A command that ran and failed; error.data.code says how ("timeout", ...).
inline constexpr int kCommandFailed = -32000;

struct MethodInfo {
  std::string_view name;
  std::string_view summary;
  // The parameter a CLI argument without "key=" sets, if any.
  std::string_view positional;
  // Valid parameters, for help text and tests.
  std::string_view example = "{}";
  // The parameters that are numbers, and those that are true or false,
  // separated by spaces; the CLI sends every other parameter as a string.
  std::string_view numbers = "";
  std::string_view flags = "";
};

// Every method, in the order `ssg help` lists them.
std::span<const MethodInfo> methods();

struct Request {
  // The request's id as raw JSON, or empty for a notification, which gets no reply.
  std::string id;
  Command command;
};

struct RequestError {
  std::string id;  // raw JSON; "null" when the id could not be read
  int code = 0;
  std::string message;
};

// Reads one request line.
std::expected<Request, RequestError> parse_request(std::string_view line);

// Builds a command from a method name and its parameters as a JSON object.
std::expected<Command, RequestError> parse_params(std::string_view method, std::string_view params);

// A command's parameters as a JSON object; parse_params reads them back.
std::string params_json(const Command& command);

// The JSON-RPC line (without the newline) answering request `id`.
std::string reply_line(std::string_view id, const Response& response);
std::string state_line(std::string_view id, const State& state);
std::string explain_line(std::string_view id, std::string_view window, std::string_view policy);
std::string error_line(std::string_view id, int code, std::string_view message, std::string_view data_code = {});

std::string request_line(std::uint64_t id, std::string_view method, std::string_view params);

// A reply as a client sees it.
struct ClientReply {
  bool ok = false;
  std::string result;  // the result as JSON, when ok
  int code = 0;
  std::string message;
  std::string data_code;
};
std::expected<ClientReply, std::string> parse_reply(std::string_view line);

// Indents JSON for people to read.
std::string pretty(std::string_view json);

}  // namespace ssg::proto

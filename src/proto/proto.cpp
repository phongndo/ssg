#include "proto/proto.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <glaze/glaze.hpp>
#include <map>
#include <utility>
#include <vector>

#include "core/text.hpp"

namespace ssg::proto {
// Named, not anonymous: glaze reflects only types with linkage.
namespace wire {

// The envelope tolerates keys it does not know, so clients may add fields;
// parameters do not, so a misspelt parameter is an error, not ignored.
// Input arrives as string_views into larger buffers, with no NUL after it. glaze
// assumes a NUL after any buffer it cannot see the end of, and reads past the
// end without one, so every read says there is none.
constexpr glz::opts kLenient{.null_terminated = false, .error_on_unknown_keys = false};
constexpr glz::opts kStrict{.null_terminated = false};

// JSON must escape control characters; glaze writes them raw unless asked.
struct WriteOpts : glz::opts {
  bool escape_control_characters = true;
};

constexpr MethodInfo kMethods[] = {
    {"summon", "Bring an app to the front with a window, launching it if needed: app=<bundle id> [launch=false]", "app",
     R"({"app":"md.obsidian"})", "", "launch"},
    {"focus.previous", "Bring back the app that was in front before this one", ""},
    {"window.focus", "Raise a window and bring its app forward: id=<window id>", "id", R"({"id":42})", "id"},
    {"window.frame", "Move and resize a window: id=<window id> x= y= w= h=, points from the screen's top left", "id",
     R"({"id":42,"x":0,"y":25,"w":800,"h":600})", "id x y w h"},
    {"wait.front", "Wait until an app is in front: app=<bundle id> [timeout_ms=2000]", "app",
     R"({"app":"md.obsidian"})", "timeout_ms"},
    {"ping", "Check that the daemon answers", ""},
    {"state", "Print ssg's state as JSON", ""},
    {"reload", "Load the config again; a failed load keeps the bindings that last loaded", ""},
    {"doctor", "Check permissions, the event tap and the config", ""},
    {"store.set", "Keep a string until ssg stops, for Lua state that survives reloads: key= value= (empty removes)",
     "key", R"({"key":"layout","value":"{}"})"},
};

struct Envelope {
  std::string jsonrpc;
  // Empty when the request has no id (a notification); "null" for an id of null.
  glz::raw_json id{""};
  std::string method;
  glz::raw_json params{"{}"};
};

// Says what is wrong with `text` and where, in words: glaze names errors in
// snake_case. The excerpt keeps printable ASCII only, so a reply never
// carries back bytes a client sent.
std::string describe(std::string_view prefix, const glz::error_ctx& ec, std::string_view text) {
  std::string what(glz::format_error(ec));
  std::ranges::replace(what, '_', ' ');
  // glaze reports an unknown key just past its opening quote.
  std::size_t at = ec.count;
  if (ec.ec == glz::error_code::unknown_key && at > 0) --at;
  std::string near;
  if (at < text.size()) {
    std::string excerpt(text.substr(at, 16));
    for (char& c : excerpt) {
      if (c < 0x20 || c > 0x7E) c = '?';
    }
    near = std::format(" at '{}'", excerpt);
  }
  return std::format("{}: {}{}", prefix, what, near);
}

template <class T>
std::expected<Command, RequestError> read_params(std::string_view params) {
  T value{};
  if (auto ec = glz::read<kStrict>(value, params)) {
    return std::unexpected(RequestError{"", kInvalidParams, describe("bad parameters", ec, params)});
  }
  return Command{std::move(value)};
}

using Reader = std::expected<Command, RequestError> (*)(std::string_view);

const std::map<std::string_view, Reader>& readers() {
  static const std::map<std::string_view, Reader> table = {
      {"summon", &read_params<Summon>},
      {"focus.previous", &read_params<FocusPrevious>},
      {"wait.front", &read_params<WaitFront>},
      {"ping", &read_params<Ping>},
      {"state", &read_params<QueryState>},
      {"reload", &read_params<Reload>},
      {"doctor", &read_params<Doctor>},
      {"window.focus", &read_params<WindowFocus>},
      {"window.frame", &read_params<WindowFrame>},
      {"store.set", &read_params<StoreSet>},
  };
  return table;
}

std::optional<std::string> validate(const Command& command) {
  if (auto* c = std::get_if<Summon>(&command); c && c->app.empty()) {
    return "summon needs app, a bundle id such as md.obsidian";
  }
  if (auto* c = std::get_if<WindowFocus>(&command); c && c->id == 0) return "window.focus needs id, a window id";
  if (auto* c = std::get_if<WindowFrame>(&command)) {
    if (c->id == 0) return "window.frame needs id, a window id";
    for (double v : {c->x, c->y, c->w, c->h}) {
      if (!std::isfinite(v) || std::abs(v) > 100000) return "window.frame values must be finite points within 100000";
    }
    if (c->w < 1 || c->h < 1) return "window.frame needs a width and height of at least 1";
  }
  if (auto* c = std::get_if<StoreSet>(&command)) {
    if (c->key.empty() || c->key.size() > kMaxStoreKey) {
      return std::format("store.set needs key, at most {} bytes", kMaxStoreKey);
    }
    if (c->value.size() > kMaxStoreValue) return std::format("store.set value is at most {} bytes", kMaxStoreValue);
  }
  if (auto* c = std::get_if<WaitFront>(&command)) {
    if (c->app.empty()) return "wait.front needs app, a bundle id";
    if (c->timeout_ms > 60000) return "wait.front timeout_ms is at most 60000";
  }
  return std::nullopt;
}

// The state as clients see it. A key bound to a Lua function shows as the
// method "lua", with null parameters.
struct BindingView {
  std::string chord;
  std::string_view method;
  glz::raw_json params;
  std::string source;
};

BindingView binding_view(const Binding& b) {
  if (const auto* command = std::get_if<Command>(&b.action)) {
    return {format_chord(b.chord), method_name(*command), {params_json(*command)}, b.source};
  }
  return {format_chord(b.chord), "lua", {"null"}, b.source};
}
struct SummonView {
  std::string app;
  std::string_view phase;
};
struct StateView {
  std::string_view version;
  std::optional<Pid> front;
  std::vector<RunningApp> apps;
  const std::vector<Window>* windows;
  const std::map<Pid, WindowId>* focused;
  const std::vector<Screen>* screens;
  std::vector<BindingView> bindings;
  const ConfigStatus* config;
  const Capabilities* caps;
  std::optional<SummonView> summon;
  std::size_t waits = 0;
};

std::string_view phase_name(PendingSummon::Phase phase) {
  switch (phase) {
    case PendingSummon::Phase::Activating: return "activating";
    case PendingSummon::Phase::Reopening: return "reopening";
    case PendingSummon::Phase::Forcing: return "forcing";
    case PendingSummon::Phase::Launching: return "launching";
  }
  return "?";
}

struct DoctorView {
  std::string_view version;
  const Capabilities* caps;
  const ConfigStatus* config;
  const std::vector<std::string>* findings;
};

template <class T>
std::string json(const T& value) {
  std::string out;
  if (auto ec = glz::write<WriteOpts{}>(value, out)) return "null";
  return out;
}

struct ResultWriter {
  std::string operator()(const Snapshot& s) const {
    const State& st = s.state;
    StateView view{kVersion, st.front,   st.apps,  &st.windows,  &st.focused,    &st.screens,
                   {},       &st.config, &st.caps, std::nullopt, st.waits.size()};
    for (const auto& b : st.bindings) view.bindings.push_back(binding_view(b));
    if (st.summon) view.summon = SummonView{st.summon->app.bundle_id, phase_name(st.summon->phase)};
    return json(view);
  }
  std::string operator()(const DoctorReport& d) const {
    return json(DoctorView{kVersion, &d.caps, &d.config, &d.findings});
  }
  std::string operator()(const Failure&) const { return "null"; }
  template <class T>
  std::string operator()(const T& value) const {
    return json(value);
  }
};

std::string result_json(const Response& response) {
  return std::visit(ResultWriter{}, response);
}

// glaze takes extra options as members of a struct derived from glz::opts.
struct PrettyOpts : glz::opts {
  std::uint8_t indentation_width = 2;
};
constexpr PrettyOpts kPretty{{.null_terminated = false}};

}  // namespace wire
using namespace wire;

// True if `text` is exactly one JSON number: -?(0|[1-9][0-9]*)(.[0-9]+)?([eE][+-]?[0-9]+)?
bool json_number(std::string_view text) {
  std::size_t i = 0;
  auto digits = [&] {
    std::size_t start = i;
    while (i < text.size() && text[i] >= '0' && text[i] <= '9') ++i;
    return i > start;
  };
  if (i < text.size() && text[i] == '-') ++i;
  if (i < text.size() && text[i] == '0') {
    ++i;
  } else if (!digits()) {
    return false;
  }
  if (i < text.size() && text[i] == '.') {
    ++i;
    if (!digits()) return false;
  }
  if (i < text.size() && (text[i] == 'e' || text[i] == 'E')) {
    ++i;
    if (i < text.size() && (text[i] == '+' || text[i] == '-')) ++i;
    if (!digits()) return false;
  }
  return i == text.size();
}

// A JSON-RPC id is a string, a number or null. The reply repeats it, so read
// it in full and write it back out rather than echo the client's bytes.
std::optional<std::string> canonical_id(std::string_view raw) {
  glz::generic value;
  if (glz::read<kLenient>(value, raw)) return std::nullopt;
  if (value.is_null()) return std::string("null");
  if (value.is_string()) return json(value.get<std::string>());
  // Numbers pass through as written, so large integers keep every digit, but
  // only once they are known to be one well-formed number.
  if (value.is_number()) {
    std::string_view trimmed = raw;
    while (!trimmed.empty() && std::string_view(" \t\r\n").contains(trimmed.front())) trimmed.remove_prefix(1);
    while (!trimmed.empty() && std::string_view(" \t\r\n").contains(trimmed.back())) trimmed.remove_suffix(1);
    if (json_number(trimmed)) return std::string(trimmed);
  }
  return std::nullopt;
}

std::span<const MethodInfo> methods() {
  return kMethods;
}

std::expected<Command, RequestError> parse_params(std::string_view method, std::string_view params) {
  auto it = readers().find(method);
  // Methods that existed once, so an old config says what to do instead.
  static const std::map<std::string_view, std::string_view> removed = {
      {"mark.set", "marks are Lua now: examples/init.lua has one in four lines"},
      {"mark.jump", "marks are Lua now: examples/init.lua has one in four lines"},
  };
  if (auto gone = removed.find(method); it == readers().end() && gone != removed.end()) {
    return std::unexpected(
        RequestError{"", kMethodNotFound, std::format("'{}' was removed; {}", method, gone->second)});
  }
  if (it == readers().end()) {
    return std::unexpected(
        RequestError{"", kMethodNotFound, std::format("no method '{}'; `ssg help` lists them", method)});
  }
  auto command = it->second(params.empty() ? std::string_view("{}") : params);
  if (command) {
    if (auto problem = validate(*command)) {
      return std::unexpected(RequestError{"", kInvalidParams, std::move(*problem)});
    }
  }
  return command;
}

std::expected<Request, RequestError> parse_request(std::string_view line) {
  Envelope envelope;
  if (auto ec = glz::read<kLenient>(envelope, line)) {
    return std::unexpected(RequestError{"null", kParseError, describe("not a JSON-RPC request", ec, line)});
  }
  std::string id;
  if (!envelope.id.str.empty()) {
    auto canonical = canonical_id(envelope.id.str);
    if (!canonical) {
      return std::unexpected(RequestError{"null", kInvalidRequest, "id must be a string, a number or null"});
    }
    id = std::move(*canonical);
  }
  if (envelope.jsonrpc != "2.0") {
    return std::unexpected(RequestError{id.empty() ? "null" : id, kInvalidRequest, R"(jsonrpc must be "2.0")"});
  }
  auto command = parse_params(envelope.method, envelope.params.str);
  if (!command) {
    command.error().id = id.empty() ? "null" : id;
    return std::unexpected(std::move(command.error()));
  }
  return Request{std::move(id), std::move(*command)};
}

std::string params_json(const Command& command) {
  return std::visit([](const auto& c) { return json(c); }, command);
}

std::string reply_line(std::string_view id, const Response& response) {
  if (auto* failure = std::get_if<Failure>(&response)) {
    return error_line(id, kCommandFailed, failure->message, failure->code);
  }
  // JSON must be UTF-8; a path or name from the system need not be.
  return valid_utf8(std::format(R"({{"jsonrpc":"2.0","id":{},"result":{}}})", id, result_json(response)));
}

std::string error_line(std::string_view id, int code, std::string_view message, std::string_view data_code) {
  std::string data = data_code.empty() ? "" : std::format(R"(,"data":{{"code":{}}})", json(data_code));
  return valid_utf8(std::format(R"({{"jsonrpc":"2.0","id":{},"error":{{"code":{},"message":{}{}}}}})",
                                id.empty() ? "null" : id, code, json(message), data));
}

std::string request_line(std::uint64_t id, std::string_view method, std::string_view params) {
  return std::format(R"({{"jsonrpc":"2.0","id":{},"method":{},"params":{}}})", id, json(method),
                     params.empty() ? "{}" : params);
}

namespace wire {
struct ErrorData {
  std::string code;
};
struct ErrorObject {
  int code = 0;
  std::string message;
  std::optional<ErrorData> data;
};
struct ReplyEnvelope {
  std::string jsonrpc;
  glz::raw_json id;
  std::optional<glz::raw_json> result;
  std::optional<ErrorObject> error;
};
}  // namespace wire
using namespace wire;

std::expected<ClientReply, std::string> parse_reply(std::string_view line) {
  ReplyEnvelope envelope;
  if (auto ec = glz::read<kLenient>(envelope, line)) return std::unexpected(describe("unreadable reply", ec, line));
  ClientReply reply;
  if (envelope.error) {
    reply.code = envelope.error->code;
    reply.message = std::move(envelope.error->message);
    if (envelope.error->data) reply.data_code = std::move(envelope.error->data->code);
    return reply;
  }
  if (!envelope.result) return std::unexpected(std::string("the reply has neither result nor error"));
  reply.ok = true;
  reply.result = std::move(envelope.result->str);
  return reply;
}

std::string pretty(std::string_view json_text) {
  std::string out;
  if (glz::prettify_json<kPretty>(json_text, out)) return std::string(json_text);
  return out;
}

}  // namespace ssg::proto

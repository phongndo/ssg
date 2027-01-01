#include "proto/proto.hpp"

#include "core/plan.hpp"

#ifdef __aarch64__
#include <arm_neon.h>
#endif

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <format>
#include <glaze/glaze.hpp>
#include <map>
#include <utility>
#include <vector>

#include "core/json_write.hpp"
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

constexpr MethodInfo kMethods[] = {
    {"summon", "Bring an app to the front with a window, launching it if needed: app=<bundle id> [launch=false]", "app",
     R"({"app":"md.obsidian"})", "", "launch"},
    {"focus.previous", "Bring back the app that was in front before this one", ""},
    {"window.focus", "Raise a window and bring its app forward: id=<window id>", "id", R"({"id":42})", "id generation"},
    {"window.frame", "Move and resize a window: id=<window id> x= y= w= h=, points from the screen's top left", "id",
     R"({"id":42,"x":0,"y":25,"w":800,"h":600})", "id x y w h generation"},
    {"wait.front", "Wait until an app is in front: app=<bundle id> [timeout_ms=2000]", "app",
     R"({"app":"md.obsidian"})", "timeout_ms"},
    {"ping", "Check that the daemon answers", ""},
    {"state", "Print ssg's state as JSON", ""},
    {"reload", "Load the config again; a failed load keeps the bindings that last loaded", ""},
    {"doctor", "Check permissions, the event tap and the config", ""},
    {"store.set", "Keep a string until ssg stops, for Lua state that survives reloads: key= value= (empty removes)",
     "key", R"({"key":"layout","value":"{}"})"},
    {"apply", "Validate and apply one arrangement, or preview with --plan", "",
     R"({"frames":[{"id":42,"x":0,"y":25,"w":800,"h":600}],"dry_run":true})", "revision", "dry_run"},
    {"subscribe", "Stream changes as NDJSON, optionally selecting channel=all|focus|windows|screens|apps", "channel"},
    {"sync", "Read state after all previously queued reducer work", ""},
    {"explain", "Show placement and eligibility for the focused window or a window ID", "id", R"({"id":42})", "id",
     "focused"},
    {"pause", "Pause hotkeys and window changes until resume or restart", ""},
    {"resume", "Re-enable hotkeys and window changes", ""},
    {"toggle", "Switch between paused and active", ""},
};

struct Envelope {
  std::string jsonrpc;
  // Empty when the request has no id (a notification); "null" for an id of null.
  glz::raw_json_view id{""};
  std::string method;
  glz::raw_json_view params{"{}"};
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

// The two selectors are exclusive. Distinguish an omitted id from an
// explicitly supplied zero, which never denotes the focused window.
struct ExplainParams {
  std::optional<WindowId> id;
  std::optional<bool> focused;
};

std::expected<Command, RequestError> read_explain(std::string_view params) {
  ExplainParams target;
  if (auto ec = glz::read<kStrict>(target, params))
    return std::unexpected(RequestError{"", kInvalidParams, describe("bad parameters", ec, params)});
  if (target.id && *target.id && !target.focused) return Command{Explain{*target.id}};
  if (!target.id && target.focused.value_or(false)) return Command{Explain{0, true}};
  return std::unexpected(RequestError{"", kInvalidParams, "explain needs either a positive window id or focused=true"});
}

Reader find_reader(std::string_view method) noexcept {
  if (method.empty()) return nullptr;
  switch (method[0]) {
    case 'a': return method == "apply" ? &read_params<Apply> : nullptr;
    case 'e': return method == "explain" ? &read_explain : nullptr;
    case 's':
      if (method == "subscribe") return &read_params<Subscribe>;
      if (method == "sync") return &read_params<Sync>;
      if (method == "summon") return &read_params<Summon>;
      if (method == "state") return &read_params<QueryState>;
      if (method == "store.set") return &read_params<StoreSet>;
      return nullptr;
    case 'w':
      if (method == "window.frame") return &read_params<WindowFrame>;
      if (method == "window.focus") return &read_params<WindowFocus>;
      if (method == "wait.front") return &read_params<WaitFront>;
      return nullptr;
    case 'p':
      if (method == "pause") return &read_params<Pause>;
      return method == "ping" ? &read_params<Ping> : nullptr;
    case 'f': return method == "focus.previous" ? &read_params<FocusPrevious> : nullptr;
    case 'r':
      if (method == "resume") return &read_params<Resume>;
      return method == "reload" ? &read_params<Reload> : nullptr;
    case 't': return method == "toggle" ? &read_params<Toggle> : nullptr;
    case 'd': return method == "doctor" ? &read_params<Doctor> : nullptr;
    default: return nullptr;
  }
}

std::optional<std::string> validate(const Command& command) {
  if (auto* c = std::get_if<Subscribe>(&command); c && c->channel != "all" && c->channel != "focus" &&
                                                  c->channel != "windows" && c->channel != "apps" &&
                                                  c->channel != "screens")
    return "unknown subscription channel";
  if (auto* c = std::get_if<Apply>(&command)) {
    if (c->frames.size() > kMaxPlanFrames || (c->frames.empty() && !c->focus))
      return "apply needs 1 to 256 frames or a focus target";
    for (const auto& frame : c->frames)
      if (auto error = validate(Command{frame})) return error;
    if (c->focus && !c->focus->id) return "apply focus needs a window id";
  }
  if (auto* c = std::get_if<Summon>(&command); c && c->app.empty()) {
    return "summon needs app, a bundle id such as md.obsidian";
  }
  if (auto* c = std::get_if<WindowFocus>(&command); c && c->id == 0) return "window.focus needs id, a window id";
  if (auto* c = std::get_if<WindowFrame>(&command)) {
    if (c->id == 0) return "window.frame needs id, a window id";
    for (double v : {c->x, c->y, c->w, c->h}) {
      if (!std::isfinite(v) || std::abs(v) > kMaxFramePoint)
        return "window.frame values must be finite points within 100000";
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

std::string_view phase_name(PendingSummon::Phase phase) {
  switch (phase) {
    case PendingSummon::Phase::Activating: return "activating";
    case PendingSummon::Phase::Reopening: return "reopening";
    case PendingSummon::Phase::Forcing: return "forcing";
    case PendingSummon::Phase::Launching: return "launching";
  }
  return "?";
}

// Direct JSON writers matching ssg's exact wire schema, with zero intermediate
// allocations and NEON/SWAR string escaping.

void write_rect(JsonWriter& w, const Rect& r) {
  w.raw(R"({"x":)");
  w.number(r.x);
  w.raw(R"(,"y":)");
  w.number(r.y);
  w.raw(R"(,"w":)");
  w.number(r.w);
  w.raw(R"(,"h":)");
  w.number(r.h);
  w.ch('}');
}

void write_app_ref(JsonWriter& w, const AppRef& a) {
  w.raw(R"({"bundle_id":)");
  w.string(a.bundle_id);
  w.raw(R"(,"path":)");
  w.string(a.path);
  w.ch('}');
}

void write_running_app(JsonWriter& w, const RunningApp& a) {
  w.raw(R"({"pid":)");
  w.integer(a.pid);
  w.raw(R"(,"app":)");
  write_app_ref(w, a.app);
  w.raw(R"(,"hidden":)");
  w.boolean(a.hidden);
  w.ch('}');
}

void write_window(JsonWriter& w, const State& st, const Window& win, const RunningApp* app) {
  w.raw(R"({"id":)");
  w.integer(win.id);
  w.raw(R"(,"pid":)");
  w.integer(win.pid);
  w.raw(R"(,"title":)");
  w.string(win.title);
  w.raw(R"(,"frame":)");
  write_rect(w, win.frame);
  w.raw(R"(,"standard":)");
  w.boolean(win.standard);
  w.raw(R"(,"minimized":)");
  w.boolean(win.minimized);
  w.raw(R"(,"fullscreen":)");
  w.boolean(win.fullscreen);
  w.raw(R"(,"space":)");
  w.integer(win.space);
  w.lit(R"(,"generation":)");
  w.integer(win.generation);
  w.lit(R"(,"subrole":)");
  w.string(win.subrole);
  // Most AX windows do not expose size bounds.
  if (win.min_w == 0 && win.min_h == 0 && win.max_w == 0 && win.max_h == 0) {
    w.lit(R"(,"min_w":0,"min_h":0,"max_w":0,"max_h":0)");
  } else {
    w.lit(R"(,"min_w":)");
    w.number(win.min_w);
    w.lit(R"(,"min_h":)");
    w.number(win.min_h);
    w.lit(R"(,"max_w":)");
    w.number(win.max_w);
    w.lit(R"(,"max_h":)");
    w.number(win.max_h);
  }
  w.lit(R"(,"hidden":)");
  w.boolean(app && app->hidden);
  if (app) {
    w.lit(R"(,"app":)");
    w.string(app->app.bundle_id);
  }
  w.lit(R"(,"focused":)");
  auto f = st.focused.find(win.pid);
  w.boolean(st.front == win.pid && f != st.focused.end() && f->second == win.id);
  if (auto h = st.homes.find(win.id); h != st.homes.end()) {
    w.lit(R"(,"home":)");
    write_rect(w, h->second);
  }
  w.ch('}');
}

void write_screen(JsonWriter& w, const Screen& s) {
  w.raw(R"({"id":)");
  w.integer(s.id);
  w.raw(R"(,"name":)");
  w.string(s.name);
  w.raw(R"(,"frame":)");
  write_rect(w, s.frame);
  w.raw(R"(,"visible":)");
  write_rect(w, s.visible);
  w.raw(R"(,"space":)");
  w.integer(s.space);
  w.lit(R"(,"uuid":)");
  w.string(s.uuid);
  w.ch('}');
}

void write_config_status(JsonWriter& w, const ConfigStatus& c) {
  w.raw(R"({"path":)");
  w.string(c.path);
  w.raw(R"(,"loaded":)");
  w.boolean(c.loaded);
  w.raw(R"(,"error":)");
  w.string(c.error);
  w.raw(R"(,"bindings":)");
  w.integer(c.bindings);
  w.ch('}');
}

void write_capabilities(JsonWriter& w, const Capabilities& c) {
  w.raw(R"({"accessibility":)");
  w.boolean(c.accessibility);
  w.raw(R"(,"event_tap":)");
  w.boolean(c.event_tap);
  w.lit(R"(,"listen_only":)");
  w.boolean(c.listen_only);
  w.raw(R"(,"secure_input":)");
  w.boolean(c.secure_input);
  w.raw(R"(,"skylight_front":)");
  w.boolean(c.skylight_front);
  w.raw(R"(,"spaces":)");
  w.boolean(c.spaces);
  w.raw(R"(,"under_launchd":)");
  w.boolean(c.under_launchd);
  w.raw(R"(,"permission_owner":)");
  w.string(c.permission_owner);
  w.ch('}');
}

void write_command_params(JsonWriter& w, const Command& command) {
  std::visit(
      [&](const auto& c) {
        using T = std::decay_t<decltype(c)>;
        if constexpr (std::is_same_v<T, Summon>) {
          w.raw(R"({"app":)");
          w.string(c.app);
          w.raw(R"(,"path":)");
          w.string(c.path);
          w.raw(R"(,"launch":)");
          w.boolean(c.launch);
          w.ch('}');
        } else if constexpr (std::is_same_v<T, WindowFocus>) {
          w.raw(R"({"id":)");
          w.integer(c.id);
          if (c.generation) {
            w.lit(R"(,"generation":)");
            w.integer(c.generation);
          }
          w.ch('}');
        } else if constexpr (std::is_same_v<T, WindowFrame>) {
          w.raw(R"({"id":)");
          w.integer(c.id);
          w.raw(R"(,"x":)");
          w.number(c.x);
          w.raw(R"(,"y":)");
          w.number(c.y);
          w.raw(R"(,"w":)");
          w.number(c.w);
          w.raw(R"(,"h":)");
          w.number(c.h);
          if (c.generation) {
            w.lit(R"(,"generation":)");
            w.integer(c.generation);
          }
          w.ch('}');
        } else if constexpr (std::is_same_v<T, WaitFront>) {
          w.raw(R"({"app":)");
          w.string(c.app);
          w.raw(R"(,"timeout_ms":)");
          w.integer(c.timeout_ms);
          w.ch('}');
        } else if constexpr (std::is_same_v<T, Explain>) {
          if (c.focused) {
            w.lit(R"({"focused":true})");
          } else {
            w.lit(R"({"id":)");
            w.integer(c.id);
            w.ch('}');
          }
        } else if constexpr (std::is_same_v<T, Apply> || std::is_same_v<T, Subscribe>) {
          w.raw(glz::write_json(c).value());
        } else if constexpr (std::is_same_v<T, StoreSet>) {
          w.raw(R"({"key":)");
          w.string(c.key);
          w.raw(R"(,"value":)");
          w.string(c.value);
          w.ch('}');
        } else {
          w.raw("{}");
        }
      },
      command);
}

void write_response_result(JsonWriter& w, const Response& response) {
  std::visit(
      [&](const auto& r) {
        using T = std::decay_t<decltype(r)>;
        if constexpr (std::is_same_v<T, Pong>) {
          w.raw(R"({"version":)");
          w.string(r.version);
          w.ch('}');
        } else if constexpr (std::is_same_v<T, Summoned>) {
          w.raw(R"({"app":)");
          w.string(r.app);
          w.raw(R"(,"pid":)");
          w.integer(r.pid);
          w.raw(R"(,"via":)");
          w.string(r.via);
          w.raw(R"(,"latency_ms":)");
          w.number(r.latency_ms);
          w.ch('}');
        } else if constexpr (std::is_same_v<T, Fronted>) {
          w.raw(R"({"app":)");
          w.string(r.app);
          w.raw(R"(,"pid":)");
          w.integer(r.pid);
          w.raw(R"(,"latency_ms":)");
          w.number(r.latency_ms);
          w.ch('}');
        } else if constexpr (std::is_same_v<T, Framed>) {
          w.raw(R"({"id":)");
          w.integer(r.id);
          w.raw(R"(,"frame":)");
          write_rect(w, r.frame);
          w.raw(R"(,"via":)");
          w.string(r.via);
          w.raw(R"(,"latency_ms":)");
          w.number(r.latency_ms);
          w.ch('}');
        } else if constexpr (std::is_same_v<T, Reloaded>) {
          w.raw(R"({"bindings":)");
          w.integer(r.bindings);
          w.ch('}');
        } else if constexpr (std::is_same_v<T, Stored>) {
          w.raw(R"({"key":)");
          w.string(r.key);
          w.ch('}');
        } else if constexpr (std::is_same_v<T, Applied>) {
          w.raw(glz::write_json(r).value());
        } else if constexpr (std::is_same_v<T, PauseStatus>) {
          w.lit(R"({"paused":)");
          w.boolean(r.paused);
          w.ch('}');
        } else if constexpr (std::is_same_v<T, DoctorReport>) {
          w.raw(R"({"version":)");
          w.string(kVersion);
          w.lit(R"(,"paused":)");
          w.boolean(r.paused);
          w.raw(R"(,"caps":)");
          write_capabilities(w, r.caps);
          w.raw(R"(,"config":)");
          write_config_status(w, r.config);
          w.raw(R"(,"findings":[)");
          for (std::size_t i = 0; i < r.findings.size(); ++i) {
            if (i > 0) w.ch(',');
            w.string(r.findings[i]);
          }
          w.raw("]}");
        } else {
          w.raw("null");
        }
      },
      response);
}

void write_state(JsonWriter& w, const State& st) {
  w.raw(R"({"version":)");
  w.string(kVersion);
  w.lit(R"(,"paused":)");
  w.boolean(st.paused);
  w.lit(R"(,"revision":)");
  w.integer(layout_revision(st));
  if (st.front) {
    w.raw(R"(,"front":)");
    w.integer(*st.front);
  }
  w.raw(R"(,"apps":[)");
  for (std::size_t i = 0; i < st.apps.size(); ++i) {
    if (i > 0) w.ch(',');
    write_running_app(w, st.apps[i]);
  }
  w.raw(R"(],"windows":[)");
  const RunningApp* owner = nullptr;
  for (std::size_t i = 0; i < st.windows.size(); ++i) {
    if (i > 0) w.ch(',');
    const auto& win = st.windows[i];
    if (i == 0 || win.pid != st.windows[i - 1].pid) {
      auto app = std::ranges::find(st.apps, win.pid, &RunningApp::pid);
      owner = app != st.apps.end() ? &*app : nullptr;
    }
    write_window(w, st, win, owner);
  }
  w.raw(R"(],"focused":{)");
  bool first_f = true;
  for (auto [pid, wid] : st.focused) {
    if (!first_f) w.ch(',');
    first_f = false;
    w.ch('"');
    w.integer(pid);
    w.raw(R"(":)");
    w.integer(wid);
  }
  w.raw(R"(},"screens":[)");
  for (std::size_t i = 0; i < st.screens.size(); ++i) {
    if (i > 0) w.ch(',');
    write_screen(w, st.screens[i]);
  }
  w.raw(R"(],"bindings":[)");
  for (std::size_t i = 0; i < st.bindings.size(); ++i) {
    if (i > 0) w.ch(',');
    const Binding& b = st.bindings[i];
    w.raw(R"({"chord":)");
    char chord_buf[32];
    w.ascii_string(format_chord_into(b.chord, chord_buf));
    if (const auto* cmd = std::get_if<Command>(&b.action)) {
      w.raw(R"(,"method":)");
      w.ascii_string(method_name(*cmd));
      w.raw(R"(,"params":)");
      write_command_params(w, *cmd);
    } else {
      w.raw(R"(,"method":"lua","params":null)");
    }
    w.raw(R"(,"source":)");
    w.string(b.source);
    w.ch('}');
  }
  w.raw(R"(],"config":)");
  write_config_status(w, st.config);
  w.raw(R"(,"caps":)");
  write_capabilities(w, st.caps);
  if (st.summon) {
    w.raw(R"(,"summon":{"app":)");
    w.string(st.summon->app.bundle_id);
    w.raw(R"(,"phase":)");
    w.string(phase_name(st.summon->phase));
    w.ch('}');
  }
  w.raw(R"(,"waits":)");
  w.integer(st.waits.size());
  w.ch('}');
}

// glaze takes extra options as members of a struct derived from glz::opts.
struct PrettyOpts : glz::opts {
  std::uint8_t indentation_width = 2;
};
constexpr PrettyOpts kPretty{{.null_terminated = false}};

// ---------------------------------------------------------------------------
// Fast strict RFC-8259 JSON value scanner for parse_reply / parse_request.
// Always stays strictly inside [p, end). Returns nullptr on any syntax error
// or deep nesting so callers fall back to glaze for diagnostics.

inline const char* skip_ws(const char* p, const char* end) noexcept {
  while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
  return p;
}

inline const char* skip_ws_fast(const char* p, const char* end) noexcept {
  if (p < end && static_cast<unsigned char>(*p) <= ' ') [[unlikely]]
    return skip_ws(p, end);
  return p;
}

inline bool is_hex(char c) noexcept {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// 1 for bytes that can appear unescaped inside a JSON string (>= 0x20, not '"' or '\\').
constexpr std::array<std::uint8_t, 256> kSafeStrChar = [] {
  std::array<std::uint8_t, 256> t{};
  for (int i = 0x20; i < 256; ++i) t[static_cast<std::size_t>(i)] = 1;
  t[static_cast<unsigned char>('"')] = 0;
  t[static_cast<unsigned char>('\\')] = 0;
  return t;
}();

inline const char* skip_json_string(const char* p, const char* end) noexcept {
  if (p >= end || *p != '"') return nullptr;
  ++p;
  // Unrolled scalar prefix skips short keys ("id", "x", "pid", "frame", ...)
  // without NEON vector setup overhead.
  if (p < end && kSafeStrChar[static_cast<unsigned char>(*p)]) ++p;
  if (p < end && kSafeStrChar[static_cast<unsigned char>(*p)]) ++p;
  if (p < end && kSafeStrChar[static_cast<unsigned char>(*p)]) ++p;
  if (p < end && kSafeStrChar[static_cast<unsigned char>(*p)]) ++p;
  if (p < end && *p == '"') return p + 1;
  while (p < end) {
#ifdef __aarch64__
    if (end - p >= 16) {
      const uint8x16_t v20 = vdupq_n_u8(0x20);
      const uint8x16_t vquot = vdupq_n_u8('"');
      const uint8x16_t vbs = vdupq_n_u8('\\');
      while (p + 16 <= end) {
        uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p));
        uint8x16_t bad = vorrq_u8(vcltq_u8(v, v20), vorrq_u8(vceqq_u8(v, vquot), vceqq_u8(v, vbs)));
        if (vmaxvq_u8(bad) != 0) break;
        p += 16;
      }
    }
#endif
    while (p < end && kSafeStrChar[static_cast<unsigned char>(*p)]) ++p;
    if (p >= end) return nullptr;
    unsigned char c = static_cast<unsigned char>(*p);
    if (c == '"') return p + 1;
    if (c == '\\') {
      ++p;
      if (p >= end) return nullptr;
      switch (*p) {
        case '"':
        case '\\':
        case '/':
        case 'b':
        case 'f':
        case 'n':
        case 'r':
        case 't': ++p; break;
        case 'u':
          if (p + 5 > end || !is_hex(p[1]) || !is_hex(p[2]) || !is_hex(p[3]) || !is_hex(p[4])) return nullptr;
          p += 5;
          break;
        default: return nullptr;
      }
      continue;
    }
    return nullptr;  // unescaped control char < 0x20
  }
  return nullptr;
}

inline const char* skip_json_number(const char* p, const char* end) noexcept {
  if (p < end && *p == '-') ++p;
  if (p >= end) return nullptr;
  if (*p == '0') {
    ++p;
  } else if (static_cast<unsigned>(*p - '1') <= 8u) {
    ++p;
    while (p < end && static_cast<unsigned>(*p - '0') <= 9u) ++p;
  } else {
    return nullptr;
  }
  if (p < end && *p == '.') {
    ++p;
    if (p >= end || static_cast<unsigned>(*p - '0') > 9u) return nullptr;
    while (p < end && static_cast<unsigned>(*p - '0') <= 9u) ++p;
  }
  if (p < end && (*p == 'e' || *p == 'E')) {
    ++p;
    if (p < end && (*p == '+' || *p == '-')) ++p;
    if (p >= end || static_cast<unsigned>(*p - '0') > 9u) return nullptr;
    while (p < end && static_cast<unsigned>(*p - '0') <= 9u) ++p;
  }
  return p;
}

#ifdef __aarch64__
inline std::uint64_t neon_movemask_bulk(uint8x16_t p0, uint8x16_t p1, uint8x16_t p2, uint8x16_t p3) noexcept {
  const uint8x16_t bit_mask = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
                               0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80};
  uint8x16_t t0 = vandq_u8(p0, bit_mask);
  uint8x16_t t1 = vandq_u8(p1, bit_mask);
  uint8x16_t t2 = vandq_u8(p2, bit_mask);
  uint8x16_t t3 = vandq_u8(p3, bit_mask);
  uint8x16_t sum0 = vpaddq_u8(t0, t1);
  uint8x16_t sum1 = vpaddq_u8(t2, t3);
  sum0 = vpaddq_u8(sum0, sum1);
  sum0 = vpaddq_u8(sum0, sum0);
  return vgetq_lane_u64(vreinterpretq_u64_u8(sum0), 0);
}

inline std::uint64_t escaped_mask64(std::uint64_t backslash, std::uint64_t& carry) noexcept {
  if (backslash == 0) {
    std::uint64_t escaped = carry;
    carry = 0;
    return escaped;
  }
  backslash &= ~carry;
  std::uint64_t follows = (backslash << 1) | carry;
  constexpr std::uint64_t kEvenBits = 0x5555555555555555ULL;
  std::uint64_t odd_starts = backslash & ~kEvenBits & ~follows;
  std::uint64_t even_seq = odd_starts + backslash;
  carry = static_cast<std::uint64_t>(even_seq < odd_starts);
  return (kEvenBits ^ (even_seq << 1)) & follows;
}

inline std::uint64_t prefix_xor64(std::uint64_t m) noexcept {
  m ^= m << 1;
  m ^= m << 2;
  m ^= m << 4;
  m ^= m << 8;
  m ^= m << 16;
  m ^= m << 32;
  return m;
}
#endif

// 64-byte SIMDJSON-style balanced delimiter skipper (handles multi-byte UTF-8
// at full SIMD speed without bailing out on non-ASCII titles, and stays
// strictly inside [p, end)).
template <char Open, char Close>
const char* skip_until_closed(const char* p, const char* end) noexcept {
  if (p >= end || *p != Open) return nullptr;
  ++p;
  std::size_t depth = 1;
  bool in_string = false;
  bool escaped = false;

#ifdef __aarch64__
  if (end - p >= 64) {
    const uint8x16_t v_open = vdupq_n_u8(static_cast<std::uint8_t>(Open));
    const uint8x16_t v_close = vdupq_n_u8(static_cast<std::uint8_t>(Close));
    const uint8x16_t v_quot = vdupq_n_u8('"');
    const uint8x16_t v_bs = vdupq_n_u8('\\');
    std::uint64_t escape_carry = 0;
    std::uint64_t in_string_carry = 0;

    while (end - p >= 64) {
      const auto* up = reinterpret_cast<const std::uint8_t*>(p);
      uint8x16_t d0 = vld1q_u8(up);
      uint8x16_t d1 = vld1q_u8(up + 16);
      uint8x16_t d2 = vld1q_u8(up + 32);
      uint8x16_t d3 = vld1q_u8(up + 48);

      std::uint64_t quote_m =
          neon_movemask_bulk(vceqq_u8(d0, v_quot), vceqq_u8(d1, v_quot), vceqq_u8(d2, v_quot), vceqq_u8(d3, v_quot));
      std::uint64_t bs_m =
          neon_movemask_bulk(vceqq_u8(d0, v_bs), vceqq_u8(d1, v_bs), vceqq_u8(d2, v_bs), vceqq_u8(d3, v_bs));
      std::uint64_t open_m =
          neon_movemask_bulk(vceqq_u8(d0, v_open), vceqq_u8(d1, v_open), vceqq_u8(d2, v_open), vceqq_u8(d3, v_open));
      std::uint64_t close_m = neon_movemask_bulk(vceqq_u8(d0, v_close), vceqq_u8(d1, v_close), vceqq_u8(d2, v_close),
                                                 vceqq_u8(d3, v_close));

      std::uint64_t esc = escaped_mask64(bs_m, escape_carry);
      std::uint64_t unesc_quote = quote_m & ~esc;
      std::uint64_t str_m = prefix_xor64(unesc_quote) ^ in_string_carry;
      // Stray backslash outside a string: bail to glaze fallback for exact error handling.
      if ((bs_m & ~str_m) != 0) [[unlikely]]
        return nullptr;

      in_string_carry = static_cast<std::uint64_t>(static_cast<std::int64_t>(str_m) >> 63);
      std::uint64_t opens = open_m & ~str_m;
      std::uint64_t closes = close_m & ~str_m;
      auto nclose = static_cast<std::size_t>(std::popcount(closes));
      if (depth > nclose) {
        depth += static_cast<std::size_t>(std::popcount(opens)) - nclose;
        p += 64;
        continue;
      }
      std::uint64_t brackets = opens | closes;
      while (brackets != 0) {
        int bit = std::countr_zero(brackets);
        brackets &= brackets - 1;
        if ((closes >> bit) & 1u) {
          if (--depth == 0) return p + bit + 1;
        } else {
          ++depth;
        }
      }
      p += 64;
    }
    in_string = (in_string_carry != 0);
    escaped = (escape_carry != 0);
  }
#endif

  while (p < end) {
    char c = *p++;
    if (in_string) {
      if (escaped) {
        escaped = false;
      } else if (c == '\\') {
        escaped = true;
      } else if (c == '"') {
        in_string = false;
      }
    } else if (c == '"') {
      in_string = true;
    } else if (c == Open) {
      ++depth;
    } else if (c == Close) {
      if (--depth == 0) return p;
    } else if (c == '\\') {
      return nullptr;
    }
  }
  return nullptr;
}

// Fast top-level JSON value skipper (uses NEON skip_until_closed for objects
// and arrays, exact validation for scalars).
inline const char* skip_json_value(const char* p, const char* end) noexcept {
  p = skip_ws_fast(p, end);
  if (p >= end) return nullptr;
  switch (*p) {
    case '{': return skip_until_closed<'{', '}'>(p, end);
    case '[': return skip_until_closed<'[', ']'>(p, end);
    case '"': return skip_json_string(p, end);
    case 't': return (end - p >= 4 && std::memcmp(p, "true", 4) == 0) ? p + 4 : nullptr;
    case 'f': return (end - p >= 5 && std::memcmp(p, "false", 5) == 0) ? p + 5 : nullptr;
    case 'n': return (end - p >= 4 && std::memcmp(p, "null", 4) == 0) ? p + 4 : nullptr;
    default: return skip_json_number(p, end);
  }
}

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
  glz::raw_json_view id;
  std::optional<glz::raw_json_view> result;
  std::optional<ErrorObject> error;
};

}  // namespace wire
using namespace wire;

void write_state_window(JsonWriter& w, const State& st, const Window& win, const RunningApp* owner) {
  wire::write_window(w, st, win, owner);
}

std::string state_window_json(const State& st, const Window& win) {
  JsonWriter w;
  auto app = std::ranges::find(st.apps, win.pid, &RunningApp::pid);
  write_state_window(w, st, win, app != st.apps.end() ? &*app : nullptr);
  const bool invalid = w.has_invalid_utf8();
  auto result = w.take();
  if (invalid) ensure_valid_utf8(result);
  return result;
}

// True if `text` is exactly one JSON number: -?(0|[1-9][0-9]*)(.[0-9]+)?([eE][+-]?[0-9]+)?
bool json_number(std::string_view text) {
  return skip_json_number(text.data(), text.data() + text.size()) == text.data() + text.size();
}

// A JSON-RPC id is a string, a number or null. The reply repeats it, so read
// it in full and write it back out rather than echo the client's bytes.
std::optional<std::string> canonical_id(std::string_view raw) {
  auto is_ws = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
  while (!raw.empty() && is_ws(raw.front())) raw.remove_prefix(1);
  while (!raw.empty() && is_ws(raw.back())) raw.remove_suffix(1);
  if (raw.empty()) return std::nullopt;
  if (raw == "null") return std::string("null");
  if (raw.front() == '-' || (raw.front() >= '0' && raw.front() <= '9')) {
    if (json_number(raw)) return std::string(raw);
    return std::nullopt;
  }
  if (raw.front() == '"' && raw.size() >= 2 && raw.back() == '"') {
    bool simple = true;
    for (std::size_t i = 1; i + 1 < raw.size(); ++i) {
      unsigned char c = static_cast<unsigned char>(raw[i]);
      if (c < 0x20 || c > 0x7E || c == '"' || c == '\\') {
        simple = false;
        break;
      }
    }
    if (simple) return std::string(raw);
    std::string decoded;
    // Reject an invalid id instead of conflating it with a different
    // request whose valid id already contains a replacement character.
    if (glz::read<kLenient>(decoded, raw) || !is_valid_utf8(decoded)) return std::nullopt;
    JsonWriter w(decoded.size() + 8);
    w.string(decoded);
    return w.take();
  }
  return std::nullopt;
}

std::span<const MethodInfo> methods() {
  return kMethods;
}

// Fast direct parameter parser for common valid JSON objects; returns
// std::nullopt on any escape, fractional float, unknown key or syntax error so
// callers fall back to glaze kStrict with identical error messages.
struct FastParamReader {
  const char* p;
  const char* end;

  void ws() noexcept {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
  }

  bool ch(char c) noexcept {
    ws();
    if (p >= end || *p != c) return false;
    ++p;
    return true;
  }

  bool plain_string(std::string_view& out) noexcept {
    ws();
    if (p >= end || *p != '"') return false;
    ++p;
    const char* start = p;
#ifdef __aarch64__
    if (end - p >= 16) {
      const uint8x16_t v20 = vdupq_n_u8(0x20);
      const uint8x16_t vquot = vdupq_n_u8('"');
      const uint8x16_t vbs = vdupq_n_u8('\\');
      while (p + 16 <= end) {
        uint8x16_t v = vld1q_u8(reinterpret_cast<const std::uint8_t*>(p));
        uint8x16_t bad = vorrq_u8(vcltq_u8(v, v20), vorrq_u8(vceqq_u8(v, vquot), vceqq_u8(v, vbs)));
        if (vmaxvq_u8(bad) != 0) break;
        p += 16;
      }
    }
#endif
    while (p < end) {
      unsigned char c = static_cast<unsigned char>(*p);
      if (c == '"') {
        out = std::string_view(start, static_cast<std::size_t>(p - start));
        ++p;
        return true;
      }
      if (c < 0x20 || c == '\\') return false;
      ++p;
    }
    return false;
  }

  template <class Int>
  bool integer(Int& out) noexcept {
    ws();
    const char* d = p;
    if constexpr (std::is_signed_v<Int>) {
      if (d < end && *d == '-') ++d;
    }
    if (d < end && *d == '0' && d + 1 < end && static_cast<unsigned>(d[1] - '0') <= 9u) return false;
    auto [ptr, ec] = std::from_chars(p, end, out);
    if (ec != std::errc{} || ptr == p) return false;
    p = ptr;
    return true;
  }

  bool decimal_double(double& out) noexcept {
    ws();
    const char* q = p;
    bool neg = false;
    if (q < end && *q == '-') {
      neg = true;
      ++q;
    }
    if (q >= end || static_cast<unsigned>(*q - '0') > 9u) return false;
    if (*q == '0' && q + 1 < end && static_cast<unsigned>(q[1] - '0') <= 9u) return false;
    std::uint64_t mantissa = 0;
    int digits = 0;
    while (q < end && static_cast<unsigned>(*q - '0') <= 9u) {
      if (digits >= 15) return false;
      mantissa = mantissa * 10 + static_cast<std::uint64_t>(*q - '0');
      ++digits;
      ++q;
    }
    int frac = 0;
    if (q < end && *q == '.') {
      ++q;
      if (q >= end || static_cast<unsigned>(*q - '0') > 9u) return false;
      while (q < end && static_cast<unsigned>(*q - '0') <= 9u) {
        if (digits >= 15) return false;
        mantissa = mantissa * 10 + static_cast<std::uint64_t>(*q - '0');
        ++digits;
        ++frac;
        ++q;
      }
    }
    if (q < end && (*q == 'e' || *q == 'E')) return false;
    static constexpr double kPow10[16] = {
        1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15,
    };
    double val = (frac == 0) ? static_cast<double>(mantissa) : (static_cast<double>(mantissa) / kPow10[frac]);
    out = neg ? -val : val;
    p = q;
    return true;
  }

  bool boolean(bool& out) noexcept {
    ws();
    if (end - p >= 4 && std::memcmp(p, "true", 4) == 0) {
      out = true;
      p += 4;
      return true;
    }
    if (end - p >= 5 && std::memcmp(p, "false", 5) == 0) {
      out = false;
      p += 5;
      return true;
    }
    return false;
  }

  bool at_end() noexcept {
    ws();
    return p == end;
  }
};

std::optional<Command> try_parse_params_fast(std::string_view method, std::string_view params) {
  FastParamReader r{params.data(), params.data() + params.size()};
  if (!r.ch('{')) return std::nullopt;
  if (method == "ping" || method == "focus.previous" || method == "state" || method == "sync" || method == "reload" ||
      method == "doctor" || method == "pause" || method == "resume" || method == "toggle") {
    if (!r.ch('}') || !r.at_end()) return std::nullopt;
    if (method == "ping") return Command{Ping{}};
    if (method == "focus.previous") return Command{FocusPrevious{}};
    if (method == "state") return Command{QueryState{}};
    if (method == "sync") return Command{Sync{}};
    if (method == "reload") return Command{Reload{}};
    if (method == "pause") return Command{Pause{}};
    if (method == "resume") return Command{Resume{}};
    if (method == "toggle") return Command{Toggle{}};
    return Command{Doctor{}};
  }
  if (method == "window.frame") {
    WindowFrame c;
    if (!r.ch('}')) {
      while (true) {
        std::string_view k;
        if (!r.plain_string(k) || !r.ch(':')) return std::nullopt;
        if (k == "id") {
          if (!r.integer(c.id)) return std::nullopt;
        } else if (k == "generation") {
          if (!r.integer(c.generation)) return std::nullopt;
        } else if (k == "x") {
          if (!r.decimal_double(c.x)) return std::nullopt;
        } else if (k == "y") {
          if (!r.decimal_double(c.y)) return std::nullopt;
        } else if (k == "w") {
          if (!r.decimal_double(c.w)) return std::nullopt;
        } else if (k == "h") {
          if (!r.decimal_double(c.h)) return std::nullopt;
        } else {
          return std::nullopt;
        }
        if (r.ch('}')) break;
        if (!r.ch(',')) return std::nullopt;
      }
    }
    if (!r.at_end()) return std::nullopt;
    return Command{c};
  }
  if (method == "window.focus") {
    WindowFocus c;
    if (!r.ch('}')) {
      while (true) {
        std::string_view k;
        if (!r.plain_string(k) || !r.ch(':')) return std::nullopt;
        if (k == "id") {
          if (!r.integer(c.id)) return std::nullopt;
        } else if (k == "generation") {
          if (!r.integer(c.generation)) return std::nullopt;
        } else {
          return std::nullopt;
        }
        if (r.ch('}')) break;
        if (!r.ch(',')) return std::nullopt;
      }
    }
    if (!r.at_end()) return std::nullopt;
    return Command{c};
  }
  if (method == "summon") {
    Summon c;
    if (!r.ch('}')) {
      while (true) {
        std::string_view k;
        if (!r.plain_string(k) || !r.ch(':')) return std::nullopt;
        std::string_view sv;
        if (k == "app") {
          if (!r.plain_string(sv)) return std::nullopt;
          c.app.assign(sv);
        } else if (k == "path") {
          if (!r.plain_string(sv)) return std::nullopt;
          c.path.assign(sv);
        } else if (k == "launch") {
          if (!r.boolean(c.launch)) return std::nullopt;
        } else {
          return std::nullopt;
        }
        if (r.ch('}')) break;
        if (!r.ch(',')) return std::nullopt;
      }
    }
    if (!r.at_end()) return std::nullopt;
    return Command{std::move(c)};
  }
  if (method == "store.set") {
    StoreSet c;
    if (!r.ch('}')) {
      while (true) {
        std::string_view k;
        if (!r.plain_string(k) || !r.ch(':')) return std::nullopt;
        std::string_view sv;
        if (k == "key") {
          if (!r.plain_string(sv)) return std::nullopt;
          c.key.assign(sv);
        } else if (k == "value") {
          if (!r.plain_string(sv)) return std::nullopt;
          c.value.assign(sv);
        } else {
          return std::nullopt;
        }
        if (r.ch('}')) break;
        if (!r.ch(',')) return std::nullopt;
      }
    }
    if (!r.at_end()) return std::nullopt;
    return Command{std::move(c)};
  }
  if (method == "wait.front") {
    WaitFront c;
    if (!r.ch('}')) {
      while (true) {
        std::string_view k;
        if (!r.plain_string(k) || !r.ch(':')) return std::nullopt;
        std::string_view sv;
        if (k == "app") {
          if (!r.plain_string(sv)) return std::nullopt;
          c.app.assign(sv);
        } else if (k == "timeout_ms") {
          if (!r.integer(c.timeout_ms)) return std::nullopt;
        } else {
          return std::nullopt;
        }
        if (r.ch('}')) break;
        if (!r.ch(',')) return std::nullopt;
      }
    }
    if (!r.at_end()) return std::nullopt;
    return Command{std::move(c)};
  }
  return std::nullopt;
}

std::expected<Command, RequestError> parse_params(std::string_view method, std::string_view params) {
  std::string_view body = params.empty() ? std::string_view("{}") : params;
  if (auto fast = try_parse_params_fast(method, body)) {
    if (auto problem = validate(*fast)) {
      return std::unexpected(RequestError{"", kInvalidParams, std::move(*problem)});
    }
    return std::move(*fast);
  }
  Reader reader = find_reader(method);
  if (!reader) {
    // Methods that existed once, so an old config says what to do instead.
    if (method == "mark.set" || method == "mark.jump") {
      return std::unexpected(RequestError{
          "", kMethodNotFound,
          std::format("'{}' was removed; marks are Lua now: examples/init.lua has one in four lines", method)});
    }
    return std::unexpected(
        RequestError{"", kMethodNotFound, std::format("no method '{}'; `ssg help` lists them", method)});
  }
  auto command = reader(body);
  if (command) {
    if (auto problem = validate(*command)) {
      return std::unexpected(RequestError{"", kInvalidParams, std::move(*problem)});
    }
  }
  return command;
}

std::expected<Request, RequestError> parse_request(std::string_view line) {
  // Fast single-pass envelope scanner for well-formed JSON-RPC requests;
  // falls back to glaze on escapes in keys/method/jsonrpc or syntax errors.
  const char* p = skip_ws(line.data(), line.data() + line.size());
  const char* end = line.data() + line.size();
  if (p < end && *p == '{') {
    std::string_view jsonrpc_v;
    std::string_view id_v;
    std::string_view method_v;
    std::string_view params_v = "{}";
    bool fast_ok = true;
    ++p;
    p = skip_ws(p, end);
    if (p < end && *p != '}') {
      while (true) {
        if (p >= end || *p != '"') {
          fast_ok = false;
          break;
        }
        const char* ks = p + 1;
        const char* ke = skip_json_string(p, end);
        if (!ke) {
          fast_ok = false;
          break;
        }
        std::string_view key(ks, static_cast<std::size_t>(ke - 1 - ks));
        if (key.find('\\') != std::string_view::npos) {
          fast_ok = false;
          break;
        }
        p = skip_ws(ke, end);
        if (p >= end || *p != ':') {
          fast_ok = false;
          break;
        }
        const char* vs = skip_ws(p + 1, end);
        const char* ve = skip_json_value(vs, end);
        if (!ve) {
          fast_ok = false;
          break;
        }
        std::string_view val(vs, static_cast<std::size_t>(ve - vs));
        if (key == "jsonrpc") {
          if (val.size() < 2 || val.front() != '"' || val.find('\\') != std::string_view::npos) {
            fast_ok = false;
            break;
          }
          jsonrpc_v = val.substr(1, val.size() - 2);
        } else if (key == "id") {
          id_v = val;
        } else if (key == "method") {
          if (val.size() < 2 || val.front() != '"' || val.find('\\') != std::string_view::npos) {
            fast_ok = false;
            break;
          }
          method_v = val.substr(1, val.size() - 2);
        } else if (key == "params") {
          if (val == "null") {
            fast_ok = false;
            break;
          }
          params_v = val;
        }
        p = skip_ws(ve, end);
        if (p >= end) {
          fast_ok = false;
          break;
        }
        if (*p == '}') {
          p = skip_ws(p + 1, end);
          if (p != end) fast_ok = false;
          break;
        }
        if (*p != ',') {
          fast_ok = false;
          break;
        }
        p = skip_ws(p + 1, end);
      }
    } else if (p < end && *p == '}') {
      p = skip_ws(p + 1, end);
      if (p != end) fast_ok = false;
    } else {
      fast_ok = false;
    }

    if (fast_ok) {
      std::string id;
      if (!id_v.empty()) {
        auto canonical = canonical_id(id_v);
        if (!canonical) {
          return std::unexpected(RequestError{"null", kInvalidRequest, "id must be a string, a number or null"});
        }
        id = std::move(*canonical);
      }
      if (jsonrpc_v != "2.0") {
        return std::unexpected(RequestError{id.empty() ? "null" : id, kInvalidRequest, R"(jsonrpc must be "2.0")"});
      }
      auto command = parse_params(method_v, params_v);
      if (!command) {
        command.error().id = id.empty() ? "null" : id;
        return std::unexpected(std::move(command.error()));
      }
      return Request{std::move(id), std::move(*command)};
    }
  }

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
  JsonWriter w(64);
  write_command_params(w, command);
  return w.take();
}

namespace {

std::string result_line(std::string_view id, std::size_t hint, auto write_result) {
  JsonWriter w(hint);
  w.raw(R"({"jsonrpc":"2.0","id":)");
  w.raw_checked(id);
  w.raw(R"(,"result":)");
  write_result(w);
  w.ch('}');
  // JSON must be UTF-8; a path or name from the system need not be.
  bool fix = w.has_invalid_utf8();
  std::string out = w.take();
  if (fix) [[unlikely]]
    ensure_valid_utf8(out);
  return out;
}

}  // namespace

std::string reply_line(std::string_view id, const Response& response) {
  if (auto* failure = std::get_if<Failure>(&response)) {
    return error_line(id, kCommandFailed, failure->message, failure->code);
  }
  return result_line(id, 128, [&](JsonWriter& w) { write_response_result(w, response); });
}

std::string state_line(std::string_view id, const State& st) {
  std::size_t hint = 512 + st.apps.size() * 96 + st.windows.size() * 400 + st.bindings.size() * 96;
  return result_line(id, hint, [&](JsonWriter& w) { write_state(w, st); });
}

std::string explain_line(std::string_view id, std::string_view window, std::string_view policy) {
  return result_line(id, 64 + id.size() + window.size() + policy.size(), [&](JsonWriter& w) {
    w.raw(R"({"window":)");
    w.raw_checked(window);
    w.raw(R"(,"policy":)");
    w.raw_checked(policy);
    w.ch('}');
  });
}

std::string error_line(std::string_view id, int code, std::string_view message, std::string_view data_code) {
  JsonWriter w(96 + id.size() + message.size() + data_code.size());
  w.raw(R"({"jsonrpc":"2.0","id":)");
  w.raw_checked(id.empty() ? "null" : id);
  w.raw(R"(,"error":{"code":)");
  w.integer(code);
  w.raw(R"(,"message":)");
  w.string(message);
  if (!data_code.empty()) {
    w.raw(R"(,"data":{"code":)");
    w.string(data_code);
    w.ch('}');
  }
  w.raw("}}");
  bool fix = w.has_invalid_utf8();
  std::string out = w.take();
  if (fix) [[unlikely]]
    ensure_valid_utf8(out);
  return out;
}

std::string request_line(std::uint64_t id, std::string_view method, std::string_view params) {
  std::string_view p = params.empty() ? std::string_view("{}") : params;
  JsonWriter w(48 + method.size() + p.size());
  w.raw(R"({"jsonrpc":"2.0","id":)");
  w.integer(id);
  w.raw(R"(,"method":)");
  w.string(method);
  w.raw(R"(,"params":)");
  w.raw(p);
  w.ch('}');
  return w.take();
}

std::expected<ClientReply, std::string> parse_reply(std::string_view line) {
  // Fast single-pass NEON-accelerated parser for successful result replies;
  // falls back to glaze for errors, escapes in keys, or malformed JSON.
  const char* p = skip_ws(line.data(), line.data() + line.size());
  const char* end = line.data() + line.size();
  if (p < end && *p == '{') {
    std::optional<std::string_view> result_v;
    bool saw_error = false;
    int err_code = 0;
    std::string_view err_msg;
    std::string_view err_data_code;
    bool fast_ok = true;
    ++p;
    p = skip_ws(p, end);
    if (p < end && *p != '}') {
      while (true) {
        if (p >= end || *p != '"') {
          fast_ok = false;
          break;
        }
        const char* ks = p + 1;
        const char* ke = skip_json_string(p, end);
        if (!ke) {
          fast_ok = false;
          break;
        }
        std::string_view key(ks, static_cast<std::size_t>(ke - 1 - ks));
        if (key.find('\\') != std::string_view::npos) {
          fast_ok = false;
          break;
        }
        p = skip_ws(ke, end);
        if (p >= end || *p != ':') {
          fast_ok = false;
          break;
        }
        const char* vs = skip_ws(p + 1, end);
        const char* ve = nullptr;
        if (key == "error") {
          FastParamReader er{vs, end};
          if (!er.ch('{')) {
            fast_ok = false;
            break;
          }
          saw_error = true;
          err_code = 0;
          err_msg = {};
          err_data_code = {};
          if (!er.ch('}')) {
            while (true) {
              std::string_view ek;
              if (!er.plain_string(ek) || !er.ch(':')) {
                fast_ok = false;
                break;
              }
              if (ek == "code") {
                if (!er.integer(err_code)) {
                  fast_ok = false;
                  break;
                }
              } else if (ek == "message") {
                if (!er.plain_string(err_msg)) {
                  fast_ok = false;
                  break;
                }
              } else if (ek == "data") {
                if (!er.ch('{')) {
                  fast_ok = false;
                  break;
                }
                if (!er.ch('}')) {
                  while (true) {
                    std::string_view dk;
                    if (!er.plain_string(dk) || !er.ch(':') || dk != "code" || !er.plain_string(err_data_code)) {
                      fast_ok = false;
                      break;
                    }
                    if (er.ch('}')) break;
                    if (!er.ch(',')) {
                      fast_ok = false;
                      break;
                    }
                  }
                }
                if (!fast_ok) break;
              } else {
                fast_ok = false;
                break;
              }
              if (er.ch('}')) break;
              if (!er.ch(',')) {
                fast_ok = false;
                break;
              }
            }
          }
          if (!fast_ok) break;
          ve = er.p;
        } else {
          ve = skip_json_value(vs, end);
          if (!ve) {
            fast_ok = false;
            break;
          }
          if (key == "jsonrpc" && (vs >= end || *vs != '"')) {
            fast_ok = false;
            break;
          }
          if (key == "result") {
            std::string_view rv(vs, static_cast<std::size_t>(ve - vs));
            if (rv == "null") {
              fast_ok = false;
              break;
            }
            result_v = rv;
          }
        }
        p = skip_ws(ve, end);
        if (p >= end) {
          fast_ok = false;
          break;
        }
        if (*p == '}') {
          p = skip_ws(p + 1, end);
          if (p != end) fast_ok = false;
          break;
        }
        if (*p != ',') {
          fast_ok = false;
          break;
        }
        p = skip_ws(p + 1, end);
      }
    } else if (p < end && *p == '}') {
      p = skip_ws(p + 1, end);
      if (p != end) fast_ok = false;
    } else {
      fast_ok = false;
    }

    if (fast_ok) {
      if (saw_error) {
        ClientReply reply;
        reply.code = err_code;
        reply.message.assign(err_msg);
        reply.data_code.assign(err_data_code);
        return reply;
      }
      if (result_v) {
        ClientReply reply;
        reply.ok = true;
        reply.result.assign(*result_v);
        return reply;
      }
    }
  }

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
  reply.result.assign(envelope.result->str);
  return reply;
}

std::string pretty(std::string_view json_text) {
  std::string out;
  if (glz::prettify_json<kPretty>(json_text, out)) return std::string(json_text);
  return out;
}

}  // namespace ssg::proto

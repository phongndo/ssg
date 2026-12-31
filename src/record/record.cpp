#include "record/record.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <format>
#include <glaze/glaze.hpp>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>

#include "core/json_write.hpp"

namespace ssg::record {
// Named, not anonymous: glaze reflects on these types by name.
namespace detail {

// A binding's action is a command or a Lua function, and a command is itself
// a variant, which glaze cannot tell apart inside another variant. In a
// recording a binding names one or the other.
struct RecordedBinding {
  Chord chord;
  std::optional<Command> command;
  std::optional<LuaFunction> lua;
  std::string source;
};
struct RecordedConfigLoaded {
  std::vector<RecordedBinding> bindings;
  std::vector<Hook> hooks;
  Time at{};
};

template <class T>
struct recorded {
  using type = T;
};
template <>
struct recorded<ConfigLoaded> {
  using type = RecordedConfigLoaded;
};

struct TypeHeader {
  std::optional<std::string> type;
};

}  // namespace detail
}  // namespace ssg::record

template <>
struct glz::meta<ssg::Command> {
  static constexpr std::string_view tag = "method";
  static constexpr auto ids = ssg::kMethodNames;
};

namespace ssg::record {
namespace {

using namespace detail;

struct ReadOpts : glz::opts {
  bool validate_skipped = true;
};
constexpr ReadOpts kReadOpts{{.null_terminated = false, .error_on_unknown_keys = false}};

// ---------------------------------------------------------------------------
// Direct cursor-based JSON writers for every Event type (zero intermediate
// copies, redacting private titles, pointer coordinates and store values on
// the fly).

void write_rect(JsonWriter& w, const Rect& r) {
  w.lit(R"({"x":)");
  w.number(r.x);
  w.lit(R"(,"y":)");
  w.number(r.y);
  w.lit(R"(,"w":)");
  w.number(r.w);
  w.lit(R"(,"h":)");
  w.number(r.h);
  w.ch('}');
}

void write_chord(JsonWriter& w, Chord c) {
  w.lit(R"({"keycode":)");
  w.integer(c.keycode);
  w.lit(R"(,"mods":)");
  w.integer(c.mods);
  w.ch('}');
}

void write_lua_fn(JsonWriter& w, LuaFunction f) {
  w.lit(R"({"generation":)");
  w.integer(f.generation);
  w.lit(R"(,"index":)");
  w.integer(f.index);
  w.ch('}');
}

void write_app_ref(JsonWriter& w, const AppRef& a) {
  w.lit(R"({"bundle_id":)");
  w.string(a.bundle_id);
  w.lit(R"(,"path":)");
  w.string(a.path);
  w.ch('}');
}

void write_running_app(JsonWriter& w, const RunningApp& a) {
  w.lit(R"({"pid":)");
  w.integer(a.pid);
  w.lit(R"(,"app":)");
  write_app_ref(w, a.app);
  w.lit(R"(,"hidden":)");
  w.boolean(a.hidden);
  w.ch('}');
}

void write_redacted_window(JsonWriter& w, const Window& win) {
  w.lit(R"({"id":)");
  w.integer(win.id);
  w.lit(R"(,"pid":)");
  w.integer(win.pid);
  w.lit(R"(,"title":"","frame":)");
  write_rect(w, win.frame);
  w.lit(R"(,"standard":)");
  w.boolean(win.standard);
  w.lit(R"(,"minimized":)");
  w.boolean(win.minimized);
  w.lit(R"(,"fullscreen":)");
  w.boolean(win.fullscreen);
  w.lit(R"(,"space":)");
  w.integer(win.space);
  if (win.generation) {
    w.lit(R"(,"generation":)");
    w.integer(win.generation);
  }
  if (!win.subrole.empty()) {
    w.lit(R"(,"subrole":)");
    w.string(win.subrole);
  }
  if (win.min_w != 0 || win.min_h != 0 || win.max_w != 0 || win.max_h != 0) {
    w.lit(R"(,"min_w":)");
    w.number(win.min_w);
    w.lit(R"(,"min_h":)");
    w.number(win.min_h);
    w.lit(R"(,"max_w":)");
    w.number(win.max_w);
    w.lit(R"(,"max_h":)");
    w.number(win.max_h);
  }
  w.ch('}');
}

void write_screen(JsonWriter& w, const Screen& s) {
  w.lit(R"({"id":)");
  w.integer(s.id);
  w.lit(R"(,"name":)");
  w.string(s.name);
  w.lit(R"(,"frame":)");
  write_rect(w, s.frame);
  w.lit(R"(,"visible":)");
  write_rect(w, s.visible);
  w.lit(R"(,"space":)");
  w.integer(s.space);
  if (!s.uuid.empty()) {
    w.lit(R"(,"uuid":)");
    w.string(s.uuid);
  }
  w.ch('}');
}

void write_capabilities(JsonWriter& w, const Capabilities& c) {
  w.lit(R"({"accessibility":)");
  w.boolean(c.accessibility);
  w.lit(R"(,"event_tap":)");
  w.boolean(c.event_tap);
  w.lit(R"(,"secure_input":)");
  w.boolean(c.secure_input);
  w.lit(R"(,"skylight_front":)");
  w.boolean(c.skylight_front);
  w.lit(R"(,"spaces":)");
  w.boolean(c.spaces);
  w.lit(R"(,"under_launchd":)");
  w.boolean(c.under_launchd);
  w.lit(R"(,"permission_owner":)");
  w.string(c.permission_owner);
  if (c.listen_only) w.lit(R"(,"listen_only":true)");
  w.ch('}');
}

void write_reply_to(JsonWriter& w, const ReplyTo& r) {
  w.lit(R"({"client":)");
  w.integer(r.client);
  w.lit(R"(,"id":)");
  w.string(r.id);
  w.ch('}');
}

void write_redacted_command(JsonWriter& w, const Command& cmd) {
  std::visit(
      [&](const auto& c) {
        using T = std::decay_t<decltype(c)>;
        if constexpr (std::is_same_v<T, Summon>) {
          w.lit(R"({"method":"summon","app":)");
          w.string(c.app);
          w.lit(R"(,"path":)");
          w.string(c.path);
          w.lit(R"(,"launch":)");
          w.boolean(c.launch);
          w.ch('}');
        } else if constexpr (std::is_same_v<T, FocusPrevious>) {
          w.lit(R"({"method":"focus.previous"})");
        } else if constexpr (std::is_same_v<T, WindowFocus>) {
          w.lit(R"({"method":"window.focus","id":)");
          w.integer(c.id);
          if (c.generation) {
            w.lit(R"(,"generation":)");
            w.integer(c.generation);
          }
          w.ch('}');
        } else if constexpr (std::is_same_v<T, WindowFrame>) {
          w.lit(R"({"method":"window.frame","id":)");
          w.integer(c.id);
          w.lit(R"(,"x":)");
          w.number(c.x);
          w.lit(R"(,"y":)");
          w.number(c.y);
          w.lit(R"(,"w":)");
          w.number(c.w);
          w.lit(R"(,"h":)");
          w.number(c.h);
          if (c.generation) {
            w.lit(R"(,"generation":)");
            w.integer(c.generation);
          }
          w.ch('}');
        } else if constexpr (std::is_same_v<T, WaitFront>) {
          w.lit(R"({"method":"wait.front","app":)");
          w.string(c.app);
          w.lit(R"(,"timeout_ms":)");
          w.integer(c.timeout_ms);
          w.ch('}');
        } else if constexpr (std::is_same_v<T, Ping>) {
          w.lit(R"({"method":"ping"})");
        } else if constexpr (std::is_same_v<T, QueryState>) {
          w.lit(R"({"method":"state"})");
        } else if constexpr (std::is_same_v<T, Reload>) {
          w.lit(R"({"method":"reload"})");
        } else if constexpr (std::is_same_v<T, Doctor>) {
          w.lit(R"({"method":"doctor"})");
        } else if constexpr (std::is_same_v<T, Apply> || std::is_same_v<T, Subscribe> || std::is_same_v<T, Sync> ||
                             std::is_same_v<T, Explain> || std::is_same_v<T, Pause> || std::is_same_v<T, Resume> ||
                             std::is_same_v<T, Toggle>) {
          w.raw(glz::write_json(cmd).value());
        } else if constexpr (std::is_same_v<T, StoreSet>) {
          w.lit(R"({"method":"store.set","key":)");
          w.string(c.key);
          if (c.value.empty()) {
            w.lit(R"(,"value":""})");
          } else {
            w.lit(R"(,"value":"<redacted>"})");
          }
        }
      },
      cmd);
}

// ---------------------------------------------------------------------------
// Fast direct JSON reader for canonical lines emitted by record::line().
// Any escape, unexpected layout, or syntax error returns false and falls back
// to glaze's general parser.

struct FastReader {
  const char* p;
  const char* end;

  template <std::size_t N>
  bool lit(const char (&s)[N]) noexcept {
    if (static_cast<std::size_t>(end - p) < N - 1 || std::memcmp(p, s, N - 1) != 0) return false;
    p += N - 1;
    return true;
  }

  bool ch(char c) noexcept {
    if (p >= end || *p != c) return false;
    ++p;
    return true;
  }

  template <class Int>
  bool integer(Int& out) noexcept {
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

  bool number(double& out) noexcept {
    // Fast path for exact integer-valued numbers (the common case for frames).
    const char* q = p;
    bool neg = false;
    if (q < end && *q == '-') {
      neg = true;
      ++q;
    }
    if (q < end && static_cast<unsigned>(*q - '0') <= 9u) {
      if (*q == '0' && q + 1 < end && static_cast<unsigned>(q[1] - '0') <= 9u) return false;
      std::uint64_t iv = 0;
      const char* limit = (end - q > 15) ? (q + 15) : end;
      while (q < limit && static_cast<unsigned>(*q - '0') <= 9u) {
        iv = iv * 10 + static_cast<std::uint64_t>(*q - '0');
        ++q;
      }
      if (q == end || (static_cast<unsigned>(*q - '0') > 9u && *q != '.' && *q != 'e' && *q != 'E')) {
        out = neg ? -static_cast<double>(iv) : static_cast<double>(iv);
        p = q;
        return true;
      }
    }
    // Fall back to glaze's exact float parser for fractional, scientific, or >15-digit numbers.
    return false;
  }

  bool boolean(bool& out) noexcept {
    if (lit("true")) {
      out = true;
      return true;
    }
    if (lit("false")) {
      out = false;
      return true;
    }
    return false;
  }

  bool simple_string(std::string& out) {
    if (!ch('"')) return false;
    const char* start = p;
    while (p < end) {
      unsigned char c = static_cast<unsigned char>(*p);
      if (c == '"') {
        out.assign(start, static_cast<std::size_t>(p - start));
        ++p;
        return true;
      }
      if (c == '\\' || c < 0x20) return false;
      ++p;
    }
    return false;
  }

  bool rect(Rect& r) noexcept {
    return lit(R"({"x":)") && number(r.x) && lit(R"(,"y":)") && number(r.y) && lit(R"(,"w":)") && number(r.w) &&
           lit(R"(,"h":)") && number(r.h) && ch('}');
  }

  bool window(Window& w) {
    if (!lit(R"({"id":)") || !integer(w.id) || !lit(R"(,"pid":)") || !integer(w.pid)) return false;
    if (!lit(R"(,"title":"","frame":)")) {
      if (!lit(R"(,"title":)") || !simple_string(w.title) || !lit(R"(,"frame":)")) return false;
    }
    return rect(w.frame) && lit(R"(,"standard":)") && boolean(w.standard) && lit(R"(,"minimized":)") &&
           boolean(w.minimized) && lit(R"(,"fullscreen":)") && boolean(w.fullscreen) && lit(R"(,"space":)") &&
           integer(w.space) && (!lit(R"(,"generation":)") || integer(w.generation)) &&
           (!lit(R"(,"subrole":)") || simple_string(w.subrole)) &&
           (!lit(R"(,"min_w":)") || (number(w.min_w) && lit(R"(,"min_h":)") && number(w.min_h) && lit(R"(,"max_w":)") &&
                                     number(w.max_w) && lit(R"(,"max_h":)") && number(w.max_h))) &&
           ch('}');
  }

  bool running_app(RunningApp& a) {
    return lit(R"({"pid":)") && integer(a.pid) && lit(R"(,"app":{"bundle_id":)") && simple_string(a.app.bundle_id) &&
           lit(R"(,"path":)") && simple_string(a.app.path) && lit(R"(},"hidden":)") && boolean(a.hidden) && ch('}');
  }

  bool capabilities(Capabilities& c) {
    return lit(R"({"accessibility":)") && boolean(c.accessibility) && lit(R"(,"event_tap":)") && boolean(c.event_tap) &&
           lit(R"(,"secure_input":)") && boolean(c.secure_input) && lit(R"(,"skylight_front":)") &&
           boolean(c.skylight_front) && lit(R"(,"spaces":)") && boolean(c.spaces) && lit(R"(,"under_launchd":)") &&
           boolean(c.under_launchd) && lit(R"(,"permission_owner":)") && simple_string(c.permission_owner) &&
           (!lit(R"(,"listen_only":)") || boolean(c.listen_only)) && ch('}');
  }

  bool screen(Screen& s) {
    return lit(R"({"id":)") && integer(s.id) && lit(R"(,"name":)") && simple_string(s.name) && lit(R"(,"frame":)") &&
           rect(s.frame) && lit(R"(,"visible":)") && rect(s.visible) && lit(R"(,"space":)") && integer(s.space) &&
           (!lit(R"(,"uuid":)") || simple_string(s.uuid)) && ch('}');
  }

  bool chord(Chord& c) noexcept {
    return lit(R"({"keycode":)") && integer(c.keycode) && lit(R"(,"mods":)") && integer(c.mods) && ch('}');
  }

  bool lua_fn(LuaFunction& f) noexcept {
    return lit(R"({"generation":)") && integer(f.generation) && lit(R"(,"index":)") && integer(f.index) && ch('}');
  }

  bool time(Time& t) noexcept {
    std::int64_t ns = 0;
    if (!integer(ns)) return false;
    t = Time{ns};
    return true;
  }

  bool command(Command& cmd) {
    if (!lit(R"({"method":")")) return false;
    const char* ms = p;
    while (p < end && *p != '"') {
      if (*p == '\\' || static_cast<unsigned char>(*p) < 0x20) return false;
      ++p;
    }
    if (p >= end) return false;
    std::string_view m(ms, static_cast<std::size_t>(p - ms));
    ++p;
    if (m == "store.set") {
      StoreSet c;
      if (!lit(R"(,"key":)") || !simple_string(c.key) || !lit(R"(,"value":)") || !simple_string(c.value) || !ch('}')) {
        return false;
      }
      cmd = std::move(c);
      return true;
    }
    if (m == "summon") {
      Summon c;
      if (!lit(R"(,"app":)") || !simple_string(c.app) || !lit(R"(,"path":)") || !simple_string(c.path) ||
          !lit(R"(,"launch":)") || !boolean(c.launch) || !ch('}')) {
        return false;
      }
      cmd = std::move(c);
      return true;
    }
    if (m == "window.frame") {
      WindowFrame c;
      if (!lit(R"(,"id":)") || !integer(c.id) || !lit(R"(,"x":)") || !number(c.x) || !lit(R"(,"y":)") || !number(c.y) ||
          !lit(R"(,"w":)") || !number(c.w) || !lit(R"(,"h":)") || !number(c.h) ||
          (lit(R"(,"generation":)") && !integer(c.generation)) || !ch('}')) {
        return false;
      }
      cmd = c;
      return true;
    }
    if (m == "window.focus") {
      WindowFocus c;
      if (!lit(R"(,"id":)") || !integer(c.id) || (lit(R"(,"generation":)") && !integer(c.generation)) || !ch('}'))
        return false;
      cmd = c;
      return true;
    }
    if (m == "focus.previous" && ch('}')) {
      cmd = FocusPrevious{};
      return true;
    }
    if (m == "ping" && ch('}')) {
      cmd = Ping{};
      return true;
    }
    return false;
  }

  bool at_end() const noexcept { return p == end; }
};

std::optional<Event> try_fast_parse(int idx, std::string_view text) {
  FastReader r{text.data(), text.data() + text.size()};
  switch (idx) {
    case 0: {  // Started
      Started e;
      if (!r.lit(R"({"type":"Started","apps":[)")) return std::nullopt;
      if (!r.ch(']')) {
        e.apps.reserve(32);
        while (true) {
          RunningApp a;
          if (!r.running_app(a)) return std::nullopt;
          e.apps.push_back(std::move(a));
          if (r.ch(']')) break;
          if (!r.ch(',')) return std::nullopt;
        }
      }
      if (!r.lit(R"(,"front":)")) return std::nullopt;
      if (!r.lit("null")) {
        Pid f = 0;
        if (!r.integer(f)) return std::nullopt;
        e.front = f;
      }
      if (r.lit(R"(,"caps":)") && r.capabilities(e.caps) && r.lit(R"(,"config_path":)") &&
          r.simple_string(e.config_path) && r.lit(R"(,"at":)") && r.time(e.at) && r.ch('}') && r.at_end()) {
        return Event(std::in_place_index<0>, std::move(e));
      }
      return std::nullopt;
    }
    case 1: {  // KeyDown
      KeyDown e;
      if (r.lit(R"({"type":"KeyDown","chord":)") && r.chord(e.chord) && r.lit(R"(,"repeat":)") && r.boolean(e.repeat) &&
          r.lit(R"(,"at":)") && r.time(e.at) && r.ch('}') && r.at_end()) {
        return Event(std::in_place_index<1>, e);
      }
      return std::nullopt;
    }
    case 4: {  // AppActivated
      AppActivated e;
      if (r.lit(R"({"type":"AppActivated","pid":)") && r.integer(e.pid) && r.lit(R"(,"at":)") && r.time(e.at) &&
          r.ch('}') && r.at_end()) {
        return Event(std::in_place_index<4>, e);
      }
      return std::nullopt;
    }
    case 5: {  // WindowsListed
      WindowsListed e;
      if (!r.lit(R"({"type":"WindowsListed","pid":)") || !r.integer(e.pid) || !r.lit(R"(,"windows":[)")) {
        return std::nullopt;
      }
      if (!r.ch(']')) {
        e.windows.reserve(8);
        while (true) {
          Window w;
          if (!r.window(w)) return std::nullopt;
          e.windows.push_back(std::move(w));
          if (r.ch(']')) break;
          if (!r.ch(',')) return std::nullopt;
        }
      }
      if (!r.lit(R"(,"focused":)")) return std::nullopt;
      if (!r.lit("null")) {
        WindowId foc = 0;
        if (!r.integer(foc)) return std::nullopt;
        e.focused = foc;
      }
      if (!r.lit(R"(,"at":)") || !r.time(e.at) || !r.lit(R"(,"elsewhere":[)")) return std::nullopt;
      if (!r.ch(']')) {
        while (true) {
          WindowId wid = 0;
          if (!r.integer(wid)) return std::nullopt;
          e.elsewhere.push_back(wid);
          if (r.ch(']')) break;
          if (!r.ch(',')) return std::nullopt;
        }
      }
      if (r.lit(R"(,"unconfirmed":[)") && !r.ch(']')) {
        while (true) {
          WindowId wid = 0;
          if (!r.integer(wid)) return std::nullopt;
          e.unconfirmed.push_back(wid);
          if (r.ch(']')) break;
          if (!r.ch(',')) return std::nullopt;
        }
      }
      if (r.ch('}') && r.at_end()) return Event(std::in_place_index<5>, std::move(e));
      return std::nullopt;
    }
    case 6: {  // WindowUpdated
      WindowUpdated e;
      if (r.lit(R"({"type":"WindowUpdated","window":)") && r.window(e.window) && r.lit(R"(,"at":)") && r.time(e.at) &&
          r.ch('}') && r.at_end()) {
        return Event(std::in_place_index<6>, std::move(e));
      }
      return std::nullopt;
    }
    case 8: {  // WindowFramed
      WindowFramed e;
      if (!r.lit(R"({"type":"WindowFramed","id":)") || !r.integer(e.id) || !r.lit(R"(,"seq":)") || !r.integer(e.seq) ||
          !r.lit(R"(,"window":)")) {
        return std::nullopt;
      }
      if (!r.lit("null")) {
        Window w;
        if (!r.window(w)) return std::nullopt;
        e.window = std::move(w);
      }
      if (r.lit(R"(,"error":)") && r.simple_string(e.error) && r.lit(R"(,"at":)") && r.time(e.at) && r.ch('}') &&
          r.at_end()) {
        return Event(std::in_place_index<8>, std::move(e));
      }
      return std::nullopt;
    }
    case 10: {  // PointerChanged
      PointerChanged e;
      if (r.lit(R"({"type":"PointerChanged","down":)") && r.boolean(e.down) && r.lit(R"(,"travelled":)") &&
          r.boolean(e.travelled) && r.lit(R"(,"at":)") && r.time(e.at) && r.lit(R"(,"x":)") && r.number(e.x) &&
          r.lit(R"(,"y":)") && r.number(e.y) && r.ch('}') && r.at_end()) {
        return Event(std::in_place_index<10>, e);
      }
      return std::nullopt;
    }
    case 11: {  // ScreensChanged
      ScreensChanged e;
      if (!r.lit(R"({"type":"ScreensChanged","screens":[)")) return std::nullopt;
      if (!r.ch(']')) {
        e.screens.reserve(4);
        while (true) {
          Screen s;
          if (!r.screen(s)) return std::nullopt;
          e.screens.push_back(std::move(s));
          if (r.ch(']')) break;
          if (!r.ch(',')) return std::nullopt;
        }
      }
      if (r.lit(R"(,"at":)") && r.time(e.at) && (!r.lit(R"(,"force_reflow":)") || r.boolean(e.force_reflow)) &&
          r.ch('}') && r.at_end()) {
        return Event(std::in_place_index<11>, std::move(e));
      }
      return std::nullopt;
    }
    case 13: {  // RequestReceived
      RequestReceived e;
      if (r.lit(R"({"type":"RequestReceived","from":{"client":)") && r.integer(e.from.client) && r.lit(R"(,"id":)") &&
          r.simple_string(e.from.id) && r.lit(R"(},"command":)") && r.command(e.command) && r.lit(R"(,"at":)") &&
          r.time(e.at) && r.ch('}') && r.at_end()) {
        return Event(std::in_place_index<13>, std::move(e));
      }
      return std::nullopt;
    }
    case 14: {  // ScriptCommand
      ScriptCommand e;
      if (r.lit(R"({"type":"ScriptCommand","command":)") && r.command(e.command) && r.lit(R"(,"at":)") &&
          r.time(e.at) && r.ch('}') && r.at_end()) {
        return Event(std::in_place_index<14>, std::move(e));
      }
      return std::nullopt;
    }
    case 15: {  // ConfigLoaded
      ConfigLoaded e;
      if (!r.lit(R"({"type":"ConfigLoaded","bindings":[)")) return std::nullopt;
      if (!r.ch(']')) {
        e.bindings.reserve(32);
        while (true) {
          Chord ch{};
          if (!r.lit(R"({"chord":)") || !r.chord(ch)) return std::nullopt;
          Action action;
          if (r.lit(R"(,"command":null,"lua":)")) {
            LuaFunction fn{};
            if (!r.lua_fn(fn)) return std::nullopt;
            action = fn;
          } else if (r.lit(R"(,"command":)")) {
            Command cmd;
            if (!r.command(cmd) || !r.lit(R"(,"lua":null)")) return std::nullopt;
            action = std::move(cmd);
          } else {
            return std::nullopt;
          }
          std::string src;
          if (!r.lit(R"(,"source":)") || !r.simple_string(src) || !r.ch('}')) return std::nullopt;
          e.bindings.push_back({ch, std::move(action), std::move(src)});
          if (r.ch(']')) break;
          if (!r.ch(',')) return std::nullopt;
        }
      }
      if (!r.lit(R"(,"hooks":[)")) return std::nullopt;
      if (!r.ch(']')) {
        e.hooks.reserve(8);
        while (true) {
          Hook h;
          if (!r.lit(R"({"event":)") || !r.simple_string(h.event) || !r.lit(R"(,"function":)") ||
              !r.lua_fn(h.function) || !r.lit(R"(,"source":)") || !r.simple_string(h.source) || !r.ch('}')) {
            return std::nullopt;
          }
          e.hooks.push_back(std::move(h));
          if (r.ch(']')) break;
          if (!r.ch(',')) return std::nullopt;
        }
      }
      if (r.lit(R"(,"at":)") && r.time(e.at) && r.ch('}') && r.at_end()) {
        return Event(std::in_place_index<15>, std::move(e));
      }
      return std::nullopt;
    }
    default: return std::nullopt;
  }
}

int find_event_index(std::string_view name) noexcept {
  for (std::size_t i = 0; i < kEventNames.size(); ++i) {
    if (kEventNames[i] == name) return static_cast<int>(i);
  }
  return -1;
}

int fast_event_type_index(std::string_view text) noexcept {
  std::size_t i = 0;
  while (i < text.size() && (text[i] == ' ' || text[i] == '\t' || text[i] == '\r' || text[i] == '\n')) ++i;
  constexpr std::string_view kPrefix = R"({"type":")";
  if (text.size() - i <= kPrefix.size() || text.substr(i, kPrefix.size()) != kPrefix) return -1;
  i += kPrefix.size();
  std::size_t start = i;
  while (i < text.size() && text[i] != '"') {
    if (text[i] == '\\' || static_cast<unsigned char>(text[i]) < 0x20) return -1;
    ++i;
  }
  if (i >= text.size()) return -1;
  return find_event_index(text.substr(start, i - start));
}

template <std::size_t I>
std::expected<Event, std::string> parse_at(std::string_view text) {
  using EventT = std::variant_alternative_t<I, Event>;
  using RecT = typename recorded<EventT>::type;
  RecT value{};
  if (auto ec = glz::read<kReadOpts>(value, text)) {
    return std::unexpected(glz::format_error(ec, text));
  }
  if constexpr (std::is_same_v<RecT, RecordedConfigLoaded>) {
    ConfigLoaded out{{}, std::move(value.hooks), value.at};
    out.bindings.reserve(value.bindings.size());
    for (auto& b : value.bindings) {
      if (b.command.has_value() == b.lua.has_value()) {
        return std::unexpected(std::format("binding at {} needs a command or a Lua function", b.source));
      }
      Action action = b.command ? Action(std::move(*b.command)) : Action(*b.lua);
      out.bindings.push_back({b.chord, std::move(action), std::move(b.source)});
    }
    return Event(std::in_place_index<I>, std::move(out));
  } else {
    return Event(std::in_place_index<I>, std::move(value));
  }
}

using ParseFn = std::expected<Event, std::string> (*)(std::string_view);

template <std::size_t... Is>
constexpr auto make_parsers(std::index_sequence<Is...>) {
  return std::array<ParseFn, sizeof...(Is)>{&parse_at<Is>...};
}

constexpr auto kParsers = make_parsers(std::make_index_sequence<std::variant_size_v<Event>>{});

}  // namespace

std::string line(const Event& event) {
  return std::visit(
      [&](const auto& e) -> std::string {
        using T = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<T, Started>) {
          JsonWriter w(256 + e.apps.size() * 96);
          w.lit(R"({"type":"Started","apps":[)");
          for (std::size_t i = 0; i < e.apps.size(); ++i) {
            if (i > 0) w.ch(',');
            write_running_app(w, e.apps[i]);
          }
          w.lit(R"(],"front":)");
          if (e.front) {
            w.integer(*e.front);
          } else {
            w.lit("null");
          }
          w.lit(R"(,"caps":)");
          write_capabilities(w, e.caps);
          w.lit(R"(,"config_path":)");
          w.string(e.config_path);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, KeyDown>) {
          JsonWriter w(96);
          w.lit(R"({"type":"KeyDown","chord":)");
          write_chord(w, e.chord);
          w.lit(R"(,"repeat":)");
          w.boolean(e.repeat);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, AppLaunched>) {
          JsonWriter w(160);
          w.lit(R"({"type":"AppLaunched","app":)");
          write_running_app(w, e.app);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, AppTerminated>) {
          JsonWriter w(64);
          w.lit(R"({"type":"AppTerminated","pid":)");
          w.integer(e.pid);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, AppActivated>) {
          JsonWriter w(64);
          w.lit(R"({"type":"AppActivated","pid":)");
          w.integer(e.pid);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, WindowsListed>) {
          JsonWriter w(128 + e.windows.size() * 144 + e.elsewhere.size() * 8);
          w.lit(R"({"type":"WindowsListed","pid":)");
          w.integer(e.pid);
          w.lit(R"(,"windows":[)");
          for (std::size_t i = 0; i < e.windows.size(); ++i) {
            if (i > 0) w.ch(',');
            write_redacted_window(w, e.windows[i]);
          }
          w.lit(R"(],"focused":)");
          if (e.focused) {
            w.integer(*e.focused);
          } else {
            w.lit("null");
          }
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.lit(R"(,"elsewhere":[)");
          for (std::size_t i = 0; i < e.elsewhere.size(); ++i) {
            if (i > 0) w.ch(',');
            w.integer(e.elsewhere[i]);
          }
          if (!e.unconfirmed.empty()) {
            w.lit(R"(],"unconfirmed":[)");
            for (std::size_t i = 0; i < e.unconfirmed.size(); ++i) {
              if (i > 0) w.ch(',');
              w.integer(e.unconfirmed[i]);
            }
          }
          w.lit("]}");
          return w.take();
        } else if constexpr (std::is_same_v<T, WindowUpdated>) {
          JsonWriter w(200);
          w.lit(R"({"type":"WindowUpdated","window":)");
          write_redacted_window(w, e.window);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, WindowFocused>) {
          JsonWriter w(80);
          w.lit(R"({"type":"WindowFocused","pid":)");
          w.integer(e.pid);
          w.lit(R"(,"id":)");
          w.integer(e.id);
          w.lit(R"(,"seq":)");
          w.integer(e.seq);
          w.lit(R"(,"generation":)");
          w.integer(e.generation);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, WindowFramed>) {
          JsonWriter w(224);
          w.lit(R"({"type":"WindowFramed","id":)");
          w.integer(e.id);
          w.lit(R"(,"seq":)");
          w.integer(e.seq);
          w.lit(R"(,"window":)");
          if (e.window) {
            write_redacted_window(w, *e.window);
          } else {
            w.lit("null");
          }
          w.lit(R"(,"error":)");
          w.string(e.error);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, WindowRaised>) {
          JsonWriter w(112);
          w.lit(R"({"type":"WindowRaised","id":)");
          w.integer(e.id);
          w.lit(R"(,"seq":)");
          w.integer(e.seq);
          w.lit(R"(,"error":)");
          w.string(e.error);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, PointerChanged>) {
          JsonWriter w(96);
          w.lit(R"({"type":"PointerChanged","down":)");
          w.boolean(e.down);
          w.lit(R"(,"travelled":)");
          w.boolean(e.travelled);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.lit(R"(,"x":0,"y":0})");
          return w.take();
        } else if constexpr (std::is_same_v<T, ScreensChanged>) {
          JsonWriter w(128 + e.screens.size() * 144);
          w.lit(R"({"type":"ScreensChanged","screens":[)");
          for (std::size_t i = 0; i < e.screens.size(); ++i) {
            if (i > 0) w.ch(',');
            write_screen(w, e.screens[i]);
          }
          w.lit(R"(],"at":)");
          w.integer(e.at.count());
          if (e.force_reflow) w.lit(R"(,"force_reflow":true)");
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, LaunchFailed>) {
          JsonWriter w(128);
          w.lit(R"({"type":"LaunchFailed","bundle_id":)");
          w.string(e.bundle_id);
          w.lit(R"(,"message":)");
          w.string(e.message);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, RequestReceived>) {
          JsonWriter w(160);
          w.lit(R"({"type":"RequestReceived","from":)");
          write_reply_to(w, e.from);
          w.lit(R"(,"command":)");
          write_redacted_command(w, e.command);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, ScriptCommand>) {
          JsonWriter w(144);
          w.lit(R"({"type":"ScriptCommand","command":)");
          write_redacted_command(w, e.command);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, ConfigLoaded>) {
          JsonWriter w(256 + e.bindings.size() * 128 + e.hooks.size() * 96);
          w.lit(R"({"type":"ConfigLoaded","bindings":[)");
          for (std::size_t i = 0; i < e.bindings.size(); ++i) {
            if (i > 0) w.ch(',');
            const Binding& b = e.bindings[i];
            w.lit(R"({"chord":)");
            write_chord(w, b.chord);
            if (const auto* cmd = std::get_if<Command>(&b.action)) {
              w.lit(R"(,"command":)");
              write_redacted_command(w, *cmd);
              w.lit(R"(,"lua":null)");
            } else {
              w.lit(R"(,"command":null,"lua":)");
              write_lua_fn(w, std::get<LuaFunction>(b.action));
            }
            w.lit(R"(,"source":)");
            w.string(b.source);
            w.ch('}');
          }
          w.lit(R"(],"hooks":[)");
          for (std::size_t i = 0; i < e.hooks.size(); ++i) {
            if (i > 0) w.ch(',');
            const Hook& h = e.hooks[i];
            w.lit(R"({"event":)");
            w.string(h.event);
            w.lit(R"(,"function":)");
            write_lua_fn(w, h.function);
            w.lit(R"(,"source":)");
            w.string(h.source);
            w.ch('}');
          }
          w.lit(R"(],"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, ConfigFailed>) {
          JsonWriter w(128);
          w.lit(R"({"type":"ConfigFailed","error":)");
          w.string(e.error);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, DeadlineFired>) {
          JsonWriter w(64);
          w.lit(R"({"type":"DeadlineFired","id":)");
          w.integer(e.id);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, CapabilitiesChanged>) {
          JsonWriter w(200);
          w.lit(R"({"type":"CapabilitiesChanged","caps":)");
          write_capabilities(w, e.caps);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        } else if constexpr (std::is_same_v<T, AppHidden>) {
          JsonWriter w(80);
          w.lit(R"({"type":"AppHidden","pid":)");
          w.integer(e.pid);
          w.lit(R"(,"hidden":)");
          w.boolean(e.hidden);
          w.lit(R"(,"at":)");
          w.integer(e.at.count());
          w.ch('}');
          return w.take();
        }
      },
      event);
}

std::expected<Event, std::string> parse(std::string_view text) {
  // Every line names its event. Without "type", glaze would guess one from
  // the fields present, and a damaged line could replay as a real event.
  int idx = fast_event_type_index(text);
  if (idx >= 0) {
    if (auto fast = try_fast_parse(idx, text)) return std::move(*fast);
  } else {
    TypeHeader header;
    if (auto ec = glz::read<kReadOpts>(header, text)) return std::unexpected(glz::format_error(ec, text));
    if (!header.type) return std::unexpected(std::string("a recorded event needs a \"type\" naming one ssg knows"));
    idx = find_event_index(*header.type);
    if (idx < 0) return std::unexpected(std::string("a recorded event needs a \"type\" naming one ssg knows"));
  }
  return kParsers[static_cast<std::size_t>(idx)](text);
}

}  // namespace ssg::record

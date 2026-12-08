#include "record/record.hpp"

#include <algorithm>
#include <format>
#include <glaze/glaze.hpp>
#include <type_traits>
#include <utility>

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
template <class V>
struct recorded_variant;
template <class... Ts>
struct recorded_variant<std::variant<Ts...>> {
  using type = std::variant<typename recorded<Ts>::type...>;
};
using RecordedEvent = recorded_variant<Event>::type;

}  // namespace detail

namespace {

using detail::RecordedBinding;
using detail::RecordedConfigLoaded;
using detail::RecordedEvent;

RecordedEvent to_recorded(const Event& event) {
  return std::visit(
      [](const auto& e) -> RecordedEvent {
        using T = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<T, ConfigLoaded>) {
          RecordedConfigLoaded out{{}, e.hooks, e.at};
          for (const auto& b : e.bindings) {
            RecordedBinding r{b.chord, std::nullopt, std::nullopt, b.source};
            if (auto* c = std::get_if<Command>(&b.action)) {
              r.command = *c;
            } else {
              r.lua = std::get<LuaFunction>(b.action);
            }
            out.bindings.push_back(std::move(r));
          }
          return out;
        } else {
          return e;
        }
      },
      event);
}

std::expected<Event, std::string> from_recorded(RecordedEvent&& recorded) {
  return std::visit(
      [](auto&& e) -> std::expected<Event, std::string> {
        using T = std::decay_t<decltype(e)>;
        if constexpr (std::is_same_v<T, RecordedConfigLoaded>) {
          ConfigLoaded out{{}, std::move(e.hooks), e.at};
          for (auto& b : e.bindings) {
            if (b.command.has_value() == b.lua.has_value()) {
              return std::unexpected(std::format("binding at {} needs a command or a Lua function", b.source));
            }
            Action action = b.command ? Action(std::move(*b.command)) : Action(*b.lua);
            out.bindings.push_back({b.chord, std::move(action), std::move(b.source)});
          }
          return Event(std::move(out));
        } else {
          return Event(std::forward<decltype(e)>(e));
        }
      },
      std::move(recorded));
}

// Lua may store a window title or other private text. The reducer only
// distinguishes setting a value from deleting it; Lua's results are recorded.
void redact_store(Command& command) {
  if (auto* set = std::get_if<StoreSet>(&command); set && !set->value.empty()) set->value = "<redacted>";
}

void blank_private(Event& event) {
  if (auto* p = std::get_if<PointerChanged>(&event)) {
    p->x = 0;
    p->y = 0;
  } else if (auto* e = std::get_if<WindowsListed>(&event)) {
    for (auto& w : e->windows) w.title.clear();
  } else if (auto* u = std::get_if<WindowUpdated>(&event)) {
    u->window.title.clear();
  } else if (auto* f = std::get_if<WindowFramed>(&event); f && f->window) {
    f->window->title.clear();
  } else if (auto* script = std::get_if<ScriptCommand>(&event)) {
    redact_store(script->command);
  } else if (auto* request = std::get_if<RequestReceived>(&event)) {
    redact_store(request->command);
  } else if (auto* config = std::get_if<ConfigLoaded>(&event)) {
    for (auto& binding : config->bindings) {
      if (auto* command = std::get_if<Command>(&binding.action)) redact_store(*command);
    }
  }
}

}  // namespace
}  // namespace ssg::record

template <>
struct glz::meta<ssg::record::detail::RecordedEvent> {
  static constexpr std::string_view tag = "type";
  static constexpr auto ids = ssg::kEventNames;
};

template <>
struct glz::meta<ssg::Command> {
  static constexpr std::string_view tag = "method";
  static constexpr auto ids = ssg::kMethodNames;
};

namespace ssg::record {

// JSON must escape control characters; glaze writes them raw unless asked,
// and a raw NUL would cut the line short when it is written.
struct WriteOpts : glz::opts {
  bool escape_control_characters = true;
};

std::string line(const Event& event) {
  Event copy = event;
  blank_private(copy);
  std::string out;
  if (auto ec = glz::write<WriteOpts{}>(to_recorded(copy), out)) return "{}";
  return out;
}

std::expected<Event, std::string> parse(std::string_view text) {
  // Every line names its event. Without "type", glaze would guess one from
  // the fields present, and a damaged line could replay as a real event.
  glz::generic whole;
  if (auto ec = glz::read_json(whole, text)) return std::unexpected(glz::format_error(ec, text));
  if (!whole.is_object()) return std::unexpected(std::string("a recorded event is a JSON object"));
  const auto& fields = whole.get_object();
  auto type = fields.find("type");
  if (type == fields.end() || !type->second.is_string() ||
      !std::ranges::contains(kEventNames, std::string_view(type->second.get_string()))) {
    return std::unexpected(std::string("a recorded event needs a \"type\" naming one ssg knows"));
  }
  RecordedEvent recorded;
  if (auto ec = glz::read<glz::opts{.error_on_unknown_keys = false}>(recorded, text)) {
    return std::unexpected(glz::format_error(ec, text));
  }
  return from_recorded(std::move(recorded));
}

}  // namespace ssg::record

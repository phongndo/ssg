#include "core/keys.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstring>
#include <format>
#include <optional>
#include <ranges>
#include <span>
#include <vector>

namespace ssg {
namespace {

struct KeyName {
  std::string_view name;
  std::uint16_t code;
};

// macOS virtual key codes (kVK_* in Carbon's Events.h) for the US layout.
// Each code's first entry is its canonical name.
constexpr KeyName kKeys[] = {
    {"a", 0x00},
    {"s", 0x01},
    {"d", 0x02},
    {"f", 0x03},
    {"h", 0x04},
    {"g", 0x05},
    {"z", 0x06},
    {"x", 0x07},
    {"c", 0x08},
    {"v", 0x09},
    {"b", 0x0B},
    {"q", 0x0C},
    {"w", 0x0D},
    {"e", 0x0E},
    {"r", 0x0F},
    {"y", 0x10},
    {"t", 0x11},
    {"1", 0x12},
    {"2", 0x13},
    {"3", 0x14},
    {"4", 0x15},
    {"6", 0x16},
    {"5", 0x17},
    {"equal", 0x18},
    {"9", 0x19},
    {"7", 0x1A},
    {"minus", 0x1B},
    {"8", 0x1C},
    {"0", 0x1D},
    {"rbracket", 0x1E},
    {"o", 0x1F},
    {"u", 0x20},
    {"lbracket", 0x21},
    {"i", 0x22},
    {"p", 0x23},
    {"return", 0x24},
    {"l", 0x25},
    {"j", 0x26},
    {"quote", 0x27},
    {"k", 0x28},
    {"semicolon", 0x29},
    {"backslash", 0x2A},
    {"comma", 0x2B},
    {"slash", 0x2C},
    {"n", 0x2D},
    {"m", 0x2E},
    {"period", 0x2F},
    {"tab", 0x30},
    {"space", 0x31},
    {"grave", 0x32},
    {"backspace", 0x33},
    {"escape", 0x35},
    {"f17", 0x40},
    {"f18", 0x4F},
    {"f19", 0x50},
    {"f20", 0x5A},
    {"f5", 0x60},
    {"f6", 0x61},
    {"f7", 0x62},
    {"f3", 0x63},
    {"f8", 0x64},
    {"f9", 0x65},
    {"f11", 0x67},
    {"f13", 0x69},
    {"f16", 0x6A},
    {"f14", 0x6B},
    {"f10", 0x6D},
    {"f12", 0x6F},
    {"f15", 0x71},
    {"home", 0x73},
    {"pageup", 0x74},
    {"delete", 0x75},
    {"f4", 0x76},
    {"end", 0x77},
    {"f2", 0x78},
    {"pagedown", 0x79},
    {"f1", 0x7A},
    {"left", 0x7B},
    {"right", 0x7C},
    {"down", 0x7D},
    {"up", 0x7E},
    // Aliases.
    {"enter", 0x24},
    {"esc", 0x35},
    {"=", 0x18},
    {";", 0x29},
    {"'", 0x27},
    {",", 0x2B},
    {".", 0x2F},
    {"/", 0x2C},
    {"\\", 0x2A},
    {"[", 0x21},
    {"]", 0x1E},
    {"`", 0x32},
};

struct ModName {
  std::string_view name;
  std::uint8_t bits;
};

constexpr ModName kMods[] = {
    {"shift", kShift},
    {"ctrl", kCtrl},
    {"control", kCtrl},
    {"alt", kAlt},
    {"opt", kAlt},
    {"option", kAlt},
    {"cmd", kCmd},
    {"command", kCmd},
    {"hyper", kShift | kCtrl | kAlt | kCmd},
    {"meh", kShift | kCtrl | kAlt},
};

std::optional<std::uint16_t> parse_key(std::string_view key) {
  for (const auto& k : kKeys) {
    if (k.name == key) return k.code;
  }
  if (key.size() > 2 && key.starts_with("0x")) {
    unsigned value = 0;
    auto [end, ec] = std::from_chars(key.data() + 2, key.data() + key.size(), value, 16);
    if (ec == std::errc{} && end == key.data() + key.size() && value <= 0xFF) {
      return static_cast<std::uint16_t>(value);
    }
  }
  return std::nullopt;
}

constexpr auto kCanonicalKeyNames = [] {
  std::array<std::string_view, 128> names{};
  for (const auto& k : kKeys) {
    if (k.code < names.size() && names[k.code].empty()) names[k.code] = k.name;
  }
  return names;
}();

}  // namespace

std::expected<Chord, std::string> parse_chord(std::string_view text) {
  std::string lower(text);
  std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

  std::vector<std::string_view> parts;
  for (auto part : std::views::split(std::string_view(lower), '-')) {
    parts.emplace_back(part.begin(), part.end());
  }
  if (parts.empty()) return std::unexpected(std::string("a key binding cannot be empty"));
  if (std::ranges::any_of(parts, &std::string_view::empty)) {
    return std::unexpected(std::format("'{}' has an empty part; write the - key as 'minus'", text));
  }

  Chord chord;
  for (auto mod : std::span(parts).first(parts.size() - 1)) {
    auto it = std::ranges::find(kMods, mod, &ModName::name);
    if (it == std::end(kMods)) {
      return std::unexpected(
          std::format("'{}' in '{}' is not a modifier; use shift, ctrl, alt, cmd, hyper or meh", mod, text));
    }
    if ((chord.mods & it->bits) != 0) {
      return std::unexpected(std::format("'{}' repeats a modifier", text));
    }
    chord.mods |= it->bits;
  }

  auto key = parse_key(parts.back());
  if (!key) {
    return std::unexpected(
        std::format("'{}' in '{}' is not a key; use a name such as f, semicolon or space, or a hex code such as 0x29",
                    parts.back(), text));
  }
  chord.keycode = *key;
  return chord;
}

std::string_view format_chord_into(Chord chord, char (&buf)[32]) noexcept {
  char* p = buf;
  auto put = [&](std::string_view sv) {
    std::memcpy(p, sv.data(), sv.size());
    p += sv.size();
  };
  // The order of macOS menus: ⌃⌥⇧⌘.
  if (chord.mods & kCtrl) put("ctrl-");
  if (chord.mods & kAlt) put("alt-");
  if (chord.mods & kShift) put("shift-");
  if (chord.mods & kCmd) put("cmd-");
  if (chord.keycode < kCanonicalKeyNames.size() && !kCanonicalKeyNames[chord.keycode].empty()) {
    put(kCanonicalKeyNames[chord.keycode]);
  } else {
    static constexpr char kHex[] = "0123456789abcdef";
    *p++ = '0';
    *p++ = 'x';
    if (chord.keycode > 0xFF) {
      if (chord.keycode > 0xFFF) *p++ = kHex[(chord.keycode >> 12) & 0xF];
      *p++ = kHex[(chord.keycode >> 8) & 0xF];
    }
    *p++ = kHex[(chord.keycode >> 4) & 0xF];
    *p++ = kHex[chord.keycode & 0xF];
  }
  return {buf, static_cast<std::size_t>(p - buf)};
}

std::string format_chord(Chord chord) {
  char buf[32];
  return std::string(format_chord_into(chord, buf));
}

}  // namespace ssg

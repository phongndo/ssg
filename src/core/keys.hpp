#pragma once

#include <compare>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace ssg {

// Modifier bits. Only these four take part in matching: caps lock, fn and the
// numeric-pad flag macOS adds to arrow and function keys are ignored.
enum Mod : std::uint8_t {
  kShift = 1 << 0,
  kCtrl = 1 << 1,
  kAlt = 1 << 2,
  kCmd = 1 << 3,
};

// A key press to bind: a macOS virtual key code plus the modifiers held.
struct Chord {
  std::uint16_t keycode = 0;
  std::uint8_t mods = 0;

  friend auto operator<=>(const Chord&, const Chord&) = default;
};

// Parses "alt-shift-f", "cmd-semicolon" or "hyper-0x2c": modifiers and a key
// joined by '-'. The key is a name from the US layout or a hex key code.
std::expected<Chord, std::string> parse_chord(std::string_view text);

// The canonical spelling of a chord, which parse_chord reads back.
std::string format_chord(Chord chord);

// Same as format_chord, writing into a caller buffer of at least 32 bytes.
std::string_view format_chord_into(Chord chord, char (&buf)[32]) noexcept;

}  // namespace ssg

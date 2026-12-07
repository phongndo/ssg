#include "core/keys.hpp"

#include <doctest/doctest.h>

using namespace ssg;

TEST_CASE("parse_chord reads modifiers and named keys") {
  auto chord = parse_chord("alt-shift-f");
  REQUIRE(chord);
  CHECK(chord->keycode == 0x03);
  CHECK(chord->mods == (kAlt | kShift));

  CHECK(parse_chord("cmd-semicolon")->keycode == 0x29);
  CHECK(parse_chord("ALT-Tab")->keycode == 0x30);
  CHECK(parse_chord("opt-quote") == parse_chord("alt-'"));
  CHECK(parse_chord("control-x") == parse_chord("ctrl-x"));
}

TEST_CASE("parse_chord reads hex key codes as skhd configs write them") {
  CHECK(parse_chord("alt-0x2c") == parse_chord("alt-slash"));
  CHECK(parse_chord("alt-0x2C") == parse_chord("alt-slash"));
  CHECK(parse_chord("alt-0x7a")->keycode == 0x7A);
}

TEST_CASE("hyper and meh expand to modifier sets") {
  CHECK(parse_chord("hyper-x")->mods == (kShift | kCtrl | kAlt | kCmd));
  CHECK(parse_chord("meh-x")->mods == (kShift | kCtrl | kAlt));
}

TEST_CASE("parse_chord explains what is wrong") {
  CHECK_FALSE(parse_chord("alt--"));
  CHECK(parse_chord("alt--").error().find("minus") != std::string::npos);
  CHECK(parse_chord("super-x").error().find("not a modifier") != std::string::npos);
  CHECK(parse_chord("alt-nope").error().find("not a key") != std::string::npos);
  CHECK(parse_chord("alt-alt-x").error().find("repeats") != std::string::npos);
  CHECK_FALSE(parse_chord(""));
  CHECK_FALSE(parse_chord("alt-0x"));
  CHECK_FALSE(parse_chord("alt-0x100"));
}

TEST_CASE("format_chord spells chords canonically and round-trips") {
  CHECK(format_chord(*parse_chord("shift-alt-f")) == "alt-shift-f");
  CHECK(format_chord(*parse_chord("hyper-semicolon")) == "ctrl-alt-shift-cmd-semicolon");
  CHECK(format_chord(*parse_chord("alt-enter")) == "alt-return");
  CHECK(format_chord(Chord{0x0A, kAlt}) == "alt-0x0a");

  for (std::uint16_t code = 0; code < 0x80; ++code) {
    Chord chord{code, kCtrl | kCmd};
    CHECK(parse_chord(format_chord(chord)) == chord);
  }
}

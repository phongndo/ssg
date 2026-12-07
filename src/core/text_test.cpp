#include "core/text.hpp"

#include <doctest/doctest.h>

using namespace ssg;

TEST_CASE("valid_utf8 keeps good text and replaces each bad byte") {
  CHECK(valid_utf8("plain") == "plain");
  CHECK(valid_utf8("caf\xC3\xA9 \xE2\x8C\x98 \xF0\x9F\x99\x82") == "caf\xC3\xA9 \xE2\x8C\x98 \xF0\x9F\x99\x82");
  CHECK(valid_utf8("a\xFF"
                   "b") ==
        "a\xEF\xBF\xBD"
        "b");
  CHECK(valid_utf8("\xC0\xAF") == "\xEF\xBF\xBD\xEF\xBF\xBD");                  // overlong '/'
  CHECK(valid_utf8("\xED\xA0\x80") == "\xEF\xBF\xBD\xEF\xBF\xBD\xEF\xBF\xBD");  // surrogate
  CHECK(valid_utf8("\xF4\x90\x80\x80").starts_with("\xEF\xBF\xBD"));            // past U+10FFFF
  CHECK(valid_utf8("\xE2\x8C") == "\xEF\xBF\xBD\xEF\xBF\xBD");                  // cut short
}

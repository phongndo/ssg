#pragma once

#include <string>
#include <string_view>

namespace ssg {

// `text` with each malformed UTF-8 sequence replaced by U+FFFD, so it can go
// into JSON, which must be UTF-8. Lua strings and error messages are bytes.
std::string valid_utf8(std::string_view text);

// Same as valid_utf8, mutating `text` in place (zero allocations when valid).
void ensure_valid_utf8(std::string& text);

// True if `text` is already well-formed UTF-8.
bool is_valid_utf8(std::string_view text) noexcept;

}  // namespace ssg

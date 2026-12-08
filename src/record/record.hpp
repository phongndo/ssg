#pragma once

// A recording begins at Started and holds the reducer's events, one JSON
// object per line. Title fields, pointer coordinates and store values are
// redacted. Lua results and timer events let replay check reducer decisions.

#include <expected>
#include <string>
#include <string_view>

#include "core/model.hpp"

namespace ssg::record {

// One redacted line for `event`, without its trailing newline.
std::string line(const Event& event);

// The event a line holds.
std::expected<Event, std::string> parse(std::string_view line);

}  // namespace ssg::record

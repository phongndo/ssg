#pragma once

// Recordings: the events a daemon's reducer saw, one JSON object per line,
// so a run can be replayed exactly. A recording starts with the daemon, at
// its Started event; Lua results and timers arrive as events, so replaying
// the file through reduce() reproduces every state the daemon was in.
//
// Window titles are left out: a recording says which apps and windows
// existed, where, and which bound keys were pressed, but not what was in them.

#include <expected>
#include <string>
#include <string_view>

#include "core/model.hpp"

namespace ssg::record {

// One line for `event`, without its trailing newline. Titles are blanked.
std::string line(const Event& event);

// The event a line holds.
std::expected<Event, std::string> parse(std::string_view line);

}  // namespace ssg::record

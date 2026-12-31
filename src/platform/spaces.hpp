#pragma once

// Which Desktop (Space) a window is on, and which Desktop each display
// shows. macOS publishes neither; SkyLight, the private framework behind the
// window server, answers both. The calls only read, work with SIP on, and
// are looked up at run time: on a macOS without them, every answer is 0 and
// ssg treats the Mac as one Desktop.

#include <cstdint>
#include <set>

namespace ssg::platform::spaces {

// Whether SkyLight's Desktop calls were found.
bool available();

// True when SkyLight reports an active native Space transition on any
// display. Unavailable detection falls back to normal screen notifications.
bool animating();

// The Desktop a window is on: 0 if it is on none (closed, or hidden away),
// on every Desktop, or unknown.
std::uint64_t of_window(std::uint32_t window);

// The Desktop each display shows now.
std::set<std::uint64_t> showing();

// The Desktop display `display` (a CGDirectDisplayID) shows, or 0.
std::uint64_t showing_on(std::uint32_t display);

// Whether the window server still has a window: one missing from an app's
// Accessibility list may be on a Desktop not showing, or gone.
bool exists(std::uint32_t window);

}  // namespace ssg::platform::spaces

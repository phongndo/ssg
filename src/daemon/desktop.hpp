#pragma once

#include "config/config.hpp"
#include "platform/status.hpp"

namespace ssg {

// Small, read-only projections of the same snapshots as state and explain.
// Window titles are used only in the local inspector.
const Window* focused_window(const State& s);
platform::MenuState menu_state(const State& state, const Capabilities& caps, const config::TileStatus* tiles,
                               bool transitioning);
std::string describe_policy(std::string_view policy);
platform::Inspection inspection(const Window& window, const config::World& world, std::string_view policy);

}  // namespace ssg

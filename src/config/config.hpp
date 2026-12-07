#pragma once

#include <chrono>
#include <expected>
#include <string>
#include <vector>

#include "core/model.hpp"

namespace ssg::config {

// $SSG_CONFIG, else $XDG_CONFIG_HOME/ssg/init.lua, else ~/.config/ssg/init.lua.
std::string default_path();

// Runs a Lua config and returns the bindings it makes. A config either loads
// whole or fails with a message naming the file and line; it never half loads.
// A config that runs longer than `limit` is stopped, so a stray loop cannot
// hang the daemon.
std::expected<std::vector<Binding>, std::string> load(const std::string& path,
                                                      std::chrono::milliseconds limit = std::chrono::seconds(1));

}  // namespace ssg::config

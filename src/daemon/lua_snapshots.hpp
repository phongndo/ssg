#pragma once

#include <algorithm>
#include <array>
#include <memory>

#include "config/config.hpp"

namespace ssg {

// Each reducer event shares one snapshot among its Lua callbacks. Jobs on
// the serial queue own it until they finish; a stalled job limits how many
// later events can retain copies of the windows and store.
class LuaSnapshots {
 public:
  static constexpr std::size_t capacity = 16;

  // Called on the main thread. Only copy the world once a slot is available.
  template <class ReadWorld>
  std::shared_ptr<const config::World> capture(ReadWorld read_world) {
    auto slot = std::ranges::find_if(slots_, [](const auto& ref) { return ref.expired(); });
    if (slot == slots_.end()) return {};
    auto world = std::make_shared<const config::World>(read_world());
    *slot = world;
    return world;
  }

 private:
  std::array<std::weak_ptr<const config::World>, capacity> slots_;
};

}  // namespace ssg

#pragma once
#include "core/model.hpp"

namespace ssg::platform {
// WindowServer order includes panels that aren't Accessibility windows.
struct Layer {
  WindowId id;
  Pid pid;
  Rect frame;
  bool background = false;
};
using Layers = std::vector<Layer>;
std::optional<Layers> window_layers();
}  // namespace ssg::platform

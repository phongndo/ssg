#pragma once

#include <functional>
#include <memory>
#include <string>

#include "core/model.hpp"

namespace ssg::platform {

enum class MenuAction { Pause, Resume, Inspect, Stack, Split, Scroll, Undo, Redo, Outline, Reload, Access, Quit };

struct MenuState {
  std::string desktop;
  std::string layout;
  std::string notice;
  bool paused = false;
  bool access = false;
  bool inspect = false;
  bool editable = false;
  bool undo = false;
  bool redo = false;
  bool outline = false;
  bool foreground = false;
};

struct Inspection {
  Window window;
  std::string bundle;
  std::string display;
  std::string layout;
  std::string decision;
  std::string reason;
  std::size_t group_size = 0;
};

// Constructed only by an interactive daemon. All methods run on the main
// thread. Opening the menu requests one asynchronous desktop snapshot.
class StatusMenu {
 public:
  StatusMenu(std::function<void()> open, std::function<void(MenuAction)> choose);
  ~StatusMenu();
  void set_paused(bool paused);
  void show(const MenuState& status);
  void inspect(const Inspection& info);
  void dismiss_inspection();
  void notice(const std::string& message);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace ssg::platform

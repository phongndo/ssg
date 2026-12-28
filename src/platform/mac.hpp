#pragma once

// The macOS side of ssg: everything that talks to the system. Events these
// types report reach the daemon through `Post`, which they may call from any
// thread and even while the daemon is performing an effect; the daemon queues
// each event for its main thread.

#include <dispatch/dispatch.h>

#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "core/model.hpp"

namespace ssg::platform {

// Monotonic time, as the core expects on every event.
Time now();

// Drive AppKit's display notifications without opening a window.
void run_loop();
void stop_loop();

// Runs `fn` on the main thread's queue.
void on_main(std::function<void()> fn);
// Runs `fn` on the main thread at monotonic time `at`.
void on_main_at(Time at, std::function<void()> fn);

using Post = std::function<void(Event)>;

// Checks what ssg may do. With `prompt`, macOS asks for Accessibility if it
// has not been granted.
Capabilities probe(bool prompt);

// Writes to stderr and the unified log (subsystem dev.ssg).
void log(Log::Level level, std::string_view message);

// A keyboard event tap on its own thread. It swallows key presses that match
// a binding and posts them as KeyDown; every other key passes untouched.
class HotkeyTap {
 public:
  // With `listen_only`, keys are reported but never swallowed.
  static std::expected<std::unique_ptr<HotkeyTap>, std::string> start(bool listen_only, Post post);
  ~HotkeyTap();

  // The chords to act on. Safe from any thread.
  void set_chords(std::vector<Chord> chords);

  struct Impl;

 private:
  explicit HotkeyTap(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

// Running apps, activation and launching, through NSWorkspace.
class Workspace {
 public:
  static std::unique_ptr<Workspace> start(Post post);
  ~Workspace();

  // Regular apps, the front one first, then those with windows on screen
  // front to back, then the rest.
  std::vector<RunningApp> running_apps() const;
  std::optional<Pid> front() const;

  void activate(Pid pid);
  // Asks a running app to show a window and come forward, as a click on its
  // Dock icon does.
  void reopen(Pid pid);
  // SkyLight's front-process call. False if it is unavailable or refused.
  bool force_front(Pid pid);
  void launch(const AppRef& app);

  struct Impl;

 private:
  explicit Workspace(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

// Windows and screens, through the Accessibility API. Each watched app's
// Accessibility calls run on that app's own queue, so a hung app delays only
// itself. Reports WindowsListed, WindowUpdated, WindowFocused and
// ScreensChanged; screens once at start and again when displays or the Space
// change. Main thread only.
// The attributes for ssg's serial queues: see windows.mm.
dispatch_queue_attr_t serial_queue();

class Windows {
 public:
  static std::unique_ptr<Windows> start(Post post);
  // Waits briefly for each app's queue; a hung app is left behind.
  ~Windows();

  // Starts or stops following an app's windows. Watching twice is harmless.
  void watch(Pid pid);
  void unwatch(Pid pid);

  // Sets a window's frame on its app's queue and posts a WindowFramed for the
  // call. Calls with no work (the frame already matches) skip the
  // Accessibility write; a call a later one for the window replaced answers
  // "replaced" without running. A call still queued when its app quits is
  // never answered: the reducer's deadline and AppTerminated cover it.
  void set_frame(Pid pid, WindowId id, Rect target, std::uint64_t seq);
  // Raises a window within its app, makes it the app's main window and posts
  // a WindowRaised, with the same exception as set_frame.
  void raise(Pid pid, WindowId id, std::uint64_t seq);

  struct Impl;

 private:
  explicit Windows(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace ssg::platform

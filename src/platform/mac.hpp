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

#include "core/highlight.hpp"
#include "core/model.hpp"

namespace ssg::platform {

// Monotonic time, as the core expects on every event.
Time now();

// When on_access is set, present setup until the user grants access or
// closes it. The normal, trusted service skips setup.
void run_loop(const std::function<void()>& on_access, bool has_menu);
void show_setup(const std::function<void()>& granted);
void stop_loop();

// A single click-through border. Owned and updated on the main thread.
class Highlight {
 public:
  Highlight();
  ~Highlight();
  void update(std::optional<HighlightTarget> target);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Runs `fn` on the main thread's queue.
void on_main(std::function<void()> fn);
// Runs `fn` on the main thread at monotonic time `at`.
void on_main_at(Time at, std::function<void()> fn);

using Post = std::function<void(Event)>;

// Read-only. Only an explicit setup action asks for access.
Capabilities probe();

// Writes to stderr and the unified log (subsystem dev.ssg).
void log(Log::Level level, std::string_view message);

// A keyboard event tap on its own thread. It swallows key presses that match
// a binding and posts them as KeyDown; every other key passes untouched.
class HotkeyTap {
 public:
  struct Drag {
    WindowId window;
    Time pressed;
    double x;
    double y;
  };

  // With `listen_only`, keys are reported but never swallowed.
  // Callbacks are asynchronous and must never wait on the main thread.
  static std::expected<std::unique_ptr<HotkeyTap>, std::string> start(bool listen_only, Post post,
                                                                      std::function<void()> lost,
                                                                      std::function<void()> motion);
  ~HotkeyTap();
  bool live() const;

  // The chords to act on. Safe from any thread.
  void set_chords(std::vector<Chord> chords);
  // Only the start of a real drag is signalled until a preview is available.
  // Multiple samples coalesce while one is waiting on the main thread.
  std::optional<Drag> drag(bool track);

  struct Impl;

 private:
  explicit HotkeyTap(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

// Some apps defer their AX move notification until the mouse is released.
// Check only the pressed window's public bounds, never its contents.
std::optional<Rect> drag_bounds(WindowId id, Pid owner);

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
  // Main-thread callbacks. transitioning runs once when the layout gate
  // closes, after start returns. settled updates the screen snapshot in
  // the same main-queue turn as reopening the gate.
  static std::unique_ptr<Windows> start(Post post, std::function<void()> transitioning,
                                        std::function<void(ScreensChanged)> settled);
  // Waits briefly for each app's queue; a hung app is left behind.
  ~Windows();

  // Capture before dispatching asynchronous layout work. Discard it if
  // the number is odd (paused or changing Desktops) or changed meanwhile.
  std::uint64_t layout_epoch() const;
  // An ongoing transition remains visible even while SSG is paused.
  bool transitioning() const;
  void set_paused(bool paused);

  // Starts or stops following an app's windows. Watching twice is harmless.
  void watch(Pid pid);
  void unwatch(Pid pid);

  // Sets a window's frame on its app's queue and posts a WindowFramed for the
  // call. Calls with no work (the frame already matches) skip the
  // Accessibility write; a call a later one for the window replaced answers
  // "replaced" without running. A call still queued when its app quits is
  // never answered: the reducer's deadline and AppTerminated cover it.
  void set_frame(Pid pid, WindowId id, Rect target, std::uint64_t seq, std::uint64_t generation);
  // Raises a window within its app, makes it the app's main window and posts
  // a WindowRaised, with the same exception as set_frame.
  void raise(Pid pid, WindowId id, std::uint64_t seq, std::uint64_t generation);
  void cancel_raise();
  void verify_focus(Pid pid, std::uint64_t seq);

  struct Impl;

 private:
  explicit Windows(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace ssg::platform

#pragma once

// The macOS side of ssg: everything that talks to the system. Events these
// types report reach the daemon through `Post`, which they may call from any
// thread and even while the daemon is performing an effect; the daemon queues
// each event for its main thread.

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
  // SkyLight's front-process call. False if it is unavailable or refused.
  bool force_front(Pid pid);
  void launch(const AppRef& app);

  struct Impl;

 private:
  explicit Workspace(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

}  // namespace ssg::platform

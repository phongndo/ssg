#include <ApplicationServices/ApplicationServices.h>
#include <pthread.h>
#include <pthread/qos.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <future>
#include <mutex>
#include <thread>

#include "platform/mac.hpp"

namespace ssg::platform {
namespace {
// A press and release closer than this, in points, is a click, not a drag.
constexpr double kClickSlop = 4;
}  // namespace

struct HotkeyTap::Impl {
  bool listen_only = false;
  CGPoint pressed_at{};  // where the left button last went down
  Post post;
  CFMachPortRef port = nullptr;
  CFRunLoopRef loop = nullptr;
  std::atomic<bool> stopping{false};
  std::thread thread;

  std::mutex mutex;           // guards chords
  std::vector<Chord> chords;  // sorted

  bool bound(Chord chord) {
    std::lock_guard lock(mutex);
    return std::ranges::binary_search(chords, chord);
  }

  static std::uint8_t mods_of(CGEventFlags flags) {
    std::uint8_t mods = 0;
    if (flags & kCGEventFlagMaskShift) mods |= kShift;
    if (flags & kCGEventFlagMaskControl) mods |= kCtrl;
    if (flags & kCGEventFlagMaskAlternate) mods |= kAlt;
    if (flags & kCGEventFlagMaskCommand) mods |= kCmd;
    return mods;
  }

  // Runs for every key press in the session, so it decides and returns: the
  // work a binding does happens on the main thread afterwards.
  static CGEventRef callback(CGEventTapProxy, CGEventType type, CGEventRef event, void* context) {
    auto* self = static_cast<Impl*>(context);
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
      // macOS turns off a tap it thinks is slow. Turn it back on.
      CGEventTapEnable(self->port, true);
      log(Log::Level::Error, type == kCGEventTapDisabledByTimeout
                                 ? "macOS turned the event tap off as too slow; turned it back on"
                                 : "macOS turned the event tap off for user input; turned it back on");
      return event;
    }
    // The left button: ssg only notes it, to tell a drag from other moves,
    // and a drag from a click by how far the pointer went.
    if (type == kCGEventLeftMouseDown) {
      self->pressed_at = CGEventGetLocation(event);
      self->post(PointerChanged{true, false, now(), self->pressed_at.x, self->pressed_at.y});
      return event;
    }
    if (type == kCGEventLeftMouseUp) {
      CGPoint p = CGEventGetLocation(event);
      double dx = p.x - self->pressed_at.x, dy = p.y - self->pressed_at.y;
      self->post(PointerChanged{false, dx * dx + dy * dy > kClickSlop * kClickSlop, now(), p.x, p.y});
      return event;
    }
    if (type != kCGEventKeyDown) return event;

    Chord chord{static_cast<std::uint16_t>(CGEventGetIntegerValueField(event, kCGKeyboardEventKeycode)),
                mods_of(CGEventGetFlags(event))};
    if (!self->bound(chord)) return event;

    bool repeat = CGEventGetIntegerValueField(event, kCGKeyboardEventAutorepeat) != 0;
    self->post(KeyDown{chord, repeat, now()});
    return self->listen_only ? event : nullptr;
  }

  void run(std::promise<std::string> started) {
    CGEventTapOptions options = listen_only ? kCGEventTapOptionListenOnly : kCGEventTapOptionDefault;
    port = CGEventTapCreate(
        kCGSessionEventTap, kCGHeadInsertEventTap, options,
        CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventLeftMouseDown) | CGEventMaskBit(kCGEventLeftMouseUp),
        &Impl::callback, this);
    if (!port) {
      started.set_value("macOS refused the keyboard event tap; hotkeys start once ssg has Accessibility");
      return;
    }
    CFRunLoopSourceRef source = CFMachPortCreateRunLoopSource(kCFAllocatorDefault, port, 0);
    loop = CFRunLoopGetCurrent();
    CFRunLoopAddSource(loop, source, kCFRunLoopCommonModes);
    CFRelease(source);
    CGEventTapEnable(port, true);
    started.set_value({});
    // A stop that comes before the loop starts is not lost: the flag stays set.
    // If the tap's source goes away the loop has nothing to run; stop rather than spin.
    while (!stopping.load()) {
      if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1e10, false) == kCFRunLoopRunFinished) break;
    }
    CGEventTapEnable(port, false);
    CFMachPortInvalidate(port);
    CFRelease(port);
  }
};

std::expected<std::unique_ptr<HotkeyTap>, std::string> HotkeyTap::start(bool listen_only, Post post) {
  auto impl = std::make_unique<Impl>();
  impl->listen_only = listen_only;
  impl->post = std::move(post);
  std::promise<std::string> started;
  auto result = started.get_future();
  Impl* raw = impl.get();
  impl->thread = std::thread([raw, p = std::move(started)]() mutable {
    pthread_setname_np("ssg.hotkeys");
    // The thread must keep up with typing, so it runs at the interactive QoS.
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    raw->run(std::move(p));
  });
  if (std::string error = result.get(); !error.empty()) {
    impl->thread.join();
    return std::unexpected(error);
  }
  return std::unique_ptr<HotkeyTap>(new HotkeyTap(std::move(impl)));
}

HotkeyTap::HotkeyTap(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

HotkeyTap::~HotkeyTap() {
  impl_->stopping.store(true);
  CFRunLoopStop(impl_->loop);
  impl_->thread.join();
}

void HotkeyTap::set_chords(std::vector<Chord> chords) {
  std::ranges::sort(chords);
  std::lock_guard lock(impl_->mutex);
  impl_->chords = std::move(chords);
}

}  // namespace ssg::platform

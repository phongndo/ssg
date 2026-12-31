#include <ApplicationServices/ApplicationServices.h>
#include <pthread.h>
#include <pthread/qos.h>

#include <algorithm>
#include <atomic>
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
  CGPoint pressed_at{};
  Time pressed{};
  WindowId window = 0;
  bool down = false;
  Post post;
  std::function<void()> lost;
  std::function<void()> motion;
  CFMachPortRef port = nullptr;
  CFRunLoopRef loop = nullptr;
  std::atomic<bool> stopping{false};
  std::atomic<bool> running{false};
  std::thread thread;

  std::mutex mutex;  // protects chords and the latest pointer sample
  std::vector<Chord> chords;
  std::optional<Drag> sample;
  bool track = false;
  bool pending = false;

  // Both references stay alive until join, even when the tap died on its own.
  ~Impl() {
    if (loop) CFRelease(loop);
    if (port) CFRelease(port);
  }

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

  bool travelled(CGPoint p) const {
    double dx = p.x - pressed_at.x, dy = p.y - pressed_at.y;
    return dx * dx + dy * dy > kClickSlop * kClickSlop;
  }

  void end_drag() {
    down = false;
    std::lock_guard lock(mutex);
    sample.reset();
    track = pending = false;
  }

  void dragged(CGPoint p) {
    if (!down) return;
    {
      std::lock_guard lock(mutex);
      bool first = !sample;
      if (first && !travelled(p)) return;
      sample = Drag{window, pressed, p.x, p.y};
      if (pending || (!first && !track)) return;
      pending = true;
    }
    motion();
  }

  // Runs for every key press in the session. Never invoke Lua, call AX,
  // read window geometry or wait for a main-thread reply here.
  static CGEventRef callback(CGEventTapProxy, CGEventType type, CGEventRef event, void* context) {
    auto* self = static_cast<Impl*>(context);
    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
      if (self->down) {
        self->end_drag();
        self->post(PointerChanged{false, false, now()});
      }
      CGEventTapEnable(self->port, true);
      if (!CGEventTapIsEnabled(self->port)) {
        self->running.store(false);
        CFRunLoopStop(self->loop);
      }
      return event;
    }
    if (type == kCGEventLeftMouseDown) {
      self->end_drag();
      self->down = true;
      self->pressed_at = CGEventGetLocation(event);
      self->pressed = now();
      self->window = static_cast<WindowId>(
          CGEventGetIntegerValueField(event, kCGMouseEventWindowUnderMousePointerThatCanHandleThisEvent));
      self->post(PointerChanged{true, false, self->pressed, self->pressed_at.x, self->pressed_at.y});
      return event;
    }
    if (type == kCGEventLeftMouseDragged) {
      self->dragged(CGEventGetLocation(event));
      return event;
    }
    if (type == kCGEventLeftMouseUp) {
      if (!self->down) return event;
      CGPoint p = CGEventGetLocation(event);
      self->end_drag();
      self->post(PointerChanged{false, self->travelled(p), now(), p.x, p.y});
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

  bool enabled() const { return CFMachPortIsValid(port) && CGEventTapIsEnabled(port); }

  void run(std::promise<std::string> started) {
    CGEventTapOptions options = listen_only ? kCGEventTapOptionListenOnly : kCGEventTapOptionDefault;
    port = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, options,
                            CGEventMaskBit(kCGEventKeyDown) | CGEventMaskBit(kCGEventLeftMouseDown) |
                                CGEventMaskBit(kCGEventLeftMouseUp) | CGEventMaskBit(kCGEventLeftMouseDragged),
                            &Impl::callback, this);
    CFRunLoopSourceRef source = port ? CFMachPortCreateRunLoopSource(kCFAllocatorDefault, port, 0) : nullptr;
    if (!source) {
      started.set_value("macOS refused the keyboard event tap");
      return;
    }
    loop = CFRunLoopGetCurrent();
    CFRetain(loop);
    CFRunLoopAddSource(loop, source, kCFRunLoopCommonModes);
    CFRelease(source);
    CGEventTapEnable(port, true);
    if (!enabled()) {
      CFMachPortInvalidate(port);
      started.set_value("macOS did not enable the keyboard event tap");
      return;
    }
    running.store(true);
    started.set_value({});
    // Removing the last source doesn't necessarily wake a sleeping loop.
    // A one-second bound also catches a tap silently disabled across sleep.
    while (!stopping.load() && running.load()) {
      auto result = CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1, false);
      if (result == kCFRunLoopRunFinished || !enabled()) break;
    }
    running.store(false);
    CFMachPortInvalidate(port);
    if (!stopping.load()) lost();
  }
};

std::expected<std::unique_ptr<HotkeyTap>, std::string> HotkeyTap::start(bool listen_only, Post post,
                                                                        std::function<void()> lost,
                                                                        std::function<void()> motion) {
  auto impl = std::make_unique<Impl>();
  impl->listen_only = listen_only;
  impl->post = std::move(post);
  impl->lost = std::move(lost);
  impl->motion = std::move(motion);
  std::promise<std::string> started;
  auto result = started.get_future();
  Impl* raw = impl.get();
  impl->thread = std::thread([raw, p = std::move(started)]() mutable {
    pthread_setname_np("ssg.hotkeys");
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
  // Stop on the tap thread. A direct CFRunLoopStop can be lost between
  // checking the flag and entering the run loop.
  CFRunLoopPerformBlock(impl_->loop, kCFRunLoopDefaultMode, ^{
    CFRunLoopStop(CFRunLoopGetCurrent());
  });
  CFRunLoopWakeUp(impl_->loop);
  impl_->thread.join();
}

bool HotkeyTap::live() const {
  return impl_->running.load() && impl_->enabled();
}

void HotkeyTap::set_chords(std::vector<Chord> chords) {
  std::ranges::sort(chords);
  std::lock_guard lock(impl_->mutex);
  impl_->chords = std::move(chords);
}

std::optional<HotkeyTap::Drag> HotkeyTap::drag(bool track) {
  std::lock_guard lock(impl_->mutex);
  impl_->track = track;
  impl_->pending = false;
  return impl_->sample;
}

std::optional<Rect> drag_bounds(WindowId id, Pid owner) {
  CFArrayRef list = CGWindowListCopyWindowInfo(kCGWindowListOptionIncludingWindow, id);
  if (!list) return {};
  std::optional<Rect> result;
  if (CFArrayGetCount(list) == 1) {
    auto item = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(list, 0));
    auto bounds = static_cast<CFDictionaryRef>(CFDictionaryGetValue(item, kCGWindowBounds));
    auto pid = static_cast<CFNumberRef>(CFDictionaryGetValue(item, kCGWindowOwnerPID));
    CGRect frame{};
    Pid reported = 0;
    if (pid && CFNumberGetValue(pid, kCFNumberSInt32Type, &reported) && reported == owner && bounds &&
        CGRectMakeWithDictionaryRepresentation(bounds, &frame)) {
      result = Rect{frame.origin.x, frame.origin.y, frame.size.width, frame.size.height};
    }
  }
  CFRelease(list);
  return result;
}

}  // namespace ssg::platform

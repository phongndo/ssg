// Windows and screens, through the Accessibility API.
//
// An Accessibility call blocks until the app it asks answers, so every call
// for an app runs on that app's own serial queue: a slow or hung app delays
// only itself, never the main thread or another app. Observer callbacks run on
// the main run loop and make no Accessibility calls; they queue work on the
// app's queue. At most one read per window and one listing per app wait at a
// time, so a drag that moves a window sixty times a second costs a read or
// two, not sixty.

#import <AppKit/AppKit.h>
#include <ApplicationServices/ApplicationServices.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <signal.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <set>

#include "core/geometry.hpp"
#include "core/reduce.hpp"
#include "platform/mac.hpp"
#include "platform/spaces.hpp"

namespace ssg::platform {
namespace {

// The window number behind an Accessibility element: private, but the only
// way to it. yabai and AeroSpace use it too. Looked up at run time.
using GetWindow = AXError (*)(AXUIElementRef, CGWindowID*);

GetWindow get_window() {
  static auto fn = reinterpret_cast<GetWindow>(dlsym(RTLD_DEFAULT, "_AXUIElementGetWindow"));
  return fn;
}

// Longer than any resize measured (Finder takes up to ~50 ms), so a slow call
// is not taken for a failed one, yet short enough that a hung app gives up.
constexpr float kMessagingTimeout = 1.0f;
constexpr std::size_t kMaxTitle = 512;
const CFStringRef kEnhancedUserInterface = CFSTR("AXEnhancedUserInterface");
// A just-launched app may refuse Accessibility for a moment: retry setup this
// many times, waiting 100 ms and doubling.
constexpr int kSetupAttempts = 6;
// How long shutdown waits for app queues before leaving them to exit.
constexpr auto kShutdownWait = std::chrono::milliseconds(500);
// How often every app's windows are listed again, in case a notification was
// lost.
constexpr auto kResync = std::chrono::seconds(60);

struct CFRelease_ {
  void operator()(CFTypeRef ref) const {
    if (ref) CFRelease(ref);
  }
};
template <class T>
using CF = std::unique_ptr<std::remove_pointer_t<T>, CFRelease_>;

CF<CFTypeRef> copy(AXUIElementRef element, CFStringRef name, AXError* error = nullptr) {
  CFTypeRef value = nullptr;
  AXError e = AXUIElementCopyAttributeValue(element, name, &value);
  if (error) *error = e;
  return CF<CFTypeRef>(e == kAXErrorSuccess ? value : nullptr);
}

// Up to `limit` UTF-16 units of a string, as UTF-8. Core Foundation only:
// NSString's UTF8String may autorelease a buffer, and these run on queues.
std::string text(CFTypeRef value, std::size_t limit) {
  if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return {};
  auto s = (CFStringRef)value;
  CFIndex length = std::min<CFIndex>(CFStringGetLength(s), static_cast<CFIndex>(limit));
  // Do not cut a character in two.
  if (length > 0 && length < CFStringGetLength(s)) {
    length = CFStringGetRangeOfComposedCharactersAtIndex(s, length).location;
  }
  CFIndex bytes = 0;
  CFStringGetBytes(s, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false, nullptr, 0, &bytes);
  std::string out(static_cast<std::size_t>(bytes), '\0');
  CFStringGetBytes(s, CFRangeMake(0, length), kCFStringEncodingUTF8, 0, false, reinterpret_cast<UInt8*>(out.data()),
                   bytes, nullptr);
  return out;
}

bool flag(AXUIElementRef element, CFStringRef name) {
  auto value = copy(element, name);
  return value && CFGetTypeID(value.get()) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)value.get());
}

WindowId id_of(AXUIElementRef element) {
  CGWindowID id = 0;
  if (GetWindow fn = get_window(); !fn || fn(element, &id) != kAXErrorSuccess) return 0;
  return id;
}

CFArrayRef window_attrs() {
  static CFArrayRef attrs = [] {
    const void* keys[] = {
        kAXRoleAttribute, kAXSubroleAttribute,   kAXTitleAttribute,     kAXPositionAttribute,
        kAXSizeAttribute, kAXMinimizedAttribute, CFSTR("AXFullScreen"),
    };
    return CFArrayCreate(nullptr, keys, 7, &kCFTypeArrayCallBacks);
  }();
  return attrs;
}

CFArrayRef frame_attrs() {
  static CFArrayRef attrs = [] {
    const void* keys[] = {kAXPositionAttribute, kAXSizeAttribute};
    return CFArrayCreate(nullptr, keys, 2, &kCFTypeArrayCallBacks);
  }();
  return attrs;
}

bool ax_point_or_size(CFTypeRef v, AXValueType type, void* out) {
  return v && CFGetTypeID(v) == AXValueGetTypeID() && AXValueGetType((AXValueRef)v) == type &&
         AXValueGetValue((AXValueRef)v, type, out);
}

bool ax_bool(CFTypeRef v) {
  return v && CFGetTypeID(v) == CFBooleanGetTypeID() && CFBooleanGetValue((CFBooleanRef)v);
}

std::optional<Rect> read_frame(AXUIElementRef element) {
  CFArrayRef raw = nullptr;
  if (AXUIElementCopyMultipleAttributeValues(element, frame_attrs(), 0, &raw) == kAXErrorSuccess && raw) {
    CF<CFArrayRef> values(raw);
    if (CFArrayGetCount(values.get()) == 2) {
      CGPoint origin{};
      CGSize size{};
      if (ax_point_or_size(CFArrayGetValueAtIndex(values.get(), 0), kAXValueTypeCGPoint, &origin) &&
          ax_point_or_size(CFArrayGetValueAtIndex(values.get(), 1), kAXValueTypeCGSize, &size)) {
        return Rect{origin.x, origin.y, size.width, size.height};
      }
      return std::nullopt;
    }
  }
  CGPoint origin{};
  CGSize size{};
  auto pos = copy(element, kAXPositionAttribute);
  auto sz = copy(element, kAXSizeAttribute);
  if (ax_point_or_size(pos.get(), kAXValueTypeCGPoint, &origin) &&
      ax_point_or_size(sz.get(), kAXValueTypeCGSize, &size)) {
    return Rect{origin.x, origin.y, size.width, size.height};
  }
  return std::nullopt;
}

// Reads a window, or nothing if `element` is not one: Finder's desktop, for
// one, comes back among its windows as a scroll area. A window whose position
// or size cannot be read is nothing too, unless `framed` asks for it anyway:
// then *framed says whether its frame is real.
std::optional<Window> read_window(AXUIElementRef element, Pid pid, bool* framed = nullptr) {
  CFArrayRef raw = nullptr;
  if (AXUIElementCopyMultipleAttributeValues(element, window_attrs(), 0, &raw) == kAXErrorSuccess && raw) {
    CF<CFArrayRef> values(raw);
    if (CFArrayGetCount(values.get()) == 7) {
      CFTypeRef role = CFArrayGetValueAtIndex(values.get(), 0);
      if (!role || CFGetTypeID(role) != CFStringGetTypeID() || !CFEqual(role, kAXWindowRole)) return std::nullopt;
      Window w;
      w.id = id_of(element);
      if (w.id == 0) return std::nullopt;
      w.pid = pid;
      CFTypeRef subrole = CFArrayGetValueAtIndex(values.get(), 1);
      w.standard = subrole && CFGetTypeID(subrole) == CFStringGetTypeID() && CFEqual(subrole, kAXStandardWindowSubrole);
      w.title = text(CFArrayGetValueAtIndex(values.get(), 2), kMaxTitle);
      CGPoint origin{};
      CGSize size{};
      bool read = ax_point_or_size(CFArrayGetValueAtIndex(values.get(), 3), kAXValueTypeCGPoint, &origin) &&
                  ax_point_or_size(CFArrayGetValueAtIndex(values.get(), 4), kAXValueTypeCGSize, &size);
      if (framed) *framed = read;
      if (!read && !framed) return std::nullopt;
      w.frame = {origin.x, origin.y, size.width, size.height};
      w.minimized = ax_bool(CFArrayGetValueAtIndex(values.get(), 5));
      w.fullscreen = ax_bool(CFArrayGetValueAtIndex(values.get(), 6));
      w.space = spaces::of_window(w.id);
      return w;
    }
  }

  auto role = copy(element, kAXRoleAttribute);
  if (!role || !CFEqual(role.get(), kAXWindowRole)) return std::nullopt;
  Window w;
  w.id = id_of(element);
  if (w.id == 0) return std::nullopt;
  w.pid = pid;
  auto subrole = copy(element, kAXSubroleAttribute);
  w.standard = subrole && CFEqual(subrole.get(), kAXStandardWindowSubrole);
  w.title = text(copy(element, kAXTitleAttribute).get(), kMaxTitle);
  CGPoint origin{};
  CGSize size{};
  auto value_of = [&](CFStringRef name, AXValueType type, void* out) {
    auto v = copy(element, name);
    return ax_point_or_size(v.get(), type, out);
  };
  bool read = value_of(kAXPositionAttribute, kAXValueTypeCGPoint, &origin) &&
              value_of(kAXSizeAttribute, kAXValueTypeCGSize, &size);
  if (framed) *framed = read;
  if (!read && !framed) return std::nullopt;
  w.frame = {origin.x, origin.y, size.width, size.height};
  w.minimized = flag(element, kAXMinimizedAttribute);
  w.fullscreen = flag(element, CFSTR("AXFullScreen"));
  w.space = spaces::of_window(w.id);
  return w;
}

// Notifications on the app, and on each window.
const CFStringRef kAppNotifications[] = {kAXWindowCreatedNotification, kAXFocusedWindowChangedNotification};
const CFStringRef kWindowNotifications[] = {kAXUIElementDestroyedNotification,
                                            kAXMovedNotification,
                                            kAXResizedNotification,
                                            kAXTitleChangedNotification,
                                            kAXWindowMiniaturizedNotification,
                                            kAXWindowDeminiaturizedNotification};

void on_notification(AXObserverRef, AXUIElementRef element, CFStringRef name, void* refcon);

}  // namespace

// Serial, with an autorelease pool around each block: queues made with
// dispatch_queue_create otherwise inherit the global queues' "never", and an
// object a system call autoreleases would live as long as the worker thread.
dispatch_queue_attr_t serial_queue() {
  return dispatch_queue_attr_make_with_autorelease_frequency(DISPATCH_QUEUE_SERIAL,
                                                             DISPATCH_AUTORELEASE_FREQUENCY_WORK_ITEM);
}

namespace {

// One watched app. Fields marked "queue" are used on `queue` only.
class App : public std::enable_shared_from_this<App> {
 public:
  static dispatch_queue_t make_queue(Pid pid) {
    char label[32];
    std::snprintf(label, sizeof label, "dev.ssg.ax.%d", pid);
    return dispatch_queue_create(label, serial_queue());
  }

  App(Pid pid, Post post)
      : pid_(pid),
        post_(std::move(post)),
        queue_(make_queue(pid)),
        reading_(CFSetCreateMutable(nullptr, 0, &kCFTypeSetCallBacks)) {}

  ~App() { CFRelease(reading_); }  // ARC releases the queue

  App(const App&) = delete;
  App& operator=(const App&) = delete;

  Pid pid() const { return pid_; }
  dispatch_queue_t queue() const { return queue_; }
  bool closed() const { return closed_; }

  void start() {
    run([](App& app) { app.setup(); });
  }

  // From the main thread: the app quit or ssg is stopping. Callbacks and
  // queued work do nothing from now on; `then` runs on the queue after the
  // app's Accessibility objects are released.
  void close(dispatch_group_t group) {
    closed_ = true;
    auto self = shared_from_this();
    auto* job = new std::shared_ptr<App>(self);
    auto work = [](void* context) {
      std::unique_ptr<std::shared_ptr<App>> app(static_cast<std::shared_ptr<App>*>(context));
      (*app)->teardown();
      // Drop the last reference on the main thread, after any callback that
      // is running there with this app as its refcon.
      auto* last = new std::shared_ptr<App>(std::move(*app));
      dispatch_async_f(dispatch_get_main_queue(), last, [](void* p) { delete static_cast<std::shared_ptr<App>*>(p); });
    };
    if (group) {
      dispatch_group_async_f(group, queue_, job, work);
    } else {
      dispatch_async_f(queue_, job, work);
    }
  }

  // The callbacks below run on the main thread and only queue work.

  void request_listing() {
    if (closed_ || listing_.exchange(true)) return;
    run([](App& app) {
      app.listing_ = false;
      app.list();
    });
  }

  void request_focus() {
    if (closed_ || focusing_.exchange(true)) return;
    run([](App& app) {
      app.focusing_ = false;
      app.read_focus();
    });
  }

  void request_frame(WindowId id, Rect target, std::uint64_t seq) {
    if (closed_) {
      post_(WindowFramed{id, seq, std::nullopt, "its app is gone", now()});
      return;
    }
    {
      std::lock_guard lock(mu_);
      latest_frame_[id] = seq;
    }
    // The request times out after kFrameTimeout; a set still queued then
    // (the app's queue was stuck) must not move the window later.
    Time expires = now() + kFrameTimeout;
    run([id, target, seq, expires](App& app) {
      {
        std::lock_guard lock(app.mu_);
        auto it = app.latest_frame_.find(id);
        if (it == app.latest_frame_.end() || it->second != seq) {
          app.post_(WindowFramed{id, seq, std::nullopt, "replaced", now()});
          return;
        }
        app.latest_frame_.erase(it);
      }
      if (now() > expires) {
        app.post_(WindowFramed{id, seq, std::nullopt, "expired before the app's queue reached it", now()});
        return;
      }
      app.set_frame(id, target, seq);
    });
  }

  void request_raise(WindowId id, std::uint64_t seq) {
    if (closed_) {
      post_(WindowRaised{id, seq, "its app is gone", now()});
      return;
    }
    run([id, seq](App& app) { app.raise(id, seq); });
  }

  void request_read(AXUIElementRef element) {
    if (closed_) return;
    {
      std::lock_guard lock(mu_);
      if (CFSetContainsValue(reading_, element)) return;
      CFSetAddValue(reading_, element);
    }
    // The job owns a reference, released when it is destroyed: run() skips
    // the body once the app has closed, and the reference must not leak then.
    CFRetain(element);
    run([element = CF<AXUIElementRef>(element)](App& app) {
      {
        std::lock_guard lock(app.mu_);
        CFSetRemoveValue(app.reading_, element.get());
      }
      if (auto w = read_window(element.get(), app.pid_)) app.post_(WindowUpdated{std::move(*w), now()});
    });
  }

 private:
  // Runs `fn` on the queue unless the app has closed by then.
  template <class F>
  void run(F fn) {
    struct Job {
      std::shared_ptr<App> app;
      F fn;
    };
    auto* job = new Job{shared_from_this(), std::move(fn)};
    dispatch_async_f(queue_, job, [](void* context) {
      std::unique_ptr<Job> j(static_cast<Job*>(context));
      if (!j->app->closed_) j->fn(*j->app);
    });
  }

  void retry_setup() {
    if (++attempts_ >= kSetupAttempts) return;
    setup_after(attempts_);
  }

  // Runs setup again after the attempt'th backoff: 100 ms, doubling.
  void setup_after(int attempt) {
    auto delay = std::chrono::milliseconds(100) * (1 << (attempt - 1));
    auto* job = new std::shared_ptr<App>(shared_from_this());
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, std::chrono::nanoseconds(delay).count()), queue_, job,
                     [](void* context) {
                       std::unique_ptr<std::shared_ptr<App>> app(static_cast<std::shared_ptr<App>*>(context));
                       if (!(*app)->closed_) (*app)->setup();
                     });
  }

  // queue
  void setup() {
    if (!element_) element_.reset(AXUIElementCreateApplication(pid_));
    if (!observer_) {
      AXObserverRef observer = nullptr;
      if (AXObserverCreate(pid_, &on_notification, &observer) != kAXErrorSuccess) return retry_setup();
      observer_.reset(observer);
    }
    // An app may not support a notification (some have no focused-window
    // one): that one is skipped for good. Others that fail for now are tried
    // again later; the ones that worked are delivered meanwhile.
    bool failed = false;
    for (CFStringRef name : kAppNotifications) {
      AXError e = AXObserverAddNotification(observer_.get(), element_.get(), name, this);
      if (e != kAXErrorSuccess && e != kAXErrorNotificationAlreadyRegistered && e != kAXErrorNotificationUnsupported) {
        failed = true;
      }
    }
    if (!source_added_) {
      CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer_.get()), kCFRunLoopDefaultMode);
      source_added_ = true;
    }
    if (failed && ++notify_attempts_ < kSetupAttempts) setup_after(notify_attempts_);
    list();
  }

  // queue
  void list() {
    if (!element_) return;
    AXError error = kAXErrorSuccess;
    auto array = copy(element_.get(), kAXWindowsAttribute, &error);
    if (!array) {
      // Not ready yet: try again later. Any other failure keeps the windows
      // ssg knows; an app with none answers with an empty list instead.
      if (error == kAXErrorCannotComplete) retry_setup();
      return;
    }
    attempts_ = 0;

    std::vector<Window> windows;
    std::map<WindowId, CF<AXUIElementRef>> seen;
    CFArrayRef items = array && CFGetTypeID(array.get()) == CFArrayGetTypeID() ? (CFArrayRef)array.get() : nullptr;
    for (CFIndex i = 0; items && i < CFArrayGetCount(items) && windows.size() < kMaxWindowsPerApp; ++i) {
      auto element = (AXUIElementRef)CFArrayGetValueAtIndex(items, i);
      bool framed = false;
      auto w = read_window(element, pid_, &framed);
      if (!w || seen.contains(w->id)) continue;
      // A frame that cannot be read right now: keep the last one read, so
      // the window neither closes nor jumps to 0,0; a window never read yet
      // waits for the next listing.
      if (!framed) {
        auto last = frames_.find(w->id);
        if (last == frames_.end()) continue;
        w->frame = last->second;
      }
      CFRetain(element);
      seen.emplace(w->id, CF<AXUIElementRef>(element));
      windows.push_back(std::move(*w));
    }

    // Follow new windows; stop following closed ones.
    for (auto& [id, element] : seen) {
      if (windows_.contains(id)) continue;
      for (CFStringRef name : kWindowNotifications) {
        AXObserverAddNotification(observer_.get(), element.get(), name, this);
      }
    }
    for (auto& [id, element] : windows_) {
      if (seen.contains(id)) continue;
      for (CFStringRef name : kWindowNotifications) AXObserverRemoveNotification(observer_.get(), element.get(), name);
    }
    // A window macOS stopped listing is on a Desktop not showing if the
    // window server still has it there; otherwise it closed.
    std::vector<WindowId> elsewhere;
    if (spaces::available()) {
      std::set<WindowId> missing = elsewhere_;
      for (const auto& [id, element] : windows_) missing.insert(id);
      std::set<std::uint64_t> showing = spaces::showing();
      for (WindowId id : missing) {
        if (seen.contains(id) || !spaces::exists(id)) continue;
        std::uint64_t space = spaces::of_window(id);
        if (space != 0 && !showing.contains(space)) elsewhere.push_back(id);
      }
    }
    elsewhere_ = {elsewhere.begin(), elsewhere.end()};
    windows_ = std::move(seen);
    frames_.clear();
    for (const auto& w : windows) frames_[w.id] = w.frame;

    post_(WindowsListed{pid_, std::move(windows), focused_id(), now(), std::move(elsewhere)});
  }

  // queue
  std::optional<WindowId> focused_id() {
    auto focused = copy(element_.get(), kAXFocusedWindowAttribute);
    if (!focused || CFGetTypeID(focused.get()) != AXUIElementGetTypeID()) return std::nullopt;
    WindowId id = id_of((AXUIElementRef)focused.get());
    return id ? std::optional(id) : std::nullopt;
  }

  // queue
  void read_focus() {
    if (!element_) return;
    AXError error = kAXErrorSuccess;
    auto focused = copy(element_.get(), kAXFocusedWindowAttribute, &error);
    if (focused && CFGetTypeID(focused.get()) == AXUIElementGetTypeID()) {
      if (WindowId id = id_of((AXUIElementRef)focused.get())) post_(WindowFocused{pid_, id, now()});
      return;
    }
    // The app answered that no window has focus (all closed or minimized):
    // say so. Any other failure says nothing either way.
    if (error == kAXErrorNoValue || (error == kAXErrorSuccess && !focused)) post_(WindowFocused{pid_, 0, now()});
  }

  // queue: the element for a window, listing again once if ssg does not
  // follow it yet (it opened a moment ago).
  AXUIElementRef element_for(WindowId id) {
    auto it = windows_.find(id);
    if (it == windows_.end()) {
      list();
      it = windows_.find(id);
    }
    return it == windows_.end() ? nullptr : it->second.get();
  }

  // queue. Size is the slow call (4-47 ms measured; moving takes ~1 ms), so
  // it runs only when the size differs. It runs before the move, so a window
  // that grows does not first stick out past the screen, and again after it
  // if the app clamped it to room it had before moving.
  void set_frame(WindowId id, Rect target, std::uint64_t seq) {
    AXUIElementRef element = element_for(id);
    if (!element) {
      post_(WindowFramed{id, seq, std::nullopt, "no such window", now()});
      return;
    }
    auto before = read_frame(element);
    if (!before) {
      post_(WindowFramed{id, seq, std::nullopt, "the window could not be read", now()});
      return;
    }
    CGPoint origin{target.x, target.y};
    CGSize size{target.w, target.h};
    bool resize = before->w != target.w || before->h != target.h;
    bool move = before->x != target.x || before->y != target.y;
    // With AXEnhancedUserInterface on (VoiceOver and some tools set it),
    // Chromium and Electron apps animate a resize: ~90 ms on screen instead of
    // ~9 (Helium, Spotify; measured December 2026). Turn it off for the set
    // and back on after, as yabai does. Reading it costs one call.
    bool enhanced = (resize || move) && flag(element_.get(), kEnhancedUserInterface);
    if (enhanced) AXUIElementSetAttributeValue(element_.get(), kEnhancedUserInterface, kCFBooleanFalse);
    auto set = [&](CFStringRef name, AXValueType type, const void* value) {
      CF<AXValueRef> v(AXValueCreate(type, value));
      return AXUIElementSetAttributeValue(element, name, v.get());
    };
    AXError error = kAXErrorSuccess;
    if (resize) error = set(kAXSizeAttribute, kAXValueTypeCGSize, &size);
    if (move && error == kAXErrorSuccess) error = set(kAXPositionAttribute, kAXValueTypeCGPoint, &origin);
    auto after = read_window(element, pid_);
    if (resize && move && error == kAXErrorSuccess && after &&
        (after->frame.w != target.w || after->frame.h != target.h)) {
      set(kAXSizeAttribute, kAXValueTypeCGSize, &size);
      after = read_window(element, pid_);
    }
    if (enhanced) AXUIElementSetAttributeValue(element_.get(), kEnhancedUserInterface, kCFBooleanTrue);
    if (error != kAXErrorSuccess) {
      post_(WindowFramed{id, seq, std::move(after), std::format("the app refused (AXError {})", int(error)), now()});
      return;
    }
    post_(WindowFramed{id, seq, std::move(after), "", now()});
  }

  // queue
  void raise(WindowId id, std::uint64_t seq) {
    AXUIElementRef element = element_for(id);
    if (!element) {
      post_(WindowRaised{id, seq, "no such window", now()});
      return;
    }
    AXError error = AXUIElementPerformAction(element, kAXRaiseAction);
    if (error == kAXErrorSuccess) error = AXUIElementSetAttributeValue(element, kAXMainAttribute, kCFBooleanTrue);
    post_(WindowRaised{id, seq, error == kAXErrorSuccess ? "" : std::format("the app refused (AXError {})", int(error)),
                       now()});
  }

  // queue
  void teardown() {
    if (observer_ && source_added_) {
      CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer_.get()), kCFRunLoopDefaultMode);
    }
    windows_.clear();
    observer_.reset();
    element_.reset();
  }

  const Pid pid_;
  const Post post_;
  const dispatch_queue_t queue_;
  std::atomic<bool> closed_{false};
  std::atomic<bool> listing_{false};
  std::atomic<bool> focusing_{false};
  std::mutex mu_;
  CFMutableSetRef reading_;                         // window elements with a read queued; under mu_
  std::map<WindowId, std::uint64_t> latest_frame_;  // the newest set per window; under mu_

  // queue
  CF<AXUIElementRef> element_;
  CF<AXObserverRef> observer_;
  bool source_added_ = false;
  int attempts_ = 0;
  int notify_attempts_ = 0;                         // retries of notifications that failed for now
  std::map<WindowId, Rect> frames_;                 // the last frame read of each listed window; queue only
  std::map<WindowId, CF<AXUIElementRef>> windows_;  // the windows followed
  std::set<WindowId> elsewhere_;                    // windows on a Desktop not showing
};

// Main thread, from the main run loop.
void on_notification(AXObserverRef, AXUIElementRef element, CFStringRef name, void* refcon) {
  auto* app = static_cast<App*>(refcon);
  if (CFEqual(name, kAXWindowCreatedNotification) || CFEqual(name, kAXUIElementDestroyedNotification)) {
    app->request_listing();
  } else if (CFEqual(name, kAXFocusedWindowChangedNotification)) {
    app->request_focus();
  } else {
    app->request_read(element);
  }
}

}  // namespace

struct Windows::Impl {
  Post post;
  std::map<Pid, std::shared_ptr<App>> apps;
  id space_observer = nil;
  id wake_observer = nil;
  id activation_observer = nil;
  id screen_observer = nil;
  NSTimer* dock_check = nil;
  NSTimer* dock_hide = nil;
  bool refreshed_dock = false;
  std::set<std::uint64_t> showing;  // the Desktops on screen, as last seen
  dispatch_source_t resync = nil;
  // The kernel's word that each followed app's process has exited. NSWorkspace
  // also says when an app quits, but its notifications can arrive out of
  // order, and an activation handled after the quit would bring a dead app
  // back; the exit of a process cannot be undone.
  std::map<Pid, dispatch_source_t> exits;

  void watch_exit(Pid pid) {
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC, static_cast<uintptr_t>(pid),
                                                      DISPATCH_PROC_EXIT, dispatch_get_main_queue());
    Post report = post;
    dispatch_source_set_event_handler(source, ^{
      report(AppTerminated{pid, now()});
    });
    dispatch_resume(source);
    exits[pid] = source;
    // Gone before the watch began: say so now, after the launch that named it.
    if (::kill(pid, 0) != 0 && errno == ESRCH) post(AppTerminated{pid, now()});
  }

  void unwatch_exit(Pid pid) {
    auto it = exits.find(pid);
    if (it == exits.end()) return;
    dispatch_source_cancel(it->second);
    exits.erase(it);
  }

  // Lists every app's windows again. Each listing is coalesced and runs on
  // its app's queue; windows that did not change produce no hooks.
  void relist() {
    for (auto& [pid, app] : apps) app->request_listing();
    screen_changed();
  }

  std::vector<Screen> screens() const {
    std::vector<Screen> out;
    NSArray<NSScreen*>* all = NSScreen.screens;
    if (all.count == 0) return out;
    double main_height = all[0].frame.size.height;  // the first screen has the menu bar
    for (NSScreen* s in all) {
      auto rect = [&](NSRect r) {
        return from_appkit({r.origin.x, r.origin.y, r.size.width, r.size.height}, main_height);
      };
      Screen screen;
      screen.id = [s.deviceDescription[@"NSScreenNumber"] unsignedIntValue];
      screen.name = text((__bridge CFTypeRef)s.localizedName, 128);
      screen.frame = rect(s.frame);
      screen.visible = rect(s.visibleFrame);
      screen.space = spaces::showing_on(screen.id);
      out.push_back(std::move(screen));
    }
    return out;
  }

  // On macOS 27, losing a Dock tile as Mission Control closes can leave
  // AppKit enforcing a visible Dock's height even after the Dock hides.
  // Check again after the animation. Never toggle the user's preferences.
  static bool dock_reserved() {
    if (@available(macOS 27.0, *)) {
      for (NSScreen* screen in NSScreen.screens) {
        if (NSMinY(screen.visibleFrame) - NSMinY(screen.frame) <= screen.safeAreaInsets.bottom + 1) continue;
        CFStringRef dock = CFSTR("com.apple.dock");
        if (!CFPreferencesGetAppBooleanValue(CFSTR("autohide"), dock, nullptr)) return false;
        CF<CFTypeRef> edge(CFPreferencesCopyAppValue(CFSTR("orientation"), dock));
        return !edge || CFEqual(edge.get(), CFSTR("bottom"));
      }
    }
    return false;
  }

  void remove_dock_tile() {
    if (!dock_hide) return;
    [dock_hide invalidate];
    dock_hide = nil;
    if (![NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited]) {
      log(Log::Level::Error, "could not remove the temporary Dock tile");
    }
  }

  void refresh_dock() {
    dock_check = nil;
    if (!dock_reserved() || NSApp.activationPolicy != NSApplicationActivationPolicyProhibited) return;
    // A temporary tile makes the Dock publish its bounds again. Do this
    // once per stale inset, even if macOS refuses to update the bounds.
    refreshed_dock = true;
    if (![NSApp setActivationPolicy:NSApplicationActivationPolicyRegular]) {
      log(Log::Level::Error, "could not refresh the hidden Dock's reserved space");
      return;
    }
    log(Log::Level::Info, "refreshing the hidden Dock's reserved space");
    auto hide = ^(NSTimer*) {
      remove_dock_tile();
    };
    dock_hide = [NSTimer scheduledTimerWithTimeInterval:0.7 repeats:NO block:hide];
  }

  void screen_changed() {
    post(ScreensChanged{screens(), now()});
    if (!dock_reserved()) {
      [dock_check invalidate];
      dock_check = nil;
      refreshed_dock = false;
      return;
    }
    if (refreshed_dock || dock_check) return;
    auto check = ^(NSTimer*) {
      refresh_dock();
    };
    dock_check = [NSTimer scheduledTimerWithTimeInterval:0.75 repeats:NO block:check];
  }
};

std::unique_ptr<Windows> Windows::start(Post post) {
  // One timeout for every element ssg creates (process-global).
  static std::once_flag timeout_once;
  std::call_once(timeout_once, [] {
    CF<AXUIElementRef> system(AXUIElementCreateSystemWide());
    AXUIElementSetMessagingTimeout(system.get(), kMessagingTimeout);
  });

  auto impl = std::make_unique<Impl>();
  impl->post = std::move(post);
  Impl* raw = impl.get();
  // macOS reports windows on the Spaces on screen; after a Space change, list
  // every app again.
  NSNotificationCenter* center = NSWorkspace.sharedWorkspace.notificationCenter;
  impl->space_observer = [center addObserverForName:NSWorkspaceActiveSpaceDidChangeNotification
                                             object:nil
                                              queue:NSOperationQueue.mainQueue
                                         usingBlock:^(NSNotification*) {
                                           raw->relist();
                                         }];
  // Notifications can be lost (around sleep, or by an app that misbehaves),
  // and the cache would stay wrong until that app's next event. Re-list after
  // waking, and every kResync as a backstop: a few milliseconds of work per
  // app on its own queue.
  impl->wake_observer = [center addObserverForName:NSWorkspaceDidWakeNotification
                                            object:nil
                                             queue:NSOperationQueue.mainQueue
                                        usingBlock:^(NSNotification*) {
                                          raw->relist();
                                        }];
  // macOS does not send ssg its Desktop-changed notification (ssg is not an
  // app with a Dock icon), but a Desktop change makes some app active: ask
  // SkyLight which Desktops show, and list again when that changed.
  impl->showing = spaces::showing();
  impl->activation_observer = [center addObserverForName:NSWorkspaceDidActivateApplicationNotification
                                                  object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification*) {
                                                std::set<std::uint64_t> now_showing = spaces::showing();
                                                if (now_showing == raw->showing) return;
                                                raw->showing = std::move(now_showing);
                                                raw->relist();
                                              }];
  impl->resync = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
  auto every = std::chrono::nanoseconds(kResync).count();
  dispatch_source_set_timer(impl->resync, dispatch_time(DISPATCH_TIME_NOW, every), every, every / 6);
  dispatch_source_set_event_handler(impl->resync, ^{
    raw->relist();
  });
  dispatch_resume(impl->resync);
  raw->screen_observer =
      [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                                      object:nil
                                                       queue:NSOperationQueue.mainQueue
                                                  usingBlock:^(NSNotification*) {
                                                    raw->screen_changed();
                                                  }];
  raw->screen_changed();
  return std::unique_ptr<Windows>(new Windows(std::move(impl)));
}

Windows::Windows(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Windows::~Windows() {
  [NSNotificationCenter.defaultCenter removeObserver:impl_->screen_observer];
  [impl_->dock_check invalidate];
  dispatch_source_cancel(impl_->resync);
  for (auto& [pid, source] : impl_->exits) dispatch_source_cancel(source);
  impl_->exits.clear();
  [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:impl_->space_observer];
  [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:impl_->wake_observer];
  [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:impl_->activation_observer];
  impl_->remove_dock_tile();
  // Wait a little for each app to let go; a hung app is left behind.
  dispatch_group_t group = dispatch_group_create();
  for (auto& [pid, app] : impl_->apps) app->close(group);
  impl_->apps.clear();
  dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, std::chrono::nanoseconds(kShutdownWait).count()));
}

void Windows::watch(Pid pid) {
  auto [it, added] = impl_->apps.try_emplace(pid);
  if (!added) return;
  it->second = std::make_shared<App>(pid, impl_->post);
  it->second->start();
  impl_->watch_exit(pid);
}

void Windows::set_frame(Pid pid, WindowId id, Rect target, std::uint64_t seq) {
  auto it = impl_->apps.find(pid);
  if (it == impl_->apps.end()) {
    impl_->post(WindowFramed{id, seq, std::nullopt, "ssg does not follow its app", now()});
    return;
  }
  it->second->request_frame(id, target, seq);
}

void Windows::raise(Pid pid, WindowId id, std::uint64_t seq) {
  auto it = impl_->apps.find(pid);
  if (it == impl_->apps.end()) {
    impl_->post(WindowRaised{id, seq, "ssg does not follow its app", now()});
    return;
  }
  it->second->request_raise(id, seq);
}

void Windows::unwatch(Pid pid) {
  auto it = impl_->apps.find(pid);
  if (it == impl_->apps.end()) return;
  it->second->close(nullptr);
  impl_->apps.erase(it);
  impl_->unwatch_exit(pid);
}

}  // namespace ssg::platform

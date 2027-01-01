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
#include <cmath>
#include <cstdio>
#include <format>
#include <map>
#include <memory>
#include <mutex>
#include <set>

#include "core/geometry.hpp"
#include "core/inventory.hpp"
#include "core/reduce.hpp"
#include "platform/layers.hpp"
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

// Unique across the app workers. Seed with uptime in microseconds so a
// daemon restart is unlikely to reissue a client's old numeric handles.
std::uint64_t fresh_generation() {
  static std::atomic<std::uint64_t> next{
      static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now()).count()) + 1};
  return next.fetch_add(1, std::memory_order_relaxed);
}

struct CFRelease_ {
  void operator()(CFTypeRef ref) const {
    if (ref) CFRelease(ref);
  }
};
template <class T>
using CF = std::unique_ptr<std::remove_pointer_t<T>, CFRelease_>;

// Batch only the ids the AX list could not account for. Quartz
// takes window ids in pointer-sized slots, not CFNumber objects. A null or
// malformed answer cannot corroborate any omission.
std::optional<WindowOwners> window_owners(std::vector<const void*>& omitted) {
  if (omitted.empty()) return std::nullopt;
  CF<CFArrayRef> ids(CFArrayCreate(nullptr, omitted.data(), static_cast<CFIndex>(omitted.size()), nullptr));
  if (!ids) return std::nullopt;
  CF<CFArrayRef> entries(CGWindowListCreateDescriptionFromArray(ids.get()));
  if (!entries) return std::nullopt;
  WindowOwners owners;
  owners.reserve(omitted.size());
  for (CFIndex i = 0; i < CFArrayGetCount(entries.get()); ++i) {
    auto entry = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(entries.get(), i));
    if (!entry || CFGetTypeID(entry) != CFDictionaryGetTypeID()) return std::nullopt;
    auto number = [&](CFStringRef key, std::int64_t& result) {
      auto value = static_cast<CFNumberRef>(CFDictionaryGetValue(entry, key));
      return value && CFGetTypeID(value) == CFNumberGetTypeID() &&
             CFNumberGetValue(value, kCFNumberSInt64Type, &result);
    };
    std::int64_t id = 0, owner = 0;
    if (!number(kCGWindowNumber, id) || id <= 0 || id > UINT32_MAX || !number(kCGWindowOwnerPID, owner) || owner <= 0 ||
        owner > INT32_MAX)
      return std::nullopt;
    owners.emplace(static_cast<WindowId>(id), static_cast<Pid>(owner));
  }
  return owners;
}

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
        kAXRoleAttribute,      kAXSubroleAttribute,   kAXTitleAttribute,  kAXPositionAttribute, kAXSizeAttribute,
        kAXMinimizedAttribute, CFSTR("AXFullScreen"), CFSTR("AXMinSize"), CFSTR("AXMaxSize"),
    };
    return CFArrayCreate(nullptr, keys, 9, &kCFTypeArrayCallBacks);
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

void read_bound(CFTypeRef value, double& width, double& height) {
  CGSize bound{};
  if (!ax_point_or_size(value, kAXValueTypeCGSize, &bound)) return;
  auto valid = [](double points) { return std::isfinite(points) && points >= 1 && points <= 100000; };
  if (valid(bound.width)) width = bound.width;
  if (valid(bound.height)) height = bound.height;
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
std::optional<Window> read_window(AXUIElementRef element, Pid pid, bool* framed = nullptr, bool* incomplete = nullptr) {
  auto skip = [&](bool unknown) -> std::optional<Window> {
    if (incomplete && unknown) *incomplete = true;
    return std::nullopt;
  };
  CFArrayRef raw = nullptr;
  if (AXUIElementCopyMultipleAttributeValues(element, window_attrs(), 0, &raw) == kAXErrorSuccess && raw) {
    CF<CFArrayRef> values(raw);
    if (CFArrayGetCount(values.get()) == 9) {
      CFTypeRef role = CFArrayGetValueAtIndex(values.get(), 0);
      if (!role || CFGetTypeID(role) != CFStringGetTypeID()) return skip(true);
      if (!CFEqual(role, kAXWindowRole)) return skip(false);
      Window w;
      w.id = id_of(element);
      if (w.id == 0) return skip(true);
      w.pid = pid;
      CFTypeRef subrole = CFArrayGetValueAtIndex(values.get(), 1);
      w.subrole = text(subrole, 128);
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
      read_bound(CFArrayGetValueAtIndex(values.get(), 7), w.min_w, w.min_h);
      read_bound(CFArrayGetValueAtIndex(values.get(), 8), w.max_w, w.max_h);
      w.space = spaces::of_window(w.id);
      return w;
    }
  }

  auto role = copy(element, kAXRoleAttribute);
  if (!role || !CFEqual(role.get(), kAXWindowRole)) return skip(!role);
  Window w;
  w.id = id_of(element);
  if (w.id == 0) return skip(true);
  w.pid = pid;
  auto subrole = copy(element, kAXSubroleAttribute);
  w.subrole = text(subrole.get(), 128);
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
  read_bound(copy(element, CFSTR("AXMinSize")).get(), w.min_w, w.min_h);
  read_bound(copy(element, CFSTR("AXMaxSize")).get(), w.max_w, w.max_h);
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

// Mission Control may open and close without changing the active Space.
// Its full-display overlay has moved from Dock to WindowManager on newer
// macOS. Only inspect the owner, layer and bounds, never titles or pixels.
bool mission_control() {
  CF<CFArrayRef> windows(CGWindowListCopyWindowInfo(
      kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
  if (!windows) return false;
  for (CFIndex i = 0; i < CFArrayGetCount(windows.get()); ++i) {
    auto entry = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(windows.get(), i));
    if (!entry || CFGetTypeID(entry) != CFDictionaryGetTypeID()) continue;
    auto value = static_cast<CFNumberRef>(CFDictionaryGetValue(entry, kCGWindowLayer));
    int layer = 0;
    if (!value || CFGetTypeID(value) != CFNumberGetTypeID() || !CFNumberGetValue(value, kCFNumberIntType, &layer) ||
        (layer != 19 && layer != 20))
      continue;
    auto name = CFDictionaryGetValue(entry, kCGWindowOwnerName);
    if (!name) continue;
    OverlayOwner owner;
    if (CFEqual(name, CFSTR("Dock")))
      owner = OverlayOwner::Dock;
    else if (CFEqual(name, CFSTR("WindowManager")) || CFEqual(name, CFSTR("Window Manager")))
      owner = OverlayOwner::WindowManager;
    else
      continue;
    auto bounds = static_cast<CFDictionaryRef>(CFDictionaryGetValue(entry, kCGWindowBounds));
    CGRect frame{};
    if (!bounds || CFGetTypeID(bounds) != CFDictionaryGetTypeID() ||
        !CGRectMakeWithDictionaryRepresentation(bounds, &frame))
      continue;
    CGDirectDisplayID ids[16];
    std::uint32_t count = 0;
    if (CGGetDisplaysWithRect(frame, 16, ids, &count) != kCGErrorSuccess) continue;
    auto rect = [](CGRect r) { return Rect{r.origin.x, r.origin.y, r.size.width, r.size.height}; };
    for (std::uint32_t j = 0; j < count; ++j) {
      if (mission_overlay(owner, layer, rect(frame), rect(CGDisplayBounds(ids[j])))) return true;
    }
  }
  return false;
}

struct Epochs {
  LayoutGate gate;
  std::atomic<std::uint64_t> latest_raise{0};
  std::atomic<bool> motion_pending{false};
  // Accessed only on the main queue, cleared on shutdown. Workers hold
  // Epochs, never the lifetime of the main-thread Windows implementation.
  Windows::Impl* owner = nullptr;
  void notify_transition() const;

  // One probe per display frame across all app queues in a burst. No idle
  // polling. The time check also covers a worker resuming after a slow AX call.
  bool in_motion() {
    std::lock_guard lock(probe_mu);
    if (now() >= next_probe) {
      active = spaces::animating() || mission_control();
      next_probe = now() + std::chrono::milliseconds(16);
    }
    return active;
  }

 private:
  std::mutex probe_mu;
  Time next_probe{};
  bool active = false;
};

constexpr auto kStaleLayout = "layout paused or Desktop changed";

// One watched app. Fields marked "queue" are used on `queue` only.
class App : public std::enable_shared_from_this<App> {
 public:
  static dispatch_queue_t make_queue(Pid pid) {
    char label[32];
    std::snprintf(label, sizeof label, "dev.ssg.ax.%d", pid);
    return dispatch_queue_create(label, serial_queue());
  }

  App(Pid pid, Post post, std::shared_ptr<Epochs> epochs)
      : pid_(pid),
        post_(std::move(post)),
        epochs_(std::move(epochs)),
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

  void verify_focus(std::uint64_t seq) {
    run([seq](App& app) { app.read_focus(seq); });
  }

  void request_frame(WindowId id, Rect target, std::uint64_t seq, std::uint64_t generation) {
    const auto epoch = epochs_->gate.layout_epoch();
    if (!epochs_->gate.writable(epoch)) {
      post_(WindowFramed{id, seq, std::nullopt, kStaleLayout, now()});
      return;
    }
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
    run([id, target, seq, expires, generation, epoch](App& app) {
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
      app.set_frame(id, target, seq, generation, epoch);
    });
  }

  void request_raise(WindowId id, std::uint64_t seq, std::uint64_t generation) {
    if (closed_) {
      post_(WindowRaised{id, seq, "its app is gone", now()});
      return;
    }
    const auto epoch = epochs_->gate.layout_epoch();
    if (!epochs_->gate.writable(epoch)) {
      post_(WindowRaised{id, seq, kStaleLayout, now()});
      return;
    }
    epochs_->latest_raise = seq;
    Time expires = now() + kRaiseTimeout;
    run([id, seq, expires, generation, epoch](App& app) {
      if (now() > expires || app.epochs_->latest_raise != seq) return;
      app.raise(id, seq, generation, epoch);
    });
  }

  void request_read(AXUIElementRef element) {
    const auto inventory = epochs_->gate.inventory_epoch();
    if (closed_ || !epochs_->gate.readable(inventory)) return;
    {
      std::lock_guard lock(mu_);
      if (CFSetContainsValue(reading_, element)) return;
      CFSetAddValue(reading_, element);
    }
    // The job owns a reference, released when it is destroyed: run() skips
    // the body once the app has closed, and the reference must not leak then.
    CFRetain(element);
    run([element = CF<AXUIElementRef>(element), inventory](App& app) {
      {
        std::lock_guard lock(app.mu_);
        CFSetRemoveValue(app.reading_, element.get());
      }
      if (!app.epochs_->gate.readable(inventory)) return;
      auto w = read_window(element.get(), app.pid_);
      if (!w || app.closed_ || !app.epochs_->gate.readable(inventory)) return;
      auto it = app.windows_.find(w->id);
      if (it == app.windows_.end() || !CFEqual(it->second.get(), element.get())) return;
      w->generation = app.generations_.at(w->id);
      app.frames_[w->id] = w->frame;
      app.post_(WindowUpdated{std::move(*w), now()});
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
  void list(bool confirmation = false) {
    const auto topology = epochs_->gate.inventory_epoch();
    if (!element_ || !epochs_->gate.readable(topology) || motion_detected()) return;  // relist after stabilization
    AXError error = kAXErrorSuccess;
    auto array = copy(element_.get(), kAXWindowsAttribute, &error);
    if (!array) {
      // Not ready yet: try again later. Any other failure keeps the windows
      // ssg knows; an app with none answers with an empty list instead.
      if (error == kAXErrorCannotComplete) retry_setup();
      return;
    }
    if (CFGetTypeID(array.get()) != CFArrayGetTypeID()) return;
    attempts_ = 0;

    bool incomplete = false;
    std::vector<Window> windows;
    std::map<WindowId, CF<AXUIElementRef>> seen;
    auto items = (CFArrayRef)array.get();
    for (CFIndex i = 0; i < CFArrayGetCount(items); ++i) {
      if (windows.size() == kMaxWindowsPerApp) {
        incomplete = true;
        break;
      }
      auto element = (AXUIElementRef)CFArrayGetValueAtIndex(items, i);
      if (!element || CFGetTypeID(element) != AXUIElementGetTypeID()) {
        incomplete = true;
        continue;
      }
      bool framed = false;
      auto w = read_window(element, pid_, &framed, &incomplete);
      if (!w || seen.contains(w->id)) continue;
      // A frame that cannot be read right now: keep the last one read, so
      // the window neither closes nor jumps to 0,0; a window never read yet
      // waits for the next listing.
      if (!framed) {
        auto last = frames_.find(w->id);
        auto old = windows_.find(w->id);
        if (last == frames_.end() || old == windows_.end() || !CFEqual(old->second.get(), element)) {
          // An id alone cannot authorize reuse of another lifetime's frame.
          incomplete = true;
          continue;
        }
        w->frame = last->second;
      }
      CFRetain(element);
      seen.emplace(w->id, CF<AXUIElementRef>(element));
      windows.push_back(std::move(*w));
    }

    const auto at = now();
    auto focused = focused_id();
    // A complete list can omit an id already reassigned to a different
    // app on another Desktop. Verify ownership before interpreting Spaces.
    std::vector<const void*> omitted;
    for (const auto& [id, generation] : generations_) {
      if (!seen.contains(id)) omitted.push_back(reinterpret_cast<const void*>(static_cast<std::uintptr_t>(id)));
    }
    const auto owners = window_owners(omitted);
    if (closed_ || !epochs_->gate.readable(topology)) return;
    // Moved to an inactive Space is positive evidence. A window on a
    // showing Space might instead have closed to the background (Cmd-W
    // can keep a WindowServer object alive). Require two reliable misses.
    std::vector<WindowId> elsewhere;
    std::vector<WindowId> unconfirmed;
    std::optional<std::set<std::uint64_t>> showing;
    for (auto it = generations_.begin(); it != generations_.end();) {
      WindowId id = it->first;
      if (seen.contains(id)) {
        misses_.seen(id);
      } else {
        if (!showing) showing = spaces::showing();
        const bool exists = (!showing->empty() || owners) && spaces::exists(id);
        const auto space = !showing->empty() && exists ? spaces::of_window(id) : 0;
        const auto disposition = misses_.classify(id, pid_, at, !incomplete, owners, exists, space, *showing);
        if (disposition == MissingWindows::Disposition::Elsewhere) {
          elsewhere.push_back(id);
        } else if (disposition == MissingWindows::Disposition::Unconfirmed) {
          unconfirmed.push_back(id);
        } else {
          inactive_.erase(id);
          it = generations_.erase(it);
          continue;
        }
      }
      ++it;
    }

    // An unconfirmed window keeps its last element and notification
    // subscriptions; a retry must not re-admit it as a new lifetime.
    auto preserved = [&](WindowId id) { return std::ranges::binary_search(unconfirmed, id); };
    std::size_t held = 0;
    for (WindowId id : unconfirmed) {
      if (windows_.contains(id)) ++held;
    }
    if (windows.size() + held > kMaxWindowsPerApp) {
      std::size_t excess = windows.size() + held - kMaxWindowsPerApp;
      std::erase_if(windows, [&](const Window& w) {
        if (!excess || windows_.contains(w.id)) return false;
        --excess;
        seen.erase(w.id);
        if (generations_.contains(w.id)) elsewhere.push_back(w.id);
        return true;
      });
    }
    for (auto& [id, element] : windows_) {
      auto current = seen.find(id);
      if (current == seen.end() && preserved(id)) {
        seen.emplace(id, std::move(element));
        continue;
      }
      if (current != seen.end() && CFEqual(current->second.get(), element.get())) continue;
      for (CFStringRef name : kWindowNotifications) AXObserverRemoveNotification(observer_.get(), element.get(), name);
      if (current != seen.end())
        generations_.erase(id);
      else if (generations_.contains(id))
        inactive_.emplace(id, std::move(element));
    }
    for (auto& w : windows) {
      auto previous = windows_.find(w.id);
      auto element = seen.at(w.id).get();
      if (previous == windows_.end() || !CFEqual(previous->second.get(), element)) {
        for (CFStringRef name : kWindowNotifications) AXObserverAddNotification(observer_.get(), element, name, this);
      }
      // A number may also have been reused while its Desktop was away.
      if (auto old = inactive_.find(w.id); old != inactive_.end()) {
        if (!CFEqual(old->second.get(), element)) generations_.erase(w.id);
        inactive_.erase(old);
      }
      auto [entry, added] = generations_.try_emplace(w.id);
      if (added) entry->second = fresh_generation();
      w.generation = entry->second;
      frames_[w.id] = w.frame;
    }
    windows_ = std::move(seen);
    std::erase_if(frames_, [&](const auto& entry) { return !windows_.contains(entry.first); });
    if (closed_ || !epochs_->gate.readable(topology)) return;
    if (!unconfirmed.empty() && (!confirmation || misses_.pending()) && !confirmation_scheduled_)
      schedule_confirmation();
    post_(WindowsListed{pid_, std::move(windows), focused, at, std::move(elsewhere), std::move(unconfirmed)});
  }

  void schedule_confirmation() {
    confirmation_scheduled_ = true;
    auto* job = new std::shared_ptr<App>(shared_from_this());
    dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, std::chrono::nanoseconds(kConfirmMissing).count()), queue_, job,
                     [](void* context) {
                       std::unique_ptr<std::shared_ptr<App>> app(static_cast<std::shared_ptr<App>*>(context));
                       (*app)->confirmation_scheduled_ = false;
                       if (!(*app)->closed_) (*app)->list(true);
                     });
  }

  // queue
  std::optional<WindowId> focused_id() {
    auto focused = copy(element_.get(), kAXFocusedWindowAttribute);
    if (!focused || CFGetTypeID(focused.get()) != AXUIElementGetTypeID()) return std::nullopt;
    WindowId id = id_of((AXUIElementRef)focused.get());
    return id ? std::optional(id) : std::nullopt;
  }

  // queue
  void read_focus(std::uint64_t seq = 0) {
    const auto inventory = epochs_->gate.inventory_epoch();
    if (!element_ || !epochs_->gate.readable(inventory)) return;
    const auto at = now();
    AXError error = kAXErrorSuccess;
    auto focused = copy(element_.get(), kAXFocusedWindowAttribute, &error);
    if (!epochs_->gate.readable(inventory)) return;
    if (focused && CFGetTypeID(focused.get()) == AXUIElementGetTypeID()) {
      if (WindowId id = id_of((AXUIElementRef)focused.get())) {
        auto it = windows_.find(id);
        if (it == windows_.end() || !CFEqual(it->second.get(), focused.get())) {
          request_listing();
          return;
        }
        if (!closed_) post_(WindowFocused{pid_, id, at, seq, generations_.at(id)});
      }
      return;
    }
    // The app answered that no window has focus (all closed or minimized):
    // say so. Any other failure says nothing either way.
    if (!closed_ && (error == kAXErrorNoValue || (error == kAXErrorSuccess && !focused)))
      post_(WindowFocused{pid_, 0, at, seq});
  }

  bool motion_detected() const {
    if (epochs_->motion_pending) return true;
    if (!epochs_->in_motion()) return false;
    // A gesture can begin before a Space notification, or return to the
    // same Space without sending one. Arrange a fresh inventory either way.
    if (!epochs_->motion_pending.exchange(true)) {
      on_main([state = epochs_] {
        state->notify_transition();
        state->motion_pending = false;
      });
    }
    return true;
  }

  bool write_allowed(std::uint64_t epoch) const {
    if (closed_ || !epochs_->gate.writable(epoch) || motion_detected()) return false;
    return !closed_ && epochs_->gate.writable(epoch);
  }

  // The target may have closed or been replaced while this worker was busy.
  // Looking up an unrecognized id again could move a different window.
  AXUIElementRef element_for(WindowId id, std::uint64_t generation) const {
    auto it = windows_.find(id);
    if (it == windows_.end() || generations_.at(id) != generation) return nullptr;
    return it->second.get();
  }

  // queue. Size is the slow call (4-47 ms measured; moving takes ~1 ms), so
  // it runs only when the size differs. It runs before the move, so a window
  // that grows does not first stick out past the screen, and again after it
  // if the app clamped it to room it had before moving.
  void set_frame(WindowId id, Rect target, std::uint64_t seq, std::uint64_t generation, std::uint64_t epoch) {
    auto stale = [&] { post_(WindowFramed{id, seq, std::nullopt, kStaleLayout, now()}); };
    if (!write_allowed(epoch)) return stale();
    AXUIElementRef element = element_for(id, generation);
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
    if (!write_allowed(epoch)) return stale();
    if (enhanced) AXUIElementSetAttributeValue(element_.get(), kEnhancedUserInterface, kCFBooleanFalse);
    auto set = [&](CFStringRef name, AXValueType type, const void* value) -> AXError {
      if (!write_allowed(epoch)) return kAXErrorCannotComplete;
      CF<AXValueRef> v(AXValueCreate(type, value));
      return AXUIElementSetAttributeValue(element, name, v.get());
    };
    AXError error = kAXErrorSuccess;
    if (resize) error = set(kAXSizeAttribute, kAXValueTypeCGSize, &size);
    if (move && error == kAXErrorSuccess) error = set(kAXPositionAttribute, kAXValueTypeCGPoint, &origin);
    auto after = read_window(element, pid_);
    if (resize && move && error == kAXErrorSuccess && after &&
        (after->frame.w != target.w || after->frame.h != target.h)) {
      error = set(kAXSizeAttribute, kAXValueTypeCGSize, &size);
      after = read_window(element, pid_);
    }
    // Restore this app-wide setting even if the transition interrupted our write.
    if (enhanced) AXUIElementSetAttributeValue(element_.get(), kEnhancedUserInterface, kCFBooleanTrue);
    if (!write_allowed(epoch)) return stale();
    if (after && after->id == id) {
      after->generation = generation;
      frames_[id] = after->frame;
    }
    if (error != kAXErrorSuccess) {
      post_(WindowFramed{id, seq, std::move(after), std::format("the app refused (AXError {})", int(error)), now()});
      return;
    }
    post_(WindowFramed{id, seq, std::move(after), "", now()});
  }

  // queue
  void raise(WindowId id, std::uint64_t seq, std::uint64_t generation, std::uint64_t epoch) {
    auto stale = [&] { post_(WindowRaised{id, seq, kStaleLayout, now()}); };
    if (!write_allowed(epoch)) return stale();
    AXUIElementRef element = element_for(id, generation);
    if (!element) {
      post_(WindowRaised{id, seq, "no such window", now()});
      return;
    }
    AXError error = AXUIElementPerformAction(element, kAXRaiseAction);
    if (!write_allowed(epoch) || epochs_->latest_raise != seq) return stale();
    if (error == kAXErrorSuccess) error = AXUIElementSetAttributeValue(element, kAXMainAttribute, kCFBooleanTrue);
    if (!write_allowed(epoch)) return stale();
    post_(WindowRaised{id, seq, error == kAXErrorSuccess ? "" : std::format("the app refused (AXError {})", int(error)),
                       now()});
  }

  // queue
  void teardown() {
    if (observer_ && source_added_) {
      CFRunLoopRemoveSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer_.get()), kCFRunLoopDefaultMode);
    }
    windows_.clear();
    inactive_.clear();
    observer_.reset();
    element_.reset();
  }

  const Pid pid_;
  const Post post_;
  const std::shared_ptr<Epochs> epochs_;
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
  int notify_attempts_ = 0;                          // retries of notifications that failed for now
  std::map<WindowId, Rect> frames_;                  // the last frame read of each listed window; queue only
  std::map<WindowId, CF<AXUIElementRef>> windows_;   // the windows followed
  std::map<WindowId, CF<AXUIElementRef>> inactive_;  // identity only, no observations or writes
  std::map<WindowId, std::uint64_t> generations_;    // visible or elsewhere
  MissingWindows misses_;
  bool confirmation_scheduled_ = false;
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
  std::function<void(ScreensChanged)> settled;
  std::map<Pid, std::shared_ptr<App>> apps;
  std::shared_ptr<Epochs> epochs = std::make_shared<Epochs>();
  ScreenSamples samples;
  std::vector<Screen> settling;
  NSTimer* resample = nil;
  id space_observer = nil;
  id wake_observer = nil;
  id activation_observer = nil;
  id screen_observer = nil;
  NSTimer* dock_check = nil;
  NSTimer* dock_hide = nil;
  NSApplicationActivationPolicy prior_policy = NSApplicationActivationPolicyProhibited;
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
    auto state = epochs;
    dispatch_source_set_event_handler(source, ^{
      if (state->owner && state->owner->exits.contains(pid)) state->owner->post(AppTerminated{pid, now()});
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
  void request_listings() {
    for (auto& [pid, app] : apps) app->request_listing();
  }

  void relist() {
    if (epochs->gate.degraded())
      request_listings();
    else
      screen_changed(true);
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
      CF<CFUUIDRef> uuid(CGDisplayCreateUUIDFromDisplayID(screen.id));
      if (uuid) {
        CF<CFStringRef> label(CFUUIDCreateString(nullptr, uuid.get()));
        screen.uuid = text(label.get(), 64);
      }
      screen.frame = rect(s.frame);
      screen.visible = rect(s.visibleFrame);
      screen.space = spaces::showing_on(screen.id);
      out.push_back(std::move(screen));
    }
    // Some otherwise-identical monitors report the same identity. Do not
    // use an ambiguous UUID to restore one display's settings on another.
    std::set<std::string> seen;
    std::set<std::string> duplicates;
    for (const auto& screen : out) {
      if (!seen.insert(screen.uuid).second) duplicates.insert(screen.uuid);
    }
    for (auto& screen : out) {
      if (duplicates.contains(screen.uuid)) screen.uuid.clear();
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
    if (NSApp.activationPolicy == NSApplicationActivationPolicyRegular && ![NSApp setActivationPolicy:prior_policy]) {
      log(Log::Level::Error, "could not remove the temporary Dock tile");
    }
  }

  void refresh_dock() {
    dock_check = nil;
    if (!dock_reserved() || dock_hide || NSApp.activationPolicy == NSApplicationActivationPolicyRegular) return;
    if (epochs->in_motion()) return transition();
    // The menu-bar agent uses Accessory. Leave setup and inspector windows
    // alone while they are open, and put the agent back exactly as it was.
    for (NSWindow* window in NSApp.windows) {
      if ((window.visible || window.miniaturized) && (window.canBecomeKeyWindow || window.canBecomeMainWindow)) return;
    }
    prior_policy = NSApp.activationPolicy;
    // A temporary tile makes the Dock publish its bounds again. Do this
    // once per stale inset, even if macOS refuses to update the bounds.
    refreshed_dock = true;
    if (![NSApp setActivationPolicy:NSApplicationActivationPolicyRegular]) {
      log(Log::Level::Error, "could not refresh the hidden Dock's reserved space");
      return;
    }
    log(Log::Level::Info, "refreshing the hidden Dock's reserved space");
    auto state = epochs;
    auto hide = ^(NSTimer*) {
      if (state->owner) state->owner->remove_dock_tile();
    };
    dock_hide = [NSTimer scheduledTimerWithTimeInterval:0.7 repeats:NO block:hide];
  }

  void sample_after(double seconds) {
    if (resample && resample.fireDate.timeIntervalSinceNow <= seconds) return;
    [resample invalidate];
    auto state = epochs;
    auto again = ^(NSTimer* timer) {
      if (!state->owner || state->owner->resample != timer) return;
      state->owner->resample = nil;
      state->owner->screen_changed(true);
    };
    resample = [NSTimer scheduledTimerWithTimeInterval:seconds repeats:NO block:again];
  }

  // Native notifications can describe an intermediate screen or even a
  // cancelled swipe. Invalidate existing work immediately, then wait for a
  // quiet period before comparing the actual screens and visible Spaces.
  void transition() {
    epochs->gate.begin();
    [dock_check invalidate];
    dock_check = nil;
    samples.interrupt();
    sample_after(0.125);
  }

  void refresh_after_transition(std::vector<Screen> current) {
    settling = std::move(current);
    const auto inventory = epochs->gate.refresh();
    auto state = epochs;
    dispatch_group_t group = dispatch_group_create();
    for (auto& [pid, app] : apps) {
      app->request_listing();
      // A marker behind the coalesced listing on the same serial queue.
      dispatch_group_async_f(group, app->queue(), nullptr, [](void*) {});
    }
    // Each listing posts to main before its marker. Avoid holding every
    // app hostage to one blocked AX queue. Only the first callback for
    // the current inventory can release the layout gate.
    auto ready = ^{
      if (state->owner) state->owner->refreshed(inventory);
    };
    dispatch_group_notify(group, dispatch_get_main_queue(), ready);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 400 * NSEC_PER_MSEC), dispatch_get_main_queue(), ready);
  }

  void refreshed(std::uint64_t inventory) {
    if (!epochs->gate.refreshing() || !epochs->gate.readable(inventory)) return;
    if (epochs->in_motion() || screens() != settling) return transition();
    showing = spaces::showing();
    // Do not enqueue this update behind hotkeys or IPC requests. The
    // reducer must see the new screens before the next main-queue task.
    if (epochs->gate.settle(inventory)) settled(ScreensChanged{std::move(settling), now(), true});
  }

  void screen_changed(bool refresh = false) {
    if (resample || epochs->gate.refreshing()) return;
    if (epochs->in_motion()) return transition();
    auto current = screens();
    auto result = samples.read(current, spaces::available());
    if (result == ScreenSamples::Result::Wait || !samples.current(current)) {
      epochs->gate.begin();
      if (result == ScreenSamples::Result::Keep && epochs->gate.degrade()) request_listings();
      // During degraded operation only sample screens. No per-app AX
      // retries until a stable sample or the existing periodic resync.
      if (epochs->gate.degraded())
        sample_after(std::chrono::duration<double>(samples.retry_delay()).count());
      else
        sample_after(0.05);
      return;
    }
    if (epochs->gate.moving() || epochs->gate.degraded()) {
      refresh_after_transition(std::move(current));
    } else {
      if (result == ScreenSamples::Result::Publish) post(ScreensChanged{std::move(current), now()});
      if (refresh) request_listings();
    }
    if (!dock_reserved()) {
      [dock_check invalidate];
      dock_check = nil;
      refreshed_dock = false;
      return;
    }
    if (refreshed_dock || dock_check) return;
    auto state = epochs;
    auto check = ^(NSTimer*) {
      if (state->owner) state->owner->refresh_dock();
    };
    dock_check = [NSTimer scheduledTimerWithTimeInterval:0.75 repeats:NO block:check];
  }
};

void Epochs::notify_transition() const {
  if (owner) owner->transition();
}

std::unique_ptr<Windows> Windows::start(Post post, std::function<void(ScreensChanged)> settled) {
  // One timeout for every element ssg creates (process-global).
  static std::once_flag timeout_once;
  std::call_once(timeout_once, [] {
    CF<AXUIElementRef> system(AXUIElementCreateSystemWide());
    AXUIElementSetMessagingTimeout(system.get(), kMessagingTimeout);
  });

  auto impl = std::make_unique<Impl>();
  impl->post = std::move(post);
  impl->settled = std::move(settled);
  // An NSOperationQueue notification can already be enqueued by the time
  // we remove its observer. Keep the token, not the raw owner, in blocks.
  auto state = impl->epochs;
  state->owner = impl.get();
  auto changed = ^(NSNotification*) {
    state->notify_transition();
  };
  // macOS reports windows on the Spaces on screen; after a Space change, list
  // every app again.
  NSNotificationCenter* center = NSWorkspace.sharedWorkspace.notificationCenter;
  impl->space_observer = [center addObserverForName:NSWorkspaceActiveSpaceDidChangeNotification
                                             object:nil
                                              queue:NSOperationQueue.mainQueue
                                         usingBlock:changed];
  // Notifications can be lost (around sleep, or by an app that misbehaves),
  // and the cache would stay wrong until that app's next event. Re-list after
  // waking, and every kResync as a backstop: a few milliseconds of work per
  // app on its own queue.
  impl->wake_observer = [center addObserverForName:NSWorkspaceDidWakeNotification
                                            object:nil
                                             queue:NSOperationQueue.mainQueue
                                        usingBlock:changed];
  // macOS does not send ssg its Desktop-changed notification (ssg is not an
  // app with a Dock icon), but a Desktop change makes some app active: ask
  // SkyLight which Desktops show, and list again when that changed.
  impl->showing = spaces::showing();
  impl->activation_observer = [center addObserverForName:NSWorkspaceDidActivateApplicationNotification
                                                  object:nil
                                                   queue:NSOperationQueue.mainQueue
                                              usingBlock:^(NSNotification*) {
                                                auto* raw = state->owner;
                                                if (!raw) return;
                                                std::set<std::uint64_t> now_showing = spaces::showing();
                                                if (now_showing == raw->showing) return;
                                                raw->showing = std::move(now_showing);
                                                raw->transition();
                                              }];
  impl->resync = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
  auto every = std::chrono::nanoseconds(kResync).count();
  dispatch_source_set_timer(impl->resync, dispatch_time(DISPATCH_TIME_NOW, every), every, every / 6);
  dispatch_source_set_event_handler(impl->resync, ^{
    if (state->owner) state->owner->relist();
  });
  dispatch_resume(impl->resync);
  impl->screen_observer =
      [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidChangeScreenParametersNotification
                                                      object:nil
                                                       queue:NSOperationQueue.mainQueue
                                                  usingBlock:changed];
  impl->screen_changed();
  return std::unique_ptr<Windows>(new Windows(std::move(impl)));
}

Windows::Windows(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Windows::~Windows() {
  impl_->epochs->gate.set_paused(true);
  impl_->epochs->owner = nullptr;
  [NSNotificationCenter.defaultCenter removeObserver:impl_->screen_observer];
  [impl_->dock_check invalidate];
  [impl_->resample invalidate];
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

std::uint64_t Windows::layout_epoch() const {
  const auto& shared = *impl_->epochs;
  return shared.gate.layout_epoch() | static_cast<std::uint64_t>(shared.motion_pending.load());
}

bool Windows::transitioning() const {
  return impl_->epochs->gate.transitioning() || impl_->epochs->motion_pending.load();
}

void Windows::set_paused(bool paused) {
  impl_->epochs->gate.set_paused(paused);
}

void Windows::watch(Pid pid) {
  auto [it, added] = impl_->apps.try_emplace(pid);
  if (!added) {
    it->second->request_listing();
    return;
  }
  it->second = std::make_shared<App>(pid, impl_->post, impl_->epochs);
  it->second->start();
  impl_->watch_exit(pid);
}

void Windows::set_frame(Pid pid, WindowId id, Rect target, std::uint64_t seq, std::uint64_t generation) {
  auto it = impl_->apps.find(pid);
  if (it == impl_->apps.end()) {
    impl_->post(WindowFramed{id, seq, std::nullopt, "ssg does not follow its app", now()});
    return;
  }
  it->second->request_frame(id, target, seq, generation);
}

void Windows::raise(Pid pid, WindowId id, std::uint64_t seq, std::uint64_t generation) {
  auto it = impl_->apps.find(pid);
  if (it == impl_->apps.end()) {
    impl_->post(WindowRaised{id, seq, "ssg does not follow its app", now()});
    return;
  }
  it->second->request_raise(id, seq, generation);
}

void Windows::cancel_raise() {
  impl_->epochs->latest_raise = 0;
}

void Windows::verify_focus(Pid pid, std::uint64_t seq) {
  auto it = impl_->apps.find(pid);
  if (it != impl_->apps.end()) it->second->verify_focus(seq);
}

void Windows::unwatch(Pid pid) {
  auto it = impl_->apps.find(pid);
  if (it == impl_->apps.end()) return;
  it->second->close(nullptr);
  impl_->apps.erase(it);
  impl_->unwatch_exit(pid);
}

std::optional<Layers> window_layers() {
  CF<CFArrayRef> windows(CGWindowListCopyWindowInfo(
      kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID));
  if (!windows) return {};
  Layers result;
  for (CFIndex i = 0; i < CFArrayGetCount(windows.get()); ++i) {
    auto entry = static_cast<CFDictionaryRef>(CFArrayGetValueAtIndex(windows.get(), i));
    if (!entry || CFGetTypeID(entry) != CFDictionaryGetTypeID()) return {};
    auto number = [&](CFStringRef key, CFNumberType type, void* out) {
      auto value = static_cast<CFNumberRef>(CFDictionaryGetValue(entry, key));
      return value && CFGetTypeID(value) == CFNumberGetTypeID() && CFNumberGetValue(value, type, out);
    };
    double alpha = 1;
    if (number(kCGWindowAlpha, kCFNumberDoubleType, &alpha) && alpha == 0) continue;
    auto bounds = static_cast<CFDictionaryRef>(CFDictionaryGetValue(entry, kCGWindowBounds));
    CGRect frame{};
    std::int64_t id = 0, pid = 0, level = 0;
    if (!bounds || CFGetTypeID(bounds) != CFDictionaryGetTypeID() ||
        !CGRectMakeWithDictionaryRepresentation(bounds, &frame) || !number(kCGWindowNumber, kCFNumberSInt64Type, &id) ||
        id <= 0 || id > UINT32_MAX || !number(kCGWindowOwnerPID, kCFNumberSInt64Type, &pid) || pid <= 0 ||
        pid > INT32_MAX)
      return {};
    if (CGRectIsEmpty(frame)) continue;
    number(kCGWindowLayer, kCFNumberSInt64Type, &level);
    result.push_back({static_cast<WindowId>(id),
                      static_cast<Pid>(pid),
                      {frame.origin.x, frame.origin.y, frame.size.width, frame.size.height},
                      level < kCGNormalWindowLevel});
  }
  return result;
}

}  // namespace ssg::platform

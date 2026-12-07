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

#include <atomic>
#include <format>
#include <map>
#include <memory>
#include <mutex>

#include "core/geometry.hpp"
#include "platform/mac.hpp"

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
// A just-launched app may refuse Accessibility for a moment: retry setup this
// many times, waiting 100 ms and doubling.
constexpr int kSetupAttempts = 6;
// How long shutdown waits for app queues before leaving them to exit.
constexpr auto kShutdownWait = std::chrono::milliseconds(500);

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

std::string text(CFTypeRef value, std::size_t limit) {
  if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return {};
  NSString* s = (__bridge NSString*)value;
  if (s.length > limit) s = [s substringToIndex:limit];
  const char* bytes = s.UTF8String;
  return bytes ? std::string(bytes) : std::string();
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

// Reads a window, or nothing if `element` is not one: Finder's desktop, for
// one, comes back among its windows as a scroll area.
std::optional<Window> read_window(AXUIElementRef element, Pid pid) {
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
  if (auto v = copy(element, kAXPositionAttribute)) AXValueGetValue((AXValueRef)v.get(), kAXValueTypeCGPoint, &origin);
  if (auto v = copy(element, kAXSizeAttribute)) AXValueGetValue((AXValueRef)v.get(), kAXValueTypeCGSize, &size);
  w.frame = {origin.x, origin.y, size.width, size.height};
  w.minimized = flag(element, kAXMinimizedAttribute);
  w.fullscreen = flag(element, CFSTR("AXFullScreen"));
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

// One watched app. Fields marked "queue" are used on `queue` only.
class App : public std::enable_shared_from_this<App> {
 public:
  App(Pid pid, Post post)
      : pid_(pid),
        post_(std::move(post)),
        queue_(dispatch_queue_create(std::format("dev.ssg.ax.{}", pid).c_str(), DISPATCH_QUEUE_SERIAL)),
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

  void request_read(AXUIElementRef element) {
    if (closed_) return;
    {
      std::lock_guard lock(mu_);
      if (CFSetContainsValue(reading_, element)) return;
      CFSetAddValue(reading_, element);
    }
    CFRetain(element);
    run([element](App& app) {
      {
        std::lock_guard lock(app.mu_);
        CFSetRemoveValue(app.reading_, element);
      }
      if (auto w = read_window(element, app.pid_)) app.post_(WindowUpdated{std::move(*w), now()});
      CFRelease(element);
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
    auto delay = std::chrono::milliseconds(100) * (1 << (attempts_ - 1));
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
    for (CFStringRef name : kAppNotifications) {
      AXError e = AXObserverAddNotification(observer_.get(), element_.get(), name, this);
      if (e != kAXErrorSuccess && e != kAXErrorNotificationAlreadyRegistered) return retry_setup();
    }
    if (!source_added_) {
      CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(observer_.get()), kCFRunLoopDefaultMode);
      source_added_ = true;
    }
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
      auto w = read_window(element, pid_);
      if (!w || seen.contains(w->id)) continue;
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
    windows_ = std::move(seen);

    post_(WindowsListed{pid_, std::move(windows), focused_id(), now()});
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
    if (auto id = focused_id()) post_(WindowFocused{pid_, *id, now()});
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
  CFMutableSetRef reading_;  // window elements with a read queued; under mu_

  // queue
  CF<AXUIElementRef> element_;
  CF<AXObserverRef> observer_;
  bool source_added_ = false;
  int attempts_ = 0;
  std::map<WindowId, CF<AXUIElementRef>> windows_;  // the windows followed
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
      out.push_back(std::move(screen));
    }
    return out;
  }

  void post_screens() { post(ScreensChanged{screens(), now()}); }

  static void displays_changed(CGDirectDisplayID, CGDisplayChangeSummaryFlags flags, void* context) {
    if (flags & kCGDisplayBeginConfigurationFlag) return;
    static_cast<Impl*>(context)->post_screens();
  }
};

std::unique_ptr<Windows> Windows::start(Post post) {
  // One timeout for every element ssg creates.
  CF<AXUIElementRef> system(AXUIElementCreateSystemWide());
  AXUIElementSetMessagingTimeout(system.get(), kMessagingTimeout);

  auto impl = std::make_unique<Impl>();
  impl->post = std::move(post);
  Impl* raw = impl.get();
  // macOS reports windows on the Spaces on screen; after a Space change, list
  // every app again.
  impl->space_observer =
      [NSWorkspace.sharedWorkspace.notificationCenter addObserverForName:NSWorkspaceActiveSpaceDidChangeNotification
                                                                  object:nil
                                                                   queue:NSOperationQueue.mainQueue
                                                              usingBlock:^(NSNotification*) {
                                                                for (auto& [pid, app] : raw->apps)
                                                                  app->request_listing();
                                                                raw->post_screens();
                                                              }];
  CGDisplayRegisterReconfigurationCallback(&Impl::displays_changed, raw);
  raw->post_screens();
  return std::unique_ptr<Windows>(new Windows(std::move(impl)));
}

Windows::Windows(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Windows::~Windows() {
  CGDisplayRemoveReconfigurationCallback(&Impl::displays_changed, impl_.get());
  [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:impl_->space_observer];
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
}

void Windows::unwatch(Pid pid) {
  auto it = impl_->apps.find(pid);
  if (it == impl_->apps.end()) return;
  it->second->close(nullptr);
  impl_->apps.erase(it);
}

}  // namespace ssg::platform

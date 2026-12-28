// NSWorkspace: app notifications, activation and launching.

#import <AppKit/AppKit.h>
#include <ApplicationServices/ApplicationServices.h>
#include <Carbon/Carbon.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <libproc.h>
#include <os/log.h>
#include <unistd.h>
#include <memory>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <format>
#include <unordered_set>

#include "platform/mac.hpp"
#include "platform/spaces.hpp"

namespace ssg::platform {
namespace {

// SkyLight's front-process call (SkyLight.framework, private). yabai uses it
// with SIP on; ssg looks it up at run time and reports in doctor whether it is
// there, so a macOS that removes it degrades to public activation.
using SetFrontProcess = CGError (*)(ProcessSerialNumber*, uint32_t window, uint32_t mode);
constexpr uint32_t kCPSUserGenerated = 0x200;

SetFrontProcess set_front_process() {
  static SetFrontProcess fn = [] {
    void* skylight = dlopen("/System/Library/PrivateFrameworks/SkyLight.framework/SkyLight", RTLD_LAZY);
    return skylight ? reinterpret_cast<SetFrontProcess>(dlsym(skylight, "_SLPSSetFrontProcessWithOptions")) : nullptr;
  }();
  return fn;
}

std::string utf8(NSString* text) {
  const char* bytes = text ? text.UTF8String : nullptr;
  return bytes ? std::string(bytes) : std::string();
}

// An NSString of `text`, or nil if it is not UTF-8 or holds a NUL byte (which a
// C string would silently cut short).
NSString* _Nullable ns(std::string_view text) {
  if (text.find('\0') != std::string_view::npos) return nil;
  return [[NSString alloc] initWithBytes:text.data() length:text.size() encoding:NSUTF8StringEncoding];
}

// The process macOS holds responsible for ssg, whose privacy grants ssg runs
// under: a terminal when started from one. Private libsystem call.
using ResponsibleFor = pid_t (*)(pid_t);

std::string responsible_app() {
  static auto fn = reinterpret_cast<ResponsibleFor>(dlsym(RTLD_DEFAULT, "responsibility_get_pid_responsible_for_pid"));
  if (!fn) return {};
  pid_t pid = fn(getpid());
  if (pid <= 0 || pid == getpid()) return "ssg";
  // The responsible process may be a helper that LaunchServices does not
  // list, so name it by the app bundle its executable is in.
  char path[PROC_PIDPATHINFO_MAXSIZE] = {};
  if (proc_pidpath(pid, path, sizeof path) <= 0) return std::format("pid {}", pid);
  std::string exe = path;
  auto app_end = exe.rfind(".app/");
  if (app_end == std::string::npos) return exe;
  NSString* bundle_path = ns(exe.substr(0, app_end + 4));
  NSBundle* bundle = bundle_path ? [NSBundle bundleWithPath:bundle_path] : nil;
  if (!bundle) return exe;
  NSString* name = [bundle objectForInfoDictionaryKey:@"CFBundleName"];
  if (!name) name = bundle.bundlePath.lastPathComponent.stringByDeletingPathExtension;
  return std::format("{} ({})", utf8(name), bundle.bundleIdentifier ? utf8(bundle.bundleIdentifier) : exe);
}

bool regular(NSRunningApplication* app) {
  return app && app.activationPolicy == NSApplicationActivationPolicyRegular && !app.terminated;
}

RunningApp running(NSRunningApplication* app) {
  return {app.processIdentifier, {utf8(app.bundleIdentifier), utf8(app.bundleURL.path)}, static_cast<bool>(app.hidden)};
}

os_log_t logger() {
  static os_log_t log = os_log_create("dev.ssg", "daemon");
  return log;
}

}  // namespace

Time now() {
  return std::chrono::steady_clock::now().time_since_epoch();
}

void run_loop() {
  // CFRunLoopRun alone leaves NSScreen.visibleFrame cached across Dock changes.
  [NSApplication sharedApplication];
  [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
  [NSApp run];
}

void stop_loop() {
  [NSApp stop:nil];
  // A stop from a dispatch source needs an event to wake nextEventMatchingMask.
  NSEvent* wake = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                     location:NSZeroPoint
                                modifierFlags:0
                                    timestamp:0
                                 windowNumber:0
                                      context:nil
                                      subtype:0
                                        data1:0
                                        data2:0];
  if (wake) [NSApp postEvent:wake atStart:NO];
}

void on_main(std::function<void()> fn) {
  auto* heap = new std::function<void()>(std::move(fn));
  dispatch_async_f(dispatch_get_main_queue(), heap, [](void* context) {
    std::unique_ptr<std::function<void()>> f(static_cast<std::function<void()>*>(context));
    (*f)();
  });
}

void on_main_at(Time at, std::function<void()> fn) {
  auto delay = std::max(Time{0}, at - now());
  auto* heap = new std::function<void()>(std::move(fn));
  dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, delay.count()), dispatch_get_main_queue(), heap, [](void* context) {
    std::unique_ptr<std::function<void()>> f(static_cast<std::function<void()>*>(context));
    (*f)();
  });
}

Capabilities probe(bool prompt) {
  Capabilities caps;
  NSDictionary* options = @{(__bridge NSString*)kAXTrustedCheckOptionPrompt : @(prompt)};
  caps.accessibility = AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)options);
  caps.secure_input = IsSecureEventInputEnabled();
  caps.skylight_front = set_front_process() != nullptr;
  caps.spaces = spaces::available();
  caps.under_launchd = getppid() == 1;
  caps.permission_owner = responsible_app();
  return caps;
}

void log(Log::Level level, std::string_view message) {
  std::string text(message);
  if (level == Log::Level::Error) {
    // Lua and OS errors can contain titles, paths and fragments of command arguments.
    os_log_error(logger(), "ssg error: %{private}s", text.c_str());
  } else {
    os_log(logger(), "%{public}s", text.c_str());
  }
  // Local time, to the millisecond.
  auto now_ms = std::chrono::floor<std::chrono::milliseconds>(std::chrono::system_clock::now());
  std::time_t secs = std::chrono::system_clock::to_time_t(now_ms);
  std::tm local{};
  localtime_r(&secs, &local);
  char clock[16];
  std::strftime(clock, sizeof clock, "%H:%M:%S", &local);
  std::fprintf(stderr, "%s.%03lld %s%s\n", clock, static_cast<long long>(now_ms.time_since_epoch().count() % 1000),
               level == Log::Level::Error ? "error: " : "", text.c_str());
}

struct Workspace::Impl {
  Post post;
  std::vector<id> observers;
};

std::unique_ptr<Workspace> Workspace::start(Post post) {
  auto impl = std::make_unique<Impl>();
  impl->post = std::move(post);
  Impl* raw = impl.get();
  NSNotificationCenter* center = NSWorkspace.sharedWorkspace.notificationCenter;
  NSOperationQueue* main = NSOperationQueue.mainQueue;

  auto app_of = [](NSNotification* note) -> NSRunningApplication* { return note.userInfo[NSWorkspaceApplicationKey]; };

  impl->observers.push_back([center addObserverForName:NSWorkspaceDidLaunchApplicationNotification
                                                object:nil
                                                 queue:main
                                            usingBlock:^(NSNotification* note) {
                                              NSRunningApplication* app = app_of(note);
                                              if (regular(app)) raw->post(AppLaunched{running(app), now()});
                                            }]);
  impl->observers.push_back([center addObserverForName:NSWorkspaceDidTerminateApplicationNotification
                                                object:nil
                                                 queue:main
                                            usingBlock:^(NSNotification* note) {
                                              NSRunningApplication* app = app_of(note);
                                              if (app) raw->post(AppTerminated{app.processIdentifier, now()});
                                            }]);
  for (NSNotificationName name :
       @[ NSWorkspaceDidHideApplicationNotification, NSWorkspaceDidUnhideApplicationNotification ]) {
    bool hidden = [name isEqualToString:NSWorkspaceDidHideApplicationNotification];
    impl->observers.push_back([center addObserverForName:name
                                                  object:nil
                                                   queue:main
                                              usingBlock:^(NSNotification* note) {
                                                NSRunningApplication* app = app_of(note);
                                                if (app) raw->post(AppHidden{app.processIdentifier, hidden, now()});
                                              }]);
  }
  impl->observers.push_back([center addObserverForName:NSWorkspaceDidActivateApplicationNotification
                                                object:nil
                                                 queue:main
                                            usingBlock:^(NSNotification* note) {
                                              NSRunningApplication* app = app_of(note);
                                              if (!app) return;
                                              Time at = now();
                                              // An app can turn regular after it launches; the core
                                              // ignores a launch it already knows.
                                              if (regular(app)) raw->post(AppLaunched{running(app), at});
                                              raw->post(AppActivated{app.processIdentifier, at});
                                            }]);
  return std::unique_ptr<Workspace>(new Workspace(std::move(impl)));
}

Workspace::Workspace(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

Workspace::~Workspace() {
  NSNotificationCenter* center = NSWorkspace.sharedWorkspace.notificationCenter;
  for (id observer : impl_->observers) [center removeObserver:observer];
}

std::vector<RunningApp> Workspace::running_apps() const {
  std::vector<RunningApp> out;
  std::unordered_set<Pid> seen;
  auto add = [&](NSRunningApplication* app) {
    if (regular(app) && seen.insert(app.processIdentifier).second) out.push_back(running(app));
  };

  add(NSWorkspace.sharedWorkspace.frontmostApplication);
  // Window owners front to back stand in for recent use, which macOS does not
  // publish. Reading owner pids needs no Screen Recording permission.
  if (CFArrayRef windows = CGWindowListCopyWindowInfo(
          kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements, kCGNullWindowID)) {
    for (NSDictionary* window in (__bridge NSArray*)windows) {
      if ([window[(__bridge NSString*)kCGWindowLayer] intValue] != 0) continue;
      pid_t pid = [window[(__bridge NSString*)kCGWindowOwnerPID] intValue];
      add([NSRunningApplication runningApplicationWithProcessIdentifier:pid]);
    }
    CFRelease(windows);
  }
  for (NSRunningApplication* app in NSWorkspace.sharedWorkspace.runningApplications) add(app);
  return out;
}

std::optional<Pid> Workspace::front() const {
  NSRunningApplication* app = NSWorkspace.sharedWorkspace.frontmostApplication;
  if (!app) return std::nullopt;
  return app.processIdentifier;
}

void Workspace::activate(Pid pid) {
  NSRunningApplication* app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
  // All windows, as Cmd-Tab brings them.
  [app activateWithOptions:NSApplicationActivateAllWindows];
}

bool Workspace::force_front(Pid pid) {
  SetFrontProcess fn = set_front_process();
  if (!fn) return false;
  ProcessSerialNumber psn{};
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  if (GetProcessForPID(pid, &psn) != noErr) return false;
#pragma clang diagnostic pop
  return fn(&psn, 0, kCPSUserGenerated) == kCGErrorSuccess;
}

void Workspace::reopen(Pid pid) {
  // Opening a running app through LaunchServices sends it the reopen event,
  // which is what makes an app closed to the background show its window.
  NSRunningApplication* app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
  NSURL* url = app.bundleURL;
  if (!url) {
    activate(pid);
    return;
  }
  NSWorkspaceOpenConfiguration* config = [NSWorkspaceOpenConfiguration configuration];
  config.activates = YES;
  [NSWorkspace.sharedWorkspace openApplicationAtURL:url
                                      configuration:config
                                  completionHandler:^(NSRunningApplication*, NSError* error) {
                                    if (!error) return;
                                    std::string message =
                                        std::format("pid {} did not reopen: {}", pid, utf8(error.localizedDescription));
                                    on_main([message] { log(Log::Level::Error, message); });
                                  }];
}

void Workspace::launch(const AppRef& app) {
  NSWorkspace* workspace = NSWorkspace.sharedWorkspace;
  NSURL* url = nil;
  NSString* path = ns(app.path);
  NSString* bundle_id = ns(app.bundle_id);
  if (path && path.length > 0 && [NSFileManager.defaultManager fileExistsAtPath:path]) {
    url = [NSURL fileURLWithPath:path];
  } else if (bundle_id && bundle_id.length > 0) {
    url = [workspace URLForApplicationWithBundleIdentifier:bundle_id];
  }
  Post post = impl_->post;
  std::string bundle = app.bundle_id;
  if (!url) {
    post(LaunchFailed{bundle, std::format("no app with bundle id {} is installed", bundle), now()});
    return;
  }
  NSWorkspaceOpenConfiguration* config = [NSWorkspaceOpenConfiguration configuration];
  config.activates = YES;
  [workspace openApplicationAtURL:url
                    configuration:config
                completionHandler:^(NSRunningApplication*, NSError* error) {
                  if (!error) return;
                  std::string message = std::format("{} did not launch: {}", bundle, utf8(error.localizedDescription));
                  on_main([post, bundle, message] { post(LaunchFailed{bundle, message, now()}); });
                }];
}

}  // namespace ssg::platform

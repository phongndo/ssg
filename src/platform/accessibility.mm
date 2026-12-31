#import <AppKit/AppKit.h>
#include <ApplicationServices/ApplicationServices.h>

#import "platform/access_view.h"
#include "platform/mac.hpp"

// Created only for a login service that still needs access. The window
// belongs to the process asking for the permission, never a helper app.
@interface SSGAccessWindow : NSPanel
- (void)beginSetup:(void (^)(void))granted;
@end

@implementation SSGAccessWindow {
  NSTimer* _timer;
  BOOL _requested;
  NSApplicationActivationPolicy _previousPolicy;
}

- (void)showStep:(SSGAccessStep)step {
  NSURL* bundle = NSRunningApplication.currentApplication.bundleURL;
  NSURL* url =
      [bundle.pathExtension.lowercaseString isEqualToString:@"app"] ? bundle : NSBundle.mainBundle.executableURL;
  __weak SSGAccessWindow* weakWindow = self;
  self.contentView = [[SSGAccessView alloc] initWithStep:step
      location:url.path.stringByAbbreviatingWithTildeInPath
      primary:^{
        SSGAccessWindow* window = weakWindow;
        if (!window) return;
        if (step == SSGAccessStepHelp) {
          [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[ url ]];
        } else if (step == SSGAccessStepWaiting) {
          NSURL* settings =
              [NSURL URLWithString:@"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"];
          if (settings) [NSWorkspace.sharedWorkspace openURL:settings];
        } else {
          // The system request is asynchronous. Leave a manual route for
          // previously denied access, without opening Settings on top of it.
          window->_requested = YES;
          [window showStep:SSGAccessStepWaiting];
          NSDictionary* options = @{(__bridge NSString*)kAXTrustedCheckOptionPrompt : @YES};
          AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)options);
        }
      }
      secondary:^{
        SSGAccessWindow* window = weakWindow;
        if (!window) return;
        SSGAccessStep previous = window->_requested ? SSGAccessStepWaiting : SSGAccessStepStart;
        [window showStep:step == SSGAccessStepHelp ? previous : SSGAccessStepHelp];
      }];
  [self recalculateKeyViewLoop];
}

- (void)beginSetup:(void (^)(void))granted {
  if (self.visible) {
    [self makeKeyAndOrderFront:nil];
    [NSApp activate];
    return;
  }
  _previousPolicy = NSApp.activationPolicy;
  [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
  _requested = NO;
  [self setContentSize:NSMakeSize(420, 356)];
  self.title = NSLocalizedString(@"SSG Accessibility", @"Setup panel title");
  self.titleVisibility = NSWindowTitleHidden;
  self.titlebarAppearsTransparent = YES;
  self.movableByWindowBackground = YES;
  self.hidesOnDeactivate = NO;
  self.releasedWhenClosed = NO;
  [self showStep:SSGAccessStepStart];
  [self center];
  [self makeKeyAndOrderFront:nil];
  [NSApp activate];

  // Also catch a missed or early distributed notification. Poll only while
  // setup is visible, and never issue another prompt.
  __weak SSGAccessWindow* weakWindow = self;
  _timer = [NSTimer scheduledTimerWithTimeInterval:0.75
                                           repeats:YES
                                             block:^(NSTimer*) {
                                               if (!AXIsProcessTrusted()) return;
                                               granted();
                                               [weakWindow close];
                                             }];
}

- (void)close {
  [_timer invalidate];
  _timer = nil;
  [super close];
  [NSApp setActivationPolicy:_previousPolicy];
}
@end

namespace ssg::platform {

namespace {
SSGAccessWindow* setup = nil;
}

void show_setup(const std::function<void()>& granted) {
  if (!setup) {
    setup = [[SSGAccessWindow alloc]
        initWithContentRect:NSZeroRect
                  styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskFullSizeContentView
                    backing:NSBackingStoreBuffered
                      defer:NO];
  }
  auto notify = granted;
  [setup beginSetup:^{
    notify();
  }];
}

void run_loop(const std::function<void()>& on_access, bool has_menu) {
  // CFRunLoopRun alone leaves NSScreen.visibleFrame cached across Dock changes.
  [NSApplication sharedApplication];
  [NSApp
      setActivationPolicy:has_menu ? NSApplicationActivationPolicyAccessory : NSApplicationActivationPolicyProhibited];
  if (on_access) show_setup(on_access);
  [NSApp run];
  if (setup.visible) [setup close];
  setup = nil;
}

}  // namespace ssg::platform

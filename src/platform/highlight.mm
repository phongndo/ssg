#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>

#include "platform/mac.hpp"

@interface SSGHighlightPanel : NSPanel
@end

@implementation SSGHighlightPanel
- (BOOL)canBecomeKeyWindow {
  return NO;
}
- (BOOL)canBecomeMainWindow {
  return NO;
}
@end

namespace ssg::platform {

struct Highlight::Impl {
  SSGHighlightPanel* panel = nil;
  std::optional<HighlightTarget> shown;

  void create(NSRect frame) {
    panel =
        [[SSGHighlightPanel alloc] initWithContentRect:frame
                                             styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
    panel.opaque = NO;
    panel.backgroundColor = NSColor.clearColor;
    panel.hasShadow = NO;
    panel.ignoresMouseEvents = YES;
    panel.hidesOnDeactivate = NO;
    panel.releasedWhenClosed = NO;
    panel.excludedFromWindowsMenu = YES;
    panel.animationBehavior = NSWindowAnimationBehaviorNone;
    // Apps can raise an already focused window without an AX focus change.
    // Keep the stroke above normal windows but below floating palettes.
    panel.level = NSNormalWindowLevel + 1;
    panel.collectionBehavior = NSWindowCollectionBehaviorTransient | NSWindowCollectionBehaviorIgnoresCycle |
                               NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorFullScreenNone;
    [panel setAccessibilityElement:NO];
    panel.contentView.wantsLayer = YES;
    panel.contentView.layer.cornerCurve = kCACornerCurveContinuous;
  }
};

Highlight::Highlight() : impl_(std::make_unique<Impl>()) {}
Highlight::~Highlight() {
  [impl_->panel close];
}

void Highlight::update(std::optional<HighlightTarget> target) {
  auto& view = *impl_;
  if (view.shown == target) return;
  if (!target) {
    [view.panel orderOut:nil];
    view.shown.reset();
    return;
  }

  const auto& [x, y, w, h] = target->frame;
  NSRect frame = NSMakeRect(x, y, w, h);
  if (!view.panel) view.create(frame);
  // The layer strokes inward, so a tile at a screen edge keeps all four
  // sides. Never resize the user's window to make room for the stroke.
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  if (!view.shown || view.shown->style != target->style) {
    CALayer* layer = view.panel.contentView.layer;
    const auto& [rgb, width, radius] = target->style;
    layer.borderWidth = width;
    layer.cornerRadius = radius;
    layer.borderColor = [NSColor colorWithSRGBRed:((rgb >> 16) & 255) / 255.0
                                            green:((rgb >> 8) & 255) / 255.0
                                             blue:(rgb & 255) / 255.0
                                            alpha:1]
                            .CGColor;
  }
  if (!view.shown || view.shown->frame != target->frame) [view.panel setFrame:frame display:YES animate:NO];
  [CATransaction commit];
  if (!view.shown) [view.panel orderFrontRegardless];
  view.shown = target;
}

}  // namespace ssg::platform

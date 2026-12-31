#pragma once

#import <AppKit/AppKit.h>

NS_ASSUME_NONNULL_BEGIN

// When launchd starts bin/ssg through a link, NSApp can show the bin
// folder's icon. The running application knows the underlying .app.
NS_INLINE NSImage* SSGApplicationIcon(void) {
  NSImage* icon = NSRunningApplication.currentApplication.icon;
  return icon ? icon : NSApp.applicationIconImage;
}

NS_INLINE void SSGMenuSymbol(NSMenuItem* item, NSString* name) {
  item.image = [NSImage imageWithSystemSymbolName:name accessibilityDescription:nil];
#if __MAC_OS_X_VERSION_MAX_ALLOWED >= 270000
  if (@available(macOS 27.0, *)) item.preferredImageVisibility = NSMenuItemImageVisibilityVisible;
#endif
}

// The same two layers as the application icon, rendered as a template so
// macOS can tint it for the wallpaper and increased contrast.
NS_INLINE NSImage* SSGMenuImage(BOOL paused) {
  NSImage* image = [NSImage imageWithSize:NSMakeSize(20, 20)
                                  flipped:NO
                           drawingHandler:^BOOL(NSRect rect) {
                             CGContextRef ctx = NSGraphicsContext.currentContext.CGContext;
                             CGContextSaveGState(ctx);
                             CGContextTranslateCTM(ctx, NSMidX(rect), NSMidY(rect));
                             CGContextScaleCTM(ctx, 0.88, 0.88);
                             [NSColor.blackColor set];
                             NSBezierPath* layer = [NSBezierPath bezierPath];
                             [layer moveToPoint:NSMakePoint(-9, 3.5)];
                             [layer lineToPoint:NSMakePoint(0, 8)];
                             [layer lineToPoint:NSMakePoint(9, 3.5)];
                             [layer lineToPoint:NSMakePoint(6.25, 2)];
                             [layer lineToPoint:NSMakePoint(0, 5)];
                             [layer lineToPoint:NSMakePoint(-6.25, 2)];
                             [layer closePath];
                             layer.lineJoinStyle = NSLineJoinStyleRound;
                             layer.lineWidth = 0.8;
                             for (int i = 0; i < 2; ++i) {
                               [layer fill];
                               [layer stroke];
                               CGContextRotateCTM(ctx, M_PI);
                             }
                             if (paused) {
                               NSRectFill(NSMakeRect(-2.6, -2.3, 1.8, 4.6));
                               NSRectFill(NSMakeRect(0.8, -2.3, 1.8, 4.6));
                             } else {
                               [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(-2, -2, 4, 4)] fill];
                             }
                             CGContextRestoreGState(ctx);
                             return YES;
                           }];
  [image setTemplate:YES];
  return image;
}

NS_ASSUME_NONNULL_END

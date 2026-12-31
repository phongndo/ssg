#import "menu_header.h"
#import "menu_icon.h"

namespace {

NSTextField* caption(NSString* value) {
  NSTextField* field = [NSTextField labelWithString:value];
  field.font = [NSFont systemFontOfSize:NSFont.smallSystemFontSize];
  field.textColor = NSColor.secondaryLabelColor;
  field.maximumNumberOfLines = 1;
  field.lineBreakMode = NSLineBreakByTruncatingMiddle;
  [field setAccessibilityElement:NO];
  return field;
}

}  // namespace

NSMenuItem* SSGMenuHeader(NSString* name, NSString* version, NSString* desktop, NSString* notice) {
  NSString* state = notice.length ? notice : NSLocalizedString(@"Running", @"SSG menu status");
  NSTextField* title = caption(name);
  title.textColor = NSColor.labelColor;
  title.font = [NSFont systemFontOfSize:NSFont.systemFontSize weight:NSFontWeightSemibold];
  NSTextField* number = caption(version);
  NSTextField* status = caption(state);
  NSTextField* summary = caption(desktop);
  NSImageView* icon = [NSImageView imageViewWithImage:SSGApplicationIcon()];
  icon.imageScaling = NSImageScaleProportionallyUpOrDown;
  [icon setAccessibilityElement:NO];
  NSImageView* dot = [[NSImageView alloc] init];
  dot.image = [NSImage imageWithSystemSymbolName:@"circle.fill" accessibilityDescription:nil];
  dot.contentTintColor = notice.length ? NSColor.systemOrangeColor : NSColor.systemGreenColor;
  [dot setAccessibilityElement:NO];

  // NSMenu sizes its custom rows from their frames. Keep ordinary display
  // names on one line and truncate only the middle of unusually long names.
  const CGFloat left = 55, right = 16;
  CGFloat topWidth = title.fittingSize.width + number.fittingSize.width + status.fittingSize.width + 32;
  CGFloat content = MAX(topWidth, MIN(summary.fittingSize.width, 295));
  CGFloat width = MAX(300, ceil(left + content + right));
  NSView* row = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, width, 48)];
  row.autoresizingMask = NSViewWidthSizable;
  for (NSView* part in @[ icon, title, number, dot, status, summary ]) {
    part.translatesAutoresizingMaskIntoConstraints = NO;
    [row addSubview:part];
  }
  [summary setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                    forOrientation:NSLayoutConstraintOrientationHorizontal];
  [NSLayoutConstraint activateConstraints:@[
    [icon.leadingAnchor constraintEqualToAnchor:row.leadingAnchor constant:12],
    [icon.centerYAnchor constraintEqualToAnchor:row.centerYAnchor],
    [icon.widthAnchor constraintEqualToConstant:36],
    [icon.heightAnchor constraintEqualToConstant:36],
    [title.leadingAnchor constraintEqualToAnchor:row.leadingAnchor constant:left],
    [title.centerYAnchor constraintEqualToAnchor:row.centerYAnchor constant:desktop.length ? -8 : 0],
    [number.leadingAnchor constraintEqualToAnchor:title.trailingAnchor constant:6],
    [number.firstBaselineAnchor constraintEqualToAnchor:title.firstBaselineAnchor],
    [status.trailingAnchor constraintEqualToAnchor:row.trailingAnchor constant:-right],
    [status.firstBaselineAnchor constraintEqualToAnchor:title.firstBaselineAnchor],
    [dot.trailingAnchor constraintEqualToAnchor:status.leadingAnchor constant:-4],
    [dot.centerYAnchor constraintEqualToAnchor:status.centerYAnchor],
    [dot.widthAnchor constraintEqualToConstant:8],
    [dot.heightAnchor constraintEqualToConstant:8],
    [summary.leadingAnchor constraintEqualToAnchor:title.leadingAnchor],
    [summary.trailingAnchor constraintEqualToAnchor:status.trailingAnchor],
    [summary.firstBaselineAnchor constraintEqualToAnchor:title.firstBaselineAnchor constant:16],
  ]];

  NSString* description = [NSString stringWithFormat:@"%@ %@, %@", name, version, state];
  if (desktop.length) description = [description stringByAppendingFormat:@", %@", desktop];
  NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:description action:nil keyEquivalent:@""];
  item.enabled = NO;
  item.view = row;
  [row setAccessibilityElement:YES];
  [row setAccessibilityRole:NSAccessibilityStaticTextRole];
  [row setAccessibilityLabel:description];
  [item setAccessibilityLabel:description];
  return item;
}

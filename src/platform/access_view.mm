#import "access_view.h"
#import "menu_icon.h"

@implementation SSGAccessView {
  void (^_primary)(void);
  void (^_secondary)(void);
}

- (BOOL)isFlipped {
  return YES;
}

- (NSTextField*)label:(NSString*)text frame:(NSRect)frame font:(NSFont*)font color:(NSColor*)color {
  NSTextField* label = [NSTextField wrappingLabelWithString:text];
  label.font = font;
  label.textColor = color;
  label.alignment = NSTextAlignmentCenter;
  label.frame = frame;
  [self addSubview:label];
  return label;
}

- (instancetype)initWithStep:(SSGAccessStep)step
                    location:(NSString*)location
                     primary:(void (^)(void))primary
                   secondary:(void (^)(void))secondary {
  self = [super initWithFrame:NSMakeRect(0, 0, 420, 356)];
  if (!self) return nil;
  _primary = [primary copy];
  _secondary = [secondary copy];
  const BOOL help = step == SSGAccessStepHelp;
  const BOOL waiting = step == SSGAccessStepWaiting;

  _icon = [NSImageView imageViewWithImage:SSGApplicationIcon()];
  _icon.frame = NSMakeRect(164, 27, 92, 92);
  _icon.imageScaling = NSImageScaleProportionallyUpOrDown;
  [_icon setAccessibilityElement:NO];
  [self addSubview:_icon];

  NSString* title = NSLocalizedString(@"Let SSG manage windows", @"SSG Accessibility setup");
  NSString* detail =
      NSLocalizedString(@"SSG uses Accessibility to move windows and respond to shortcuts. This also lets it read "
                        @"keystrokes and control other apps.",
                        @"SSG Accessibility setup");
  NSString* action = NSLocalizedString(@"Allow Access…", @"SSG Accessibility setup");
  if (help) {
    title = NSLocalizedString(@"Find the right SSG", @"SSG Accessibility setup");
    detail = NSLocalizedString(
        @"In Accessibility, turn on this copy or add it with +. Use − only for old copies you recognize.",
        @"SSG Accessibility setup");
    action = NSLocalizedString(@"Show in Finder", @"SSG Accessibility setup");
    NSTextField* path = [NSTextField labelWithString:location];
    path.frame = NSMakeRect(24, 212, 372, 22);
    path.font = [NSFont monospacedSystemFontOfSize:11 weight:NSFontWeightRegular];
    path.lineBreakMode = NSLineBreakByTruncatingMiddle;
    path.alignment = NSTextAlignmentCenter;
    path.selectable = YES;
    path.toolTip = location;
    _locationLabel = path;
  } else if (waiting) {
    title = NSLocalizedString(@"Turn on SSG", @"SSG Accessibility setup");
    detail = NSLocalizedString(
        @"Open Privacy & Security → Accessibility and turn on SSG. This window closes automatically when access "
        @"is granted.",
        @"SSG Accessibility setup");
    action = NSLocalizedString(@"Open System Settings", @"SSG Accessibility setup");
  }
  _heading = [self label:title
                   frame:NSMakeRect(10, 126, 400, 34)
                    font:[NSFont boldSystemFontOfSize:23]
                   color:NSColor.labelColor];
  _detail = [self label:detail
                  frame:NSMakeRect(37, 169, 346, help ? 40 : 68)
                   font:[NSFont systemFontOfSize:14]
                  color:NSColor.secondaryLabelColor];

  if (_locationLabel) [self addSubview:_locationLabel];

  _primaryButton = [NSButton buttonWithTitle:action target:self action:@selector(performPrimary:)];
  _primaryButton.controlSize = NSControlSizeLarge;
  _primaryButton.frame = NSMakeRect(100, 246, 220, 40);
  _primaryButton.keyEquivalent = @"\r";
  [self addSubview:_primaryButton];
  NSString* caption = help ? NSLocalizedString(@"Back to setup", @"SSG Accessibility setup")
                           : NSLocalizedString(@"Missing or duplicate entries?", @"SSG Accessibility setup");
  NSButton* link = [NSButton buttonWithTitle:caption target:self action:@selector(performSecondary:)];
  link.bordered = NO;
  link.attributedTitle =
      [[NSAttributedString alloc] initWithString:caption
                                      attributes:@{NSForegroundColorAttributeName : NSColor.linkColor}];
  link.frame = NSMakeRect(50, 294, 320, 26);
  _secondaryButton = link;
  [self addSubview:link];
  return self;
}

- (void)performPrimary:(id)sender {
  _primary();
}

- (void)performSecondary:(id)sender {
  _secondary();
}

@end

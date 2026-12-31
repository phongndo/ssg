#import <AppKit/AppKit.h>

#include <format>
#include <utility>

#import "platform/menu_icon.h"
#include "platform/status.hpp"

using ssg::platform::Inspection;
using ssg::platform::MenuAction;
using ssg::platform::MenuState;

namespace {

NSString* text(const std::string& value) {
  NSString* string = [[NSString alloc] initWithBytes:value.data() length:value.size() encoding:NSUTF8StringEncoding];
  return string ? string : @"";
}

NSTextField* label(NSString* value, bool secondary = false) {
  NSTextField* field = [NSTextField labelWithString:value];
  field.font = [NSFont systemFontOfSize:NSFont.systemFontSize];
  if (secondary) field.textColor = NSColor.secondaryLabelColor;
  field.lineBreakMode = NSLineBreakByTruncatingTail;
  field.maximumNumberOfLines = 1;
  [field setContentCompressionResistancePriority:NSLayoutPriorityDefaultLow
                                  forOrientation:NSLayoutConstraintOrientationHorizontal];
  return field;
}

// One reusable inspector. A snapshot keeps its identity even when clicking
// the panel moves focus away from the inspected app.
NSView* inspector_view(const Inspection& info) {
  const auto& w = info.window;
  NSString* bundle = text(info.bundle);
  NSRunningApplication* app = [NSRunningApplication runningApplicationWithProcessIdentifier:w.pid];
  NSString* name = app.localizedName ? app.localizedName : bundle;
  NSString* title = w.title.empty() ? text(std::format("Window {}", w.id)) : text(w.title);
  NSTextField* heading = label(name.length ? name : NSLocalizedString(@"Window", @"SSG menu and inspector"));
  heading.font = [NSFont systemFontOfSize:16 weight:NSFontWeightSemibold];
  NSTextField* subtitle = label(title, true);
  subtitle.toolTip = title;
  NSStackView* identity = [NSStackView stackViewWithViews:@[ heading, subtitle ]];
  identity.orientation = NSUserInterfaceLayoutOrientationVertical;
  identity.alignment = NSLayoutAttributeLeading;
  identity.spacing = 3;
  NSImageView* icon = [NSImageView imageViewWithImage:app.icon ? app.icon : NSApp.applicationIconImage];
  icon.imageScaling = NSImageScaleProportionallyUpOrDown;
  [icon.widthAnchor constraintEqualToConstant:38].active = YES;
  [icon.heightAnchor constraintEqualToConstant:38].active = YES;
  NSStackView* header = [NSStackView stackViewWithViews:@[ icon, identity ]];
  header.spacing = 12;

  NSBox* line = [[NSBox alloc] init];
  line.boxType = NSBoxSeparator;
  NSGridView* rows = [NSGridView gridViewWithViews:@[]];
  rows.rowAlignment = NSGridRowAlignmentFirstBaseline;
  rows.rowSpacing = 9;
  rows.columnSpacing = 16;
  auto row = [&](NSString* key, NSString* value) {
    if (!value.length) return;
    NSTextField* field = label(value);
    field.selectable = YES;
    field.toolTip = value;
    [rows addRowWithViews:@[ label(key, true), field ]];
  };
  row(NSLocalizedString(@"Policy", @"SSG menu and inspector"), text(info.decision));
  NSTextField* reason = [NSTextField wrappingLabelWithString:text(info.reason)];
  reason.font = [NSFont systemFontOfSize:NSFont.systemFontSize];
  reason.preferredMaxLayoutWidth = 264;
  reason.selectable = YES;
  [rows addRowWithViews:@[ label(NSLocalizedString(@"Reason", @"SSG menu and inspector"), true), reason ]];
  row(NSLocalizedString(@"Layout", @"SSG menu and inspector"), text(info.layout));
  row(NSLocalizedString(@"Display", @"SSG menu and inspector"), text(info.display));
  if (info.group_size > 1)
    row(NSLocalizedString(@"Group", @"SSG menu and inspector"), text(std::format("{} windows", info.group_size)));
  row(NSLocalizedString(@"Window", @"SSG menu and inspector"),
      text(std::format("{}  ·  {:.0f} × {:.0f} pt", w.id, w.frame.w, w.frame.h)));
  row(NSLocalizedString(@"Bundle ID", @"SSG menu and inspector"), bundle);
  row(NSLocalizedString(@"Subrole", @"SSG menu and inspector"), text(w.subrole));
  [rows columnAtIndex:0].xPlacement = NSGridCellPlacementLeading;
  [rows columnAtIndex:0].width = 76;
  [rows columnAtIndex:1].width = 264;
  NSStackView* stack = [NSStackView stackViewWithViews:@[ header, line, rows ]];
  stack.orientation = NSUserInterfaceLayoutOrientationVertical;
  stack.alignment = NSLayoutAttributeLeading;
  stack.spacing = 15;
  stack.edgeInsets = NSEdgeInsetsMake(14, 20, 20, 20);
  [line.widthAnchor constraintEqualToAnchor:rows.widthAnchor].active = YES;
  [header.widthAnchor constraintLessThanOrEqualToAnchor:rows.widthAnchor].active = YES;
  return stack;
}

}  // namespace

@interface SSGMenuController : NSObject
- (instancetype)initWithOpen:(std::function<void()>)open choose:(std::function<void(MenuAction)>)choose;
- (void)setPaused:(bool)paused;
- (void)show:(const MenuState&)status;
- (void)showPanel:(NSView*)view title:(NSString*)title;
- (void)dismissInspection;
- (void)stop;
@end

@implementation SSGMenuController {
  NSStatusItem* _item;
  NSPanel* _panel;
  bool _opening;
  std::function<void()> _open;
  std::function<void(MenuAction)> _choose;
}

- (instancetype)initWithOpen:(std::function<void()>)open choose:(std::function<void(MenuAction)>)choose {
  if ((self = [super init])) {
    _open = std::move(open);
    _choose = std::move(choose);
    _item = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
    _item.button.target = self;
    _item.button.action = @selector(request:);
    [self setPaused:false];
  }
  return self;
}

- (void)stop {
  _item.button.target = nil;
  [NSStatusBar.systemStatusBar removeStatusItem:_item];
  [self dismissInspection];
}

- (void)dismissInspection {
  [_panel close];
  _panel = nil;
}

- (void)setPaused:(bool)paused {
  NSStatusBarButton* button = _item.button;
  button.image = SSGMenuImage(paused);
  button.toolTip = paused ? NSLocalizedString(@"SSG · Paused", @"SSG menu and inspector")
                          : NSLocalizedString(@"SSG", @"SSG menu and inspector");
  [button setAccessibilityLabel:button.toolTip];
}

- (void)request:(id)sender {
  if (_opening) return;
  _opening = true;
  _open();
}

- (void)choose:(NSMenuItem*)sender {
  _choose(static_cast<MenuAction>(sender.tag));
}

- (NSMenu*)menuForStatus:(const MenuState&)status {
  NSMenu* menu = [[NSMenu alloc] initWithTitle:NSLocalizedString(@"SSG", @"SSG menu and inspector")];
  menu.autoenablesItems = NO;
  auto item = [&](NSMenu* parent, NSString* name, MenuAction action, NSString* symbol, bool enabled = true) {
    NSMenuItem* entry = [parent addItemWithTitle:name action:@selector(choose:) keyEquivalent:@""];
    entry.target = self;
    entry.tag = static_cast<NSInteger>(action);
    entry.enabled = enabled;
    if (symbol) SSGMenuSymbol(entry, symbol);
    return entry;
  };
  if (!status.notice.empty()) [menu addItem:[NSMenuItem sectionHeaderWithTitle:text(status.notice)]];
  if (!status.desktop.empty()) [menu addItem:[NSMenuItem sectionHeaderWithTitle:text(status.desktop)]];
  if (!status.access)
    item(menu, NSLocalizedString(@"Set Up Accessibility…", @"SSG menu and inspector"), MenuAction::Access,
         @"accessibility");
  if (status.paused)
    item(menu, NSLocalizedString(@"Resume SSG", @"SSG menu and inspector"), MenuAction::Resume, @"play");
  else
    item(menu, NSLocalizedString(@"Pause SSG", @"SSG menu and inspector"), MenuAction::Pause, @"pause");
  if (status.access)
    item(menu, NSLocalizedString(@"Inspect Focused Window…", @"SSG menu and inspector"), MenuAction::Inspect, @"scope",
         status.inspect);
  if (!status.layout.empty()) {
    [menu addItem:NSMenuItem.separatorItem];
    NSMenuItem* layout = [menu addItemWithTitle:NSLocalizedString(@"Layout", @"SSG menu and inspector")
                                         action:nil
                                  keyEquivalent:@""];
    SSGMenuSymbol(layout, @"rectangle.split.2x1");
    NSMenu* choices = [[NSMenu alloc] initWithTitle:NSLocalizedString(@"Layout", @"SSG menu and inspector")];
    choices.autoenablesItems = NO;
    layout.submenu = choices;
    layout.enabled = status.editable;
    auto choice = [&](NSString* title, MenuAction action, const char* name) {
      auto* entry = item(choices, title, action, nil, status.editable);
      entry.state = status.layout == name ? NSControlStateValueOn : NSControlStateValueOff;
    };
    choice(NSLocalizedString(@"Stack", @"SSG menu and inspector"), MenuAction::Stack, "stack");
    choice(NSLocalizedString(@"Split (BSP)", @"SSG menu and inspector"), MenuAction::Split, "bsp");
    choice(NSLocalizedString(@"Scroll", @"SSG menu and inspector"), MenuAction::Scroll, "scroll");
    item(menu, NSLocalizedString(@"Undo Layout Change", @"SSG menu and inspector"), MenuAction::Undo,
         @"arrow.uturn.backward", status.undo);
    item(menu, NSLocalizedString(@"Redo Layout Change", @"SSG menu and inspector"), MenuAction::Redo,
         @"arrow.uturn.forward", status.redo);
  }
  if (status.access) {
    NSMenuItem* outline = item(menu, NSLocalizedString(@"Focus Outline", @"SSG menu and inspector"),
                               MenuAction::Outline, @"viewfinder", !status.paused);
    outline.state = status.outline ? NSControlStateValueOn : NSControlStateValueOff;
  }
  [menu addItem:NSMenuItem.separatorItem];
  item(menu, NSLocalizedString(@"Reload Configuration", @"SSG menu and inspector"), MenuAction::Reload,
       @"arrow.clockwise");
  if (status.foreground)
    item(menu, NSLocalizedString(@"Quit SSG", @"SSG menu and inspector"), MenuAction::Quit, @"power");

  return menu;
}

- (void)show:(const MenuState&)status {
  if (!_opening) return;
  _opening = false;
  NSMenu* menu = [self menuForStatus:status];
  NSStatusBarButton* button = _item.button;
  [button highlight:YES];
  NSPoint anchor = NSMakePoint(0, button.isFlipped ? NSMaxY(button.bounds) : NSMinY(button.bounds));
  [menu popUpMenuPositioningItem:nil atLocation:anchor inView:button];
  [button highlight:NO];
}

- (void)showPanel:(NSView*)view title:(NSString*)title {
  if (!_panel) {
    _panel = [[NSPanel alloc] initWithContentRect:NSZeroRect
                                        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                          backing:NSBackingStoreBuffered
                                            defer:NO];
    _panel.releasedWhenClosed = NO;
    _panel.hidesOnDeactivate = NO;
    _panel.movableByWindowBackground = YES;
    _panel.collectionBehavior = NSWindowCollectionBehaviorMoveToActiveSpace;
  }
  _panel.title = title;
  NSSize size = view.fittingSize;
  _panel.contentView = view;
  [_panel setContentSize:size];
  if (!_panel.visible) [_panel center];
  [_panel makeKeyAndOrderFront:nil];
  [NSApp activate];
}
@end

namespace ssg::platform {

struct StatusMenu::Impl {
  SSGMenuController* controller = nil;
};

StatusMenu::StatusMenu(std::function<void()> open, std::function<void(MenuAction)> choose)
    : impl_(std::make_unique<Impl>()) {
  [NSApplication sharedApplication];
  [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
  impl_->controller = [[SSGMenuController alloc] initWithOpen:std::move(open) choose:std::move(choose)];
}

StatusMenu::~StatusMenu() {
  [impl_->controller stop];
}

void StatusMenu::set_paused(bool paused) {
  [impl_->controller setPaused:paused];
}

void StatusMenu::show(const MenuState& status) {
  [impl_->controller show:status];
}

void StatusMenu::inspect(const Inspection& info) {
  [impl_->controller showPanel:inspector_view(info)
                         title:NSLocalizedString(@"Window Inspector", @"SSG menu and inspector")];
}

void StatusMenu::dismiss_inspection() {
  [impl_->controller dismissInspection];
}

void StatusMenu::notice(const std::string& message) {
  NSTextField* body = [NSTextField wrappingLabelWithString:text(message)];
  body.preferredMaxLayoutWidth = 320;
  NSStackView* content = [NSStackView stackViewWithViews:@[ body ]];
  content.edgeInsets = NSEdgeInsetsMake(16, 20, 20, 20);
  [impl_->controller showPanel:content title:NSLocalizedString(@"SSG", @"SSG menu and inspector")];
}

}  // namespace ssg::platform

#pragma once

#import <AppKit/AppKit.h>

NS_ASSUME_NONNULL_BEGIN

// The daemon and the preview use the same view. Only the daemon provides
// actions that request access or open System Settings.
typedef NS_ENUM(NSInteger, SSGAccessStep) {
  SSGAccessStepStart,
  SSGAccessStepWaiting,
  SSGAccessStepHelp,
};

@interface SSGAccessView : NSView
// Embedding the setup in Settings uses the same controls with a compact layout.
@property(nonatomic, readonly) NSImageView* icon;
@property(nonatomic, readonly) NSTextField* heading;
@property(nonatomic, readonly) NSTextField* detail;
@property(nonatomic, readonly, nullable) NSTextField* locationLabel;
@property(nonatomic, readonly) NSButton* primaryButton;
@property(nonatomic, readonly) NSButton* secondaryButton;
- (instancetype)initWithStep:(SSGAccessStep)step
                    location:(NSString*)location
                     primary:(void (^)(void))primary
                   secondary:(void (^)(void))secondary;
@end

NS_ASSUME_NONNULL_END

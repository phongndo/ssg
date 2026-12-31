#pragma once

#import <AppKit/AppKit.h>

NS_ASSUME_NONNULL_BEGIN

// The menu's status line and display summary are read together by VoiceOver.
// An empty notice means the service is running normally.
FOUNDATION_EXPORT NSMenuItem* SSGMenuHeader(NSString* name, NSString* version, NSString* desktop, NSString* notice);

NS_ASSUME_NONNULL_END

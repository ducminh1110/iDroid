// SPDX-License-Identifier: GPL-3.0-or-later

// Run in the guest's logged-in Aqua session, not from a headless launchd job.
// xcrun --sdk macosx clang -fobjc-arc -mmacosx-version-min=27.0 \
//   -framework AppKit -framework CoreGraphics -framework IOKit mac-touch-probe.m -o mac-touch-probe
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>

static BOOL reportDisplays(void) {
  BOOL multiTouch = NO;
  for (NSScreen *screen in NSScreen.screens) {
    NSNumber *number = screen.deviceDescription[@"NSScreenNumber"];
    CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(number.unsignedIntValue);
    NSString *name = uuid ? CFBridgingRelease(CFUUIDCreateString(NULL, uuid)) : @"unavailable";
    if (uuid) CFRelease(uuid);
    BOOL capable = (screen.touchCapabilities & NSScreenTouchCapabilitiesMultiTouch) != 0;
    printf("display=%u uuid=%s multiTouch=%d\n", number.unsignedIntValue, name.UTF8String, capable);
    if (screen == NSScreen.mainScreen) multiTouch = capable;
  }
  io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceNameMatching("touchscreen"));
  if (!service) {
    puts("digitizer=absent");
    return multiTouch;
  }
  id display = CFBridgingRelease(IORegistryEntryCreateCFProperty(service, CFSTR("displayUUID"), NULL, 0));
  printf("digitizer=present displayUUID=%s\n", [[display ?: @"unavailable" description] UTF8String]);
  IOObjectRelease(service);
  return multiTouch;
}

@interface TouchProbe : NSObject <NSGestureRecognizerDelegate, NSWindowDelegate>
@property(nonatomic, strong) NSTextField *status;
@end

@implementation TouchProbe
- (void)tap:(NSClickGestureRecognizer *)gesture {
  NSPoint p = [gesture locationInView:gesture.view];
  printf("direct-tap x=%.1f y=%.1f\n", p.x, p.y);
  self.status.stringValue = [NSString stringWithFormat:@"Direct tap at %.1f, %.1f", p.x, p.y];
}
- (void)pinch:(NSMagnificationGestureRecognizer *)gesture {
  printf("direct-pinch state=%ld delta=%.4f\n", (long)gesture.state, gesture.magnification);
  if (gesture.magnification != 0)
    self.status.stringValue = [NSString stringWithFormat:@"Direct pinch: %.4f", gesture.magnification];
}
- (BOOL)gestureRecognizer:(NSGestureRecognizer *)gesture shouldReceiveTouch:(NSTouch *)touch {
  if (gesture.action == @selector(pinch:)) {
    printf("contact type=%s id=%s\n", touch.type == NSTouchTypeDirect ? "direct" : "indirect",
           [[touch.identity description] UTF8String]);
  }
  return touch.type == NSTouchTypeDirect;
}
- (BOOL)gestureRecognizer:(NSGestureRecognizer *)gesture
    shouldRequireFailureOfGestureRecognizer:(NSGestureRecognizer *)other {
  return gesture.action == @selector(tap:) && other.action == @selector(pinch:);
}
- (BOOL)windowShouldClose:(NSWindow *)window {
  [NSApp stop:nil];
  return YES;
}
@end

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  @autoreleasepool {
    NSApplication *app = NSApplication.sharedApplication;
    BOOL multiTouch = reportDisplays();
    if (argc == 2 && strcmp(argv[1], "--display") == 0) return 0;

    [app setActivationPolicy:NSApplicationActivationPolicyRegular];
    TouchProbe *probe __attribute__((objc_precise_lifetime)) = [TouchProbe new];
    NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 760, 460)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO;
    window.title = @"Mac Native Touch Probe";
    window.delegate = probe;
    NSTextField *status = [NSTextField labelWithString:multiTouch
        ? @"Main display reports MultiTouch. Tap or pinch here."
        : @"Main display does not report MultiTouch. Tap or pinch here to test delivery."];
    status.frame = NSInsetRect(window.contentView.bounds, 24, 24);
    status.alignment = NSTextAlignmentCenter;
    status.font = [NSFont systemFontOfSize:17];
    status.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    [window.contentView addSubview:status];
    probe.status = status;
    NSClickGestureRecognizer *tap = [[NSClickGestureRecognizer alloc] initWithTarget:probe action:@selector(tap:)];
    tap.allowedTouchTypes = NSTouchTypeMaskDirect;
    tap.buttonMask = 0;
    tap.delegate = probe;
    [window.contentView addGestureRecognizer:tap];
    NSMagnificationGestureRecognizer *pinch = [[NSMagnificationGestureRecognizer alloc]
        initWithTarget:probe action:@selector(pinch:)];
    pinch.allowedTouchTypes = NSTouchTypeMaskDirect;
    pinch.delegate = probe;
    [window.contentView addGestureRecognizer:pinch];
    window.acceptsMouseMovedEvents = YES;
    id mouse = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskMouseMoved | NSEventMaskLeftMouseDown |
        NSEventMaskLeftMouseUp | NSEventMaskLeftMouseDragged | NSEventMaskRightMouseDown | NSEventMaskRightMouseUp |
        NSEventMaskScrollWheel handler:^NSEvent *(NSEvent *event) {
      switch (event.type) {
        case NSEventTypeMouseMoved: puts("mouse-move"); break;
        case NSEventTypeLeftMouseDown: puts("mouse-down"); break;
        case NSEventTypeLeftMouseUp: puts("mouse-up"); break;
        case NSEventTypeLeftMouseDragged: puts("mouse-drag"); break;
        case NSEventTypeRightMouseDown: puts("mouse-right"); break;
        case NSEventTypeRightMouseUp: puts("mouse-right-up"); break;
        case NSEventTypeScrollWheel: printf("mouse-scroll dy=%.2f\n", event.scrollingDeltaY); break;
        default: break;
      }
      return event;
    }];
    [window center];
    [window makeKeyAndOrderFront:nil];
    [app activateIgnoringOtherApps:YES];
    puts("ready: tap or pinch inside the probe window");
    [app run];
    [NSEvent removeMonitor:mouse];
  }
  return 0;
}

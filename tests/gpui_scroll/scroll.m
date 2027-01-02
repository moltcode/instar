#import <AppKit/AppKit.h>
#include "instar_ffi.h"

// The test sends wheel packets directly to its own view without moving the
// hardware cursor or delivering input to another application.
@interface ScrollPacket : NSObject
@property(nonatomic) double scrollingDeltaY;
@end

@implementation ScrollPacket
- (double)scrollingDeltaX { return 0; }
- (BOOL)hasPreciseScrollingDeltas { return YES; }
- (NSEventModifierFlags)modifierFlags { return 0; }
- (NSPoint)locationInWindow { return NSMakePoint(240, 300); }
@end

V gpui_scroll_bench_start_scroll(int argc, V *args) {
    (void)argc;
    (void)args;
    static bool started;
    if (started) return VUNIT;
    started = true;
    __block unsigned turn = 0;
    [NSTimer scheduledTimerWithTimeInterval:1.0 / 60 repeats:YES block:^(NSTimer *timer) {
        NSWindow *window = NSApp.windows.firstObject;
        if (!window) return;
        if (turn++ == 360) {
            [timer invalidate];
            [window close];
        } else {
            ScrollPacket *packet = [[[ScrollPacket alloc] init] autorelease];
            // Finish partly scrolled so the model can verify its handle after the run.
            packet.scrollingDeltaY = turn <= 220 ? -4.625 : 4.625;
            for (int i = 0; i < 5; i++) [window.contentView scrollWheel:(NSEvent *)packet];
        }
        NSEvent *wake = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint
            modifierFlags:0 timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0];
        [NSApp postEvent:wake atStart:NO];
    }];
    return VUNIT;
}

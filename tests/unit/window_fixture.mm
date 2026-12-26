// SPDX-FileCopyrightText: MunkiCast contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Window-capture fixture: one solid-coloured window whose ID and size the test controls.
// Prints "ready <windowID>" once on screen, then follows stdin commands:
//   size <w> <h>    resize the content to w x h points
//   quit            exit
#import <AppKit/AppKit.h>
#include <cstdio>
#include <cstdlib>

@interface FixtureView : NSView
@end
@implementation FixtureView
- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    // Pure sRGB magenta: unmistakable in a capture, and distinct in every channel.
    [[NSColor colorWithSRGBRed:1 green:0 blue:1 alpha:1] setFill];
    NSRectFill(self.bounds);
}
@end

int main(int argc, char** argv) {
    @autoreleasepool {
        const double width = argc > 1 ? std::atof(argv[1]) : 640, height = argc > 2 ? std::atof(argv[2]) : 360;
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        NSWindow* window = [[NSWindow alloc] initWithContentRect:NSMakeRect(80, 80, width, height)
            styleMask:NSWindowStyleMaskTitled backing:NSBackingStoreBuffered defer:NO];
        window.title = @"MunkiCast window fixture";
        window.contentView = [FixtureView new];
        window.releasedWhenClosed = NO;
        [window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
            std::printf("ready %ld\n", static_cast<long>(window.windowNumber));
            std::fflush(stdout);
        });
        auto input = [NSFileHandle fileHandleWithStandardInput];
        __block NSMutableString* pending = [NSMutableString new];
        input.readabilityHandler = ^(NSFileHandle* handle) {
            NSData* data = handle.availableData;
            if (data.length == 0) { dispatch_async(dispatch_get_main_queue(), ^{ std::exit(0); }); return; }
            [pending appendString:[[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding]];
            NSRange newline;
            while ((newline = [pending rangeOfString:@"\n"]).location != NSNotFound) {
                NSString* line = [pending substringToIndex:newline.location];
                [pending deleteCharactersInRange:NSMakeRange(0, newline.location + 1)];
                NSArray* words = [line componentsSeparatedByString:@" "];
                dispatch_async(dispatch_get_main_queue(), ^{
                    if ([words.firstObject isEqual:@"quit"]) std::exit(0);
                    if ([words.firstObject isEqual:@"size"] && words.count == 3) {
                        [window setContentSize:NSMakeSize([words[1] doubleValue], [words[2] doubleValue])];
                        [window.contentView setNeedsDisplay:YES];
                        std::printf("sized\n");
                        std::fflush(stdout);
                    }
                });
            }
        };
        [NSApp run];
    }
}

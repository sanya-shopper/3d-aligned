/*
 * aligned-light -- turn the display into a lamp.
 *
 * The built-in camera decides its own frame rate: macOS enforces the rate
 * ceiling (activeVideoMinFrameDuration) but accepts and ignores the floor, so
 * in a dim scene auto-exposure lengthens the exposure and the frame rate falls
 * out of it.  Two machines that settle at different rates cannot be aligned at
 * all -- their relative phase sweeps the whole frame period.
 *
 * The screen faces the same way as the camera, so it is a light source we can
 * actually control.  Measured on a MacBook Air, a white fullscreen window
 * raised the camera's own reported LuxLevel by 23-51% and moved auto-exposure
 * from below its target to at or above it.
 *
 * This is deliberately a SEPARATE process from BA and BB.  Driving an AppKit
 * window needs a main-thread run loop, and the capture sessions need their
 * main threads for blocking socket and frame loops; keeping them apart means
 * the lamp cannot perturb the timing being measured.
 *
 * Raising the display brightness multiplies the effect, but there is no public
 * API for it -- use the keyboard brightness key or Control Center.
 */
#import <AppKit/AppKit.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void usage(FILE *f, const char *argv0)
{
    fprintf(f,
"usage: %s [options]\n"
"\n"
"Fills every display with a flat bright field, to give the camera enough\n"
"light to hold its full frame rate.  Runs until killed unless --seconds is\n"
"given.  Keyboard focus stays with your terminal, so Ctrl-C still works.\n"
"\n"
"  --seconds N     close after N seconds (default: run until killed)\n"
"  --level L       0.0 (black) to 1.0 (white), default 1.0\n"
"  --main-only     only cover the main display\n"
"\n"
"Turn the display brightness up as well; the lamp is only as bright as the\n"
"screen it runs on.\n", argv0);
}

int main(int argc, char **argv)
{
    double seconds = 0.0;
    double level   = 1.0;
    int    main_only = 0;

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--seconds") == 0 && i + 1 < argc) {
            seconds = atof(argv[++i]);
        } else if (strcmp(a, "--level") == 0 && i + 1 < argc) {
            level = atof(argv[++i]);
            if (level < 0.0) level = 0.0;
            if (level > 1.0) level = 1.0;
        } else if (strcmp(a, "--main-only") == 0) {
            main_only = 1;
        } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
            usage(stdout, argv[0]);
            return 0;
        } else {
            fprintf(stderr, "unknown option '%s' (try --help)\n", a);
            return 2;
        }
    }

    @autoreleasepool {
        [NSApplication sharedApplication];
        /*
         * Accessory, and ordered front *without* becoming key: the window
         * covers the screen but never steals keyboard focus, so the terminal
         * underneath still receives Ctrl-C and can still be typed into blind.
         */
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];

        NSMutableArray<NSWindow *> *windows = [NSMutableArray array];
        NSArray<NSScreen *> *screens = main_only
            ? @[ [NSScreen mainScreen] ]
            : [NSScreen screens];

        for (NSScreen *scr in screens) {
            NSWindow *w = [[NSWindow alloc] initWithContentRect:scr.frame
                                                      styleMask:NSWindowStyleMaskBorderless
                                                        backing:NSBackingStoreBuffered
                                                          defer:NO];
            w.backgroundColor    = [NSColor colorWithWhite:level alpha:1.0];
            w.level              = NSScreenSaverWindowLevel;
            w.opaque             = YES;
            w.ignoresMouseEvents = YES;   /* clicks fall through to what is under it */
            w.releasedWhenClosed = NO;
            [w setFrame:scr.frame display:YES];
            [w orderFrontRegardless];
            [windows addObject:w];
        }

        fprintf(stderr, "aligned-light: %lu display(s) at level %.2f",
                (unsigned long)windows.count, level);
        if (seconds > 0) {
            fprintf(stderr, ", closing in %.1f s\n", seconds);
        } else {
            fprintf(stderr, ", Ctrl-C in your terminal to stop\n");
        }
        fflush(stderr);

        NSDate *deadline = seconds > 0
            ? [NSDate dateWithTimeIntervalSinceNow:seconds]
            : [NSDate distantFuture];
        [[NSRunLoop currentRunLoop] runUntilDate:deadline];

        for (NSWindow *w in windows) {
            [w orderOut:nil];
        }
    }
    return 0;
}

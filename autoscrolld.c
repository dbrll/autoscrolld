/*
 * autoscrolld — a small macOS daemon for trackballs (Logitech M570).
 *
 *  - middle click (press and release without moving): autoscroll. Scroll
 *    speed depends on how far the ball has moved from the starting point.
 *    Exit with another click (any button) or Esc.
 *    Scrolling follows the direction of the offset: panning in any direction.
 *  - middle button held + ball: zoom (pinch), ball down = zoom in.
 *    Uses undocumented macOS "gesture" events, like a trackpad: works in
 *    apps that support pinch (Safari, Finder, Preview...).
 *  - buttons 4/5: Back / Forward, through a simulated three-finger swipe
 *    (Safari, Finder...) or through ⌘[ / ⌘] with the -K option.
 *
 * Requires the "Accessibility" permission (System Settings > Privacy & Security).
 */

#include <ApplicationServices/ApplicationServices.h>
#include <Carbon/Carbon.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/* CGEvent button numbers (0 = left, 1 = right, 2 = middle...) */
#define BTN_MIDDLE   2
#define BTN_BACK     3
#define BTN_FORWARD  4

/* Defaults (can be changed from the command line) */
static double zoom_gain      = 0.004; /* magnification per pixel of ball    */
static double auto_speed     = 4.0;   /* px/s per pixel of offset           */
static double auto_curve     = 80.0;  /* smaller = steeper acceleration     */
static double auto_deadzone  = 6.0;   /* offset (px) with no effect         */
static double auto_max_off   = 600.0; /* maximum offset taken into account  */
static double zoom_threshold = 4.0;   /* movement (px) to switch to zoom    */
static int    zoom_sign      = 1;     /* 1: ball down = zoom in             */
static int    auto_sign      = 1;     /* 1: ball down = scroll down         */
static bool   nav_keys       = false; /* ⌘[ / ⌘] instead of swipe           */
static bool   verbose        = false;

#define TICK_HZ 120.0

typedef enum { IDLE, PENDING, ZOOM, AUTOSCROLL } state_t;

static state_t           state = IDLE;
static CGPoint           anchor;
static double            pending_moved;
static double            off_x, off_y;   /* accumulated offset (autoscroll) */
static double            acc_x, acc_y;   /* pixel fractions left to emit    */
static bool              phase_began;
static uint32_t          swallow_up;     /* buttons whose "up" we swallow   */
static CFMachPortRef     tap;
static CFRunLoopTimerRef timer;
static CGEventSourceRef  src;

#define LOG(...) do { if (verbose) { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

/* ---------- Cursor ---------- */

static void freeze_cursor(CGPoint at)
{
    anchor = at;
    CGAssociateMouseAndMouseCursorPosition(false);
}

static void hold_cursor(void)
{
    CGEventRef e = CGEventCreate(NULL);
    CGPoint p = CGEventGetLocation(e);
    CFRelease(e);
    if (fabs(p.x - anchor.x) > 0.5 || fabs(p.y - anchor.y) > 0.5)
        CGWarpMouseCursorPosition(anchor);
}

static void release_cursor(void)
{
    CGAssociateMouseAndMouseCursorPosition(true);
}

/* Modifiers actually held on the keyboard. */
static CGEventFlags real_flags(void)
{
    return CGEventSourceFlagsState(kCGEventSourceStateHIDSystemState) & ~kCGEventFlagMaskNonCoalesced;
}

/* ---------- Scroll ---------- */

static void post_scroll(double dx, double dy, CGScrollPhase phase)
{
    acc_x += dx;
    acc_y += dy;
    int32_t ix = (int32_t)acc_x, iy = (int32_t)acc_y;
    if (phase == kCGScrollPhaseChanged && ix == 0 && iy == 0)
        return;
    acc_x -= ix;
    acc_y -= iy;

    if (phase == kCGScrollPhaseChanged && !phase_began) {
        phase = kCGScrollPhaseBegan;
        phase_began = true;
    }
    CGEventRef e = CGEventCreateScrollWheelEvent2(src, kCGScrollEventUnitPixel, 2, iy, ix, 0);
    CGEventSetIntegerValueField(e, kCGScrollWheelEventIsContinuous, 1);
    CGEventSetIntegerValueField(e, kCGScrollWheelEventScrollPhase, phase);
    CGEventSetFlags(e, real_flags());
    CGEventSetLocation(e, anchor);
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

static void begin_scroll(void)
{
    acc_x = acc_y = 0;
    phase_began = false;
}

static void end_scroll(void)
{
    if (phase_began) {
        acc_x = acc_y = 0;
        post_scroll(0, 0, kCGScrollPhaseEnded);
    }
    phase_began = false;
}

/* ---------- Zoom (magnify gesture, private API) ----------
 * Undocumented CGEvent fields: 55 = type (29 = NSEventTypeGesture),
 * 110 = IOHID subtype (8 = kIOHIDEventTypeZoom), 113 = magnification,
 * 132 = phase (IOHIDEventPhaseBits: 1 began, 2 changed, 4 ended). */

enum { ZOOM_BEGAN = 1, ZOOM_CHANGED = 2, ZOOM_ENDED = 4 };

static void post_zoom(double magnification, int phase)
{
    CGEventRef e = CGEventCreate(src);
    CGEventSetIntegerValueField(e, 55, 29);
    CGEventSetIntegerValueField(e, 110, 8);
    CGEventSetIntegerValueField(e, 132, phase);
    CGEventSetDoubleValueField(e, 113, magnification);
    CGEventSetFlags(e, real_flags());
    CGEventSetLocation(e, anchor);
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

/* ---------- Autoscroll ---------- */

static void autoscroll_tick(CFRunLoopTimerRef t, void *info)
{
    (void)t; (void)info;
    double r = hypot(off_x, off_y);
    if (r <= auto_deadzone)
        return;
    double d = r - auto_deadzone;
    double v = auto_speed * d * (1.0 + d / auto_curve);   /* px/s */
    double k = v / r / TICK_HZ;
    post_scroll(-auto_sign * off_x * k, -auto_sign * off_y * k, kCGScrollPhaseChanged);
}

static void start_autoscroll(void)
{
    LOG("autoscroll: on");
    state = AUTOSCROLL;
    off_x = off_y = 0;
    begin_scroll();
    timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent(), 1.0 / TICK_HZ,
                                 0, 0, autoscroll_tick, NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopCommonModes);
}

static void stop_autoscroll(void)
{
    LOG("autoscroll: off");
    if (timer) {
        CFRunLoopTimerInvalidate(timer);
        CFRelease(timer);
        timer = NULL;
    }
    end_scroll();
    release_cursor();
    state = IDLE;
}

/* ---------- Back / Forward ---------- */

/* Finds the key (+ Shift/Option) producing `ch` in the current keyboard
 * layout, so that ⌘[ works whatever the layout. */
static bool key_for_char(UniChar ch, CGKeyCode *code, CGEventFlags *flags)
{
    TISInputSourceRef is = TISCopyCurrentKeyboardLayoutInputSource();
    if (!is)
        return false;
    CFDataRef data = TISGetInputSourceProperty(is, kTISPropertyUnicodeKeyLayoutData);
    bool found = false;
    if (data) {
        const UCKeyboardLayout *layout = (const UCKeyboardLayout *)CFDataGetBytePtr(data);
        static const struct { UInt32 carbon; CGEventFlags cg; } mods[] = {
            { 0, 0 },
            { shiftKey >> 8, kCGEventFlagMaskShift },
            { optionKey >> 8, kCGEventFlagMaskAlternate },
            { (shiftKey | optionKey) >> 8, kCGEventFlagMaskShift | kCGEventFlagMaskAlternate },
        };
        for (size_t m = 0; m < sizeof mods / sizeof *mods && !found; m++) {
            for (CGKeyCode k = 0; k < 128 && !found; k++) {
                UInt32 dead = 0;
                UniChar buf[4];
                UniCharCount len = 0;
                if (UCKeyTranslate(layout, k, kUCKeyActionDown, mods[m].carbon, LMGetKbdType(),
                                   kUCKeyTranslateNoDeadKeysBit, &dead, 4, &len, buf) == noErr
                    && len == 1 && buf[0] == ch) {
                    *code = k;
                    *flags = mods[m].cg;
                    found = true;
                }
            }
        }
    }
    CFRelease(is);
    return found;
}

static void post_key(CGKeyCode code, bool down, CGEventFlags flags)
{
    CGEventRef e = CGEventCreateKeyboardEvent(src, code, down);
    CGEventSetFlags(e, flags);
    CGEventPost(kCGHIDEventTap, e);
    CFRelease(e);
}

/* Full sequence (⌘ down, key, ⌘ up) so that apps tracking modifier state
 * (Firefox...) don't end up with a "stuck" ⌘. */
static void send_nav_keys(bool forward)
{
    CGKeyCode code = forward ? kVK_ANSI_RightBracket : kVK_ANSI_LeftBracket;
    CGEventFlags mods = 0;
    key_for_char(forward ? ']' : '[', &code, &mods);

    static const struct { CGKeyCode code; CGEventFlags flag; } modkeys[] = {
        { kVK_Command, kCGEventFlagMaskCommand },
        { kVK_Shift,   kCGEventFlagMaskShift },
        { kVK_Option,  kCGEventFlagMaskAlternate },
    };
    const size_t n = sizeof modkeys / sizeof *modkeys;
    CGEventFlags flags = 0;
    for (size_t i = 0; i < n; i++) {
        if (i == 0 || (mods & modkeys[i].flag)) {
            flags |= modkeys[i].flag;
            post_key(modkeys[i].code, true, flags);
        }
    }
    post_key(code, true, flags);
    post_key(code, false, flags);
    for (size_t i = n; i-- > 0;) {
        if (flags & modkeys[i].flag) {
            flags &= ~modkeys[i].flag;
            post_key(modkeys[i].code, false, flags);
        }
    }
}

/* Simulated three-finger swipe (private API), after SensibleSideButtons:
 * serialize a gesture event (type 29) and append raw fields to it:
 * 0x6e = subtype (0x10 = swipe), 0x84 = phase, 0x73 = direction. */
enum { SWIPE_LEFT = 4, SWIPE_RIGHT = 8 };

static void append_field(CFMutableDataRef data, uint8_t field, uint8_t value)
{
    const UInt8 bytes[] = { 0x00, 0x01, 0x40, field, 0, 0, 0, value };
    CFDataAppendBytes(data, bytes, sizeof bytes);
}

static void post_swipe(uint8_t direction, uint8_t phase)
{
    CGEventRef proto = CGEventCreate(NULL);
    CGEventSetType(proto, 29);
    CGEventSetFlags(proto, 256);
    CGEventSetTimestamp(proto, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
    CFDataRef base = CGEventCreateData(NULL, proto);
    CFRelease(proto);
    CFMutableDataRef data = CFDataCreateMutableCopy(NULL, 0, base);
    CFRelease(base);

    append_field(data, 0x6e, 0x10);
    append_field(data, 0x84, phase);
    if (phase == kCGGesturePhaseEnded)  /* otherwise the swipe may be doubled */
        append_field(data, 0x73, direction);

    CGEventRef e = CGEventCreateFromData(NULL, data);
    CFRelease(data);
    if (e) {
        CGEventPost(kCGHIDEventTap, e);
        CFRelease(e);
    }
}

static void send_nav(bool forward)
{
    LOG("nav: %s (%s)", forward ? "forward" : "back", nav_keys ? "keys" : "swipe");
    if (nav_keys) {
        send_nav_keys(forward);
    } else {
        uint8_t dir = forward ? SWIPE_RIGHT : SWIPE_LEFT;
        post_swipe(dir, kCGGesturePhaseBegan);
        post_swipe(dir, kCGGesturePhaseEnded);
    }
}

/* ---------- Event tap ---------- */

/* If the Accessibility permission is revoked while the tap is active, the tap
 * must NOT be re-enabled: events would stay blocked and all input would
 * freeze. Give control back and quit. */
static void bail_out(void)
{
    fprintf(stderr, "autoscrolld: Accessibility permission revoked, exiting\n");
    if (tap)
        CGEventTapEnable(tap, false);
    CGAssociateMouseAndMouseCursorPosition(true);
    _exit(1);
}

static void watchdog(CFRunLoopTimerRef t, void *info)
{
    (void)t; (void)info;
    if (!AXIsProcessTrusted())
        bail_out();
}

static CGEventRef on_event(CGEventTapProxy proxy, CGEventType type, CGEventRef ev, void *info)
{
    (void)proxy; (void)info;

    if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
        if (!AXIsProcessTrusted())
            bail_out();
        LOG("tap disabled, re-enabling");
        CGEventTapEnable(tap, true);
        return ev;
    }

    int64_t btn = CGEventGetIntegerValueField(ev, kCGMouseEventButtonNumber);
    uint32_t bit = (btn >= 0 && btn < 32) ? (1u << btn) : 0;

    switch (type) {
    case kCGEventOtherMouseDown:
        if (btn == BTN_BACK || btn == BTN_FORWARD) {
            send_nav(btn == BTN_FORWARD);
            swallow_up |= bit;
            return NULL;
        }
        /* fallthrough */
    case kCGEventLeftMouseDown:
    case kCGEventRightMouseDown:
        if (state == AUTOSCROLL) {
            stop_autoscroll();
            swallow_up |= bit;
            return NULL;
        }
        if (btn == BTN_MIDDLE && state == IDLE) {
            state = PENDING;
            pending_moved = 0;
            freeze_cursor(CGEventGetLocation(ev));
            swallow_up |= bit;
            return NULL;
        }
        break;

    case kCGEventOtherMouseUp:
        if (btn == BTN_MIDDLE && state == PENDING) {
            swallow_up &= ~bit;
            start_autoscroll();
            return NULL;
        }
        if (btn == BTN_MIDDLE && state == ZOOM) {
            LOG("zoom: off");
            swallow_up &= ~bit;
            post_zoom(0, ZOOM_ENDED);
            release_cursor();
            state = IDLE;
            return NULL;
        }
        /* fallthrough */
    case kCGEventLeftMouseUp:
    case kCGEventRightMouseUp:
        if (swallow_up & bit) {
            swallow_up &= ~bit;
            return NULL;
        }
        break;

    case kCGEventMouseMoved:
    case kCGEventLeftMouseDragged:
    case kCGEventRightMouseDragged:
    case kCGEventOtherMouseDragged: {
        if (state == IDLE)
            break;
        double dx = (double)CGEventGetIntegerValueField(ev, kCGMouseEventDeltaX);
        double dy = (double)CGEventGetIntegerValueField(ev, kCGMouseEventDeltaY);
        if (state == PENDING) {
            pending_moved += fabs(dx) + fabs(dy);
            if (pending_moved >= zoom_threshold) {
                LOG("zoom: on");
                state = ZOOM;
                post_zoom(0, ZOOM_BEGAN);
            }
        }
        if (state == ZOOM) {
            if (dy != 0)
                post_zoom(zoom_sign * dy * zoom_gain, ZOOM_CHANGED);
        } else if (state == AUTOSCROLL) {
            off_x = fmax(-auto_max_off, fmin(auto_max_off, off_x + dx));
            off_y = fmax(-auto_max_off, fmin(auto_max_off, off_y + dy));
        }
        hold_cursor();
        return NULL;
    }

    case kCGEventKeyDown:
        if (state == AUTOSCROLL &&
            CGEventGetIntegerValueField(ev, kCGKeyboardEventKeycode) == kVK_Escape) {
            stop_autoscroll();
            return NULL;
        }
        break;

    default:
        break;
    }
    return ev;
}

/* ---------- main ---------- */

static void on_signal(int sig)
{
    (void)sig;
    CGAssociateMouseAndMouseCursorPosition(true);
    _exit(0);
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "usage: %s [-g zoom_gain] [-s auto_speed] [-c auto_curve] [-z deadzone]\n"
        "          [-Z] [-A] [-K] [-v]\n"
        "  -g  zoom per pixel of ball movement (default %.3f)\n"
        "  -s  autoscroll speed, px/s per pixel of offset (default %.1f)\n"
        "  -c  autoscroll acceleration curve (default %.0f, smaller = steeper)\n"
        "  -z  autoscroll dead zone in pixels (default %.0f)\n"
        "  -Z  invert zoom direction\n"
        "  -A  invert autoscroll direction\n"
        "  -K  Back/Forward with ⌘[ / ⌘] instead of swipe\n"
        "  -v  verbose\n",
        prog, zoom_gain, auto_speed, auto_curve, auto_deadzone);
}

int main(int argc, char **argv)
{
    int opt;
    while ((opt = getopt(argc, argv, "g:s:c:z:ZAKvh")) != -1) {
        switch (opt) {
        case 'g': zoom_gain     = atof(optarg); break;
        case 's': auto_speed    = atof(optarg); break;
        case 'c': auto_curve    = fmax(1.0, atof(optarg)); break;
        case 'z': auto_deadzone = atof(optarg); break;
        case 'Z': zoom_sign = -1; break;
        case 'A': auto_sign = -1; break;
        case 'K': nav_keys = true; break;
        case 'v': verbose = true; break;
        default:  usage(argv[0]); return opt == 'h' ? 0 : 1;
        }
    }

    signal(SIGTERM, on_signal);
    signal(SIGINT, on_signal);
    signal(SIGHUP, on_signal);

    /* Ask for the Accessibility permission (shows the system dialog). */
    const void *keys[] = { kAXTrustedCheckOptionPrompt };
    const void *vals[] = { kCFBooleanTrue };
    CFDictionaryRef opts = CFDictionaryCreate(NULL, keys, vals, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    bool trusted = AXIsProcessTrustedWithOptions(opts);
    CFRelease(opts);
    if (!trusted)
        fprintf(stderr, "autoscrolld: waiting for Accessibility permission...\n");

    src = CGEventSourceCreate(kCGEventSourceStatePrivate);
    /* Don't freeze hardware events after CGWarpMouseCursorPosition. */
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CGSetLocalEventsSuppressionInterval(0.0);
#pragma clang diagnostic pop

    CGEventMask mask =
        CGEventMaskBit(kCGEventLeftMouseDown)  | CGEventMaskBit(kCGEventLeftMouseUp)   |
        CGEventMaskBit(kCGEventRightMouseDown) | CGEventMaskBit(kCGEventRightMouseUp)  |
        CGEventMaskBit(kCGEventOtherMouseDown) | CGEventMaskBit(kCGEventOtherMouseUp)  |
        CGEventMaskBit(kCGEventMouseMoved)     | CGEventMaskBit(kCGEventLeftMouseDragged) |
        CGEventMaskBit(kCGEventRightMouseDragged) | CGEventMaskBit(kCGEventOtherMouseDragged) |
        CGEventMaskBit(kCGEventKeyDown);

    while (!(tap = CGEventTapCreate(kCGHIDEventTap, kCGHeadInsertEventTap,
                                    kCGEventTapOptionDefault, mask, on_event, NULL)))
        sleep(3);

    CFRunLoopSourceRef rls = CFMachPortCreateRunLoopSource(NULL, tap, 0);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), rls, kCFRunLoopCommonModes);
    CGEventTapEnable(tap, true);

    CFRunLoopTimerRef wd = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 0.5, 0.5,
                                                0, 0, watchdog, NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), wd, kCFRunLoopCommonModes);
    fprintf(stderr, "autoscrolld: ready\n");
    CFRunLoopRun();
    return 0;
}

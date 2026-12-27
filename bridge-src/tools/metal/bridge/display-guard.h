#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

// Only the real drawable counts. Feedback can arrive out of order.
typedef struct {
    uint64_t last, since, incident;
    unsigned requests, zeros;
    int notified;
} DisplayGuard;

static inline int display_guard_note(DisplayGuard *g, uint64_t frame, uint64_t now, int valid)
{
    if (frame <= g->last) return 0;
    g->last = frame;
    if (valid) {
        g->incident = 0;
        g->notified = 0;
        g->zeros = 0;
        return 0;
    }
    if (!g->incident) { g->incident = frame; g->since = now; }
    if (g->notified || g->requests >= 2 || ++g->zeros < 24 ||
        now < g->since || now - g->since < 2000000000ull)
        return 0;
    g->notified = 1;
    ++g->requests;
    return 1;
}

static inline int display_guard_allowed(int active, int key, int visible, int on_space,
                                        int minimized, int fullscreen, int resizing)
{
    return active && key && visible && on_space && !minimized && !fullscreen && !resizing;
}

// A hidden window is expected not to present. Defer until more feedback
// arrives, rather than using up the two repairs while on another desktop.
static inline void display_guard_defer(DisplayGuard *g, uint64_t incident, uint64_t now)
{
    if (!incident || g->incident != incident || !g->notified) return;
    g->since = now;
    g->zeros = 0;
    g->notified = 0;
    if (g->requests) --g->requests;
}

// An explicit WxH probe owns the drawable. The adaptive "game" mode can
// still start at one backing pixel per picture pixel.
static inline int display_guard_auto_size(const char *mode)
{
    return !mode || !strcmp(mode, "game");
}

// Called only during acquisition. A minimized or resized game that was
// already bound must keep its layer. A 32x36 pt startup view passed the
// previous fit check and was then enlarged into a blank titled window.
static inline int display_initial_view_ok(double width, double height)
{
    return isfinite(width) && isfinite(height) && width >= 160 && height >= 90;
}

// In "game" mode only cap oversized drawables. Keep the limiting axis
// exact and round just the axis with the bars. picture_viewport() then
// fits the original picture at integral pixel coordinates.
static inline void display_game_size(double pw, double ph, double *w, double *h)
{
    if (!(pw > 0 && ph > 0 && *w > pw && *h > ph)) return;
    if (*w * ph > *h * pw) {
        *w = round(*w * ph / *h);
        *h = ph;
    } else {
        *h = round(*h * pw / *w);
        *w = pw;
    }
}

// Work in points. Reserve any space between the content rect and Wine's Metal
// view, then fit whole 16:9 units. A 1920x1080 plane needs 120 units in pixels.
static inline int display_guard_fit(double scale, double max_w, double max_h,
                                    double view_px_w, double view_px_h, double *w, double *h)
{
    if (!(scale >= 1 && max_w > 0 && max_h > 0 && view_px_w > 0 && view_px_h > 0)) return 0;
    double dx = fmax(0, *w - view_px_w/scale), dy = fmax(0, *h - view_px_h/scale);
    double units = floor(fmin(120/scale, fmin((max_w-dx)/16, (max_h-dy)/9)));
    if (units < 1) return 0;
    *w = dx + 16*units;
    *h = dy + 9*units;
    return 1;
}

#ifdef __OBJC__
// Called once from the game's initial window setup on the main thread.
// Do not activate the app, move Spaces, order the window, or toggle full screen.
static void display_guard_window(NSWindow *w)
{
    if (!w || w.parentWindow || w.isMiniaturized || w.inLiveResize ||
        (w.styleMask & NSWindowStyleMaskFullScreen)) return;
    w.styleMask |= NSWindowStyleMaskTitled | NSWindowStyleMaskResizable |
                   NSWindowStyleMaskClosable | NSWindowStyleMaskMiniaturizable;
    w.titleVisibility = NSWindowTitleVisible;
    NSScreen *screen = w.screen ?: NSScreen.mainScreen;
    if (!screen) return;
    NSRect room = NSInsetRect(screen.visibleFrame, 12, 12);
    if (NSIsEmptyRect(room)) return;
    [w.contentView layoutSubtreeIfNeeded];
    NSRect limit = [w contentRectForFrameRect:room];
    NSSize size = [w contentRectForFrameRect:w.frame].size;
    if (NSIsEmptyRect(limit) || size.width <= 0 || size.height <= 0) return;
    NSView *view = (__bridge NSView *)metal_view;
    NSRect pixels = [view convertRectToBacking:view.bounds];
    const char *out = getenv("WINMAC_OUTPUT"), *retina = getenv("WINMAC_METAL_RETINA");
    double width = size.width, height = size.height;
    int fit = out && !strcmp(out, "1920x1080") && retina && !strcmp(retina, "1") &&
        display_guard_auto_size(getenv("WINMAC_METAL_DRAWABLE")) && display_guard_fit(w.backingScaleFactor,
            NSWidth(limit), NSHeight(limit), NSWidth(pixels), NSHeight(pixels), &width, &height);
    if (!fit && !NSContainsRect(room, w.frame)) {
        CGFloat k = MIN(1.0, MIN(NSWidth(limit)/size.width, NSHeight(limit)/size.height));
        width = floor(size.width*k);
        height = floor(size.height*k);
        if (width < 1 || height < 1) return;
    }
    if (width != size.width || height != size.height || !NSContainsRect(room, w.frame)) {
        NSRect f = [w frameRectForContentRect:NSMakeRect(0, 0, width, height)];
        f.origin = NSMakePoint(floor(NSMidX(room)-NSWidth(f)/2), floor(NSMidY(room)-NSHeight(f)/2));
        [w setFrame:f display:NO];
        [w.contentView layoutSubtreeIfNeeded];
        pixels = [view convertRectToBacking:view.bounds];
    }
    fprintf(stderr, "winmac_metal: display guard windowed %.0fx%.0f points, Metal view %.0fx%.0f backing pixels\n",
            NSWidth(w.frame), NSHeight(w.frame), NSWidth(pixels), NSHeight(pixels));
}

static void display_guard_feedback(u64 frame, int valid)
{
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static DisplayGuard guard;
    os_unfair_lock_lock(&lock);
    int notify = display_guard_note(&guard, frame, now_ns(), valid);
    uint64_t incident = guard.incident;
    os_unfair_lock_unlock(&lock);
    if (!notify) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        os_unfair_lock_lock(&lock);
        int current = guard.incident == incident;
        os_unfair_lock_unlock(&lock);
        if (!current) return;
        NSView *view = (__bridge NSView *)metal_view;
        NSWindow *w = [view isKindOfClass:NSView.class] ? view.window : nil;
        int visible = w.isVisible && (w.occlusionState & NSWindowOcclusionStateVisible);
        int allowed = display_guard_allowed(NSApp.isActive, w.isKeyWindow, visible, w.isOnActiveSpace,
            w.isMiniaturized, !!(w.styleMask & NSWindowStyleMaskFullScreen), w.inLiveResize);
        os_unfair_lock_lock(&lock);
        current = guard.incident == incident;
        if (!allowed) display_guard_defer(&guard, incident, now_ns());
        os_unfair_lock_unlock(&lock);
        if (!current) return;
        static uint64_t last_deferred;
        if (allowed || incident != last_deferred)
            fprintf(stderr, "winmac_metal: display guard zero presentedTime from %llu to %llu, active=%d key=%d visible=%d, %s\n",
                    (unsigned long long)incident, frame, NSApp.isActive, w.isKeyWindow, visible,
                    allowed ? "refreshing layout" : "leaving window alone");
        if (!allowed) last_deferred = incident;
        if (!allowed) return;
        [w.contentView setNeedsLayout:YES];
        [w.contentView layoutSubtreeIfNeeded];
        fit_layer_main();
        [view setNeedsDisplay:YES];
    });
}
#endif

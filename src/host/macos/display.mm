// Live host windows on macOS (Cocoa).
//
// Each guest window on screen gets a borderless NSWindow (the guest draws
// its own Aqua frame). Every flush hands the backing store to the window's
// layer as a CGImage: guest pixels are big-endian premultiplied ARGB words,
// which CoreGraphics takes as they are. The shadow is the one the guest asked
// for, drawn in a click-through child window below (the host's own shadow
// has a different shape and a rim 10.6 never had). Mouse and key events go
// back through the Display callbacks.
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>

#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "host/host.h"

namespace champagne::host {
class MacDisplay;
}

// The primary screen (the one with the menu bar): the guest display.
static NSScreen* primary_screen() { return NSScreen.screens.firstObject; }

// The host menu bar's strip across the top of the primary screen (24 points,
// more with a camera notch; 0 when the user auto-hides the menu bar).
static NSRect menu_strip() {
    NSRect f = primary_screen().frame, v = primary_screen().visibleFrame;
    CGFloat h = NSMaxY(f) - NSMaxY(v);
    return NSMakeRect(NSMinX(f), NSMaxY(f) - h, NSWidth(f), h);
}

// The guest display's area: the primary screen without the Dock. It reaches
// up into the menu bar strip so that the guest's 22-point menu bar lines up
// with the strip's bottom edge and guest windows start where host windows do.
static NSRect guest_area() {
    NSRect v = primary_screen().visibleFrame, strip = menu_strip();
    CGFloat top = NSMaxY(v) + std::min<CGFloat>(NSHeight(strip), 22);
    return NSMakeRect(NSMinX(v), NSMinY(v), NSWidth(v), top - NSMinY(v));
}

// Window levels above the host menu bar (24) and its status items (25): a
// filler hiding the host menu bar, and the guest's menu bar over it.
static const NSInteger kStripLevel = 26, kGuestMenuBarLevel = 27;

static champagne::host::MacDisplay* g_display = nullptr;

namespace champagne::host {

// The guest display is the host's primary screen without the Dock (see
// guest_area), the guest's (0, 0) at its top-left corner. While Champagne is
// the active host application, the guest's menu bar covers the host's (over a
// filler for the rest of the strip); switching to another host application
// hides it, like any window that hides on deactivation.
class MacDisplay final : public Display {
public:
    MacDisplay() {
        NSRect f = guest_area();
        width_ = int(f.size.width);
        height_ = int(f.size.height);
    }

    std::pair<int, int> size() const override { return {width_, height_}; }

    void update(uint32_t id, WindowUpdate u) override {
        std::lock_guard g(mutex_);
        auto& p = pending_[id];
        // a geometry-only update keeps a frame that is still pending, with its own size
        bool keep_frame = p.has_frame && !u.has_frame;
        WindowUpdate pending_frame;
        if (keep_frame) pending_frame = std::move(p);
        int restack = u.restack ? u.restack : (keep_frame ? pending_frame.restack : p.restack);
        p = std::move(u);
        p.restack = restack;
        if (keep_frame) {
            p.has_frame = true;
            p.frame = std::move(pending_frame.frame);
            p.rowbytes = pending_frame.rowbytes;
            p.frame_width = pending_frame.frame_width;
            p.frame_height = pending_frame.frame_height;
            p.frame_alpha = pending_frame.frame_alpha;
        }
        closed_.erase(id);
    }

    void close(uint32_t id) override {
        std::lock_guard g(mutex_);
        pending_.erase(id);
        closed_.insert(id);
    }

    int run(std::function<int()> work) override;

    void mouse(int etype, double gx, double gy, int clicks, uint32_t flags) {
        with_input([&](Input& in) { if (in.mouse) in.mouse(etype, gx, gy, clicks, flags); });
    }
    void key(int keycode, uint32_t ch, bool down, uint32_t flags) {
        with_input([&](Input& in) { if (in.key) in.key(keycode, ch, down, flags); });
    }
    void scroll(double gx, double gy, double dy, double dx, double py, double px, bool continuous) {
        with_input([&](Input& in) { if (in.scroll) in.scroll(gx, gy, dy, dx, py, px, continuous); });
    }

    void tick();
    std::pair<double, double> global_point();

private:
    std::mutex mutex_;
    std::map<uint32_t, WindowUpdate> pending_;
    std::set<uint32_t> closed_;
    struct HostWindow {
        NSWindow* win = nil;
        NSWindow* shadow = nil;          // the guest-requested shadow, below `win`
    };
    void update_shadow(HostWindow& h, const WindowUpdate& p);
    std::map<uint32_t, HostWindow> windows_;
    std::atomic<bool> done_{false};
    bool activated_ = false;
    int width_ = 0, height_ = 0;
    NSWindow* strip_ = nil;                 // hides the host menu bar under the guest's
    void update_strip();
};

}  // namespace champagne::host

using champagne::host::MacDisplay;

@interface ChampagneView : NSView
@end

@implementation ChampagneView
- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent*)e { return YES; }
- (BOOL)mouseDownCanMoveWindow { return NO; }
- (void)mouse:(int)etype event:(NSEvent*)e {
    if (!g_display) return;
    auto [gx, gy] = g_display->global_point();
    int clicks = (int)MAX(1, e.clickCount);
    uint32_t flags = 0x100 | ((uint32_t)e.modifierFlags & 0xFF0000);
    g_display->mouse(etype, gx, gy, clicks, flags);
}
- (void)mouseDown:(NSEvent*)e { [self mouse:1 event:e]; }
- (void)mouseUp:(NSEvent*)e { [self mouse:2 event:e]; }
- (void)mouseDragged:(NSEvent*)e { [self mouse:6 event:e]; }
- (void)mouseMoved:(NSEvent*)e { [self mouse:5 event:e]; }
- (void)mouseExited:(NSEvent*)e { [self mouse:5 event:e]; }   // the guest sees the pointer leave too
- (void)scrollWheel:(NSEvent*)e {
    if (!g_display) return;
    auto [gx, gy] = g_display->global_point();
    double py = e.hasPreciseScrollingDeltas ? e.scrollingDeltaY : e.deltaY * 10;
    double px = e.hasPreciseScrollingDeltas ? e.scrollingDeltaX : e.deltaX * 10;
    g_display->scroll(gx, gy, e.deltaY, e.deltaX, py, px, e.hasPreciseScrollingDeltas);
}
// Mouse movement arrives whether or not the window is key, so the guest's
// tracking areas (button rollovers, cursor rects) see it.
- (void)updateTrackingAreas {
    for (NSTrackingArea* a in self.trackingAreas) [self removeTrackingArea:a];
    [self addTrackingArea:[[NSTrackingArea alloc]
                              initWithRect:NSZeroRect
                                   options:NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                                           NSTrackingActiveAlways | NSTrackingInVisibleRect
                                     owner:self
                                  userInfo:nil]];
    [super updateTrackingAreas];
}
- (void)key:(BOOL)down event:(NSEvent*)e {
    if (!g_display) return;
    NSString* chars = e.charactersIgnoringModifiers;
    uint32_t c = chars.length ? [chars characterAtIndex:0] : 0;
    uint32_t flags = 0x100 | ((uint32_t)e.modifierFlags & 0xFF0000);
    g_display->key(e.keyCode, c, down, flags);
}
- (void)keyDown:(NSEvent*)e { [self key:YES event:e]; }
- (void)keyUp:(NSEvent*)e { [self key:NO event:e]; }
@end

@interface ChampagneWindow : NSWindow
@end

@implementation ChampagneWindow
- (BOOL)canBecomeKeyWindow { return YES; }
- (BOOL)canBecomeMainWindow { return YES; }
// guest windows go exactly where the guest puts them, the menu bar strip included
- (NSRect)constrainFrameRect:(NSRect)r toScreen:(NSScreen*)s { return r; }
@end

// Host-only decoration (shadows, the menu bar filler): never key, never moved.
@interface ChampagneShadowWindow : NSWindow
@end

@implementation ChampagneShadowWindow
- (BOOL)canBecomeKeyWindow { return NO; }
- (BOOL)canBecomeMainWindow { return NO; }
- (NSRect)constrainFrameRect:(NSRect)r toScreen:(NSScreen*)s { return r; }
@end

@interface ChampagneTicker : NSObject
@end

@implementation ChampagneTicker
- (void)tick:(NSTimer*)t {
    if (g_display) g_display->tick();
}
@end

namespace champagne::host {

namespace {

// Guest coordinates (top-left origin) to the host's (bottom-left), on the main screen.
NSRect host_rect(int x, int y, int w, int h) {
    NSRect f = guest_area();
    return NSMakeRect(f.origin.x + x, f.origin.y + f.size.height - y - h, w, h);
}

// How far a shadow reaches past the window: three standard deviations, plus the offset.
CGFloat shadow_margin(const WindowUpdate& p) {
    return std::ceil(3 * p.shadow_std + std::max(std::abs(p.shadow_dx), std::abs(p.shadow_dy)));
}

}  // namespace

std::pair<double, double> MacDisplay::global_point() {
    NSPoint m = NSEvent.mouseLocation;
    NSRect f = guest_area();
    return {m.x - f.origin.x, f.origin.y + f.size.height - m.y};
}

void MacDisplay::update_shadow(HostWindow& h, const WindowUpdate& p) {
    bool want = p.visible && p.shadow_std > 0 && p.shadow_density > 0;
    if (!want) {
        if (h.shadow && h.shadow.visible) {
            [h.win removeChildWindow:h.shadow];
            [h.shadow orderOut:nil];
        }
        return;
    }
    CGFloat m = shadow_margin(p);
    NSRect r = NSInsetRect(host_rect(p.x, p.y, p.width, p.height), -m, -m);
    if (!h.shadow) {
        h.shadow = [[ChampagneShadowWindow alloc] initWithContentRect:r
                                                            styleMask:NSWindowStyleMaskBorderless
                                                              backing:NSBackingStoreBuffered
                                                                defer:NO];
        h.shadow.opaque = NO;
        h.shadow.backgroundColor = NSColor.clearColor;
        h.shadow.hasShadow = NO;
        h.shadow.ignoresMouseEvents = YES;
        h.shadow.releasedWhenClosed = NO;
        NSView* view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, r.size.width, r.size.height)];
        CALayer* root = [CALayer layer];
        CALayer* caster = [CALayer layer];      // casts the shadow of the window's outline
        caster.shadowColor = CGColorGetConstantColor(kCGColorBlack);
        caster.actions = @{@"bounds" : [NSNull null], @"position" : [NSNull null], @"shadowPath" : [NSNull null],
                           @"shadowOpacity" : [NSNull null], @"shadowRadius" : [NSNull null],
                           @"shadowOffset" : [NSNull null]};
        [root addSublayer:caster];
        view.layer = root;
        view.wantsLayer = YES;
        h.shadow.contentView = view;
    }
    [h.shadow setFrame:r display:NO];
    h.shadow.level = h.win.level;
    h.shadow.hidesOnDeactivate = h.win.hidesOnDeactivate;
    h.shadow.alphaValue = p.alpha;
    CALayer* caster = h.shadow.contentView.layer.sublayers.firstObject;
    caster.frame = CGRectMake(m, m, p.width, p.height);   // an unflipped view: y up
    CGPathRef path = CGPathCreateWithRect(CGRectMake(0, 0, p.width, p.height), nullptr);
    caster.shadowPath = path;
    CGPathRelease(path);
    // CGS gives a Gaussian's standard deviation; Core Animation's radius is about the same measure
    caster.shadowRadius = p.shadow_std;
    caster.shadowOpacity = p.shadow_density;
    caster.shadowOffset = CGSizeMake(p.shadow_dx, -p.shadow_dy);
    if (!h.shadow.visible || h.shadow.parentWindow != h.win) {
        [h.shadow orderWindow:NSWindowBelow relativeTo:h.win.windowNumber];
        [h.win addChildWindow:h.shadow ordered:NSWindowBelow];   // keeps it below when `win` is raised
    }
}

// Over the host menu bar while a guest menu bar is on screen: black above
// the guest's menu bar (like the notch and the screen's edge), light grey
// behind it (the 10.6 menu bar is translucent; the host's menu titles must not
// show through, and black would darken it).
void MacDisplay::update_strip() {
    bool want = false;
    for (auto& [wid, h] : windows_)
        if (h.win.level == kGuestMenuBarLevel && h.win.visible) want = true;
    NSRect r = menu_strip();
    if (!want || NSHeight(r) <= 0) {
        if (strip_ && strip_.visible) [strip_ orderOut:nil];
        return;
    }
    if (!NSApp.active) return;              // AppKit hid it; it comes back on activation
    if (!strip_) {
        strip_ = [[ChampagneShadowWindow alloc] initWithContentRect:r
                                                    styleMask:NSWindowStyleMaskBorderless
                                                      backing:NSBackingStoreBuffered
                                                        defer:NO];
        strip_.backgroundColor = NSColor.blackColor;
        strip_.opaque = YES;
        NSView* view = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, NSWidth(r), NSHeight(r))];
        CALayer* root = [CALayer layer];
        root.backgroundColor = CGColorGetConstantColor(kCGColorBlack);
        CALayer* behind = [CALayer layer];      // under the guest menu bar
        behind.backgroundColor = CGColorCreateGenericGray(0.93, 1);
        behind.actions = @{@"bounds" : [NSNull null], @"position" : [NSNull null]};
        [root addSublayer:behind];
        view.layer = root;
        view.wantsLayer = YES;
        strip_.contentView = view;
        strip_.hasShadow = NO;
        strip_.movable = NO;
        strip_.level = kStripLevel;
        strip_.hidesOnDeactivate = YES;
        strip_.releasedWhenClosed = NO;
    }
    if (!NSEqualRects(strip_.frame, r)) [strip_ setFrame:r display:NO];
    CALayer* behind = strip_.contentView.layer.sublayers.firstObject;
    behind.frame = CGRectMake(0, 0, NSWidth(r), std::min<CGFloat>(NSHeight(r), 22));   // unflipped: the bottom 22 points
    if (!strip_.visible) [strip_ orderFront:nil];
}

void MacDisplay::tick() {
    std::map<uint32_t, WindowUpdate> pending;
    std::set<uint32_t> closed;
    {
        std::lock_guard g(mutex_);
        pending.swap(pending_);
        closed.swap(closed_);
    }
    for (uint32_t wid : closed) {
        auto it = windows_.find(wid);
        if (it == windows_.end()) continue;
        if (it->second.shadow) {
            [it->second.win removeChildWindow:it->second.shadow];
            [it->second.shadow orderOut:nil];
        }
        [it->second.win orderOut:nil];
        windows_.erase(it);
    }
    for (auto& [wid, p] : pending) {
        if (p.width <= 1 || p.height <= 1) continue;
        NSWindow* win = nil;
        auto it = windows_.find(wid);
        if (it != windows_.end()) {
            win = it->second.win;
        } else {
            if (!p.has_frame) continue;                 // nothing to show yet
            win = [[ChampagneWindow alloc] initWithContentRect:host_rect(p.x, p.y, p.width, p.height)
                                                     styleMask:NSWindowStyleMaskBorderless
                                                       backing:NSBackingStoreBuffered
                                                         defer:NO];
            ChampagneView* view = [[ChampagneView alloc] initWithFrame:NSMakeRect(0, 0, p.width, p.height)];
            // A layer-hosting view: the layer is ours, and AppKit never redraws
            // it (a layer-backed view is redisplayed on every resize step, which
            // blanked the content: the flashing). The last frame stays at its
            // own size in the top-left corner; area the guest hasn't drawn yet
            // stays empty instead of showing stretched pixels.
            CALayer* layer = [CALayer layer];
            // AppKit gives a flipped view's hosted layer flipped geometry, so
            // the visual top-left is "bottom left" in gravity terms.
            layer.contentsGravity = kCAGravityBottomLeft;
            layer.contentsScale = 1;                     // one guest pixel per point
            layer.actions = @{@"contents" : [NSNull null], @"bounds" : [NSNull null],
                              @"position" : [NSNull null], @"frame" : [NSNull null]};
            view.layer = layer;
            view.wantsLayer = YES;
            win.contentView = view;
            win.acceptsMouseMovedEvents = YES;
            win.hasShadow = NO;                          // the guest's own shadow is drawn below
            win.opaque = NO;
            win.backgroundColor = NSColor.clearColor;     // undrawn area is empty, not white
            // Only the guest moves its windows (through the WindowServer's drag
            // regions); the host must never drag one by its background.
            win.movable = NO;
            win.releasedWhenClosed = NO;
            windows_[wid].win = win;
        }
        // geometry and pixels change together, without implicit animations
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        [win setFrame:host_rect(p.x, p.y, p.width, p.height) display:NO];
        // menus and floating panels float; the guest menu bar hides with the app
        // menus and floating panels float; the guest menu bar goes over the host's
        win.level = p.level == 24 ? kGuestMenuBarLevel : (p.level < 24 || p.level >= 100) ? p.level : 3;
        win.hidesOnDeactivate = p.level >= 3;
        win.alphaValue = p.alpha;
        if (p.has_frame && !p.frame.empty() && p.frame_width > 0 && p.frame_height > 0 &&
            p.frame.size() >= size_t(p.rowbytes) * size_t(p.frame_height)) {
            CFDataRef data = CFDataCreate(nullptr, p.frame.data(), CFIndex(p.frame.size()));
            CGDataProviderRef provider = CGDataProviderCreateWithCFData(data);
            CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
            CGImageRef img = CGImageCreate(size_t(p.frame_width), size_t(p.frame_height), 8, 32, p.rowbytes, cs,
                                           CGBitmapInfo(p.frame_alpha ? kCGImageAlphaPremultipliedFirst : kCGImageAlphaNoneSkipFirst) |
                                               CGBitmapInfo(kCGBitmapByteOrder32Big), provider, nullptr,
                                           false, kCGRenderingIntentDefault);
            win.contentView.layer.contents = (__bridge id)img;
            CGImageRelease(img);
            CGColorSpaceRelease(cs);
            CGDataProviderRelease(provider);
            CFRelease(data);
        }
        [CATransaction commit];
        HostWindow& h = windows_[wid];
        if (p.visible && !win.visible) {
            if (!activated_) {
                // like any launched app, come to the front with the first window
                activated_ = true;
                [NSApp activateIgnoringOtherApps:YES];
            }
            [win orderFront:nil];
        } else if (!p.visible && win.visible) {
            update_shadow(h, p);
            [win orderOut:nil];
        }
        if (p.visible && p.restack > 0) [win orderFront:nil];
        else if (p.visible && p.restack < 0) [win orderBack:nil];
        if (p.visible) {
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            update_shadow(h, p);
            [CATransaction commit];
        }
    }
    update_strip();
    if (done_) {
        [NSApp stop:nil];
        NSEvent* e = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0
                                       timestamp:0 windowNumber:0 context:nil subtype:0 data1:0 data2:0];
        [NSApp postEvent:e atStart:YES];
    }
}

int MacDisplay::run(std::function<int()> work) {
    @autoreleasepool {
        g_display = this;
        NSApplication* app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        std::atomic<int> code{0};
        std::thread worker([&] {
            code = work();
            done_ = true;
        });
        ChampagneTicker* ticker = [ChampagneTicker new];
        [NSTimer scheduledTimerWithTimeInterval:1.0 / 60 target:ticker selector:@selector(tick:) userInfo:nil repeats:YES];
        [app activateIgnoringOtherApps:YES];
        [app run];
        worker.join();
        g_display = nullptr;
        return code;
    }
}

std::unique_ptr<Display> create_display(const DisplayOptions&) { return std::make_unique<MacDisplay>(); }

}  // namespace champagne::host

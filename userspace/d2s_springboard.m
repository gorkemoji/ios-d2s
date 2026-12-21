// SPDX-License-Identifier: BSD-2-Clause
// d2s-springboard: SpringBoard enhancements for Galaxy Note 10+ (iPhone10,3 / iOS 16.7.16)
//   - Wallpaper placeholder behind/over PosterBoard black remote views (b2l-springboard.m)
//   - Drop arm64e capability check on CCSModuleMetadata so Control Center loads all modules
//   - Raise SpringBoard animation frame-rate caps (<60 -> 60 fps, Jesvi-iOS inject_sb.c)
//   - Plain vibrancy mode when software CoreAnimation is active (BSUIVibrancyEffectViewDisabled)
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <math.h>
#include <dlfcn.h>
#include <mach-o/getsect.h>
#include <errno.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define B2L_FORCE_WALLPAPER 0
static const NSInteger kB2LTag = 0x42324c42;
static unsigned rounds;
static FILE *b2l_logfile;

static void b2l_log(NSString *s)
{
    if (!b2l_logfile) b2l_logfile = fopen("/private/var/mobile/Library/Logs/b2l-springboard.log", "a");
    if (b2l_logfile) { fprintf(b2l_logfile, "%s\n", s.UTF8String); fflush(b2l_logfile); }
}

static BOOL wants_placeholder(UIWindow *w)
{
    NSString *n = NSStringFromClass([w class]);
    NSString *r = w.rootViewController ? NSStringFromClass([w.rootViewController class]) : @"";
    return [n rangeOfString:@"Wallpaper" options:NSCaseInsensitiveSearch].location != NSNotFound ||
           [r rangeOfString:@"Wallpaper" options:NSCaseInsensitiveSearch].location != NSNotFound;
}

static UIImage *b2l_owner_wallpaper(void)
{
    Dl_info info;
    unsigned long size = 0;
    if (!dladdr((const void *)&b2l_owner_wallpaper, &info) || !info.dli_fbase) return nil;
    uint8_t *data = getsectiondata((const struct mach_header_64 *)info.dli_fbase, "__DATA", "__b2l_wall", &size);
    if (!data || size < 1024) return nil;
    UIImage *jpeg = [UIImage imageWithData:[NSData dataWithBytesNoCopy:data length:size freeWhenDone:NO]];
    UIImage *img = nil;
    if (jpeg) {
        CGSize screen = UIScreen.mainScreen.bounds.size;
        UIGraphicsImageRendererFormat *f = [UIGraphicsImageRendererFormat preferredFormat];
        f.opaque = YES;
        f.preferredRange = UIGraphicsImageRendererFormatRangeStandard;
        UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:screen format:f];
        img = [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
            (void)ctx;
            CGSize js = jpeg.size;
            CGFloat k = MAX(screen.width / js.width, screen.height / js.height);
            CGSize d = CGSizeMake(js.width * k, js.height * k);
            [jpeg drawInRect:CGRectMake((screen.width - d.width) / 2, (screen.height - d.height) / 2, d.width, d.height)];
        }];
    }
    return img;
}

static UIImage *b2l_wallpaper(CGSize size)
{
    static UIImage *img;
    if (img) return img;
    img = b2l_owner_wallpaper();
    if (img) return img;
    if (size.width < 1 || size.height < 1) size = UIScreen.mainScreen.bounds.size;
    UIGraphicsImageRendererFormat *f = [UIGraphicsImageRendererFormat preferredFormat];
    f.opaque = YES;
    f.preferredRange = UIGraphicsImageRendererFormatRangeStandard;
    UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:size format:f];
    img = [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
        CGContextRef c = ctx.CGContext;
        CGFloat W = size.width, H = size.height;
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGFloat comps[] = { 0.13, 0.05, 0.32, 1,   0.04, 0.30, 0.50, 1,   0.93, 0.42, 0.22, 1 };
        CGFloat locs[] = { 0, 0.55, 1 };
        CGGradientRef g = CGGradientCreateWithColorComponents(cs, comps, locs, 3);
        CGContextDrawLinearGradient(c, g, CGPointMake(0, 0), CGPointMake(W, H), 0);
        CGGradientRelease(g);
        const CGFloat blobs[][6] = {
            { 0.18, 0.12, 0.55, 1.00, 0.22, 0.55 }, { 0.88, 0.30, 0.45, 0.15, 0.90, 0.70 },
            { 0.25, 0.62, 0.55, 0.55, 0.30, 1.00 }, { 0.80, 0.86, 0.50, 1.00, 0.80, 0.20 },
            { 0.55, 0.42, 0.30, 0.20, 0.55, 1.00 },
        };
        for (unsigned i = 0; i < sizeof(blobs) / sizeof(blobs[0]); i++) {
            CGFloat bc[] = { blobs[i][3], blobs[i][4], blobs[i][5], 0.80, blobs[i][3], blobs[i][4], blobs[i][5], 0.0 };
            CGFloat bl[] = { 0, 1 };
            CGGradientRef rg = CGGradientCreateWithColorComponents(cs, bc, bl, 2);
            CGPoint p = CGPointMake(blobs[i][0] * W, blobs[i][1] * H);
            CGContextDrawRadialGradient(c, rg, p, 0, p, blobs[i][2] * W, 0);
            CGGradientRelease(rg);
        }
        CGColorSpaceRelease(cs);
    }];
    return img;
}

static void give_placeholder(UIWindow *w, BOOL on_top)
{
    UIView *v = [w viewWithTag:kB2LTag];
    if (v) {
        if (on_top && w.subviews.lastObject != v) [w bringSubviewToFront:v];
        return;
    }
    UIImageView *iv = [[UIImageView alloc] initWithFrame:w.bounds];
    iv.image = b2l_wallpaper(UIScreen.mainScreen.bounds.size);
    iv.contentMode = UIViewContentModeScaleAspectFill;
    iv.clipsToBounds = YES;
    v = iv;
    v.tag = kB2LTag;
    v.userInteractionEnabled = NO;
    v.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    v.backgroundColor = [UIColor colorWithRed:0.07 green:0.30 blue:0.78 alpha:1.0];
    if (on_top) [w addSubview:v]; else [w insertSubview:v atIndex:0];
}

static NSArray *all_windows(void)
{
    SEL s = NSSelectorFromString(@"allWindowsIncludingInternalWindows:onlyVisibleWindows:");
    if ([UIWindow respondsToSelector:s]) {
        NSArray *(*f)(id, SEL, BOOL, BOOL) = (void *)objc_msgSend;
        return f([UIWindow class], s, YES, NO);
    }
    return @[];
}

static void d2s_log_bt_state(NSString *tag)
{
    dlopen("/System/Library/PrivateFrameworks/BluetoothManager.framework/BluetoothManager", RTLD_NOW);
    Class btCls = objc_getClass("BluetoothManager");
    SEL shSel = @selector(sharedInstance);
    id bt = (btCls && [btCls respondsToSelector:shSel])
        ? ((id (*)(id, SEL))objc_msgSend)((id)btCls, shSel)
        : nil;
    if (bt) {
        BOOL avail = [bt respondsToSelector:NSSelectorFromString(@"available")]
            ? ((BOOL (*)(id, SEL))objc_msgSend)(bt, NSSelectorFromString(@"available")) : NO;
        BOOL enabled = [bt respondsToSelector:NSSelectorFromString(@"enabled")]
            ? ((BOOL (*)(id, SEL))objc_msgSend)(bt, NSSelectorFromString(@"enabled")) : NO;
        BOOL powered = [bt respondsToSelector:NSSelectorFromString(@"powered")]
            ? ((BOOL (*)(id, SEL))objc_msgSend)(bt, NSSelectorFromString(@"powered")) : NO;
        BOOL connected = [bt respondsToSelector:NSSelectorFromString(@"connected")]
            ? ((BOOL (*)(id, SEL))objc_msgSend)(bt, NSSelectorFromString(@"connected")) : NO;
        int pstate = [bt respondsToSelector:NSSelectorFromString(@"powerState")]
            ? ((int (*)(id, SEL))objc_msgSend)(bt, NSSelectorFromString(@"powerState")) : -1;
        int scan = [bt respondsToSelector:NSSelectorFromString(@"isDeviceScanningEnabled")]
            ? (((BOOL (*)(id, SEL))objc_msgSend)(bt, NSSelectorFromString(@"isDeviceScanningEnabled")) ? 1 : 0) : -1;
        int pair = [bt respondsToSelector:NSSelectorFromString(@"devicePairingEnabled")]
            ? (((BOOL (*)(id, SEL))objc_msgSend)(bt, NSSelectorFromString(@"devicePairingEnabled")) ? 1 : 0) : -1;
        b2l_log([NSString stringWithFormat:@"BluetoothManager[%@]: avail=%d enabled=%d powered=%d connected=%d powerState=%d scan=%d pair=%d",
                 tag, avail, enabled, powered, connected, pstate, scan, pair]);
    } else {
        b2l_log([NSString stringWithFormat:@"BluetoothManager[%@]: unavailable (cls=%@)", tag, btCls ? @"yes" : @"no"]);
    }
}

static void look(void)
{
    rounds++;
    if (rounds == 1) {
        d2s_log_bt_state(@"round 1");
    } else if (rounds == 10) {
        d2s_log_bt_state(@"round 10");
    }
    NSArray *ws = all_windows();
    if (rounds == 1 || rounds == 10 || rounds == 60) {
        NSMutableString *m = [NSMutableString stringWithFormat:@"round %u: %lu windows:", rounds, (unsigned long)ws.count];
        for (UIWindow *w in ws) [m appendFormat:@" %@/%@", NSStringFromClass([w class]), NSStringFromClass([w.rootViewController class])];
        b2l_log(m);
    }
    for (UIWindow *w in ws) {
        if (!B2L_FORCE_WALLPAPER) break;
        if (wants_placeholder(w)) give_placeholder(w, YES);
        else if ([NSStringFromClass([w class]) isEqualToString:@"SBHomeScreenWindow"]) give_placeholder(w, NO);
    }
    double next = rounds < 120 ? 1.0 : 10.0;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(next * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ look(); });
}

/* Drop arm64e and camera-flash capability checks on CCSModuleMetadata */
static NSSet *(*caps_was)(id, SEL);
static NSSet *caps_without_arm64e(id self, SEL cmd)
{
    NSSet *s = caps_was(self, cmd);
    if (![s containsObject:@"arm64e"] && ![s containsObject:@"camera-flash"]) return s;
    NSMutableSet *m = [s mutableCopy];
    [m removeObject:@"arm64e"];
    [m removeObject:@"camera-flash"];
    return m;
}
static void hook_module_caps(void)
{
    static BOOL done;
    if (done) return;
    Class c = objc_getClass("CCSModuleMetadata");
    Method meth = c ? class_getInstanceMethod(c, NSSelectorFromString(@"requiredDeviceCapabilities")) : NULL;
    if (!meth) return;
    caps_was = (NSSet *(*)(id, SEL))method_setImplementation(meth, (IMP)caps_without_arm64e);
    done = YES;
    b2l_log(@"CCSModuleMetadata requiredDeviceCapabilities: arm64e & camera-flash dropped");
}

/* Safe AVFlashlight + SBUIFlashlightController hooks -> kern.d2s_torch */
static float g_d2s_av_lvl = 0.0f;

static void d2s_torch_write(const char *s)
{
    int rc = sysctlbyname("kern.d2s_torch", NULL, NULL, (void *)s, strlen(s));
    if (rc != 0) {
        int err = errno;
        NSString *cmdStr = [NSString stringWithUTF8String:s];
        dispatch_async(dispatch_get_main_queue(), ^{
            b2l_log([NSString stringWithFormat:@"d2s_torch(%@) failed errno=%d", cmdStr, err]);
        });
    }
}

static void d2s_set_torch_level(int lvl)
{
    if (lvl <= 0) {
        d2s_torch_write("0");
        return;
    }
    if (lvl > 4) lvl = 4;
    static const char *const kReg[4] = {
        "reg=0x14 val=0x33", "reg=0x14 val=0x66", "reg=0x14 val=0x99", "reg=0x14 val=0xcc"
    };
    d2s_torch_write(kReg[lvl - 1]);
    d2s_torch_write("1");
}

static int d2s_step_from_float(float lvl)
{
    if (lvl <= 0.0f) return 0;
    int step = (int)lroundf(lvl * 4.0f);
    if (step < 1) step = 1;
    if (step > 4) step = 4;
    return step;
}

static BOOL d2s_cls_has_flash(id self, SEL cmd) { (void)self; (void)cmd; return YES; }

static id d2s_av_init(id self, SEL cmd)
{
    (void)cmd;
    struct objc_super sup = { self, [NSObject class] };
    return ((id (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(init));
}
static void d2s_av_dealloc(id self, SEL cmd)
{
    (void)cmd;
    struct objc_super sup = { self, [NSObject class] };
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, sel_registerName("dealloc"));
}
static BOOL d2s_av_bool_yes(id self, SEL cmd) { (void)self; (void)cmd; return YES; }
static BOOL d2s_av_bool_no(id self, SEL cmd) { (void)self; (void)cmd; return NO; }
static float d2s_av_level(id self, SEL cmd) { (void)self; (void)cmd; return g_d2s_av_lvl; }
static BOOL d2s_av_set_level(id self, SEL cmd, float lvl, NSError *__autoreleasing *err)
{
    (void)self; (void)cmd;
    g_d2s_av_lvl = lvl;
    if (err) *err = nil;
    d2s_set_torch_level(d2s_step_from_float(lvl));
    return YES;
}
static void d2s_av_turn_off(id self, SEL cmd)
{
    (void)self; (void)cmd;
    g_d2s_av_lvl = 0.0f;
    d2s_set_torch_level(0);
}
static BOOL d2s_av_turn_on(id self, SEL cmd, NSError *__autoreleasing *err)
{
    (void)self; (void)cmd;
    if (g_d2s_av_lvl <= 0.0f) g_d2s_av_lvl = 1.0f;
    if (err) *err = nil;
    d2s_set_torch_level(d2s_step_from_float(g_d2s_av_lvl));
    return YES;
}
static BOOL d2s_av_noop_bool(id self, SEL cmd) { (void)self; (void)cmd; return YES; }
static void d2s_av_noop_void(id self, SEL cmd) { (void)self; (void)cmd; }

static BOOL d2s_sb_has_flash(id self, SEL cmd) { (void)self; (void)cmd; return YES; }
static BOOL d2s_sb_is_avail(id self, SEL cmd) { (void)self; (void)cmd; return YES; }
static BOOL d2s_sb_is_overheated(id self, SEL cmd) { (void)self; (void)cmd; return NO; }

static void hook_flashlight(void)
{
    static BOOL done_av, done_sb;
    if (!done_av) {
        Class c = objc_getClass("AVFlashlight");
        if (c) {
            Class meta = object_getClass((id)c);
            Method m;
            if (meta && (m = class_getClassMethod(c, NSSelectorFromString(@"hasFlashlight"))))
                method_setImplementation(m, (IMP)d2s_cls_has_flash);
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"init"))))
                method_setImplementation(m, (IMP)d2s_av_init);
            if ((m = class_getInstanceMethod(c, sel_registerName("dealloc"))))
                method_setImplementation(m, (IMP)d2s_av_dealloc);
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"hasFlashlight"))))
                method_setImplementation(m, (IMP)d2s_av_bool_yes);
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"isAvailable"))))
                method_setImplementation(m, (IMP)d2s_av_bool_yes);
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"isOverheated"))))
                method_setImplementation(m, (IMP)d2s_av_bool_no);
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"flashlightLevel"))))
                method_setImplementation(m, (IMP)d2s_av_level);
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"setFlashlightLevel:withError:"))))
                method_setImplementation(m, (IMP)d2s_av_set_level);
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"turnPowerOnWithError:"))))
                method_setImplementation(m, (IMP)d2s_av_turn_on);
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"turnPowerOff"))))
                method_setImplementation(m, (IMP)d2s_av_turn_off);
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"_setupFlashlight"))))
                method_setImplementation(m, (IMP)d2s_av_noop_bool);
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"_teardownFlashlight"))))
                method_setImplementation(m, (IMP)d2s_av_noop_void);
            done_av = YES;
            b2l_log(@"AVFlashlight (cls+init+dealloc+on/off+4-step-level) hooked -> kern.d2s_torch");
        }
    }
    if (!done_sb) {
        Class c = objc_getClass("SBUIFlashlightController");
        if (c) {
            Method m;
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"hasFlashlight"))))
                method_setImplementation(m, (IMP)d2s_sb_has_flash);
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"isAvailable"))))
                method_setImplementation(m, (IMP)d2s_sb_is_avail);
            if ((m = class_getInstanceMethod(c, NSSelectorFromString(@"isOverheated"))))
                method_setImplementation(m, (IMP)d2s_sb_is_overheated);
            done_sb = YES;
            b2l_log(@"SBUIFlashlightController availability hooked (native KVO/level preserved)");
        }
    }
}

/* Standalone Power-Off / Restart overlay triggered by kern.d2s_power_chord */
static dispatch_source_t g_chord_timer;
static uint32_t g_chord_last;
static UIWindow *g_power_window;

static void d2s_trigger_power_action(const char *action)
{
    int rc = sysctlbyname("kern.d2s_power_action", NULL, NULL, (void *)action, strlen(action));
    if (rc != 0) {
        b2l_log([NSString stringWithFormat:@"kern.d2s_power_action(%s) failed errno=%d", action, errno]);
    } else {
        b2l_log([NSString stringWithFormat:@"kern.d2s_power_action(%s) dispatched", action]);
    }
}

static UIImage *d2s_power_glyph_image(CGFloat size, UIColor *color)
{
    UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(size, size)];
    return [r imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
        CGContextRef c = ctx.CGContext;
        CGContextSetStrokeColorWithColor(c, color.CGColor);
        CGContextSetLineWidth(c, 2.8);
        CGContextSetLineCap(c, kCGLineCapRound);
        CGFloat cx = size * 0.5, cy = size * 0.54, rad = size * 0.32;
        CGFloat gap = (CGFloat)(M_PI * 0.22);
        CGContextAddArc(c, cx, cy, rad, -(CGFloat)M_PI_2 + gap, (CGFloat)(1.5 * M_PI) - gap, 0);
        CGContextStrokePath(c);
        CGContextMoveToPoint(c, cx, cy - rad * 1.15);
        CGContextAddLineToPoint(c, cx, cy - rad * 0.15);
        CGContextStrokePath(c);
    }];
}

@interface D2SPowerMenuController : UIViewController
@property (nonatomic, strong) UIVisualEffectView *blurView;
@property (nonatomic, strong) UIView *trackView;
@property (nonatomic, strong) UILabel *slideLabel;
@property (nonatomic, strong) UIView *thumbView;
@property (nonatomic, strong) UIButton *restartBtn;
@property (nonatomic, strong) UIButton *cancelBtn;
@property (nonatomic, strong) UILabel *cancelLabel;
@property (nonatomic, assign) CGFloat panStartX;
@end

@implementation D2SPowerMenuController
- (void)viewDidLoad
{
    [super viewDidLoad];
    self.view.backgroundColor = [UIColor clearColor];

    UIBlurEffect *blur = [UIBlurEffect effectWithStyle:UIBlurEffectStyleSystemUltraThinMaterialDark];
    self.blurView = [[UIVisualEffectView alloc] initWithEffect:blur];
    self.blurView.frame = self.view.bounds;
    self.blurView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    [self.view addSubview:self.blurView];
    UITapGestureRecognizer *bgTap = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(dismissMenu)];
    [self.blurView addGestureRecognizer:bgTap];

    self.trackView = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 268, 62)];
    self.trackView.backgroundColor = [UIColor colorWithWhite:0.15 alpha:0.68];
    self.trackView.layer.cornerRadius = 31;
    self.trackView.clipsToBounds = YES;
    [self.view addSubview:self.trackView];

    self.slideLabel = [[UILabel alloc] initWithFrame:CGRectMake(62, 0, 198, 62)];
    self.slideLabel.text = @"slide to power off";
    self.slideLabel.textColor = [UIColor colorWithWhite:1.0 alpha:0.92];
    self.slideLabel.font = [UIFont systemFontOfSize:17 weight:UIFontWeightMedium];
    self.slideLabel.textAlignment = NSTextAlignmentCenter;
    [self.trackView addSubview:self.slideLabel];

    self.thumbView = [[UIView alloc] initWithFrame:CGRectMake(4, 4, 54, 54)];
    self.thumbView.backgroundColor = [UIColor whiteColor];
    self.thumbView.layer.cornerRadius = 27;
    UIImageView *glyph = [[UIImageView alloc] initWithFrame:CGRectMake(13, 13, 28, 28)];
    glyph.image = d2s_power_glyph_image(28.0, [UIColor systemRedColor]);
    [self.thumbView addSubview:glyph];
    [self.trackView addSubview:self.thumbView];

    UIPanGestureRecognizer *pan = [[UIPanGestureRecognizer alloc] initWithTarget:self action:@selector(handleSlide:)];
    [self.thumbView addGestureRecognizer:pan];

    self.restartBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    self.restartBtn.frame = CGRectMake(0, 0, 220, 48);
    self.restartBtn.backgroundColor = [UIColor colorWithRed:0.18 green:0.45 blue:0.85 alpha:0.82];
    self.restartBtn.layer.cornerRadius = 24;
    [self.restartBtn setTitle:@"Restart" forState:UIControlStateNormal];
    [self.restartBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    self.restartBtn.titleLabel.font = [UIFont systemFontOfSize:16 weight:UIFontWeightSemibold];
    [self.restartBtn addTarget:self action:@selector(handleRestart) forControlEvents:UIControlEventTouchUpInside];
    [self.view addSubview:self.restartBtn];

    self.cancelBtn = [UIButton buttonWithType:UIButtonTypeSystem];
    self.cancelBtn.frame = CGRectMake(0, 0, 56, 56);
    self.cancelBtn.backgroundColor = [UIColor colorWithWhite:0.95 alpha:0.22];
    self.cancelBtn.layer.cornerRadius = 28;
    [self.cancelBtn setTitle:@"✕" forState:UIControlStateNormal];
    [self.cancelBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
    self.cancelBtn.titleLabel.font = [UIFont systemFontOfSize:22 weight:UIFontWeightRegular];
    [self.cancelBtn addTarget:self action:@selector(dismissMenu) forControlEvents:UIControlEventTouchUpInside];
    [self.view addSubview:self.cancelBtn];

    self.cancelLabel = [[UILabel alloc] initWithFrame:CGRectMake(0, 0, 120, 20)];
    self.cancelLabel.text = @"Cancel";
    self.cancelLabel.textColor = [UIColor colorWithWhite:1.0 alpha:0.85];
    self.cancelLabel.font = [UIFont systemFontOfSize:13 weight:UIFontWeightRegular];
    self.cancelLabel.textAlignment = NSTextAlignmentCenter;
    [self.view addSubview:self.cancelLabel];
}

- (void)viewDidLayoutSubviews
{
    [super viewDidLayoutSubviews];
    CGSize sz = self.view.bounds.size;
    CGFloat safeTop = self.view.safeAreaInsets.top;
    CGFloat safeBot = self.view.safeAreaInsets.bottom;
    self.trackView.center = CGPointMake(sz.width * 0.5, MAX(safeTop + 76, 118));
    self.restartBtn.center = CGPointMake(sz.width * 0.5, CGRectGetMaxY(self.trackView.frame) + 42);
    self.cancelLabel.center = CGPointMake(sz.width * 0.5, sz.height - MAX(safeBot, 20) - 24);
    self.cancelBtn.center = CGPointMake(sz.width * 0.5, CGRectGetMinY(self.cancelLabel.frame) - 36);
}

- (void)handleSlide:(UIPanGestureRecognizer *)pan
{
    CGFloat maxX = self.trackView.bounds.size.width - 58.0;
    if (pan.state == UIGestureRecognizerStateBegan) {
        self.panStartX = self.thumbView.frame.origin.x;
    } else if (pan.state == UIGestureRecognizerStateChanged) {
        CGFloat tx = [pan translationInView:self.trackView].x;
        CGFloat x = MIN(MAX(4.0, self.panStartX + tx), maxX);
        CGRect f = self.thumbView.frame;
        f.origin.x = x;
        self.thumbView.frame = f;
        CGFloat progress = (maxX > 4.0) ? ((x - 4.0) / (maxX - 4.0)) : 0.0;
        self.slideLabel.alpha = MAX(0.0, 1.0 - progress * 1.15);
    } else if (pan.state == UIGestureRecognizerStateEnded || pan.state == UIGestureRecognizerStateCancelled) {
        CGFloat x = self.thumbView.frame.origin.x;
        CGFloat threshold = 4.0 + (maxX - 4.0) * 0.75;
        if (pan.state == UIGestureRecognizerStateEnded && x >= threshold) {
            self.view.userInteractionEnabled = NO;
            self.slideLabel.text = @"Shutting down...";
            self.slideLabel.alpha = 1.0;
            [UIView animateWithDuration:0.15 animations:^{
                CGRect f = self.thumbView.frame;
                f.origin.x = maxX;
                self.thumbView.frame = f;
            }];
            d2s_trigger_power_action("poweroff");
        } else {
            [UIView animateWithDuration:0.25 animations:^{
                CGRect f = self.thumbView.frame;
                f.origin.x = 4.0;
                self.thumbView.frame = f;
                self.slideLabel.alpha = 1.0;
            }];
        }
    }
}

- (void)handleRestart
{
    self.view.userInteractionEnabled = NO;
    [self.restartBtn setTitle:@"Restarting..." forState:UIControlStateNormal];
    d2s_trigger_power_action("reboot");
}

- (void)dismissMenu
{
    UIWindow *w = g_power_window;
    if (!w) return;
    b2l_log(@"power menu dismissed");
    self.view.userInteractionEnabled = NO;
    [UIView animateWithDuration:0.18 animations:^{
        w.alpha = 0.0;
    } completion:^(BOOL finished) {
        (void)finished;
        w.hidden = YES;
        w.rootViewController = nil;
        if (g_power_window == w) {
            g_power_window = nil;
        }
    }];
}
@end

static void d2s_show_power_menu(void)
{
    if (g_power_window && !g_power_window.hidden) {
        b2l_log(@"power menu already visible");
        return;
    }
    UIWindowScene *activeScene = nil;
    UIWindowScene *anyScene = nil;
    for (UIScene *s in UIApplication.sharedApplication.connectedScenes) {
        if ([s isKindOfClass:[UIWindowScene class]]) {
            UIWindowScene *ws = (UIWindowScene *)s;
            if (!anyScene) anyScene = ws;
            if (ws.activationState == UISceneActivationStateForegroundActive) {
                activeScene = ws;
                break;
            }
        }
    }
    UIWindowScene *scene = activeScene ?: anyScene;
    UIWindow *w = scene
        ? [[UIWindow alloc] initWithWindowScene:scene]
        : [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    w.frame = UIScreen.mainScreen.bounds;
    w.windowLevel = UIWindowLevelAlert + 100;
    w.backgroundColor = [UIColor clearColor];
    w.rootViewController = [D2SPowerMenuController new];
    w.alpha = 0.0;
    g_power_window = w;
    [w makeKeyAndVisible];
    [UIView animateWithDuration:0.18 animations:^{
        w.alpha = 1.0;
    }];
    b2l_log(@"presented standalone power menu");
}

static void start_power_chord_watcher(void)
{
    size_t sz = sizeof(g_chord_last);
    if (sysctlbyname("kern.d2s_power_chord", &g_chord_last, &sz, NULL, 0) != 0) {
        g_chord_last = 0;
    }
    dispatch_queue_t q = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0);
    g_chord_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, q);
    if (!g_chord_timer) return;
    dispatch_source_set_timer(g_chord_timer,
        dispatch_time(DISPATCH_TIME_NOW, (int64_t)(200 * NSEC_PER_MSEC)),
        200 * NSEC_PER_MSEC, 50 * NSEC_PER_MSEC);
    dispatch_source_set_event_handler(g_chord_timer, ^{
        uint32_t cur = 0;
        size_t csz = sizeof(cur);
        if (sysctlbyname("kern.d2s_power_chord", &cur, &csz, NULL, 0) != 0 || cur == g_chord_last) return;
        g_chord_last = cur;
        dispatch_async(dispatch_get_main_queue(), ^{
            b2l_log([NSString stringWithFormat:@"power+vol chord #%u detected", cur]);
            d2s_show_power_menu();
        });
    });
    dispatch_resume(g_chord_timer);
    b2l_log(@"power_chord_watcher active");
}

/* Raise SpringBoard 20-30 fps caps to 60 fps (Jesvi-iOS sb_fps_hooks) */
#define SB_FPS_FLOOR 60.0f
typedef struct { float minimum, maximum, preferred; } sb_frame_rate_range;
static void (*orig_fluid_set_range)(id, SEL, sb_frame_rate_range, unsigned);
static void (*orig_anim_set_range)(id, SEL, sb_frame_rate_range, unsigned);
static sb_frame_rate_range sb_fps_raise(sb_frame_rate_range r)
{
    if (r.maximum > 0.0f && r.maximum < SB_FPS_FLOOR) {
        r.maximum = SB_FPS_FLOOR;
        r.preferred = SB_FPS_FLOOR;
    }
    return r;
}
static void d2s_fluid_set_range(id self, SEL cmd, sb_frame_rate_range r, unsigned reason)
{
    orig_fluid_set_range(self, cmd, sb_fps_raise(r), reason);
}
static void d2s_anim_set_range(id self, SEL cmd, sb_frame_rate_range r, unsigned reason)
{
    orig_anim_set_range(self, cmd, sb_fps_raise(r), reason);
}
static void hook_sb_fps(void)
{
    static BOOL done_f, done_a;
    if (!done_f) {
        Class c = objc_getClass("SBFFluidBehaviorSettings");
        Method m = c ? class_getInstanceMethod(c, NSSelectorFromString(@"setFrameRateRange:highFrameRateReason:")) : NULL;
        if (m) { orig_fluid_set_range = (void *)method_setImplementation(m, (IMP)d2s_fluid_set_range); done_f = YES; }
    }
    if (!done_a) {
        Class c = objc_getClass("SBFAnimationSettings");
        Method m = c ? class_getInstanceMethod(c, NSSelectorFromString(@"setFrameRateRange:highFrameRateReason:")) : NULL;
        if (m) { orig_anim_set_range = (void *)method_setImplementation(m, (IMP)d2s_anim_set_range); done_a = YES; }
    }
}

static void apply_plain_vibrancy_if_needed(void)
{
    BOOL want_plain = NO;
    if (access("/var/tmp/d2s_no_bb_metal", F_OK) == 0 || access("/var/tmp/d2s_plain_vibrancy", F_OK) == 0) {
        want_plain = YES;
    } else {
        char args[1024] = "";
        size_t len = sizeof(args) - 1;
        if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && strstr(args, "b2l_metal_ui=0") != NULL) {
            want_plain = YES;
        }
    }
    if (want_plain) {
        CFPreferencesSetAppValue(CFSTR("BSUIVibrancyEffectViewDisabled"), kCFBooleanTrue, kCFPreferencesCurrentApplication);
        b2l_log(@"BSUIVibrancyEffectViewDisabled=true (CPU vibrancy fix)");
    } else {
        CFPreferencesSetAppValue(CFSTR("BSUIVibrancyEffectViewDisabled"), NULL, kCFPreferencesCurrentApplication);
    }
}

static void image_added(const struct mach_header *mh, intptr_t slide)
{
    (void)mh; (void)slide;
    hook_module_caps();
    hook_sb_fps();
    hook_flashlight();
}

__attribute__((constructor)) static void d2s_springboard_init(void)
{
    b2l_log(@"d2s-springboard (sb_fps + vibrancy + flashlight + standalone-power-menu + rotation-ready) loaded");
    apply_plain_vibrancy_if_needed();
    hook_module_caps();
    hook_sb_fps();
    hook_flashlight();
    start_power_chord_watcher();
    _dyld_register_func_for_add_image(image_added);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(2 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ look(); });
}

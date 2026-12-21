/* SPDX-License-Identifier: BSD-2-Clause
 * B1L-0080, Metal M6b: the plug-in Metal loads for IOAcceleratorES when the kernel's switch b2l_metal_ui is on
 * (MetalPluginName B2LMetalV4, MetalPluginClassName B2LMetalUIDevice; B2LMetalAccel.cpp). It is a thin bundle over
 * Scion's Mali driver, libhakiosmetal (linked by its install name, so every process shares the one image the tests and
 * M6a also load): B2LMetalUIDevice is HakiosMetalDevice, shown ONLY to the window server, backboardd -- QuartzCore
 * there takes it instead of the CPU renderer. Every other process gets no device from Metal's discovery, as before.
 * Log prefix "b2l-plugin:" (kern.hakios.say).
 */
#import <Foundation/Foundation.h>
#include <Block.h>
#include <IOKit/IOKitLib.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

@interface HakiosMetalDevice : NSObject
- (instancetype)initWithAcceleratorPort:(io_service_t)port;
@end

@interface B2LMetalUIDevice : HakiosMetalDevice
@end

static void
psay(const char *format, ...)
{
	char line[400], out[440];
	va_list ap;
	va_start(ap, format);
	vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	snprintf(out, sizeof(out), "b2l-plugin: %s", line);
	(void)sysctlbyname("kern.hakios.say", NULL, NULL, out, strlen(out));
}

/* ---- CoreMotion orientation hook for iPhone10,3 backboardd (polls kern.d2s_orientation) ---- */
static pthread_mutex_t g_ori_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_ori_cur = 1;
static id g_ori_queue = nil;
static void (^g_ori_handler)(id, id) = NULL;

static id
d2s_make_orientation(int value)
{
	Class cls = objc_getClass("CMDeviceOrientation");
	id obj = cls ? ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("alloc")) : nil;
	if (obj == nil) return nil;
	return ((id (*)(id, SEL, int, double))objc_msgSend)(obj, sel_registerName("initWithOrientation:andTimestamp:"),
	    value, [NSDate timeIntervalSinceReferenceDate]);
}

static void
d2s_orientation_push(int value)
{
	id q = nil;
	void (^h)(id, id) = NULL;
	pthread_mutex_lock(&g_ori_lock);
	g_ori_cur = value;
	q = g_ori_queue;
	h = g_ori_handler ? Block_copy(g_ori_handler) : NULL;
	pthread_mutex_unlock(&g_ori_lock);
	if (!h || !q) {
		if (h) Block_release(h);
		return;
	}
	((void (*)(id, SEL, void (^)(void)))objc_msgSend)(q, sel_registerName("addOperationWithBlock:"), ^{
		id o = d2s_make_orientation(value);
		h(o, nil);
		if (o) ((void (*)(id, SEL))objc_msgSend)(o, sel_registerName("release"));
		Block_release(h);
	});
}

static void
d2s_start_orientation(__unused id self, __unused SEL sel, id queue, void (^handler)(id, id))
{
	int cur = 1;
	pthread_mutex_lock(&g_ori_lock);
	if (g_ori_handler) Block_release(g_ori_handler);
	if (g_ori_queue) ((void (*)(id, SEL))objc_msgSend)(g_ori_queue, sel_registerName("release"));
	g_ori_handler = handler ? Block_copy(handler) : NULL;
	g_ori_queue = queue ? ((id (*)(id, SEL))objc_msgSend)(queue, sel_registerName("retain")) : nil;
	cur = g_ori_cur;
	pthread_mutex_unlock(&g_ori_lock);
	psay("backboardd orientation observer started (cur=%d)", cur);
	d2s_orientation_push(cur);
}

static void
d2s_stop_orientation(__unused id self, __unused SEL sel)
{
	pthread_mutex_lock(&g_ori_lock);
	if (g_ori_handler) { Block_release(g_ori_handler); g_ori_handler = NULL; }
	if (g_ori_queue) { ((void (*)(id, SEL))objc_msgSend)(g_ori_queue, sel_registerName("release")); g_ori_queue = nil; }
	pthread_mutex_unlock(&g_ori_lock);
}

static id
d2s_orientation_blocking(__unused id self, __unused SEL sel)
{
	id o = d2s_make_orientation(g_ori_cur);
	return o ? ((id (*)(id, SEL))objc_msgSend)(o, sel_registerName("autorelease")) : nil;
}

static BOOL
d2s_orientation_available(__unused id self, __unused SEL sel)
{
	return YES;
}

static void *
d2s_ori_poll_thread(__unused void *arg)
{
	int last = g_ori_cur;
	for (;;) {
		int val = 0;
		size_t sz = sizeof(val);
		if (sysctlbyname("kern.d2s_orientation", &val, &sz, NULL, 0) == 0 && val >= 1 && val <= 6 && val != last) {
			last = val;
			psay("kern.d2s_orientation -> %d", val);
			d2s_orientation_push(val);
		}
		usleep(50000);
	}
	return NULL;
}

static void
d2s_install_orientation_hooks(void)
{
	static int once = 0;
	if (__sync_lock_test_and_set(&once, 1)) return;
	const char *me = getprogname();
	if (me == NULL || strcmp(me, "backboardd") != 0) return;

	int initial = 1;
	size_t sz = sizeof(initial);
	if (sysctlbyname("kern.d2s_orientation", &initial, &sz, NULL, 0) == 0 && initial >= 1 && initial <= 6) {
		g_ori_cur = initial;
	}
	Class cls = objc_getClass("CMDeviceOrientationManager");
	if (cls != NULL) {
		static const struct { const char *name; IMP imp; } mtab[] = {
			{ "startDeviceOrientationUpdatesToQueue:withHandler:", (IMP)d2s_start_orientation },
			{ "stopDeviceOrientationUpdates", (IMP)d2s_stop_orientation },
			{ "deviceOrientationBlocking", (IMP)d2s_orientation_blocking },
			{ "isDeviceOrientationAvailable", (IMP)d2s_orientation_available },
		};
		unsigned rep = 0;
		for (unsigned i = 0; i < sizeof(mtab) / sizeof(mtab[0]); i++) {
			Method m = class_getInstanceMethod(cls, sel_registerName(mtab[i].name));
			if (m) { method_setImplementation(m, mtab[i].imp); rep++; }
		}
		psay("CMDeviceOrientationManager hooked (%u methods)", rep);
	}
	pthread_t th;
	if (pthread_create(&th, NULL, d2s_ori_poll_thread, NULL) == 0) {
		pthread_detach(th);
	}
}

@implementation B2LMetalUIDevice
- (instancetype)initWithAcceleratorPort:(io_service_t)port
{
	/* B2L (B1L-0185): the window server, and the processes that draw icons, widgets and Control Center glyphs
	 * offscreen and get nothing on screen without a GPU (SpringBoard, chronod, iconservicesagent) */
	/* B1L-0269: the window server alone again, as before B1L-0185. Icons, widgets and Control Center glyphs are
	 * drawn without the GPU by Apple's own code (right, but Clock, Calendar and widgets stay empty as in 0184).
	 * Boot-arg b2l_gpu_icons=1 brings back the 0185 list, b2l_gpu_all=1 every process (the 0248 behaviour).
	 * A process the sandbox stops from reading kern.bootargs reads neither, so it stays without a GPU. */
	/* B1L-0292 (O1, docs/journal/suivi-plan-gpu.md): every process gets the Mali but those that draw the home screen's icons,
	 * widgets, snapshots and posters, whose GPU drawing is still wrong (enquete-icones-lenteur.md). The first three
	 * come back with b2l_gpu_icons=1, all of them with b2l_gpu_all=1; b2l_gpu_apps=0 is 0269 again (backboardd alone).
	 * Shaders are now kept on disk for every process (B1L-0290), so each compiles once, not at every boot. */
	static const char *const denied[] = { "SpringBoard", "chronod", "iconservicesagent", "WidgetRenderer_Default",
	    "SBRendererService",   /* B1L-0337: PosterBoard and MercuryPosterExtension get the Mali, to draw Apple's wallpaper */
	    "AegirPoster", "CollectionsPoster", "CollectionsPost",
	    "com.apple.WebKit.GPU" };   /* B1L-0294: Safari's pages came out white with it on the Mali (0292/0293) */
	d2s_install_orientation_hooks();
	const char *me = getprogname();
	if (me != NULL && strcmp(me, "backboardd") == 0 && access("/var/tmp/d2s_no_bb_metal", F_OK) == 0) {
		psay("backboardd skipped (/var/tmp/d2s_no_bb_metal)");
		return nil;
	}
	char args[1024] = "";
	size_t len = sizeof(args) - 1;
	(void)sysctlbyname("kern.bootargs", args, &len, NULL, 0);
	if (me != NULL && strcmp(me, "backboardd") == 0 && strstr(args, "b2l_metal_bb=0") != NULL) { psay("backboardd skipped (b2l_metal_bb=0)"); return nil; }
	bool icons = strstr(args, "b2l_gpu_icons=1") != NULL;
	bool ok = strstr(args, "b2l_gpu_all=1") != NULL || (me != NULL && strcmp(me, "backboardd") == 0);
	if (!ok && me != NULL && strstr(args, "b2l_gpu_apps=0") == NULL) {
		ok = true;
		for (unsigned i = 0; i < sizeof(denied) / sizeof(denied[0]); i++)
			if (strcmp(me, denied[i]) == 0)
				ok = icons && i < 3;
		if (strstr(me, "Poster") != NULL || strstr(me, "Photo") != NULL ||
		    strstr(me, "SlideShow") != NULL || strstr(me, "Wallpaper") != NULL) ok = false;
	}
	if (!ok) {
		/* not the window server: no device, as the hidden plug-in of B1L-0049. NOT released: -[_MTLDevice dealloc]
		 * on an object _MTLDevice never initialised crashed SpringBoard four times a boot (B1L-0085..0087, EXC_BAD_ACCESS
		 * in its dealloc, via -[HakiosMetalDevice dealloc]); one unused object a process is the price. */
		return nil;
	}
	psay("%s (pid %d) asks for a device: the Mali's", me, getpid());
	self = [super initWithAcceleratorPort:port];
	psay("device %s", self != nil ? "made" : "NOT made");
	return self;
}
@end

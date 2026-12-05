// SweetGlyph: Nothing Phone 3a glyph LEDs for iOS (SpringBoard tweak).
// Kernel side: sysctl kern.sweet_glyph = brightness 0..255 of all glyph LEDs (bsd/dev/sweet_glyph.c, boot-arg vglyph=1).
//  - SpringBoard start: a short fade up and down (the "hello").
//  - every new notification (NCNotificationDispatcher postNotificationWithRequest:): two quick flashes.
//  - while charging: a slow breath, off when the cable comes out.
// Off switch: /private/var/mobile/.sweet-glyph-off. Log: /private/var/mobile/.sweet-glyph-log
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <sys/sysctl.h>
#include <stdio.h>
#include <unistd.h>
#include <dlfcn.h>
#include <string.h>

static dispatch_queue_t gq;
static volatile int g_busy;        /* an effect runs (the breath yields to it) */
static volatile int g_charging;
static int g_ok = -1;

static void glog(NSString *s)
{
	FILE *f = fopen("/private/var/mobile/.sweet-glyph-log", "a");
	if (f) { fprintf(f, "%.1f %s\n", CFAbsoluteTimeGetCurrent(), s.UTF8String); fclose(f); }
}

static BOOL off(void) { return access("/private/var/mobile/.sweet-glyph-off", F_OK) == 0; }

static void glyph(int v)
{
	if (v < 0) v = 0;
	if (v > 255) v = 255;
	if (access("/private/var/mobile/.sweet-glyph-torch", F_OK) == 0) v = 255;   /* the Control Center toggle is on */
	int r = sysctlbyname("kern.sweet_glyph", NULL, NULL, &v, sizeof(v));
	if (r != g_ok) { g_ok = r; glog([NSString stringWithFormat:@"kern.sweet_glyph -> %d (errno %d)", r, r ? errno : 0]); }
}

static void ramp(int from, int to, int ms)
{
	int steps = ms / 25;
	if (steps < 1) steps = 1;
	for (int i = 1; i <= steps; i++) {
		glyph(from + (to - from) * i / steps);
		usleep(25000);
	}
}

static void hello(void)
{
	dispatch_async(gq, ^{
		g_busy = 1;
		ramp(0, 255, 600);
		usleep(300000);
		ramp(255, 0, 600);
		g_busy = 0;
	});
}

static void flash(void)
{
	if (off()) return;
	dispatch_async(gq, ^{
		g_busy = 1;
		for (int k = 0; k < 2; k++) {
			glyph(255);
			usleep(90000);
			glyph(0);
			usleep(140000);
		}
		g_busy = 0;
	});
}

static void breathe(void)
{
	/* one slow breath at a time on the glyph queue, again while charging */
	dispatch_async(gq, ^{
		if (!g_charging || off()) { glyph(0); return; }
		if (!g_busy) {
			ramp(0, 90, 1400);
			ramp(90, 0, 1400);
			usleep(600000);
		}
		dispatch_async(dispatch_get_main_queue(), ^{ breathe(); });
	});
}

static void battery_changed(void)
{
	id dev = ((id (*)(id, SEL))objc_msgSend)(objc_getClass("UIDevice"), sel_registerName("currentDevice"));
	long st = ((long (*)(id, SEL))objc_msgSend)(dev, sel_registerName("batteryState"));
	static int plugged = -1;
	int pl = (st == 2 || st == 3);          /* UIDeviceBatteryStateCharging / Full: on the cable */
	int ch = (st == 2);                     /* breathe only while it actually charges */
	glog([NSString stringWithFormat:@"battery state %ld", st]);
	if (plugged == 0 && pl && !off())       /* the cable just went in: one glow */
		dispatch_async(gq, ^{ g_busy = 1; ramp(0, 200, 300); usleep(1200000); ramp(200, 0, 500); g_busy = 0; });
	plugged = pl;
	if (ch && !g_charging) { g_charging = 1; breathe(); }
	else if (!ch) g_charging = 0;
}

/* NCNotificationDispatcher -postNotificationWithRequest: (iOS 16) */
static IMP orig_post;
static void my_post(id self, SEL _cmd, id req)
{
	((void (*)(id, SEL, id))orig_post)(self, _cmd, req);
	glog(@"notification");
	flash();
}

static void hook(const char *cls, const char *sel, IMP mine, IMP *orig)
{
	Class c = objc_getClass(cls);
	Method m = c ? class_getInstanceMethod(c, sel_registerName(sel)) : NULL;
	if (!m) { glog([NSString stringWithFormat:@"no %s %s", cls, sel]); return; }
	*orig = method_setImplementation(m, mine);
	glog([NSString stringWithFormat:@"hooked %s %s", cls, sel]);
}

/* put the Glyph module (/System/Library/ControlCenter/Bundles/SweetGlyph.bundle) into Control Center once */
static void cc_enable(void)
{
	static NSString *const mine = @"com.sweet.glyph.ccmodule";
	dlopen("/System/Library/PrivateFrameworks/ControlCenterServices.framework/ControlCenterServices", RTLD_NOW);
	Class c = objc_getClass("CCSModuleSettingsProvider");
	id p = c ? ((id (*)(id, SEL))objc_msgSend)(c, sel_registerName("sharedProvider")) : nil;
	if (!p) { glog(@"cc: no CCSModuleSettingsProvider"); return; }
	SEL get = sel_registerName("orderedUserEnabledModuleIdentifiers");
	SEL set = sel_registerName("setAndSaveOrderedUserEnabledModuleIdentifiers:");
	if (![p respondsToSelector:get] || ![p respondsToSelector:set]) { glog(@"cc: provider selectors missing"); return; }
	NSArray *ids = ((id (*)(id, SEL))objc_msgSend)(p, get);
	glog([NSString stringWithFormat:@"cc: enabled %@", [ids componentsJoinedByString:@","]]);
	if ([ids containsObject:mine] || access("/private/var/mobile/.sweet-glyph-cc-added", F_OK) == 0) return;
	NSMutableArray *n = [NSMutableArray arrayWithArray:ids ?: @[]];
	[n addObject:mine];
	((void (*)(id, SEL, id))objc_msgSend)(p, set, n);
	FILE *f = fopen("/private/var/mobile/.sweet-glyph-cc-added", "w");
	if (f) fclose(f);
	glog(@"cc: added the Glyph module");
}

/* test only: boot-arg glyphcctest=1 -> check the module bundle and open Control Center (for a GL shot) */
static void cc_test(void)
{
	char ba[1024] = { 0 };
	size_t bl = sizeof(ba) - 1;
	if (sysctlbyname("kern.bootargs", ba, &bl, NULL, 0) != 0 || !strstr(ba, "glyphcctest=1")) return;
	NSString *bp = @"/System/Library/ControlCenter/Bundles/SweetGlyph.bundle";
	glog([NSString stringWithFormat:@"cctest: bundle exe %d", access([bp stringByAppendingString:@"/SweetGlyphModule"].UTF8String, R_OK)]);
	NSBundle *nb = [NSBundle bundleWithPath:bp];
	NSError *err = nil;
	BOOL ld = [nb loadAndReturnError:&err];
	glog([NSString stringWithFormat:@"cctest: load %d %@ class %@", ld, err.localizedDescription ?: @"", NSStringFromClass(nb.principalClass)]);
	id app = ((id (*)(id, SEL))objc_msgSend)(objc_getClass("UIApplication"), sel_registerName("sharedApplication"));
	if ([app respondsToSelector:sel_registerName("_simulateHomeButtonPressWithCompletion:")])
		((void (*)(id, SEL, id))objc_msgSend)(app, sel_registerName("_simulateHomeButtonPressWithCompletion:"), nil);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		id lsm = ((id (*)(id, SEL))objc_msgSend)(objc_getClass("SBLockScreenManager"), sel_registerName("sharedInstance"));
		if ([lsm respondsToSelector:sel_registerName("unlockUIFromSource:withOptions:")])
			((void (*)(id, SEL, int, id))objc_msgSend)(lsm, sel_registerName("unlockUIFromSource:withOptions:"), 17, nil);
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 7 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		Class c = objc_getClass("SBControlCenterController");
		id cc = c ? ((id (*)(id, SEL))objc_msgSend)(c, sel_registerName("sharedInstance")) : nil;
		const char *sels[] = { "presentAnimated:", "presentAnimated:completion:" };
		if ([cc respondsToSelector:sel_registerName(sels[0])]) {
			((void (*)(id, SEL, BOOL))objc_msgSend)(cc, sel_registerName(sels[0]), YES);
			glog(@"cctest: presentAnimated");
		} else if ([cc respondsToSelector:sel_registerName(sels[1])]) {
			((void (*)(id, SEL, BOOL, id))objc_msgSend)(cc, sel_registerName(sels[1]), YES, nil);
			glog(@"cctest: presentAnimated:completion:");
		} else glog([NSString stringWithFormat:@"cctest: cannot present (%@)", cc]);
	});
}

/* test only: boot-arg sndtest=1 -> play system sounds through the HAL (AudioToolbox), for the speaker bring-up */
static void snd_test(void)
{
	char ba[1024] = { 0 };
	size_t bl = sizeof(ba) - 1;
	if (sysctlbyname("kern.bootargs", ba, &bl, NULL, 0) != 0 || !strstr(ba, "sndtest=1")) return;
	void *h = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_NOW);
	void (*play)(unsigned) = h ? (void (*)(unsigned))dlsym(h, "AudioServicesPlaySystemSound") : NULL;
	void (*alert)(unsigned) = h ? (void (*)(unsigned))dlsym(h, "AudioServicesPlayAlertSound") : NULL;
	glog([NSString stringWithFormat:@"sndtest: AudioToolbox %p play %p", h, play]);
	/* full volume first (AVSystemController, Celestial) */
	dlopen("/System/Library/PrivateFrameworks/Celestial.framework/Celestial", RTLD_NOW);
	Class avc = objc_getClass("AVSystemController");
	id sc = avc ? ((id (*)(id, SEL))objc_msgSend)(avc, sel_registerName("sharedAVSystemController")) : nil;
	SEL sv = sel_registerName("setActiveCategoryVolumeTo:");
	if ([sc respondsToSelector:sv]) {
		BOOL r = ((BOOL (*)(id, SEL, float))objc_msgSend)(sc, sv, 1.0f);
		glog([NSString stringWithFormat:@"sndtest: volume 1.0 -> %d", r]);
	} else glog([NSString stringWithFormat:@"sndtest: no AVSystemController (%@)", sc]);
	/* a route re-evaluation: an AVAudioSession category change + a ringtone through AVAudioPlayer (a185) */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 6 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		dlopen("/System/Library/Frameworks/AVFAudio.framework/AVFAudio", RTLD_NOW);
		Class as = objc_getClass("AVAudioSession");
		id s = as ? ((id (*)(id, SEL))objc_msgSend)(as, sel_registerName("sharedInstance")) : nil;
		NSError *e1 = nil, *e2 = nil;
		BOOL c = s ? ((BOOL (*)(id, SEL, id, NSError **))objc_msgSend)(s, sel_registerName("setCategory:error:"), @"AVAudioSessionCategoryPlayback", &e1) : NO;
		BOOL a = s ? ((BOOL (*)(id, SEL, BOOL, NSError **))objc_msgSend)(s, sel_registerName("setActive:error:"), YES, &e2) : NO;
		glog([NSString stringWithFormat:@"sndtest: session %p category %d (%@) active %d (%@)", s, c, e1, a, e2]);
		NSString *path = nil;
		for (NSString *p in @[ @"/Library/Ringtones/Opening.m4r", @"/Library/Ringtones/Reflection.m4r", @"/System/Library/Audio/UISounds/new-mail.caf" ]) {
			if ([[NSFileManager defaultManager] fileExistsAtPath:p]) { path = p; break; }
		}
		Class ap = objc_getClass("AVAudioPlayer");
		id pl = (ap && path) ? ((id (*)(id, SEL))objc_msgSend)(ap, sel_registerName("alloc")) : nil;
		NSError *e3 = nil;
		pl = pl ? ((id (*)(id, SEL, id, NSError **))objc_msgSend)(pl, sel_registerName("initWithContentsOfURL:error:"), [NSURL fileURLWithPath:path], &e3) : nil;
		BOOL ok = pl ? ((BOOL (*)(id, SEL))objc_msgSend)(pl, sel_registerName("play")) : NO;
		static id keep;
		keep = pl;
		glog([NSString stringWithFormat:@"sndtest: player %@ %p play %d (%@)", path, pl, ok, e3]);
	});
	if (!play) return;
	for (int i = 0; i < 6; i++) {
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(i * 4) * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
			unsigned id = (i % 2) ? 1016 : 1005;
			if (i == 4 && alert) alert(1005); else play(id);
			glog([NSString stringWithFormat:@"sndtest: played %u", id]);
		});
	}
}

__attribute__((constructor)) static void sweetglyph_init(void)
{
	gq = dispatch_queue_create("sweetglyph", DISPATCH_QUEUE_SERIAL);
	glog(@"loaded");
	if (off()) { glog(@"off"); return; }
	hook("NCNotificationDispatcher", "postNotificationWithRequest:", (IMP)my_post, &orig_post);
	hello();
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		@try { cc_enable(); cc_test(); snd_test(); } @catch (NSException *e) { glog([@"cc: exception " stringByAppendingString:e.reason ?: @"?"]); }
	});
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
		id dev = ((id (*)(id, SEL))objc_msgSend)(objc_getClass("UIDevice"), sel_registerName("currentDevice"));
		((void (*)(id, SEL, BOOL))objc_msgSend)(dev, sel_registerName("setBatteryMonitoringEnabled:"), YES);
		[[NSNotificationCenter defaultCenter] addObserverForName:@"UIDeviceBatteryStateDidChangeNotification" object:nil
		    queue:[NSOperationQueue mainQueue] usingBlock:^(NSNotification *n) { battery_changed(); }];
		battery_changed();
	});
}

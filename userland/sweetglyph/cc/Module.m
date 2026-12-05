// SweetGlyph Control Center module: a toggle that lights all glyph LEDs (kern.sweet_glyph 255) or turns them off.
// The class is made at load time as a subclass of ControlCenterUIKit's CCUIToggleModule (no framework link needed).
// State: /private/var/mobile/.sweet-glyph-torch (SweetGlyph.dylib keeps the LEDs on after its effects while it exists).
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <sys/sysctl.h>
#include <stdio.h>
#include <unistd.h>
#include <dlfcn.h>

#define TORCH "/private/var/mobile/.sweet-glyph-torch"

static void mlog(NSString *s)
{
	FILE *f = fopen("/private/var/mobile/.sweet-glyph-log", "a");
	if (f) { fprintf(f, "%.1f cc: %s\n", CFAbsoluteTimeGetCurrent(), s.UTF8String); fclose(f); }
}

static BOOL m_isSelected(id self, SEL _cmd) { return access(TORCH, F_OK) == 0; }

static void m_setSelected(id self, SEL _cmd, BOOL on)
{
	int v = on ? 255 : 0;
	if (on) { FILE *f = fopen(TORCH, "w"); if (f) fclose(f); } else unlink(TORCH);
	int r = sysctlbyname("kern.sweet_glyph", NULL, NULL, &v, sizeof(v));
	mlog([NSString stringWithFormat:@"toggle %d -> %d", on, r]);
	if ([self respondsToSelector:sel_registerName("refreshState")])
		((void (*)(id, SEL))objc_msgSend)(self, sel_registerName("refreshState"));
}

static id image(const char *const *names)
{
	Class ui = objc_getClass("UIImage");
	for (int i = 0; names[i]; i++) {
		id img = ((id (*)(id, SEL, id))objc_msgSend)(ui, sel_registerName("systemImageNamed:"), @(names[i]));
		if (img) return img;
	}
	return nil;
}

static id m_iconGlyph(id self, SEL _cmd)
{
	static const char *const n[] = { "light.strip.2", "rays", "sun.max", NULL };
	return image(n);
}

static id m_selectedIconGlyph(id self, SEL _cmd)
{
	static const char *const n[] = { "light.strip.2.fill", "light.strip.2", "rays", "sun.max.fill", NULL };
	return image(n);
}

static id m_selectedColor(id self, SEL _cmd)
{
	return ((id (*)(id, SEL))objc_msgSend)(objc_getClass("UIColor"), sel_registerName("systemRedColor"));
}

__attribute__((constructor)) static void module_init(void)
{
	Class base = objc_getClass("CCUIToggleModule");
	if (!base) {
		dlopen("/System/Library/PrivateFrameworks/ControlCenterUIKit.framework/ControlCenterUIKit", RTLD_NOW);
		base = objc_getClass("CCUIToggleModule");
	}
	if (!base) { mlog(@"no CCUIToggleModule"); return; }
	if (objc_getClass("SweetGlyphModule")) return;
	Class c = objc_allocateClassPair(base, "SweetGlyphModule", 0);
	class_addMethod(c, sel_registerName("isSelected"), (IMP)m_isSelected, "B@:");
	class_addMethod(c, sel_registerName("setSelected:"), (IMP)m_setSelected, "v@:B");
	class_addMethod(c, sel_registerName("iconGlyph"), (IMP)m_iconGlyph, "@@:");
	class_addMethod(c, sel_registerName("selectedIconGlyph"), (IMP)m_selectedIconGlyph, "@@:");
	class_addMethod(c, sel_registerName("selectedColor"), (IMP)m_selectedColor, "@@:");
	objc_registerClassPair(c);
	mlog(@"module class ready");
}

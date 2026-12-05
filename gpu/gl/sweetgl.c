/*
 * sweetgl.dylib: loaded into backboardd by sweethook (when /usr/lib/sweetgl.dylib exists).
 * Boot-arg vgl=1 (and a RedwoodGPU service): dlopen libredwood-gl.dylib (ios-topaz eagl.c over Mesa 26
 * freedreno, A810), which puts itself behind EAGLContext, so CoreAnimation's render server gets its
 * OpenGL ES renderer instead of the CPU one. Plus the GLESContext hooks ios-topaz's inject.c had
 * (function_supported census, function_uniform values for eagl.c's own programs) and a renderer log.
 * Log: backboardd's stderr goes to /private/var/.sweet-gl-log (eagl.c and Mesa write there).
 * Addresses: iOS 16.5 (20F66) iPhone10,3 shared cache, each checked before it is touched.
 */
#include <IOKit/IOKitLib.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL
#define REDWOOD_GL "/usr/lib/libredwood-gl.dylib"
#define LOG "/private/var/mobile/.sweet-gl-log"    /* (backboardd is mobile: /private/var is not its to write) */

static uintptr_t slide;

static void
say(const char *format, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, format);
	int n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
	int c = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (c >= 0) {
		write(c, line, (size_t)n);
		close(c);
	}
}

static void *
replace_virtual(const char *what, uintptr_t slot, uintptr_t expected, void *replacement)
{
	uintptr_t *entry = (uintptr_t *)(slot + slide);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	if (*entry != expected + slide) {
		say("sweetgl: %s: found %#lx, expected %#lx; left alone\n", what, *entry - slide, expected);
		return NULL;
	}
	kern_return_t kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("sweetgl: %s: cannot make the table writable (%d)\n", what, kr);
		return NULL;
	}
	void *original = (void *)*entry;
	*entry = (uintptr_t)replacement;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	return original;
}

#define VT_EAGL_SERVER  0x1d5b45c58UL   /* CA::WindowServer::EAGLServer */
#define VT_GLES_CONTEXT 0x1d5b3b540UL   /* CA::OGL::GLESContext */
#define VSLOT(vtable, offset) ((vtable) + 0x10 + (offset))

static void *(*orig_renderer)(void *server);
static int (*orig_function_supported)(void *context);
static void (*orig_function_uniform)(void *context, unsigned index, size_t components, size_t count, const float *values);
static void (*gl_function_refused)(unsigned function);
static void (*gl_function_values)(void *context, unsigned function, unsigned index, size_t components, size_t count,
    const float *values);

static void *
my_renderer(void *server)
{
	static int failed, said;
	if (failed) {
		return NULL;
	}
	void *r = orig_renderer(server);
	if (r == NULL) {
		failed = 1;
		say("sweetgl: no accelerated renderer; the software one will draw\n");
	} else if (!said) {
		said = 1;
		say("sweetgl: the server has an accelerated renderer (%p)\n", r);
	}
	return r;
}

static int
my_function_supported(void *context)
{
	int supported = orig_function_supported(context);
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);
	if (!supported && gl_function_refused != NULL) {
		gl_function_refused(function);
	}
	return supported;
}

static void
my_function_uniform(void *context, unsigned index, size_t components, size_t count, const float *values)
{
	if (gl_function_values != NULL) {
		gl_function_values(context, *(*(uint8_t **)((char *)context + 0x10) + 0x10), index, components, count, values);
	}
	orig_function_uniform(context, index, components, count, values);
}

static int
bootarg(const char *args, const char *key)
{
	size_t k = strlen(key);
	for (const char *a = args; (a = strstr(a, key)) != NULL; a += k) {
		if (a == args || a[-1] == ' ') {
			return 1;
		}
	}
	return 0;
}

__attribute__((constructor)) static void
sweetgl_init(void)
{
	const char *name = getprogname();
	size_t length = 0;
	const void *cache = _dyld_get_shared_cache_range(&length);
	char args[1024] = "";
	size_t size = sizeof(args) - 1;

	if (name == NULL || strcmp(name, "backboardd") != 0 || cache == NULL) {
		return;
	}
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0 || !bootarg(args, "vgl=1")) {
		return;
	}
	int fd = open(LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		dup2(fd, 2);
		close(fd);
	}
	slide = (uintptr_t)cache - CACHE_BASE;
	io_service_t gpu = IOServiceGetMatchingService(0, IOServiceMatching("RedwoodGPU"));
	if (gpu == 0) {
		say("sweetgl: no RedwoodGPU: CoreAnimation keeps its software renderer\n");
		return;
	}
	IOObjectRelease(gpu);
	/* Mesa's switches from boot-args: vglenv=NAME=VALUE */
	for (const char *a = args; (a = strstr(a, "vglenv=")) != NULL; a += 7) {
		char s[128];
		size_t n = strcspn(a + 7, " ");
		if ((a != args && a[-1] != ' ') || n == 0 || n >= sizeof(s)) {
			continue;
		}
		memcpy(s, a + 7, n);
		s[n] = 0;
		char *eq = strchr(s, '=');
		if (eq != NULL) {
			*eq = 0;
			setenv(s, eq + 1, 1);
			say("sweetgl: env %s=%s\n", s, eq + 1);
		}
	}
	void *lib = dlopen(REDWOOD_GL, RTLD_NOW);
	if (lib == NULL) {
		say("sweetgl: %s\n", dlerror());
		return;
	}
	gl_function_values = (void (*)(void *, unsigned, unsigned, size_t, size_t, const float *))dlsym(lib,
	    "redwood_gl_function_values");
	gl_function_refused = (void (*)(unsigned))dlsym(lib, "redwood_gl_function_refused");
	orig_renderer = replace_virtual("renderer", VSLOT(VT_EAGL_SERVER, 0x1a0), 0x1882e2548UL, my_renderer);
	orig_function_supported = replace_virtual("function_supported", VSLOT(VT_GLES_CONTEXT, 0x378), 0x1884a9308UL,
	    my_function_supported);
	if (gl_function_values != NULL) {
		orig_function_uniform = replace_virtual("function_uniform", VSLOT(VT_GLES_CONTEXT, 0x388), 0x1884a9350UL,
		    my_function_uniform);
	}
	say("sweetgl: loaded %s (renderer hook %s, uniform hook %s)\n", REDWOOD_GL, orig_renderer ? "ok" : "NO",
	    orig_function_uniform ? "ok" : "NO");
}

/*
 * sweetms.dylib: debugging aid for mediaserverd (inserted by the kernel, topaz_inject).
 * Interposes _os_log_impl (+ error/fault variants are the same entry) and writes every message,
 * formatted here with private arguments shown, to /private/var/mobile/.sweet-ms-log (first LIMIT
 * bytes), so Android can read it with ipabox cat. The original call still happens.
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <mach/mach_time.h>
#include <CoreFoundation/CoreFoundation.h>

#define LOGF  "/private/var/mobile/.sweet-ms-log"
#define LIMIT (2560u * 1024u)

extern void _os_log_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size);
extern void _os_log_error_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size);
extern void _os_log_fault_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size);
extern void _os_log_debug_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size);
extern bool os_log_type_enabled(void *log, uint8_t type);

static int g_fd = -1;
static size_t g_written;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

static void
out(const char *s, size_t n)
{
	if (g_fd < 0 || g_written >= LIMIT) {
		return;
	}
	if (g_written + n > LIMIT) {
		n = LIMIT - g_written;
	}
	write(g_fd, s, n);
	g_written += n;
}

/* one os_log argument */
struct arg {
	uint8_t type, size;
	const uint8_t *data;
};

static uint64_t
argint(const struct arg *a)
{
	uint64_t v = 0;
	if (a == NULL) {
		return 0;
	}
	memcpy(&v, a->data, a->size < 8 ? a->size : 8);
	if (a->size == 4) {
		v = (uint64_t)(int64_t)(int32_t)v;
	}
	return v;
}

static void
fmtmsg(char *dst, size_t cap, const char *fmt, const uint8_t *buf, uint32_t size)
{
	struct arg args[48];
	int nargs = 0, ai = 0;
	if (buf != NULL && size >= 2) {
		int cnt = buf[1];
		uint32_t o = 2;
		for (int i = 0; i < cnt && nargs < 48 && o + 2 <= size; i++) {
			args[nargs].type = buf[o] >> 4;
			args[nargs].size = buf[o + 1];
			args[nargs].data = buf + o + 2;
			o += 2 + buf[o + 1];
			if (o > size) {
				break;
			}
			nargs++;
		}
	}
	size_t d = 0;
	const char *p = fmt;
	while (*p != 0 && d + 1 < cap) {
		if (*p != '%') {
			dst[d++] = *p++;
			continue;
		}
		if (p[1] == '%') {
			dst[d++] = '%';
			p += 2;
			continue;
		}
		/* spec: %[{...}][flags][width][.prec][len]conv */
		char spec[32];
		size_t s = 0;
		spec[s++] = '%';
		p++;
		if (*p == '{') {
			while (*p != 0 && *p != '}') {
				p++;
			}
			if (*p == '}') {
				p++;
			}
		}
		int star[2] = { -1, -1 }, ns = 0;
		while (*p != 0 && strchr("-+ #0123456789.*", *p) != NULL && s < 20) {
			if (*p == '*') {
				star[ns < 2 ? ns : 1] = ai < nargs ? (int)argint(&args[ai]) : 0;
				ai++;
				ns++;
				s += (size_t)snprintf(spec + s, sizeof(spec) - s, "%d", star[ns - 1]);
				p++;
				continue;
			}
			spec[s++] = *p++;
		}
		while (*p != 0 && strchr("hlqzjtL", *p) != NULL) {
			p++;
		}
		char conv = *p;
		if (conv == 0) {
			break;
		}
		p++;
		const struct arg *a = ai < nargs ? &args[ai] : NULL;
		ai++;
		char tmp[512];
		tmp[0] = 0;
		switch (conv) {
		case 'd': case 'i':
			spec[s++] = 'l'; spec[s++] = 'l'; spec[s++] = conv; spec[s] = 0;
			snprintf(tmp, sizeof(tmp), spec, a != NULL && a->size == 4 ? (long long)(int32_t)argint(a) : (long long)argint(a));
			break;
		case 'u': case 'x': case 'X': case 'o': case 'c':
			if (conv == 'c') {
				spec[s++] = 'c'; spec[s] = 0;
				snprintf(tmp, sizeof(tmp), spec, (int)argint(a));
				break;
			}
			spec[s++] = 'l'; spec[s++] = 'l'; spec[s++] = conv; spec[s] = 0;
			snprintf(tmp, sizeof(tmp), spec, a != NULL && a->size == 4 ? (unsigned long long)(uint32_t)argint(a) : (unsigned long long)argint(a));
			break;
		case 'f': case 'g': case 'e': case 'F': case 'G': case 'E': {
			double v = 0;
			if (a != NULL && a->size == 8) {
				memcpy(&v, a->data, 8);
			} else if (a != NULL && a->size == 4) {
				float f;
				memcpy(&f, a->data, 4);
				v = f;
			}
			spec[s++] = conv; spec[s] = 0;
			snprintf(tmp, sizeof(tmp), spec, v);
			break;
		}
		case 'p':
			snprintf(tmp, sizeof(tmp), "0x%llx", (unsigned long long)argint(a));
			break;
		case 's': {
			const char *str = a != NULL && a->size == 8 ? (const char *)(uintptr_t)argint(a) : NULL;
			spec[s++] = 's'; spec[s] = 0;
			snprintf(tmp, sizeof(tmp), spec, str != NULL ? str : "(null)");
			break;
		}
		case '@': {
			CFTypeRef obj = a != NULL && a->size == 8 ? (CFTypeRef)(uintptr_t)argint(a) : NULL;
			if (obj == NULL) {
				strcpy(tmp, "(null)");
			} else {
				CFStringRef desc = CFCopyDescription(obj);
				if (desc == NULL || !CFStringGetCString(desc, tmp, sizeof(tmp), kCFStringEncodingUTF8)) {
					strcpy(tmp, "<obj>");
				}
				if (desc != NULL) {
					CFRelease(desc);
				}
			}
			break;
		}
		case 'P': case 'm':
			strcpy(tmp, "<data>");
			break;
		default:
			snprintf(tmp, sizeof(tmp), "<%%%c>", conv);
			break;
		}
		for (char *t = tmp; *t != 0 && d + 1 < cap; t++) {
			dst[d++] = *t == '\n' ? ' ' : *t;
		}
	}
	dst[d] = 0;
}

static __thread int t_in;

static void
capture(void *dso, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size)
{
	if (!t_in && g_fd >= 0 && g_written < LIMIT && fmt != NULL) {
		t_in = 1;
		char msg[1536];
		fmtmsg(msg, sizeof(msg) - 2, fmt, buf, size);
		Dl_info di;
		const char *who = "?";
		if (dladdr(dso, &di) && di.dli_fname != NULL) {
			who = strrchr(di.dli_fname, '/') != NULL ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname;
		}
		char line[1700];
		uint64_t ms = mach_absolute_time() / 24000;  /* 24 MHz timebase */
		int n = snprintf(line, sizeof(line), "%llu %s %u: %s\n", (unsigned long long)ms, who, type, msg);
		if (n > (int)sizeof(line) - 1) {
			n = sizeof(line) - 1;
			line[n - 1] = '\n';
		}
		pthread_mutex_lock(&g_lock);
		out(line, (size_t)n);
		pthread_mutex_unlock(&g_lock);
		t_in = 0;
	}
}

static void
my_os_log_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size)
{
	capture(dso, type, fmt, buf, size);
	_os_log_impl(dso, log, type, fmt, buf, size);
}

static void
my_os_log_error_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size)
{
	capture(dso, type, fmt, buf, size);
	_os_log_error_impl(dso, log, type, fmt, buf, size);
}

static void
my_os_log_fault_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size)
{
	capture(dso, type, fmt, buf, size);
	_os_log_fault_impl(dso, log, type, fmt, buf, size);
}

static void
my_os_log_debug_impl(void *dso, void *log, uint8_t type, const char *fmt, uint8_t *buf, uint32_t size)
{
	capture(dso, type, fmt, buf, size);
	_os_log_debug_impl(dso, log, type, fmt, buf, size);
}

/* VirtualAudio's info/debug lines too (only that plug-in: the rest stays as configured) */
static uintptr_t va_lo, va_hi;

static bool
my_os_log_type_enabled(void *log, uint8_t type)
{
	uintptr_t ra = (uintptr_t)__builtin_return_address(0);
	if (va_lo == 0) {
		Dl_info di;
		if (dladdr((void *)ra, &di) && di.dli_fname != NULL && strstr(di.dli_fname, "VirtualAudio") != NULL) {
			va_lo = (uintptr_t)di.dli_fbase;
			va_hi = va_lo + 0x700000;
		}
	}
	if (g_written >= LIMIT) {
		return os_log_type_enabled(log, type);
	}
	if (va_lo != 0 && ra >= va_lo && ra < va_hi) {
		return true;
	}
	/* the HAL itself (CoreAudio / AudioToolbox) and our driver: info + debug too */
	Dl_info di;
	if (dladdr((void *)ra, &di) && di.dli_fname != NULL &&
	    (strstr(di.dli_fname, "CoreAudio") != NULL || strstr(di.dli_fname, "AudioToolbox") != NULL ||
	    strstr(di.dli_fname, "SweetAudio") != NULL || strstr(di.dli_fname, "mediaserverd") != NULL)) {
		return true;
	}
	return os_log_type_enabled(log, type);
}

__attribute__((used, section("__DATA,__interpose"))) static struct {
	const void *replacement, *original;
} interposers[] = {
	{ (const void *)my_os_log_impl, (const void *)_os_log_impl },
	{ (const void *)my_os_log_error_impl, (const void *)_os_log_error_impl },
	{ (const void *)my_os_log_fault_impl, (const void *)_os_log_fault_impl },
	{ (const void *)my_os_log_debug_impl, (const void *)_os_log_debug_impl },
	{ (const void *)my_os_log_type_enabled, (const void *)os_log_type_enabled },
};

__attribute__((constructor)) static void
init(void)
{
	char name[64] = "";
	const char *pn = getprogname();
	if (pn != NULL) {
		strlcpy(name, pn, sizeof(name));
	}
	g_fd = open(LOGF, O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0666);
	if (g_fd >= 0) {
		/* one contiguous extent: HFS forks with overflow extents are not readable by ipabox */
		fstore_t fs = { F_ALLOCATECONTIG | F_ALLOCATEALL, F_PEOFPOSMODE, 0, LIMIT, 0 };
		if (fcntl(g_fd, F_PREALLOCATE, &fs) < 0) {
			fs.fst_flags = F_ALLOCATEALL;
			fcntl(g_fd, F_PREALLOCATE, &fs);
		}
		char l[160];
		int n = snprintf(l, sizeof(l), "=== sweetms in %s pid %d\n", name, getpid());
		out(l, (size_t)n);
	}
	int c = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (c >= 0) {
		char l[160];
		int n = snprintf(l, sizeof(l), "sweetms: in %s pid %d, log fd %d\n", name, getpid(), g_fd);
		write(c, l, (size_t)n);
		close(c);
	}
}

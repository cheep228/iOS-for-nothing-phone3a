/*
 * sweethook.dylib: tweak injection for the volcano iOS port (no ElleKit, no jailbreak tools).
 *
 * sweetinit (PID 1) execs launchd with DYLD_INSERT_LIBRARIES=/usr/lib/sweethook.dylib; the
 * kernel's AMFI stand-in lets dyld honour DYLD_* everywhere. One library, three roles:
 *   launchd   posix_spawn of /usr/libexec/xpcproxy: add ourselves to its environment
 *   xpcproxy  posix_spawn(SETEXEC) into the job's program: add ourselves when the program is
 *             SpringBoard or an app (nothing else: daemons stay untouched)
 *   target    tweak loader: every /var/jb/Library/MobileSubstrate/DynamicLibraries/X.plist whose
 *             Filter matches (Bundles: a loaded bundle id, Executables: our name) -> dlopen X.dylib
 * Off switch: /var/mobile/.sweet-no-tweaks (sweetinit also skips launchd after two bad boots).
 */
#include <CoreFoundation/CoreFoundation.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define SELF     "/usr/lib/sweethook.dylib"
#define TWEAKS   "/var/jb/Library/MobileSubstrate/DynamicLibraries"
#define OFF      "/var/mobile/.sweet-no-tweaks"
#define DYLDVAR  "DYLD_INSERT_LIBRARIES="
#define SB       "/System/Library/CoreServices/SpringBoard.app/SpringBoard"
#define BBD      "/usr/libexec/backboardd"
#define SWEETGL  "/usr/lib/sweetgl.dylib"                 /* GPU (GL ES) renderer for CoreAnimation */
#define XPCLOG   "/private/var/.sweet-hook-xpc"            /* xpcproxy (root): SpringBoard / app launches */
#define SBSTAT   "/private/var/mobile/.sweet-hook-status"  /* SpringBoard (mobile): what got loaded */

#ifndef POSIX_SPAWN_SETEXEC
#define POSIX_SPAWN_SETEXEC 0x0040
#endif

static void
note(const char *fmt, ...)
{
	char buf[400];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(buf) - 1) {
		n = (int)sizeof(buf) - 1;
	}
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, "sweethook: ", 11);
		write(fd, buf, (size_t)n);
		close(fd);
	}
}

/* append a line to a status file Android reads with ipabox cat (the console drops lines) */
static void
flog(const char *file, const char *fmt, ...)
{
	char buf[400];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(buf) - 1) {
		n = (int)sizeof(buf) - 1;
	}
	int fd = open(file, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (fd >= 0) {
		write(fd, buf, (size_t)n);
		if (file != XPCLOG) {
			fsync(fd);     /* the spawn log is flushed by sweetinit's sync() once SpringBoard is up */
		}
		close(fd);
	}
}

static int
want_tweaks(const char *path)
{
	struct stat st;
	if (path == NULL || stat(OFF, &st) == 0) {
		return 0;
	}
	if (strcmp(path, BBD) == 0) {          /* the window server: only for the GL loader */
		return access(SWEETGL, R_OK) == 0;
	}
	return strcmp(path, SB) == 0 || strncmp(path, "/Applications/", 14) == 0 ||
	       strncmp(path, "/private/var/containers/Bundle/Application/", 43) == 0 ||
	       strncmp(path, "/var/containers/Bundle/Application/", 35) == 0;
}

/* envp without any DYLD_INSERT_LIBRARIES, plus ours when add != 0 (malloc'd array, strings shared) */
static char **
env_with(char *const envp[], int add)
{
	size_t n = 0;
	while (envp != NULL && envp[n] != NULL) {
		n++;
	}
	char **e = calloc(n + 2, sizeof(char *));
	if (e == NULL) {
		return NULL;
	}
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		if (strncmp(envp[i], DYLDVAR, sizeof(DYLDVAR) - 1) != 0) {
			e[k++] = envp[i];
		}
	}
	if (add) {
		e[k++] = (char *)DYLDVAR SELF;
	}
	e[k] = NULL;
	return e;
}

static int s_role;      /* 1 launchd, 2 xpcproxy, 0 other */
static char s_loaded[256];   /* what load_tweaks did, for the SpringBoard status line */

static int
spawn_common(int p, pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa,
             const posix_spawnattr_t *attr, char *const argv[], char *const envp[])
{
	char **e = NULL;
	if (s_role == 1) {
		int x = path != NULL && strcmp(path, "/usr/libexec/xpcproxy") == 0;
		flog(XPCLOG, "L %s %s%s\n", path ? path : "-", argv && argv[0] && argv[1] ? argv[1] : "",
		     x ? "" : " (direct)");
		if (x || want_tweaks(path)) {   /* launchd starts SpringBoard itself, not through xpcproxy */
			e = env_with(envp, 1);
		}
	} else if (s_role == 2) {
		short fl = 0;
		if (attr != NULL) {
			posix_spawnattr_getflags(attr, &fl);
		}
		int add = (fl & POSIX_SPAWN_SETEXEC) ? want_tweaks(path) : 0;
		if (add || (path != NULL && strstr(path, "SpringBoard") != NULL)) {
			note("xpc %s fl %x %s\n", path, fl, add ? "+tweaks" : "skip");
		}
		flog(XPCLOG, "X %d %s fl %x%s\n", getpid(), path ? path : "-", fl, add ? " +tweaks" : "");
		if (fl & POSIX_SPAWN_SETEXEC) {
			e = env_with(envp, add);
		}
	}
	int r = p ? posix_spawnp(pid, path, fa, attr, argv, e ? e : envp)
	          : posix_spawn(pid, path, fa, attr, argv, e ? e : envp);
	free(e);
	return r;
}

static int
my_posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *fa,
               const posix_spawnattr_t *attr, char *const argv[], char *const envp[])
{
	return spawn_common(0, pid, path, fa, attr, argv, envp);
}

static int
my_posix_spawnp(pid_t *pid, const char *file, const posix_spawn_file_actions_t *fa,
                const posix_spawnattr_t *attr, char *const argv[], char *const envp[])
{
	return spawn_common(1, pid, file, fa, attr, argv, envp);
}

__attribute__((used)) static const struct {
	const void *replacement;
	const void *replacee;
} interposers[] __attribute__((section("__DATA,__interpose"))) = {
	{ (const void *)my_posix_spawn, (const void *)posix_spawn },
	{ (const void *)my_posix_spawnp, (const void *)posix_spawnp },
};

/* Filter: { Bundles = (...); Executables = (...); } -> match? (no Filter: no match) */
static int
filter_match(CFDictionaryRef plist, const char *exe)
{
	CFDictionaryRef f = CFDictionaryGetValue(plist, CFSTR("Filter"));
	if (f == NULL || CFGetTypeID(f) != CFDictionaryGetTypeID()) {
		return 0;
	}
	CFArrayRef b = CFDictionaryGetValue(f, CFSTR("Bundles"));
	if (b != NULL && CFGetTypeID(b) == CFArrayGetTypeID()) {
		for (CFIndex i = 0; i < CFArrayGetCount(b); i++) {
			CFStringRef id = CFArrayGetValueAtIndex(b, i);
			if (CFGetTypeID(id) == CFStringGetTypeID() && CFBundleGetBundleWithIdentifier(id) != NULL) {
				return 1;
			}
		}
	}
	CFArrayRef x = CFDictionaryGetValue(f, CFSTR("Executables"));
	if (x != NULL && CFGetTypeID(x) == CFArrayGetTypeID()) {
		CFStringRef me = CFStringCreateWithCString(NULL, exe, kCFStringEncodingUTF8);
		int hit = 0;
		for (CFIndex i = 0; me != NULL && i < CFArrayGetCount(x); i++) {
			CFStringRef s = CFArrayGetValueAtIndex(x, i);
			if (CFGetTypeID(s) == CFStringGetTypeID() && CFStringCompare(s, me, 0) == kCFCompareEqualTo) {
				hit = 1;
			}
		}
		if (me != NULL) {
			CFRelease(me);
		}
		return hit;
	}
	return 0;
}

static void
load_tweaks(void)
{
	struct stat st;
	if (stat(OFF, &st) == 0) {
		return;
	}
	char exe[1024];
	uint32_t len = sizeof(exe);
	if (_NSGetExecutablePath(exe, &len) != 0) {
		return;
	}
	const char *base = strrchr(exe, '/') ? strrchr(exe, '/') + 1 : exe;
	DIR *d = opendir(TWEAKS);
	if (d == NULL) {
		snprintf(s_loaded, sizeof(s_loaded), " nodir errno %d", errno);
		return;
	}
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		size_t n = strlen(de->d_name);
		if (n < 7 || strcmp(de->d_name + n - 6, ".plist") != 0) {
			continue;
		}
		char p[1200];
		snprintf(p, sizeof(p), "%s/%s", TWEAKS, de->d_name);
		int fd = open(p, O_RDONLY);
		if (fd < 0) {
			continue;
		}
		char buf[16384];
		ssize_t r = read(fd, buf, sizeof(buf));
		close(fd);
		if (r <= 0) {
			continue;
		}
		CFDataRef data = CFDataCreate(NULL, (const UInt8 *)buf, r);
		CFPropertyListRef pl = data ? CFPropertyListCreateWithData(NULL, data, 0, NULL, NULL) : NULL;
		if (data != NULL) {
			CFRelease(data);
		}
		int hit = pl != NULL && CFGetTypeID(pl) == CFDictionaryGetTypeID() && filter_match(pl, base);
		if (pl != NULL) {
			CFRelease(pl);
		}
		if (!hit) {
			size_t u = strlen(s_loaded);
			snprintf(s_loaded + u, sizeof(s_loaded) - u, " %.*s=%s", (int)(n - 6), de->d_name,
			         pl == NULL ? "badplist" : "nomatch");
			continue;
		}
		p[strlen(p) - 6] = 0;
		strlcat(p, ".dylib", sizeof(p));
		void *h = dlopen(p, RTLD_NOW);
		const char *err = h ? "ok" : dlerror();
		note("%s: load %s: %s\n", base, de->d_name, err);
		size_t u = strlen(s_loaded);
		snprintf(s_loaded + u, sizeof(s_loaded) - u, " %.*s=%.60s", (int)(n - 6), de->d_name, err);
	}
	closedir(d);
}


/* the console log is lossy while hundreds of jobs start: repeat SpringBoard's result for 2 min */
static void *
sb_status(void *arg)
{
	(void)arg;
	for (int i = 0; i < 12; i++) {
		sleep(10);
		note("SB pid %d tweaks:%s\n", getpid(), s_loaded[0] ? s_loaded : " none");
	}
	return NULL;
}

__attribute__((constructor)) static void
sweethook_init(void)
{
	char exe[1024] = { 0 };
	uint32_t len = sizeof(exe);
	if (getpid() == 1) {
		s_role = 1;
		note("in launchd\n");
		unlink(XPCLOG);
		flog(XPCLOG, "launchd hooked\n");
		return;
	}
	if (_NSGetExecutablePath(exe, &len) == 0 && strcmp(exe, "/usr/libexec/xpcproxy") == 0) {
		s_role = 2;
		return;
	}
	unsetenv("DYLD_INSERT_LIBRARIES");     /* children of SpringBoard / apps start clean */
	if (strcmp(exe, BBD) == 0) {
		void *h = dlopen(SWEETGL, RTLD_NOW);
		note("backboardd pid %d: sweetgl %s\n", getpid(), h ? "loaded" : dlerror());
		return;
	}
	load_tweaks();
	if (strcmp(exe, SB) == 0) {
		unlink(SBSTAT);
		flog(SBSTAT, "pid %d uid %d tweaks:%s\n", getpid(), getuid(), s_loaded[0] ? s_loaded : " none");
		pthread_t t;
		pthread_create(&t, NULL, sb_status, NULL);
		pthread_detach(t);
	}
}

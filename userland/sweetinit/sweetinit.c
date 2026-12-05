/*
 * sweetinit: PID 1 for the volcano iOS port, before launchd.
 *
 * The kernel (bsd_init.c sweet_install_payload) writes the jailbreak payload
 * from the boot image to /private/var/tmp/sweet-payload.tar.gz while the root
 * is not set up yet, and loads this program instead of /sbin/launchd
 * (kern_exec.c init_programs). A child process unpacks the archive into /
 * with libarchive (Procursus rootless bootstrap in /var/jb, Sileo.app in
 * /Applications), drops the LaunchServices database so lsd registers the new
 * app, writes the marker and deletes the archive. PID 1 then always execs
 * /sbin/launchd, whatever the child did.
 */
#include <dirent.h>
#include <errno.h>
#include <ftw.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <fcntl.h>
#include <glob.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <dlfcn.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <mach/mach.h>
#include <mach/mig.h>
#include <mach/ndr.h>
#include <CoreFoundation/CoreFoundation.h>

#define PAYLOAD "/private/var/tmp/sweet-payload.tar.gz"
#define MARKER  "/private/var/.sweet-jb-installed"
#define EXTRA   "/private/var/tmp/sweet-extra.tar.gz"   /* Test.app, written by the kernel every boot */
#define SILEO   "/Applications/Sileo.app"
#define HIDDEN  "/Applications/.sileo-hidden"           /* not *.app: lsd skips it */
#define FLAG    "/private/var/mobile/Library/.sweet-hide-sileo"   /* Test.app "remove Jailbreak" */
#define HOOK    "/usr/lib/sweethook.dylib"              /* tweak injection (sileo/sweethook), from the extra archive */
#define HOOKOFF "/private/var/mobile/.sweet-no-tweaks"  /* user off switch */
#define HOOKCNT "/private/var/.sweet-hook-boots"        /* boots with injection that never reached SpringBoard */
#define HOOKLOG "/private/var/.sweet-hook-log"          /* this boot's tweaks: lines (Android: ipabox cat) */
#define HOOKSB  "/private/var/mobile/.sweet-hook-status" /* written by sweethook inside SpringBoard */

/* libarchive (/usr/lib/libarchive.2.dylib): the SDK has the library, not the headers */
struct archive;
struct archive_entry;
#define ARCHIVE_EOF   1
#define ARCHIVE_OK    0
#define ARCHIVE_WARN  (-20)
#define ARCHIVE_EXTRACT_OWNER            0x0001
#define ARCHIVE_EXTRACT_PERM             0x0002
#define ARCHIVE_EXTRACT_TIME             0x0004
#define ARCHIVE_EXTRACT_UNLINK           0x0010
#define ARCHIVE_EXTRACT_SECURE_NODOTDOT  0x0200
#define ARCHIVE_EXTRACT_SECURE_SYMLINKS  0x0100
#define ARCHIVE_EXTRACT_SECURE_NOABSOLUTEPATHS 0x10000
struct archive *archive_read_new(void);
int archive_read_support_filter_all(struct archive *);
int archive_read_support_format_all(struct archive *);
int archive_read_open_filename(struct archive *, const char *, size_t);
int archive_read_open_memory(struct archive *, const void *, size_t);
int archive_read_next_header(struct archive *, struct archive_entry **);
int archive_read_data_block(struct archive *, const void **, size_t *, long long *);
int archive_read_free(struct archive *);
struct archive *archive_write_disk_new(void);
int archive_write_disk_set_options(struct archive *, int);
int archive_write_disk_set_standard_lookup(struct archive *);
int archive_write_header(struct archive *, struct archive_entry *);
long archive_write_data_block(struct archive *, const void *, size_t, long long);
int archive_write_finish_entry(struct archive *);
int archive_write_free(struct archive *);
const char *archive_error_string(struct archive *);
const char *archive_entry_pathname(struct archive_entry *);


static void
say(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(buf) - 1) {
		n = (int)sizeof(buf) - 1;
	}
	/* launchd revokes /dev/console: open it again for every line */
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, "sweetinit: ", 11);
		write(fd, buf, (size_t)n);
		close(fd);
	}
	if (strncmp(buf, "tweaks:", 7) == 0) {
		fd = open(HOOKLOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
		if (fd >= 0) {
			write(fd, buf, (size_t)n);
			fsync(fd);
			close(fd);
		}
	}
}

static int
unpack(const char *path)
{
	struct archive *in = archive_read_new(), *out = archive_write_disk_new();
	struct archive_entry *e;
	int r, files = 0, bad = 0;

	archive_read_support_filter_all(in);
	archive_read_support_format_all(in);
	archive_write_disk_set_options(out, ARCHIVE_EXTRACT_OWNER | ARCHIVE_EXTRACT_PERM | ARCHIVE_EXTRACT_TIME |
	    ARCHIVE_EXTRACT_UNLINK | ARCHIVE_EXTRACT_SECURE_NODOTDOT);
	archive_write_disk_set_standard_lookup(out);
	if (archive_read_open_filename(in, path, 1 << 16) != ARCHIVE_OK) {
		say("open %s: %s\n", path, archive_error_string(in));
		return -1;
	}
	while ((r = archive_read_next_header(in, &e)) != ARCHIVE_EOF) {
		if (r < ARCHIVE_WARN) {
			say("read: %s\n", archive_error_string(in));
			bad++;
			break;
		}
		if (archive_write_header(out, e) < ARCHIVE_WARN) {
			if (bad++ < 20) {
				say("%s: %s\n", archive_entry_pathname(e), archive_error_string(out));
			}
			continue;
		}
		const void *buf;
		size_t len;
		long long off;
		while ((r = archive_read_data_block(in, &buf, &len, &off)) == ARCHIVE_OK) {
			if (archive_write_data_block(out, buf, len, off) < ARCHIVE_WARN) {
				bad++;
				break;
			}
		}
		archive_write_finish_entry(out);
		files++;
	}
	archive_read_free(in);
	archive_write_free(out);
	say("unpacked %d entries, %d errors\n", files, bad);
	return bad ? -1 : 0;
}

/* lsd rebuilds its database at the next start and finds /Applications/Sileo.app */
static void
reset_launchservices(void)
{
	glob_t g;
	if (glob("/private/var/containers/Data/System/*/Library/Caches/com.apple.LaunchServices-*.csstore", 0, NULL, &g) == 0) {
		for (size_t i = 0; i < g.gl_pathc; i++) {
			say("drop %s: %d\n", g.gl_pathv[i], unlink(g.gl_pathv[i]));
		}
		globfree(&g);
	}
}

static void
install(void)
{
	struct stat st;
	if (stat(MARKER, &st) == 0 || stat(PAYLOAD, &st) != 0) {
		return;
	}
	say("installing %s (%lld bytes)\n", PAYLOAD, (long long)st.st_size);
	chdir("/");
	umask(022);
	if (unpack(PAYLOAD) != 0) {
		say("unpack failed: will retry at the next boot\n");
		return;
	}
	/* /var/jb is a directory here, not the usual link into /private/preboot */
	chown("/private/var/jb/var/mobile", 501, 501);
	reset_launchservices();
	int fd = open(MARKER, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		write(fd, "sileo 2.5.1 + procursus 1800\n", 29);
		fsync(fd);
		close(fd);
	}
	unlink(PAYLOAD);
	sync();
	say("done\n");
}

/*
 * The LaunchServices database, wherever this iOS keeps it (the glob above
 * found none): every *.csstore with LaunchServices in its name under
 * /private/var, the bootstrap skipped. With drop, delete them: lsd then
 * rebuilds the database at its start and scans /Applications again.
 */
static int
find_ls(const char *dir, int depth, int drop)
{
	DIR *d = opendir(dir);
	struct dirent *e;
	int n = 0;
	if (d == NULL) {
		return 0;
	}
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.' && (e->d_name[1] == 0 || (e->d_name[1] == '.' && e->d_name[2] == 0))) {
			continue;
		}
		char path[1024];
		snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
		if (strcmp(path, "/private/var/jb") == 0) {
			continue;
		}
		struct stat st;
		if (lstat(path, &st) != 0) {
			continue;
		}
		if (S_ISDIR(st.st_mode)) {
			if (depth > 0) {
				n += find_ls(path, depth - 1, drop);
			}
		} else if (strstr(e->d_name, "LaunchServices") != NULL || strstr(e->d_name, ".csstore") != NULL) {
			say("ls db: %s (%lld bytes)%s: %d\n", path, (long long)st.st_size, drop ? " dropped" : "",
			    drop ? unlink(path) : 0);
			n++;
		}
	}
	closedir(d);
	return n;
}

#define LSMARKER "/private/var/.sweet-ls-reset"

/* once after the install: drop the LaunchServices database before launchd starts lsd */
static void
reset_ls_once(void)
{
	struct stat st;
	if (stat(MARKER, &st) != 0 || stat(LSMARKER, &st) == 0) {
		return;
	}
	int n = find_ls("/private/var", 9, 1);
	say("launchservices reset: %d files\n", n);
	if (n > 0) {
		int fd = open(LSMARKER, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) {
			close(fd);
		}
		sync();
	}
}

/*
 * .ipa inbox. Android (tools/ipabox.c, the SukiSU module) cannot write HFS+,
 * so we keep one preallocated file it can find through the catalog and write
 * raw by its blocks. Block 0: header (magic, cookie, state, file list), block 1:
 * our results, data from 8 KiB. state 1 = queued by Android; at boot, before
 * launchd, every Payload/X.app goes to /Applications/X.app and lsd rebuilds its
 * database. Only apps we installed (marker file inside) are ever replaced.
 */
#define INBOX       "/private/var/.sweet-ipa-inbox.bin"
#define IPA_MAGIC   "SWIPAIN1"
#define RES_MAGIC   "SWIPARS1"
#define IPA_DATA    8192u
#define IPA_MAXENT  24
#define STAGE       "/private/var/tmp/sweet-ipa-stage"
#define OLDAPP      "/private/var/tmp/sweet-ipa-old"
#define APPMARKS    "/private/var/.sweet-ipa-apps"   /* one marker per app we installed */

struct ipa_ent { uint64_t off, len; char name[112]; };
struct ipa_hdr {
	char magic[8];
	uint32_t version, state;
	uint8_t cookie[16];
	uint64_t capacity, seq;
	uint32_t count, rsv;
	struct ipa_ent ent[IPA_MAXENT];
};

static int
rm_cb(const char *p, const struct stat *st, int type, struct FTW *f)
{
	(void)st;
	(void)f;
	return type == FTW_DP ? rmdir(p) : unlink(p);
}

static void
rm_rf(const char *p)
{
	struct stat st;
	if (lstat(p, &st) == 0) {
		nftw(p, rm_cb, 32, FTW_DEPTH | FTW_PHYS);
	}
}

/* zips made on Windows lose the x bit: dirs 0755, files 0644, Mach-O 0755 */
static int
perm_cb(const char *p, const struct stat *st, int type, struct FTW *f)
{
	(void)f;
	if (type == FTW_D || type == FTW_DP) {
		chmod(p, 0755);
		return 0;
	}
	if (type != FTW_F) {
		return 0;
	}
	mode_t m = ((st->st_mode & 0777) | 0644) & ~(mode_t)022;
	uint32_t mg = 0;
	int fd = open(p, O_RDONLY);
	if (fd >= 0) {
		if (read(fd, &mg, 4) != 4) {
			mg = 0;
		}
		close(fd);
	}
	if (mg == 0xfeedfacf || mg == 0xfeedface || mg == 0xbebafeca) {
		m |= 0755;
	}
	chmod(p, m);
	return 0;
}

/* one result line, into res and the console */
static void
addres(char *res, size_t rl, const char *fmt, ...)
{
	size_t u = strlen(res);
	if (u + 2 >= rl) {
		return;
	}
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(res + u, rl - u - 1, fmt, ap);
	va_end(ap);
	size_t e = strlen(res);
	res[e] = '\n';
	res[e + 1] = 0;
	say("ipa: %s", res + u);
}

static int
ipa_unpack(const void *mem, size_t len, char *err, size_t el)
{
	struct archive *in = archive_read_new(), *out = archive_write_disk_new();
	struct archive_entry *e;
	int r, bad = 0, files = 0;

	archive_read_support_filter_all(in);
	archive_read_support_format_all(in);
	archive_write_disk_set_options(out, ARCHIVE_EXTRACT_PERM | ARCHIVE_EXTRACT_TIME | ARCHIVE_EXTRACT_UNLINK |
	    ARCHIVE_EXTRACT_SECURE_NODOTDOT | ARCHIVE_EXTRACT_SECURE_SYMLINKS | ARCHIVE_EXTRACT_SECURE_NOABSOLUTEPATHS);
	archive_write_disk_set_standard_lookup(out);
	if (archive_read_open_memory(in, mem, len) != ARCHIVE_OK) {
		snprintf(err, el, "not an archive: %s", archive_error_string(in));
		bad++;
		goto out;
	}
	while ((r = archive_read_next_header(in, &e)) != ARCHIVE_EOF) {
		if (r < ARCHIVE_WARN) {
			snprintf(err, el, "read: %s", archive_error_string(in));
			bad++;
			break;
		}
		const char *pn = archive_entry_pathname(e);
		if (pn == NULL || strncmp(pn, "Payload/", 8) != 0) {
			continue;
		}
		if (archive_write_header(out, e) < ARCHIVE_WARN) {
			if (!err[0]) {
				snprintf(err, el, "%s: %s", pn, archive_error_string(out));
			}
			bad++;
			continue;
		}
		const void *buf;
		size_t n;
		long long off;
		while ((r = archive_read_data_block(in, &buf, &n, &off)) == ARCHIVE_OK) {
			if (archive_write_data_block(out, buf, n, off) < ARCHIVE_WARN) {
				bad++;
				break;
			}
		}
		archive_write_finish_entry(out);
		files++;
	}
out:
	archive_read_free(in);
	archive_write_free(out);
	if (!files && !err[0]) {
		snprintf(err, el, "no Payload/ in the archive");
	}
	say("ipa: unpacked %d entries, %d errors\n", files, bad);
	return (bad || !files) ? -1 : 0;
}

static int
ipa_one(const uint8_t *base, const struct ipa_ent *en, char *res, size_t rl)
{
	char name[113], err[256] = "", app[256] = "", src[1024], dst[1024], mark[1100];
	int ok = 0;
	memcpy(name, en->name, 112);
	name[112] = 0;
	for (char *c = name; *c; c++) {
		if (*c == '\n' || *c == '\r') {
			*c = ' ';
		}
	}
	rm_rf(STAGE);
	mkdir(STAGE, 0755);
	if (chdir(STAGE) != 0) {
		addres(res, rl, "ERR %s: stage dir", name);
		return 0;
	}
	if (ipa_unpack(base + en->off, (size_t)en->len, err, sizeof(err)) != 0) {
		addres(res, rl, "ERR %s: %s", name, err);
		goto done;
	}
	DIR *d = opendir(STAGE "/Payload");
	struct dirent *de;
	while (d != NULL && (de = readdir(d)) != NULL) {
		size_t l = strlen(de->d_name);
		if (de->d_name[0] != '.' && l > 4 && strcmp(de->d_name + l - 4, ".app") == 0) {
			snprintf(app, sizeof(app), "%s", de->d_name);
			break;
		}
	}
	if (d != NULL) {
		closedir(d);
	}
	if (!app[0]) {
		addres(res, rl, "ERR %s: no Payload/*.app", name);
		goto done;
	}
	snprintf(src, sizeof(src), STAGE "/Payload/%s", app);
	snprintf(dst, sizeof(dst), "/Applications/%s", app);
	mkdir(APPMARKS, 0755);
	snprintf(mark, sizeof(mark), APPMARKS "/%s", app);
	nftw(src, perm_cb, 32, FTW_PHYS);
	struct stat st;
	int had = lstat(dst, &st) == 0;
	if (had) {
		if (stat(mark, &st) != 0) {
			addres(res, rl, "ERR %s: %s is a system app, not replaced", name, app);
			goto done;
		}
		rm_rf(OLDAPP);
		if (rename(dst, OLDAPP) != 0) {
			addres(res, rl, "ERR %s: move old %s: %s", name, app, strerror(errno));
			goto done;
		}
	}
	if (rename(src, dst) != 0) {
		addres(res, rl, "ERR %s: install %s: %s", name, app, strerror(errno));
		if (had) {
			rename(OLDAPP, dst);
		}
		goto done;
	}
	int fd = open(mark, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		write(fd, name, strlen(name));
		close(fd);
	}
	rm_rf(OLDAPP);
	addres(res, rl, "OK %s: /Applications/%s%s", name, app, had ? " (updated)" : "");
	ok = 1;
done:
	chdir("/");
	rm_rf(STAGE);
	return ok;
}

/* before launchd: install what Android queued; 1 when /Applications changed */
static int
inbox_install(void)
{
	struct stat st;
	struct ipa_hdr h;
	int fd = open(INBOX, O_RDWR);
	if (fd < 0) {
		return 0;
	}
	if (fstat(fd, &st) != 0 || pread(fd, &h, sizeof(h), 0) != (ssize_t)sizeof(h) ||
	    memcmp(h.magic, IPA_MAGIC, 8) != 0 || h.version != 1 || h.capacity != (uint64_t)st.st_size || h.state != 1) {
		close(fd);
		return 0;
	}
	say("ipa inbox: %u files queued (seq %llu)\n", h.count, (unsigned long long)h.seq);
	char res[4000] = "";
	int installed = 0;
	const uint8_t *base = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
	if (base == MAP_FAILED) {
		addres(res, sizeof(res), "ERR mmap: %s", strerror(errno));
	} else {
		umask(022);
		for (uint32_t i = 0; i < h.count && i < IPA_MAXENT; i++) {
			const struct ipa_ent *en = &h.ent[i];
			if (en->off < IPA_DATA || en->off % 4096 || en->len == 0 || en->off > (uint64_t)st.st_size ||
			    en->len > (uint64_t)st.st_size - en->off) {
				addres(res, sizeof(res), "ERR entry %u: bad range", i);
				continue;
			}
			installed += ipa_one(base, en, res, sizeof(res));
		}
		munmap((void *)base, (size_t)st.st_size);
	}
	uint8_t rb[4096];
	memset(rb, 0, sizeof(rb));
	memcpy(rb, RES_MAGIC, 8);
	memcpy(rb + 8, &h.seq, 8);
	memcpy(rb + 16, res, strlen(res) < 4000 ? strlen(res) : 4000);
	pwrite(fd, rb, sizeof(rb), 4096);
	h.state = 2;
	pwrite(fd, &h, sizeof(h), 0);
	fcntl(fd, F_FULLFSYNC);
	close(fd);
	sync();
	say("ipa inbox: %d installed\n", installed);
	return installed > 0;
}

/* in the session (after launchd): make the inbox once, contiguous, zero filled */
static void
inbox_ensure(void)
{
	struct stat st;
	struct ipa_hdr h;
	int fd = open(INBOX, O_RDONLY);
	if (fd >= 0) {
		int ok = fstat(fd, &st) == 0 && pread(fd, &h, sizeof(h), 0) == (ssize_t)sizeof(h) &&
		    memcmp(h.magic, IPA_MAGIC, 8) == 0 && h.version == 1 && h.capacity == (uint64_t)st.st_size;
		close(fd);
		if (ok) {
			return;
		}
	}
	struct statfs sf;
	if (statfs("/private/var", &sf) != 0) {
		return;
	}
	uint64_t fr = (uint64_t)sf.f_bavail * sf.f_bsize, cap = fr / 4;
	if (cap > (1ull << 30)) {
		cap = 1ull << 30;
	}
	cap &= ~((1ull << 20) - 1);
	if (cap < (64ull << 20)) {
		say("ipa inbox: only %llu MB free, not made\n", (unsigned long long)(fr >> 20));
		return;
	}
	unlink(INBOX);
	fd = open(INBOX, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (fd < 0) {
		return;
	}
	/* one extent if at all possible: Android reads only the 8 in the catalog record */
	int contig = 0;
	for (uint64_t c = cap; c >= (64ull << 20); c /= 2) {
		fstore_t fs = { F_ALLOCATECONTIG | F_ALLOCATEALL, F_PEOFPOSMODE, 0, (off_t)c, 0 };
		if (fcntl(fd, F_PREALLOCATE, &fs) == 0) {
			cap = c;
			contig = 1;
			break;
		}
	}
	if (!contig) {
		fstore_t fs = { F_ALLOCATEALL, F_PEOFPOSMODE, 0, (off_t)cap, 0 };
		fcntl(fd, F_PREALLOCATE, &fs);
	}
	say("ipa inbox: making %llu MB (contiguous %d)\n", (unsigned long long)(cap >> 20), contig);
	void *z = calloc(1, 1u << 20);
	for (uint64_t o = 0; z != NULL && o < cap; o += 1u << 20) {
		if (pwrite(fd, z, 1u << 20, (off_t)o) != (ssize_t)(1u << 20)) {
			say("ipa inbox: write: %s\n", strerror(errno));
			free(z);
			close(fd);
			unlink(INBOX);
			return;
		}
	}
	free(z);
	fcntl(fd, F_FULLFSYNC);
	memset(&h, 0, sizeof(h));
	memcpy(h.magic, IPA_MAGIC, 8);
	h.version = 1;
	arc4random_buf(h.cookie, sizeof(h.cookie));
	h.capacity = cap;
	pwrite(fd, &h, sizeof(h), 0);
	fcntl(fd, F_FULLFSYNC);
	close(fd);
	sync();
	say("ipa inbox: %llu MB ready\n", (unsigned long long)(cap >> 20));
}

/*
 * Every boot, before launchd: put a hidden Sileo back, install Test.app from the extra
 * archive, and drop the LaunchServices database when either changed what lsd should see.
 */
static void
boot_fixups(void)
{
	struct stat st;
	int drop = 0;
	unlink(FLAG);
	if (stat(HIDDEN, &st) == 0) {
		say("restore Sileo: %d\n", rename(HIDDEN, SILEO));
		drop = 1;
	}
	if (stat(EXTRA, &st) == 0) {
		int had = stat("/Applications/Test.app/Test", &st) == 0;
		chdir("/");
		umask(022);
		int r = unpack(EXTRA);
		unlink(EXTRA);
		if (!had && r == 0) {
			say("Test.app installed\n");
			drop = 1;
		}
	}
	if (inbox_install()) {
		drop = 1;
	}
	if (drop && stat(MARKER, &st) == 0) {
		say("launchservices reset: %d files\n", find_ls("/private/var", 9, 1));
		sync();
	}
}

static void
kill_named(const char *name)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
	size_t len = 0;
	if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0 || len == 0) {
		return;
	}
	len += 16 * sizeof(struct kinfo_proc);
	struct kinfo_proc *kp = malloc(len);
	if (kp == NULL) {
		return;
	}
	if (sysctl(mib, 3, kp, &len, NULL, 0) == 0) {
		for (size_t i = 0; i < len / sizeof(*kp); i++) {
			if (strncmp(kp[i].kp_proc.p_comm, name, MAXCOMLEN) == 0) {
				say("kill %s (%d): %d\n", name, kp[i].kp_proc.p_pid, kill(kp[i].kp_proc.p_pid, SIGKILL));
			}
		}
	}
	free(kp);
}

static int
proc_running(const char *name)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
	size_t len = 0;
	int hit = 0;
	if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0 || len == 0) {
		return 0;
	}
	len += 16 * sizeof(struct kinfo_proc);
	struct kinfo_proc *kp = malloc(len);
	if (kp == NULL) {
		return 0;
	}
	if (sysctl(mib, 3, kp, &len, NULL, 0) == 0) {
		for (size_t i = 0; i < len / sizeof(*kp); i++) {
			if (strncmp(kp[i].kp_proc.p_comm, name, MAXCOMLEN) == 0) {
				hit = 1;
			}
		}
	}
	free(kp);
	return hit;
}

/*
 * Tweak injection guard: launchd gets DYLD_INSERT_LIBRARIES=HOOK unless the user switched it
 * off or two boots in a row with it never had SpringBoard up for 30 s (late() clears HOOKCNT).
 */
static int
hook_enable(void)
{
	struct stat st;
	char b[16] = { 0 };
	unlink(HOOKLOG);
	if (stat(HOOK, &st) != 0) {
		say("tweaks: no %s\n", HOOK);
		return 0;
	}
	if (stat(HOOKOFF, &st) == 0) {
		say("tweaks: off (%s)\n", HOOKOFF);
		return 0;
	}
	int fd = open(HOOKCNT, O_RDONLY);
	int n = 0;
	if (fd >= 0) {
		if (read(fd, b, sizeof(b) - 1) > 0) {
			n = atoi(b);
		}
		close(fd);
	}
	if (n >= 2) {
		say("tweaks: safe mode, %d boots without SpringBoard (rm %s to retry)\n", n, HOOKCNT);
		return 0;
	}
	fd = open(HOOKCNT, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0) {
		snprintf(b, sizeof(b), "%d\n", n + 1);
		write(fd, b, strlen(b));
		fsync(fd);
		close(fd);
	}
	say("tweaks: inject %s into launchd (try %d)\n", HOOK, n + 1);
	return 1;
}

static void
hook_ok(void)
{
	struct stat st;
	if (stat(HOOKCNT, &st) != 0) {
		return;
	}
	for (int t = 0, up = 0; t < 300; t++) {
		up = proc_running("SpringBoard") ? up + 1 : 0;
		if (up >= 30) {
			unlink(HOOKCNT);
			sync();
			say("tweaks: SpringBoard up, boot ok\n");
			sleep(15);      /* sweethook's status file in SpringBoard */
			char sb[300] = { 0 };
			int fd = open(HOOKSB, O_RDONLY);
			if (fd >= 0) {
				read(fd, sb, sizeof(sb) - 1);
				close(fd);
			}
			say("tweaks: sb: %s\n", sb[0] ? sb : "(no status file)");
			sync();
			return;
		}
		sleep(1);
	}
	say("tweaks: no SpringBoard after 5 min\n");
}

/*
 * GPU userland test (gpu/rgprobe): if the kernel wrote RGPROBE (every-boot file in the GPU test blob),
 * run it; its stdout goes to RGLOG (Android: ipabox cat), its lines also to the console.
 */
#define RGPROBE "/usr/libexec/rgprobe"
#define RGLOG   "/private/var/.sweet-rgprobe-log"
static void
rgprobe_run(void)
{
	struct stat st;
	if (stat(RGPROBE, &st) != 0) {
		return;
	}
	chmod(RGPROBE, 0755);
	unlink(RGLOG);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 1, RGLOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
	posix_spawn_file_actions_adddup2(&fa, 1, 2);
	char *av[] = { RGPROBE, NULL };
	char *ev[] = { NULL };
	pid_t pid;
	int r = posix_spawn(&pid, RGPROBE, &fa, NULL, av, ev);
	say("rgprobe: spawn %d\n", r);
	if (r == 0) {
		int status = 0;
		waitpid(pid, &status, 0);
		say("rgprobe: exit %#x\n", status);
		sync();
	}
}

/*
 * Root watcher for the session (a child of launchd once PID 1 execs it): when Test.app
 * drops FLAG, hide Sileo until the next boot (boot_fixups puts it back).
 */
static void
late(void)
{
	struct stat st;
	if (fork() == 0) {
		hook_ok();
		_exit(0);
	}
	sleep(20);
	if (fork() == 0) {
		rgprobe_run();
		_exit(0);
	}
	inbox_ensure();
	for (;;) {
		sleep(1);
		if (stat(FLAG, &st) != 0) {
			continue;
		}
		unlink(FLAG);
		int r = rename(SILEO, HIDDEN);
		say("remove jailbreak: hide Sileo: %d\n", r);
		if (r == 0) {
			say("launchservices reset: %d files\n", find_ls("/private/var", 9, 1));
			sync();
			kill_named("lsd");
			sleep(1);
			kill_named("SpringBoard");
		}
	}
}

/*
 * Wi-Fi: DHCP for en0 (v3.4).
 *
 * The kernel joins the network by itself (TopazModem + topaz_sta.c) and reports the link up, but nothing
 * asks configd's IPConfiguration to configure en0. That needs a bootstrap port from launchd, which a child
 * of PID 1 forked before launchd has not got. So PID 1 adds a job to launchd's job cache
 * (/System/Library/xpc/launchd.plist, what iOS 16's launchd reads) that runs "/usr/libexec/sweetinit wifi":
 * wait for en0 and its link, give configd 20 s to configure it itself, otherwise send
 * ipconfig_set_service("en0", {ConfigMethod = DHCP}) (bootp's ipconfig.defs, subsystem 20000, msgh_id
 * 20011), then wait for an address and try DNS + TCP. Lines go to the console and to WIFILOG
 * (Android: ipabox cat). Boot-arg sweetdhcp=0: the job does nothing.
 * CoreFoundation is dlopen()ed, never linked: PID 1 must not load it.
 */
#define LDPLIST "/System/Library/xpc/launchd.plist"
#define LDBACK  "/System/Library/xpc/launchd.plist.sweet-orig"
#define LDKEY   "/System/Library/LaunchDaemons/com.sweet.wifi.plist"
#define WIFILOG "/private/var/.sweet-wifi-log"

#define CFN(fn) static __typeof__(&fn) p_##fn
CFN(CFDataCreate);
CFN(CFDataGetBytePtr);
CFN(CFDataGetLength);
CFN(CFPropertyListCreateWithData);
CFN(CFPropertyListCreateData);
CFN(CFDictionaryGetValue);
CFN(CFDictionarySetValue);
CFN(CFDictionaryCreateMutable);
CFN(CFArrayCreate);
CFN(CFStringCreateWithCString);
CFN(CFGetTypeID);
CFN(CFDictionaryGetTypeID);
CFN(CFRelease);
static const CFDictionaryKeyCallBacks *p_keycb;
static const CFDictionaryValueCallBacks *p_valcb;
static const CFArrayCallBacks *p_arrcb;
static const CFBooleanRef *p_true;

static int
cf_load(void)
{
	void *h = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_NOW);
	if (h == NULL) {
		return 0;
	}
#define CFL(fn) if ((p_##fn = (__typeof__(&fn))dlsym(h, #fn)) == NULL) return 0
	CFL(CFDataCreate);
	CFL(CFDataGetBytePtr);
	CFL(CFDataGetLength);
	CFL(CFPropertyListCreateWithData);
	CFL(CFPropertyListCreateData);
	CFL(CFDictionaryGetValue);
	CFL(CFDictionarySetValue);
	CFL(CFDictionaryCreateMutable);
	CFL(CFArrayCreate);
	CFL(CFStringCreateWithCString);
	CFL(CFGetTypeID);
	CFL(CFDictionaryGetTypeID);
	CFL(CFRelease);
	p_keycb = dlsym(h, "kCFTypeDictionaryKeyCallBacks");
	p_valcb = dlsym(h, "kCFTypeDictionaryValueCallBacks");
	p_arrcb = dlsym(h, "kCFTypeArrayCallBacks");
	p_true = dlsym(h, "kCFBooleanTrue");
	return p_keycb != NULL && p_valcb != NULL && p_arrcb != NULL && p_true != NULL;
}

static CFStringRef
cfs(const char *s)
{
	return p_CFStringCreateWithCString(NULL, s, kCFStringEncodingUTF8);
}

static void *
read_all(const char *path, size_t *size)
{
	int fd = open(path, O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 64 * 1024 * 1024) {
		if (fd >= 0) {
			close(fd);
		}
		return NULL;
	}
	char *buf = malloc((size_t)st.st_size);
	size_t got = 0;
	while (buf != NULL && got < (size_t)st.st_size) {
		ssize_t r = read(fd, buf + got, (size_t)st.st_size - got);
		if (r <= 0) {
			free(buf);
			buf = NULL;
			break;
		}
		got += (size_t)r;
	}
	close(fd);
	*size = got;
	return buf;
}

static int
write_all(const char *path, const void *data, size_t size)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		return -1;
	}
	size_t put = 0;
	while (put < size) {
		ssize_t w = write(fd, (const char *)data + put, size - put);
		if (w <= 0) {
			close(fd);
			return -1;
		}
		put += (size_t)w;
	}
	fsync(fd);
	close(fd);
	return 0;
}

/* In a child of PID 1, before launchd: add the job once. A bad write is undone from the backup. */
static void
wifi_job_install(void)
{
	size_t size = 0;
	void *raw = read_all(LDPLIST, &size);
	if (raw == NULL) {
		say("wifi: no %s\n", LDPLIST);
		return;
	}
	if (memmem(raw, size, "com.sweet.wifi", 14) != NULL) {
		free(raw);
		return;                         /* there already */
	}
	if (!cf_load()) {
		say("wifi: no CoreFoundation\n");
		free(raw);
		return;
	}
	CFDataRef data = p_CFDataCreate(NULL, raw, (CFIndex)size);
	CFPropertyListFormat format = 0;
	CFMutableDictionaryRef top = (CFMutableDictionaryRef)p_CFPropertyListCreateWithData(NULL, data,
	    kCFPropertyListMutableContainers, &format, NULL);
	p_CFRelease(data);
	CFStringRef k_ld = cfs("LaunchDaemons");
	CFMutableDictionaryRef jobs = top != NULL && p_CFGetTypeID(top) == p_CFDictionaryGetTypeID() ?
	    (CFMutableDictionaryRef)p_CFDictionaryGetValue(top, k_ld) : NULL;
	if (jobs == NULL || p_CFGetTypeID(jobs) != p_CFDictionaryGetTypeID()) {
		say("wifi: %s has no LaunchDaemons\n", LDPLIST);
		free(raw);
		return;
	}
	CFMutableDictionaryRef job = p_CFDictionaryCreateMutable(NULL, 0, p_keycb, p_valcb);
	CFStringRef args[2] = { cfs("/usr/libexec/sweetinit"), cfs("wifi") };
	CFArrayRef argv = p_CFArrayCreate(NULL, (const void **)args, 2, p_arrcb);
	p_CFDictionarySetValue(job, cfs("Label"), cfs("com.sweet.wifi"));
	p_CFDictionarySetValue(job, cfs("ProgramArguments"), argv);
	p_CFDictionarySetValue(job, cfs("RunAtLoad"), *p_true);
	p_CFDictionarySetValue(job, cfs("UserName"), cfs("root"));
	p_CFDictionarySetValue(job, cfs("StandardOutPath"), cfs("/dev/console"));
	p_CFDictionarySetValue(job, cfs("StandardErrorPath"), cfs("/dev/console"));
	p_CFDictionarySetValue(jobs, cfs(LDKEY), job);
	CFDataRef out = p_CFPropertyListCreateData(NULL, top, format, 0, NULL);
	if (out == NULL) {
		say("wifi: could not serialize the job cache\n");
		free(raw);
		return;
	}
	struct stat st;
	if (stat(LDBACK, &st) != 0 && write_all(LDBACK, raw, size) != 0) {
		say("wifi: no backup, job not added\n");
		free(raw);
		return;
	}
	free(raw);
	const UInt8 *bytes = p_CFDataGetBytePtr(out);
	size_t n = (size_t)p_CFDataGetLength(out);
	/* check that what goes in reads back with the job */
	CFDataRef back = p_CFDataCreate(NULL, bytes, (CFIndex)n);
	CFPropertyListRef check = p_CFPropertyListCreateWithData(NULL, back, 0, NULL, NULL);
	int ok = check != NULL && memmem(bytes, n, "com.sweet.wifi", 14) != NULL;
	if (!ok) {
		say("wifi: serialized cache does not read back, job not added\n");
		return;
	}
	if (write_all(LDPLIST ".sweet-new", bytes, n) == 0 && rename(LDPLIST ".sweet-new", LDPLIST) == 0) {
		sync();
		say("wifi: job com.sweet.wifi added to launchd's cache (%zu -> %zu bytes, format %d)\n", size, n, (int)format);
	} else {
		say("wifi: writing the job cache failed: %d\n", errno);
		unlink(LDPLIST ".sweet-new");
	}
}

/*
 * configd never made a network set on this root: preferences.plist has only "System", so en0 (known to it
 * from NetworkInterfaces.plist, type IEEE80211) has no service, IPConfiguration never runs DHCP for it by
 * itself and wifid does not take the interface for usable. Write the default set a stock iPhone has: one
 * "Wi-Fi" service on en0 (IPv4 DHCP, IPv6 automatic). Only when there is no service yet; backup kept.
 */
#define SCPREFS "/private/var/preferences/SystemConfiguration/preferences.plist"
#define SCBACK  "/private/var/preferences/SystemConfiguration/preferences.plist.sweet-orig"
#define SC_SET  "5E6E7A11-0000-4000-8000-5357EE7A5E70"
#define SC_SVC  "5E6E7A11-0001-4000-8000-5357EE7A5E71"

static CFMutableDictionaryRef
cfd(void)
{
	return p_CFDictionaryCreateMutable(NULL, 0, p_keycb, p_valcb);
}

static void
cfset(CFMutableDictionaryRef d, const char *k, CFTypeRef v)
{
	CFStringRef key = cfs(k);
	p_CFDictionarySetValue(d, key, v);
	p_CFRelease(key);
}

static void
wifi_prefs_install(void)
{
	size_t size = 0;
	void *raw = read_all(SCPREFS, &size);
	if (raw != NULL && memmem(raw, size, "NetworkServices", 15) != NULL) {
		free(raw);
		return;                         /* configd (or we) made one already */
	}
	if (!cf_load()) {
		free(raw);
		return;
	}
	CFMutableDictionaryRef top = NULL;
	CFPropertyListFormat format = kCFPropertyListBinaryFormat_v1_0;
	if (raw != NULL) {
		CFDataRef data = p_CFDataCreate(NULL, raw, (CFIndex)size);
		top = (CFMutableDictionaryRef)p_CFPropertyListCreateWithData(NULL, data, kCFPropertyListMutableContainers, &format, NULL);
		p_CFRelease(data);
		if (top != NULL && p_CFGetTypeID(top) != p_CFDictionaryGetTypeID()) {
			top = NULL;
		}
	}
	if (top == NULL) {
		top = cfd();            /* configd adds __VERSION__ itself */
	}
	/* the service */
	CFMutableDictionaryRef svc = cfd(), v4 = cfd(), v6 = cfd(), ifc = cfd(), px = cfd();
	cfset(v4, "ConfigMethod", cfs("DHCP"));
	cfset(v6, "ConfigMethod", cfs("Automatic"));
	cfset(ifc, "DeviceName", cfs("en0"));
	cfset(ifc, "Hardware", cfs("AirPort"));
	cfset(ifc, "Type", cfs("Ethernet"));
	cfset(ifc, "UserDefinedName", cfs("Wi-Fi"));
	cfset(svc, "DNS", cfd());
	cfset(svc, "IPv4", v4);
	cfset(svc, "IPv6", v6);
	cfset(svc, "Interface", ifc);
	cfset(svc, "Proxies", px);
	cfset(svc, "UserDefinedName", cfs("Wi-Fi"));
	CFMutableDictionaryRef services = cfd();
	cfset(services, SC_SVC, svc);
	cfset(top, "NetworkServices", services);
	/* the set that links it */
	CFMutableDictionaryRef set = cfd(), net = cfd(), glob = cfd(), gv4 = cfd(), link = cfd(), sset = cfd(), sets = cfd();
	CFStringRef order[1] = { cfs(SC_SVC) };
	cfset(gv4, "ServiceOrder", p_CFArrayCreate(NULL, (const void **)order, 1, p_arrcb));
	cfset(glob, "IPv4", gv4);
	cfset(net, "Global", glob);
	cfset(link, "__LINK__", cfs("/NetworkServices/" SC_SVC));
	cfset(sset, SC_SVC, link);
	cfset(net, "Service", sset);
	cfset(set, "Network", net);
	cfset(set, "UserDefinedName", cfs("Automatic"));
	cfset(sets, SC_SET, set);
	cfset(top, "Sets", sets);
	cfset(top, "CurrentSet", cfs("/Sets/" SC_SET));
	CFDataRef out = p_CFPropertyListCreateData(NULL, top, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
	if (out == NULL) {
		say("wifi: preferences.plist: could not serialize\n");
		free(raw);
		return;
	}
	struct stat st;
	if (raw != NULL && stat(SCBACK, &st) != 0) {
		write_all(SCBACK, raw, size);
	}
	free(raw);
	const UInt8 *bytes = p_CFDataGetBytePtr(out);
	size_t n = (size_t)p_CFDataGetLength(out);
	if (write_all(SCPREFS ".sweet-new", bytes, n) == 0 && rename(SCPREFS ".sweet-new", SCPREFS) == 0) {
		sync();
		say("wifi: preferences.plist: Wi-Fi service on en0 added (%zu -> %zu bytes)\n", size, n);
	} else {
		say("wifi: preferences.plist: write failed %d\n", errno);
		unlink(SCPREFS ".sweet-new");
	}
}

static double
now_s(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return tv.tv_sec + tv.tv_usec / 1e6;
}

static void
wsay(const char *fmt, ...)
{
	char buf[400];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	say("wifi: %s", buf);
	int fd = open(WIFILOG, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (fd >= 0) {
		write(fd, buf, strlen(buf));
		fsync(fd);
		close(fd);
	}
}

struct sw_ifmediareq {
	char ifm_name[IFNAMSIZ];
	int ifm_current, ifm_mask, ifm_status, ifm_active, ifm_count;
	int *ifm_ulist;
} __attribute__((packed, aligned(4)));
#define SW_SIOCGIFMEDIA _IOWR('i', 56, struct sw_ifmediareq)

static int
link_active(const char *ifname)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct sw_ifmediareq m;
	memset(&m, 0, sizeof(m));
	strlcpy(m.ifm_name, ifname, sizeof(m.ifm_name));
	int r = s >= 0 && ioctl(s, SW_SIOCGIFMEDIA, &m) == 0;
	if (s >= 0) {
		close(s);
	}
	return r && (m.ifm_status & 0x3) == 0x3;      /* IFM_AVALID | IFM_ACTIVE */
}

static int
ipv4_of(const char *ifname, char *out, size_t size)
{
	struct ifaddrs *list = NULL;
	int found = 0;
	if (getifaddrs(&list) != 0) {
		return 0;
	}
	for (struct ifaddrs *a = list; a != NULL; a = a->ifa_next) {
		if (a->ifa_addr != NULL && a->ifa_addr->sa_family == AF_INET && strcmp(a->ifa_name, ifname) == 0) {
			inet_ntop(AF_INET, &((struct sockaddr_in *)a->ifa_addr)->sin_addr, out, (socklen_t)size);
			found = 1;
			break;
		}
	}
	freeifaddrs(list);
	return found;
}

extern mach_port_t bootstrap_port;
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);

#pragma pack(push, 4)
struct set_request {
	mach_msg_header_t head;
	mach_msg_body_t body;
	mach_msg_ool_descriptor_t method;
	NDR_record_t ndr;
	char name[16];
	mach_msg_type_number_t method_length;
};
struct set_reply {
	mach_msg_header_t head;
	NDR_record_t ndr;
	kern_return_t result;
	char service[128];
	int status;
	mach_msg_max_trailer_t trailer;
};
#pragma pack(pop)

static void
dhcp(const char *ifname)
{
	static const char method[] =
	    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	    "<plist version=\"1.0\"><dict><key>ConfigMethod</key><string>DHCP</string></dict></plist>\n";
	const void *bytes = method;
	size_t length = sizeof(method) - 1;
	CFDataRef bin = NULL;
	/* the binary form, as net_test sent it, when CoreFoundation is there */
	if (cf_load()) {
		CFMutableDictionaryRef d = p_CFDictionaryCreateMutable(NULL, 0, p_keycb, p_valcb);
		p_CFDictionarySetValue(d, cfs("ConfigMethod"), cfs("DHCP"));
		bin = p_CFPropertyListCreateData(NULL, d, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
		if (bin != NULL) {
			bytes = p_CFDataGetBytePtr(bin);
			length = (size_t)p_CFDataGetLength(bin);
		}
	}
	mach_port_t server = MACH_PORT_NULL, reply_port = mig_get_reply_port();
	union {
		struct set_request request;
		struct set_reply reply;
	} m;
	kern_return_t kr = bootstrap_look_up(bootstrap_port, "com.apple.network.IPConfiguration", &server);
	if (kr != KERN_SUCCESS) {
		wsay("dhcp: no IPConfiguration service: %#x (bootstrap port %#x)\n", kr, bootstrap_port);
		return;
	}
	memset(&m, 0, sizeof(m));
	m.request.head.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
	m.request.head.msgh_size = sizeof(m.request);
	m.request.head.msgh_remote_port = server;
	m.request.head.msgh_local_port = reply_port;
	m.request.head.msgh_id = 20011;
	m.request.body.msgh_descriptor_count = 1;
	m.request.method.address = (void *)bytes;
	m.request.method.size = (mach_msg_size_t)length;
	m.request.method.deallocate = FALSE;
	m.request.method.copy = MACH_MSG_VIRTUAL_COPY;
	m.request.method.type = MACH_MSG_OOL_DESCRIPTOR;
	m.request.ndr = NDR_record;
	strlcpy(m.request.name, ifname, sizeof(m.request.name));
	m.request.method_length = (mach_msg_type_number_t)length;
	kr = mach_msg(&m.request.head, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, sizeof(m.request), sizeof(m),
	    reply_port, 30000, MACH_PORT_NULL);
	if (kr != KERN_SUCCESS) {
		wsay("dhcp: message failed: %#x\n", kr);
	} else if (m.reply.result != KERN_SUCCESS) {
		wsay("dhcp: IPConfiguration refused the message: %d\n", m.reply.result);
	} else {
		m.reply.service[sizeof(m.reply.service) - 1] = 0;
		wsay("dhcp: setservice %s DHCP (%s plist): status %d, service %s\n", ifname, bin ? "binary" : "xml",
		    m.reply.status, m.reply.service);
	}
}

static int
boot_arg(const char *name, int dflt)
{
	char args[1024] = "";
	size_t size = sizeof(args) - 1;
	if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) != 0) {
		return dflt;
	}
	size_t n = strlen(name);
	for (char *w = strtok(args, " "); w != NULL; w = strtok(NULL, " ")) {
		if (strncmp(w, name, n) == 0 && w[n] == '=') {
			return atoi(w + n + 1);
		}
	}
	return dflt;
}

/* DNS + one TCP connection, to show the path works. Logs no names of the user's network. */
static void
net_check(void)
{
	static const char *const hosts[] = { "captive.apple.com", "www.google.com" };
	for (int i = 0; i < 2; i++) {
		struct addrinfo hints, *res = NULL;
		memset(&hints, 0, sizeof(hints));
		hints.ai_family = AF_INET;
		hints.ai_socktype = SOCK_STREAM;
		double t = now_s();
		int e = getaddrinfo(hosts[i], "80", &hints, &res);
		if (e != 0 || res == NULL) {
			wsay("dns %s: error %d after %.1f s\n", hosts[i], e, now_s() - t);
			continue;
		}
		char a[64] = "";
		inet_ntop(AF_INET, &((struct sockaddr_in *)res->ai_addr)->sin_addr, a, sizeof(a));
		int s = socket(AF_INET, SOCK_STREAM, 0);
		struct timeval tv = { 10, 0 };
		setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
		setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
		int c = connect(s, res->ai_addr, res->ai_addrlen);
		int got = -1;
		if (c == 0) {
			char req[128], resp[64];
			snprintf(req, sizeof(req), "HEAD / HTTP/1.0\r\nHost: %s\r\n\r\n", hosts[i]);
			write(s, req, strlen(req));
			got = (int)read(s, resp, sizeof(resp) - 1);
			if (got > 0) {
				resp[got] = 0;
				char *nl = strchr(resp, '\r');
				if (nl != NULL) {
					*nl = 0;
				}
				wsay("http %s (%s): \"%s\" after %.1f s\n", hosts[i], a, resp, now_s() - t);
			}
		}
		if (got <= 0) {
			wsay("tcp %s (%s): connect %d errno %d read %d\n", hosts[i], a, c, errno, got);
		}
		close(s);
		freeaddrinfo(res);
	}
}

/* The request Settings' Wi-Fi switch ends in (wifid -> IO80211.framework -> SIOCSA80211 POWER). */
struct sw_a80211req {
	char name[16];
	int32_t type, val;
	uint32_t len;
	uint64_t data __attribute__((aligned(8)));
};
#define SW_SIOCSA80211 0x802869c8u

static int
a80211_power(int on)
{
	struct { uint32_t version, radios, state[4]; } p = { 1, 1, { on ? 1u : 0u } };
	struct sw_a80211req r;
	memset(&r, 0, sizeof(r));
	strlcpy(r.name, "en0", sizeof(r.name));
	r.type = 19;
	r.len = sizeof(p);
	r.data = (uint64_t)(uintptr_t)&p;
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0) {
		return errno;
	}
	int e = ioctl(s, SW_SIOCSA80211, &r) == 0 ? 0 : errno;
	close(s);
	return e;
}

/* sweetpwtest=1: off for 8 s, then on; the link and the address have to come back by themselves */
static void
power_test(void)
{
	char a[64];
	double t = now_s();
	wsay("power test: off -> %d\n", a80211_power(0));
	while (link_active("en0") && now_s() - t < 10) {
		usleep(200000);
	}
	wsay("power test: link %s %.1f s after off\n", link_active("en0") ? "STILL UP" : "down", now_s() - t);
	sleep(8);
	t = now_s();
	wsay("power test: on -> %d\n", a80211_power(1));
	while (!link_active("en0") && now_s() - t < 90) {
		usleep(500000);
	}
	if (!link_active("en0")) {
		wsay("power test: no link 90 s after on\n");
		return;
	}
	wsay("power test: link back after %.1f s\n", now_s() - t);
	while (!ipv4_of("en0", a, sizeof(a)) && now_s() - t < 120) {
		usleep(500000);
	}
	wsay("power test: IPv4 %s after %.1f s\n", ipv4_of("en0", a, sizeof(a)) ? "back" : "NOT back", now_s() - t);
	sleep(3);
	net_check();
}

static int
wifi_job(void)
{
	char a[64];
	double t0 = now_s();
	unlink(WIFILOG);
	if (boot_arg("sweetdhcp", 1) == 0) {
		wsay("job off (sweetdhcp=0)\n");
		return 0;
	}
	wsay("job started, bootstrap port %#x\n", bootstrap_port);
	while (if_nametoindex("en0") == 0) {
		if (now_s() - t0 > 240) {
			wsay("no en0 after 240 s\n");
			return 0;
		}
		usleep(500000);
	}
	wsay("en0 there after %.1f s\n", now_s() - t0);
	double tl = now_s();
	while (!link_active("en0")) {
		if (now_s() - tl > 240) {
			wsay("en0 link not active after 240 s\n");
			return 0;
		}
		usleep(500000);
	}
	wsay("en0 link active after %.1f s\n", now_s() - t0);
	double tw = now_s();
	int have = 0;
	/* configd's own Wi-Fi service (wifi_prefs_install) runs DHCP by itself, and it has to be the one that
	 * does: wifid ticks the network only when the address is under a service naming en0. Give it longer. */
	size_t psz = 0;
	char *prefs = read_all(SCPREFS, &psz);
	int svc = prefs != NULL && memmem(prefs, psz, SC_SVC, strlen(SC_SVC)) != NULL;
	free(prefs);
	int wait = boot_arg("sweetdhcpwait", svc ? 75 : 20);
	wsay("configd Wi-Fi service %s; waiting up to %d s for its DHCP\n", svc ? "present" : "absent", wait);
	while (!(have = ipv4_of("en0", a, sizeof(a))) && now_s() - tw < wait) {
		usleep(500000);
	}
	if (have) {
		wsay("en0 already has IPv4 %s (configd did it) after %.1f s\n", a, now_s() - t0);
	} else {
		wsay("no IPv4 on en0 from configd after %.0f s: asking for DHCP\n", now_s() - tw);
		dhcp("en0");
		double td = now_s();
		while (!(have = ipv4_of("en0", a, sizeof(a))) && now_s() - td < 90) {
			usleep(500000);
		}
		if (!have) {
			wsay("still no IPv4 on en0 90 s after the DHCP request\n");
			return 0;
		}
		wsay("en0 IPv4 %s after %.1f s (%.1f s after the request)\n", a, now_s() - t0, now_s() - td);
	}
	sleep(3);
	net_check();
	if (boot_arg("sweetpwtest", 0) != 0) {
		power_test();
	}
	return 0;
}

int
main(int argc, char *argv[])
{
	if (getpid() != 1) {
		/* run as a launchd job (wifi_job_install) */
		if (argc > 1 && strcmp(argv[1], "wifi") == 0) {
			return wifi_job();
		}
		return 0;
	}
	pid_t c = fork();
	if (c == 0) {
		install();
		reset_ls_once();
		boot_fixups();
		wifi_job_install();
		if (boot_arg("sweetscprefs", 1) != 0) {
			wifi_prefs_install();
		}
		_exit(0);
	}
	if (c > 0) {
		int status = 0;
		waitpid(c, &status, 0);
	}
	int hook = hook_enable();
	if (fork() == 0) {
		setsid();
		late();
		_exit(0);
	}
	if (hook) {
		setenv("DYLD_INSERT_LIBRARIES", HOOK, 1);
	}
	argv[0] = "/sbin/launchd";
	execv("/sbin/launchd", argv);
	return 1;
}

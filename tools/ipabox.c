/*
 * ipabox: put .ipa files into the iOS app inbox, from Android.
 *
 * The iOS root is the pinned file /data/volcano/iosroot.img (HFS+, written
 * raw on userdata by its extents, see pinwrite.sh). sweetinit on iOS keeps a
 * preallocated file /private/var/.sweet-ipa-inbox.bin in that volume; at the
 * next iOS boot it installs what the header lists into /Applications.
 *
 * This tool finds the inbox through the HFS+ catalog (read only), checks the
 * header iOS wrote (magic + cookie) and only then writes, and only inside the
 * inbox file's own blocks: header block 0 and the data area from 8 KiB.
 *
 *   ipabox MAPFILE DEVICE status
 *   ipabox MAPFILE DEVICE put FILE...     (no FILE: clear the queue)
 *
 * MAPFILE: "pinfile map" of iosroot.img ("ext LOGICAL PHYSICAL LENGTH FLAGS").
 * Static aarch64:  aarch64-linux-gnu-gcc -static -O2 -o ipabox ipabox.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define INBOX_NAME  ".sweet-ipa-inbox.bin"
#define IPA_MAGIC   "SWIPAIN1"
#define RES_MAGIC   "SWIPARS1"
#define DATA_OFF    8192u
#define MAX_ENT     24

struct ipa_ent { uint64_t off, len; char name[112]; };
struct ipa_hdr {
	char magic[8];
	uint32_t version, state;        /* state: 0 empty, 1 pending (Android), 2 done (iOS) */
	uint8_t cookie[16];
	uint64_t capacity, seq;
	uint32_t count, rsv;
	struct ipa_ent ent[MAX_ENT];
};

struct ext { uint64_t l, p, n; };
static struct ext *ext;
static unsigned next;
static uint64_t img_size;
static int dev = -1;

static void
die(const char *fmt, const char *a)
{
	printf("error=");
	printf(fmt, a);
	printf("\n");
	exit(1);
}

static void
load_map(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		die("no map %s", path);
	}
	char line[256];
	unsigned cap = 0;
	while (fgets(line, sizeof(line), f)) {
		unsigned long long l, p, n;
		unsigned fl;
		if (sscanf(line, "ext %llu %llu %llu %x", &l, &p, &n, &fl) != 4) {
			continue;
		}
		if (l != img_size || (l | p | n) % 4096 || n == 0) {
			die("bad map line %s", line);
		}
		if (next == cap) {
			cap = cap ? 2 * cap : 1024;
			ext = realloc(ext, cap * sizeof(*ext));
		}
		ext[next++] = (struct ext){ l, p, n };
		img_size = l + n;
	}
	fclose(f);
	if (!next) {
		die("empty map %s", path);
	}
}

/* image offset -> device offset, and the bytes contiguous from there */
static uint64_t
img2dev(uint64_t off, uint64_t *run)
{
	unsigned lo = 0, hi = next;
	while (hi - lo > 1) {
		unsigned mid = (lo + hi) / 2;
		if (ext[mid].l <= off) {
			lo = mid;
		} else {
			hi = mid;
		}
	}
	*run = ext[lo].l + ext[lo].n - off;
	return ext[lo].p + (off - ext[lo].l);
}

static void
img_rw(int wr, uint64_t off, void *buf, uint64_t len)
{
	if (off > img_size || len > img_size - off) {
		die("outside the image%s", "");
	}
	for (uint64_t done = 0; done < len;) {
		uint64_t run, d = img2dev(off + done, &run);
		size_t n = (size_t)(len - done < run ? len - done : run);
		ssize_t r = wr ? pwrite(dev, (uint8_t *)buf + done, n, (off_t)d) : pread(dev, (uint8_t *)buf + done, n, (off_t)d);
		if (r != (ssize_t)n) {
			die("device io: %s", strerror(errno));
		}
		done += n;
	}
}

static uint16_t be16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)be16(p) << 16 | be16(p + 2); }
static uint64_t be64(const uint8_t *p) { return (uint64_t)be32(p) << 32 | be32(p + 4); }

/* an HFS+ fork: up to 8 extents in allocation blocks */
struct fork { uint64_t size; uint32_t n; uint32_t start[8], count[8]; };
static uint32_t blksz;

static void
fork_parse(struct fork *f, const uint8_t *p)
{
	f->size = be64(p);
	uint32_t total = be32(p + 12), sum = 0;
	f->n = 0;
	for (int i = 0; i < 8; i++) {
		f->start[i] = be32(p + 16 + 8 * i);
		f->count[i] = be32(p + 20 + 8 * i);
		if (f->count[i]) {
			sum += f->count[i];
			f->n = i + 1;
		}
	}
	if (sum != total || (uint64_t)total * blksz < f->size) {
		die("fork has overflow extents%s", "");
	}
}

/* fork offset -> image offset, bytes contiguous */
static uint64_t
fork2img(const struct fork *f, uint64_t off, uint64_t *run)
{
	uint64_t base = 0;
	for (uint32_t i = 0; i < f->n; i++) {
		uint64_t len = (uint64_t)f->count[i] * blksz;
		if (off < base + len) {
			*run = base + len - off;
			return (uint64_t)f->start[i] * blksz + (off - base);
		}
		base += len;
	}
	die("offset outside the fork%s", "");
	return 0;
}

static void
fork_rw(const struct fork *f, int wr, uint64_t off, void *buf, uint64_t len)
{
	if (off > f->size || len > f->size - off) {
		die("outside the inbox%s", "");
	}
	for (uint64_t done = 0; done < len;) {
		uint64_t run, io = fork2img(f, off + done, &run);
		uint64_t n = len - done < run ? len - done : run;
		img_rw(wr, io, (uint8_t *)buf + done, n);
		done += n;
	}
}

static struct fork inbox;

/* catalog leaf scan: data forks of every file record named `want` (count returned, first kept) */
static unsigned
find_file(const char *want, struct fork *out)
{
	uint8_t vh[4096];
	img_rw(0, 0, vh, sizeof(vh));
	const uint8_t *h = vh + 1024;
	if (be16(h) != 0x482b && be16(h) != 0x4858) {
		die("iOS root is not HFS+%s", "");
	}
	blksz = be32(h + 40);
	if (blksz < 512 || blksz > 65536 || blksz & (blksz - 1)) {
		die("odd HFS block size%s", "");
	}
	struct fork cat;
	fork_parse(&cat, h + 272);

	uint8_t hdr[512];
	fork_rw(&cat, 0, 0, hdr, sizeof(hdr));
	uint32_t node = be32(hdr + 24), total = be32(hdr + 36);
	uint16_t nsz = be16(hdr + 32);
	if (nsz < 512 || nsz > 32768) {
		die("odd catalog node size%s", "");
	}
	uint8_t *nb = malloc(nsz);
	unsigned wl = (unsigned)strlen(want), found = 0;
	for (uint32_t steps = 0; node && steps <= total; steps++) {
		fork_rw(&cat, 0, (uint64_t)node * nsz, nb, nsz);
		if ((int8_t)nb[8] != -1) {
			die("catalog leaf chain broken%s", "");
		}
		uint16_t nrec = be16(nb + 10);
		for (uint16_t i = 0; i < nrec; i++) {
			uint16_t ro = be16(nb + nsz - 2 * (i + 1));
			if (ro < 14 || ro + 8u > nsz) {
				break;
			}
			const uint8_t *r = nb + ro;
			uint16_t kl = be16(r), nl = be16(r + 6);
			if (kl < 6 || ro + 2u + kl + 2u > nsz || nl != wl) {
				continue;
			}
			int same = 1;
			for (unsigned c = 0; c < wl && same; c++) {
				same = be16(r + 8 + 2 * c) == (uint8_t)want[c];
			}
			const uint8_t *d = r + 2 + kl;
			if (!same || be16(d) != 2 || ro + 2u + kl + 248u > nsz) {
				continue;
			}
			if (found++ == 0) {
				fork_parse(out, d + 88);
			}
		}
		node = be32(nb);
	}
	free(nb);
	return found;
}

static void
find_inbox(void)
{
	unsigned found = find_file(INBOX_NAME, &inbox);
	if (found != 1) {
		printf("error=inbox not found (%u): boot iOS once and wait a minute\n", found);
		exit(3);
	}
	if (inbox.size < DATA_OFF + 4096) {
		die("inbox too small%s", "");
	}
}

static void
read_hdr(struct ipa_hdr *x)
{
	uint8_t b[4096];
	fork_rw(&inbox, 0, 0, b, sizeof(b));
	memcpy(x, b, sizeof(*x));
	if (memcmp(x->magic, IPA_MAGIC, 8) != 0 || x->version != 1 || x->capacity != inbox.size) {
		printf("error=inbox header not valid yet: boot iOS once and wait a minute\n");
		exit(3);
	}
}

static void
status(void)
{
	struct ipa_hdr x;
	read_hdr(&x);
	printf("inbox=ok\ncapacity=%llu\nstate=%u\nseq=%llu\ncount=%u\n", (unsigned long long)x.capacity, x.state,
	    (unsigned long long)x.seq, x.count);
	for (uint32_t i = 0; i < x.count && i < MAX_ENT; i++) {
		x.ent[i].name[111] = 0;
		printf("ent=%s %llu\n", x.ent[i].name, (unsigned long long)x.ent[i].len);
	}
	char res[4096];
	fork_rw(&inbox, 0, 4096, res, sizeof(res));
	if (memcmp(res, RES_MAGIC, 8) == 0) {
		uint64_t s;
		memcpy(&s, res + 8, 8);
		res[4095] = 0;
		printf("result_seq=%llu\n", (unsigned long long)s);
		for (char *l = strtok(res + 16, "\n"); l; l = strtok(NULL, "\n")) {
			printf("result=%s\n", l);
		}
	}
}

static void
put(int n, char **files)
{
	struct ipa_hdr x;
	read_hdr(&x);
	uint8_t cookie[16];
	memcpy(cookie, x.cookie, 16);
	if (n > MAX_ENT) {
		die("too many files (max 24)%s", "");
	}
	uint64_t off = DATA_OFF;
	struct ipa_ent ent[MAX_ENT];
	memset(ent, 0, sizeof(ent));
	for (int i = 0; i < n; i++) {
		struct stat st;
		if (stat(files[i], &st) != 0 || !S_ISREG(st.st_mode) || st.st_size == 0) {
			die("cannot read %s", files[i]);
		}
		uint64_t len = (uint64_t)st.st_size, pad = (len + 4095) & ~4095ull;
		if (pad > inbox.size || off > inbox.size - pad) {
			printf("error=files too big: %llu MB free in the inbox\n",
			    (unsigned long long)((inbox.size - DATA_OFF) >> 20));
			exit(4);
		}
		const char *b = strrchr(files[i], '/');
		snprintf(ent[i].name, sizeof(ent[i].name), "%s", b ? b + 1 : files[i]);
		ent[i].off = off;
		ent[i].len = len;
		off += pad;
	}
	/* mark the header empty first: a half written queue is never "pending" */
	x.state = 0;
	x.count = 0;
	uint8_t b[4096] = {0};
	memcpy(b, &x, sizeof(x));
	fork_rw(&inbox, 1, 0, b, sizeof(b));
	fsync(dev);

	uint8_t *buf = aligned_alloc(4096, 1u << 20);
	for (int i = 0; i < n; i++) {
		int fd = open(files[i], O_RDONLY);
		if (fd < 0) {
			die("cannot open %s", files[i]);
		}
		for (uint64_t done = 0; done < ent[i].len;) {
			size_t want = ent[i].len - done < (1u << 20) ? (size_t)(ent[i].len - done) : (1u << 20);
			ssize_t r = pread(fd, buf, want, (off_t)done);
			if (r != (ssize_t)want) {
				die("short read %s", files[i]);
			}
			size_t w = (want + 4095) & ~4095u;
			memset(buf + want, 0, w - want);
			fork_rw(&inbox, 1, ent[i].off + done, buf, w);
			done += want;
		}
		close(fd);
		/* read back and compare */
		uint8_t *chk = aligned_alloc(4096, 1u << 20);
		for (uint64_t done = 0; done < ent[i].len;) {
			size_t want = ent[i].len - done < (1u << 20) ? (size_t)(ent[i].len - done) : (1u << 20);
			int f2 = open(files[i], O_RDONLY);
			if (f2 < 0 || pread(f2, buf, want, (off_t)done) != (ssize_t)want) {
				die("reread %s", files[i]);
			}
			close(f2);
			fork_rw(&inbox, 0, ent[i].off + done, chk, want);
			if (memcmp(buf, chk, want) != 0) {
				die("verify failed for %s", files[i]);
			}
			done += want;
		}
		free(chk);
		printf("wrote=%s %llu\n", ent[i].name, (unsigned long long)ent[i].len);
	}
	free(buf);
	if (fsync(dev) != 0) {
		die("fsync: %s", strerror(errno));
	}

	/* the header last, with the cookie iOS wrote */
	struct ipa_hdr y;
	read_hdr(&y);
	if (memcmp(y.cookie, cookie, 16) != 0) {
		die("inbox changed while writing%s", "");
	}
	y.state = n ? 1 : 0;
	y.seq = x.seq + 1;
	y.count = (uint32_t)n;
	memcpy(y.ent, ent, sizeof(ent));
	memset(b, 0, sizeof(b));
	memcpy(b, &y, sizeof(y));
	fork_rw(&inbox, 1, 0, b, sizeof(b));
	if (fsync(dev) != 0) {
		die("fsync: %s", strerror(errno));
	}
	printf("queued=%d\nseq=%llu\n", n, (unsigned long long)y.seq);
}

/* small status files sweetinit / sweethook leave in the iOS root, e.g. .sweet-hook-status */
static void
cat_file(const char *name)
{
	struct fork f;
	unsigned found = find_file(name, &f);
	if (found == 0) {
		printf("error=%s not found\n", name);
		exit(3);
	}
	uint64_t n = f.size < 1048576 ? f.size : 1048576;
	char *b = calloc(1, n + 1);
	if (n) {
		fork_rw(&f, 0, 0, b, n);
	}
	fwrite(b, 1, n, stdout);
	free(b);
}

int
main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc < 4) {
		fprintf(stderr, "usage: ipabox MAPFILE DEVICE status | put FILE... | cat NAME\n");
		return 2;
	}
	load_map(argv[1]);
	int wr = strcmp(argv[3], "put") == 0;
	dev = open(argv[2], (wr ? O_RDWR : O_RDONLY) | O_CLOEXEC);
	if (dev < 0) {
		die("open device: %s", strerror(errno));
	}
	if (wr) {
		find_inbox();
		put(argc - 4, argv + 4);
	} else if (strcmp(argv[3], "status") == 0) {
		find_inbox();
		status();
	} else if (strcmp(argv[3], "cat") == 0 && argc == 5) {
		cat_file(argv[4]);
	} else {
		die("unknown command %s", argv[3]);
	}
	return 0;
}

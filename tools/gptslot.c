/*
 * gptslot: read/modify the Qualcomm A/B slot attributes of boot_a/boot_b in
 * a GPT (primary and backup), keeping both copies consistent.
 *
 * Attribute bits (QTI gpt-utils.h, used by ABL FindBootableSlot):
 *   48..49 priority, 50 active, 51..53 retry count, 54 successful, 55 unbootable
 *
 *   gptslot show  <disk>
 *   gptslot get   <disk>                 -> "<attr_a hex> <attr_b hex>"
 *   gptslot set   <disk> <attr_a> <attr_b>   (exact values, e.g. a restore)
 *   gptslot once  <disk> <a|b>           boot that slot once: active, prio 3,
 *                                        retry 1, not successful; the other
 *                                        slot keeps successful, prio 2, inactive.
 *                                        ABL decrements retry on that boot; the
 *                                        next boot finds retry 0, marks it
 *                                        unbootable and falls back.
 *   gptslot activate <disk> <a|b>        make a slot active (successful, prio 3),
 *                                        other inactive prio 2, retry kept.
 *
 * Every write is checked: both headers and both entry arrays must be valid
 * and identical before anything is written; everything is re-read after.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <linux/fs.h>

#define PRIO_SHIFT 48
#define PRIO_MASK  (3ull << PRIO_SHIFT)
#define ACTIVE     (1ull << 50)
#define RETRY_SHIFT 51
#define RETRY_MASK (7ull << RETRY_SHIFT)
#define SUCCESS    (1ull << 54)
#define UNBOOT     (1ull << 55)
#define SLOT_MASK  (PRIO_MASK | ACTIVE | RETRY_MASK | SUCCESS | UNBOOT)

struct gpt_hdr {
	char sig[8];
	uint32_t rev, hsize, hcrc, rsvd;
	uint64_t my_lba, alt_lba, first, last;
	uint8_t guid[16];
	uint64_t ent_lba;
	uint32_t nent, entsz, entcrc;
} __attribute__((packed));

struct gpt_ent {
	uint8_t type[16], uniq[16];
	uint64_t first, last, attr;
	uint16_t name[36];
} __attribute__((packed));

static uint32_t crc_table[256];

static void
crc_init(void)
{
	for (uint32_t i = 0; i < 256; ++i) {
		uint32_t c = i;
		for (int k = 0; k < 8; ++k) {
			c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
		}
		crc_table[i] = c;
	}
}

static uint32_t
crc32(const void *p, size_t n)
{
	const uint8_t *b = p;
	uint32_t c = 0xffffffffu;
	while (n--) {
		c = crc_table[(c ^ *b++) & 0xff] ^ (c >> 8);
	}
	return c ^ 0xffffffffu;
}

static int fd = -1;
static unsigned bs = 512;

static int
rd(uint64_t lba, void *buf, size_t len)
{
	ssize_t r = pread(fd, buf, len, (off_t)(lba * bs));
	if (r != (ssize_t)len) {
		fprintf(stderr, "read lba %llu len %zu failed: %s\n",
		    (unsigned long long)lba, len, r < 0 ? strerror(errno) : "short");
		return -1;
	}
	return 0;
}

static int
wr(uint64_t lba, const void *buf, size_t len)
{
	ssize_t r = pwrite(fd, buf, len, (off_t)(lba * bs));
	if (r != (ssize_t)len) {
		fprintf(stderr, "write lba %llu len %zu failed: %s\n",
		    (unsigned long long)lba, len, r < 0 ? strerror(errno) : "short");
		return -1;
	}
	return 0;
}

struct copy {
	uint8_t *hblk;          /* whole header block */
	struct gpt_hdr *h;
	uint8_t *ents;
	size_t entlen;
};

static int
load(uint64_t lba, struct copy *c, const char *what)
{
	c->hblk = calloc(1, bs);
	if (!c->hblk || rd(lba, c->hblk, bs)) {
		return -1;
	}
	c->h = (struct gpt_hdr *)c->hblk;
	struct gpt_hdr *h = c->h;
	if (memcmp(h->sig, "EFI PART", 8) || h->hsize < 92 || h->hsize > bs ||
	    h->my_lba != lba || h->entsz != 128 || h->nent == 0 || h->nent > 1024) {
		fprintf(stderr, "%s GPT header invalid\n", what);
		return -1;
	}
	uint32_t want = h->hcrc;
	h->hcrc = 0;
	uint32_t got = crc32(h, h->hsize);
	h->hcrc = want;
	if (got != want) {
		fprintf(stderr, "%s GPT header CRC mismatch\n", what);
		return -1;
	}
	c->entlen = (size_t)h->nent * h->entsz;
	size_t rlen = (c->entlen + bs - 1) / bs * bs;
	c->ents = calloc(1, rlen);
	if (!c->ents || rd(h->ent_lba, c->ents, rlen)) {
		return -1;
	}
	if (crc32(c->ents, c->entlen) != h->entcrc) {
		fprintf(stderr, "%s GPT entries CRC mismatch\n", what);
		return -1;
	}
	return 0;
}

static int
name_is(const struct gpt_ent *e, const char *n)
{
	size_t i;
	for (i = 0; n[i]; ++i) {
		if (i >= 36 || e->name[i] != (uint16_t)(unsigned char)n[i]) {
			return 0;
		}
	}
	return i < 36 ? e->name[i] == 0 : 1;
}

static struct gpt_ent *
find(struct copy *c, const char *n)
{
	struct gpt_ent *hit = NULL;
	for (uint32_t i = 0; i < c->h->nent; ++i) {
		struct gpt_ent *e = (struct gpt_ent *)(c->ents + (size_t)i * 128);
		if (name_is(e, n)) {
			if (hit) {
				fprintf(stderr, "duplicate partition %s\n", n);
				return NULL;
			}
			hit = e;
		}
	}
	if (!hit) {
		fprintf(stderr, "partition %s not found\n", n);
	}
	return hit;
}

static void
describe(const char *n, uint64_t a)
{
	printf("%s attr=0x%016llx prio=%llu active=%d retry=%llu successful=%d unbootable=%d\n",
	    n, (unsigned long long)a, (unsigned long long)((a & PRIO_MASK) >> PRIO_SHIFT),
	    !!(a & ACTIVE), (unsigned long long)((a & RETRY_MASK) >> RETRY_SHIFT),
	    !!(a & SUCCESS), !!(a & UNBOOT));
}

static int
store(struct copy *c)
{
	size_t rlen = (c->entlen + bs - 1) / bs * bs;
	c->h->entcrc = crc32(c->ents, c->entlen);
	c->h->hcrc = 0;
	c->h->hcrc = crc32(c->h, c->h->hsize);
	if (wr(c->h->ent_lba, c->ents, rlen) || fsync(fd) ||
	    wr(c->h->my_lba, c->hblk, bs) || fsync(fd)) {
		return -1;
	}
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc < 3) {
		fprintf(stderr, "usage: gptslot show|get|set|once|activate <disk> [...]\n");
		return 2;
	}
	crc_init();
	const char *cmd = argv[1], *disk = argv[2];
	int write = strcmp(cmd, "show") && strcmp(cmd, "get");
	fd = open(disk, write ? O_RDWR | O_SYNC : O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", disk, strerror(errno));
		return 1;
	}
	struct stat sb;
	if (fstat(fd, &sb) == 0 && S_ISBLK(sb.st_mode)) {
		int ss = 0;
		if (ioctl(fd, BLKSSZGET, &ss) || (ss != 512 && ss != 4096)) {
			fprintf(stderr, "bad sector size %d\n", ss);
			return 1;
		}
		bs = (unsigned)ss;
	} else if (getenv("GPTSLOT_BS")) {
		bs = (unsigned)atoi(getenv("GPTSLOT_BS"));
	}
	struct copy p = {0}, b = {0};
	if (load(1, &p, "primary") || load(p.h->alt_lba, &b, "backup")) {
		return 1;
	}
	if (b.h->alt_lba != 1 || p.entlen != b.entlen || memcmp(p.ents, b.ents, p.entlen)) {
		fprintf(stderr, "primary and backup GPT differ; refusing\n");
		return 1;
	}
	struct gpt_ent *pa = find(&p, "boot_a"), *pb = find(&p, "boot_b");
	struct gpt_ent *ba = find(&b, "boot_a"), *bb = find(&b, "boot_b");
	if (!pa || !pb || !ba || !bb) {
		return 1;
	}
	uint64_t a = pa->attr, bt = pb->attr;
	if (!strcmp(cmd, "show")) {
		describe("boot_a", a);
		describe("boot_b", bt);
		return 0;
	}
	if (!strcmp(cmd, "get")) {
		printf("0x%016llx 0x%016llx\n", (unsigned long long)a, (unsigned long long)bt);
		return 0;
	}
	uint64_t na, nb;
	if (!strcmp(cmd, "set") && argc == 5) {
		char *e1, *e2;
		na = strtoull(argv[3], &e1, 0);
		nb = strtoull(argv[4], &e2, 0);
		if (*e1 || *e2 || ((na ^ a) & ~SLOT_MASK) || ((nb ^ bt) & ~SLOT_MASK)) {
			fprintf(stderr, "set: values must differ only in slot bits\n");
			return 2;
		}
	} else if ((!strcmp(cmd, "once") || !strcmp(cmd, "activate")) && argc == 4 &&
	    (!strcmp(argv[3], "a") || !strcmp(argv[3], "b"))) {
		int ta = argv[3][0] == 'a';
		uint64_t t = ta ? a : bt, o = ta ? bt : a;
		if (!strcmp(cmd, "once")) {
			if (!(o & SUCCESS) || (o & UNBOOT)) {
				fprintf(stderr, "the other slot is not marked successful/bootable; refusing\n");
				return 1;
			}
			t = (t & ~SLOT_MASK) | (3ull << PRIO_SHIFT) | ACTIVE | (1ull << RETRY_SHIFT);
		} else {
			t = (t & ~(PRIO_MASK | UNBOOT)) | (3ull << PRIO_SHIFT) | ACTIVE | SUCCESS;
		}
		o = (o & ~(PRIO_MASK | ACTIVE)) | (2ull << PRIO_SHIFT);
		na = ta ? t : o;
		nb = ta ? o : t;
	} else {
		fprintf(stderr, "bad arguments\n");
		return 2;
	}
	describe("old boot_a", a);
	describe("old boot_b", bt);
	pa->attr = ba->attr = na;
	pb->attr = bb->attr = nb;
	if (store(&p) || store(&b)) {
		fprintf(stderr, "WRITE FAILED\n");
		return 1;
	}
	ioctl(fd, BLKFLSBUF, 0);
	struct copy p2 = {0}, b2 = {0};
	if (load(1, &p2, "primary(after)") || load(p2.h->alt_lba, &b2, "backup(after)") ||
	    memcmp(p2.ents, p.ents, p.entlen) || memcmp(b2.ents, p.ents, p.entlen)) {
		fprintf(stderr, "VERIFY FAILED\n");
		return 1;
	}
	describe("new boot_a", na);
	describe("new boot_b", nb);
	close(fd);
	return 0;
}

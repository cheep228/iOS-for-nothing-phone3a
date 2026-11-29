/*
 * pinfile: the iOS root as a pinned file inside Android's /data (f2fs), the
 * way Android keeps DSU images in /data/gsi. Android keeps working; XNU
 * gets only the blocks of this file (sweet_ufs.c, ADT /sweet-ufs
 * "root-extents").
 *
 *   pinfile create PATH SIZE_MB   new file (O_EXCL), F2FS pin, fallocate,
 *                                 fsync, then the same output as "map"
 *   pinfile map PATH              pin state and extents
 *
 * Output:
 *   pinned N size BYTES
 *   ext LOGICAL PHYSICAL LENGTH FLAGS     (bytes; PHYSICAL from the start of
 *                                          the block device /data is on)
 *   extents N total BYTES
 *
 * f2fs never moves the blocks of a pinned file in GC (unless GC failed on it
 * gc_pin_file_thresh times, so the extents are checked again before every
 * use). Static aarch64 binary, no libc needed at runtime:
 *   aarch64-linux-gnu-gcc -static -O2 -o pinfile pinfile.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define F2FS_IOC_SET_PIN_FILE   _IOW(0xf5, 13, uint32_t)
#define F2FS_IOC_GET_PIN_FILE   _IOR(0xf5, 14, uint32_t)

struct fiemap_extent {
	uint64_t fe_logical, fe_physical, fe_length, fe_reserved64[2];
	uint32_t fe_flags, fe_reserved[3];
};
struct fiemap {
	uint64_t fm_start, fm_length;
	uint32_t fm_flags, fm_mapped_extents, fm_extent_count, fm_reserved;
	struct fiemap_extent fm_extents[];
};
#define FS_IOC_FIEMAP           _IOWR('f', 11, struct fiemap)
#define FIEMAP_FLAG_SYNC        0x1
#define FIEMAP_EXTENT_LAST      0x1

static int
map(int fd)
{
	uint32_t pin = 0;
	off_t size = lseek(fd, 0, SEEK_END);
	if (ioctl(fd, F2FS_IOC_GET_PIN_FILE, &pin) != 0) {
		fprintf(stderr, "F2FS_IOC_GET_PIN_FILE: %s\n", strerror(errno));
		return 1;
	}
	printf("pinned %u size %lld\n", pin, (long long)size);

	enum { N = 512 };
	struct fiemap *fm = calloc(1, sizeof(*fm) + N * sizeof(struct fiemap_extent));
	uint64_t start = 0, total = 0;
	unsigned count = 0;
	for (;;) {
		memset(fm, 0, sizeof(*fm));
		fm->fm_start = start;
		fm->fm_length = ~0ull - start;
		fm->fm_flags = FIEMAP_FLAG_SYNC;
		fm->fm_extent_count = N;
		if (ioctl(fd, FS_IOC_FIEMAP, fm) != 0) {
			fprintf(stderr, "FS_IOC_FIEMAP: %s\n", strerror(errno));
			return 1;
		}
		if (fm->fm_mapped_extents == 0) {
			break;
		}
		int last = 0;
		for (unsigned i = 0; i < fm->fm_mapped_extents; i++) {
			struct fiemap_extent *e = &fm->fm_extents[i];
			printf("ext %llu %llu %llu 0x%x\n", (unsigned long long)e->fe_logical,
			    (unsigned long long)e->fe_physical, (unsigned long long)e->fe_length, e->fe_flags);
			total += e->fe_length;
			count++;
			start = e->fe_logical + e->fe_length;
			last |= e->fe_flags & FIEMAP_EXTENT_LAST;
		}
		if (last) {
			break;
		}
	}
	printf("extents %u total %llu\n", count, (unsigned long long)total);
	return 0;
}

int
main(int argc, char **argv)
{
	if (argc == 4 && strcmp(argv[1], "create") == 0) {
		long long mb = atoll(argv[3]);
		if (mb <= 0) {
			fprintf(stderr, "bad size\n");
			return 2;
		}
		int fd = open(argv[2], O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
		if (fd < 0) {
			fprintf(stderr, "open %s: %s\n", argv[2], strerror(errno));
			return 1;
		}
		uint32_t one = 1;
		if (ioctl(fd, F2FS_IOC_SET_PIN_FILE, &one) != 0) {
			fprintf(stderr, "F2FS_IOC_SET_PIN_FILE: %s\n", strerror(errno));
			unlink(argv[2]);
			return 1;
		}
		if (fallocate(fd, 0, 0, (off_t)mb << 20) != 0) {
			fprintf(stderr, "fallocate %lld MiB: %s\n", mb, strerror(errno));
			unlink(argv[2]);
			return 1;
		}
		if (fsync(fd) != 0) {
			fprintf(stderr, "fsync: %s\n", strerror(errno));
			return 1;
		}
		return map(fd);
	}
	if (argc == 3 && strcmp(argv[1], "map") == 0) {
		int fd = open(argv[2], O_RDONLY | O_CLOEXEC);
		if (fd < 0) {
			fprintf(stderr, "open %s: %s\n", argv[2], strerror(errno));
			return 1;
		}
		return map(fd);
	}
	fprintf(stderr, "usage: pinfile create PATH SIZE_MB | pinfile map PATH\n");
	return 2;
}

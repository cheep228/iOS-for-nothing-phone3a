/*
 * extwrite: write stdin into the blocks of the pinned iOS root file, raw on
 * the block device, by the extents "pinfile map" printed (tools/pinfile.c).
 * Nothing outside those extents is written. Used by tools/pinwrite.sh:
 *
 *   gzip -dc | extwrite MAPFILE DEVICE        (stdin: the image, from offset 0)
 *   extwrite -r MAPFILE DEVICE BYTES          (read the same blocks back to stdout)
 *
 * MAPFILE lines: "ext LOGICAL PHYSICAL LENGTH FLAGS" (bytes), as in pinfile.
 * Static aarch64:  aarch64-linux-gnu-gcc -static -O2 -o extwrite extwrite.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BUF (4u << 20)

struct ext { uint64_t l, p, n; };

static struct ext *ext;
static unsigned next;

static void
load(const char *path)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		perror(path);
		exit(1);
	}
	char line[256];
	unsigned cap = 0;
	uint64_t want = 0;
	while (fgets(line, sizeof(line), f)) {
		unsigned long long l, p, n;
		unsigned fl;
		if (sscanf(line, "ext %llu %llu %llu %x", &l, &p, &n, &fl) != 4) {
			continue;
		}
		if (l != want || (l | p | n) % 4096 || n == 0) {
			fprintf(stderr, "bad extent: %s", line);
			exit(1);
		}
		if (next == cap) {
			cap = cap ? 2 * cap : 1024;
			ext = realloc(ext, cap * sizeof(*ext));
		}
		ext[next++] = (struct ext){ l, p, n };
		want = l + n;
	}
	fclose(f);
	if (!next) {
		fprintf(stderr, "%s: no extents\n", path);
		exit(1);
	}
}

/* fill buf from fd: returns bytes read, short only at EOF */
static size_t
readfull(int fd, uint8_t *buf, size_t n)
{
	size_t got = 0;
	while (got < n) {
		ssize_t r = read(fd, buf + got, n - got);
		if (r < 0) {
			if (errno == EINTR) {
				continue;
			}
			perror("read");
			exit(1);
		}
		if (r == 0) {
			break;
		}
		got += (size_t)r;
	}
	return got;
}

int
main(int argc, char **argv)
{
	int rb = argc == 5 && strcmp(argv[1], "-r") == 0;
	if (!rb && argc != 3) {
		fprintf(stderr, "usage: extwrite MAPFILE DEVICE < IMAGE | extwrite -r MAPFILE DEVICE BYTES\n");
		return 2;
	}
	load(argv[1 + rb]);
	int fd = open(argv[2 + rb], (rb ? O_RDONLY : O_WRONLY) | O_CLOEXEC);
	if (fd < 0) {
		perror(argv[2 + rb]);
		return 1;
	}
	uint64_t limit = rb ? strtoull(argv[4], NULL, 0) : UINT64_MAX;
	uint8_t *buf = aligned_alloc(4096, BUF);
	uint64_t total = 0;
	for (unsigned i = 0; i < next && total < limit; i++) {
		for (uint64_t o = 0; o < ext[i].n && total < limit;) {
			size_t want = ext[i].n - o < BUF ? (size_t)(ext[i].n - o) : BUF;
			if (rb) {
				if (limit - total < want) {
					want = (size_t)(limit - total);
				}
				if (pread(fd, buf, want, (off_t)(ext[i].p + o)) != (ssize_t)want) {
					perror("pread");
					return 1;
				}
				if (write(1, buf, want) != (ssize_t)want) {
					perror("write");
					return 1;
				}
			} else {
				size_t got = readfull(0, buf, want);
				if (got == 0) {
					goto eof;
				}
				if (got % 4096) {
					memset(buf + got, 0, 4096 - got % 4096);
					got += 4096 - got % 4096;
				}
				if (pwrite(fd, buf, got, (off_t)(ext[i].p + o)) != (ssize_t)got) {
					fprintf(stderr, "pwrite at %llu: %s\n", (unsigned long long)(ext[i].p + o), strerror(errno));
					return 1;
				}
				want = got;
			}
			o += want;
			total += want;
		}
	}
	if (!rb) {
		uint8_t extra;
		if (read(0, &extra, 1) == 1) {
			fprintf(stderr, "image larger than the file (%llu bytes written)\n", (unsigned long long)total);
			return 1;
		}
	}
eof:
	if (!rb && fsync(fd) != 0) {
		perror("fsync");
		return 1;
	}
	fprintf(stderr, "%s %llu bytes\n", rb ? "read" : "wrote", (unsigned long long)total);
	return 0;
}

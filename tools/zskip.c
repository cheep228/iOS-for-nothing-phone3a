/*
 * zskip: read a block device and write it to stdout with runs of zero
 * chunks left out, so a raw backup over adb only carries the used blocks
 * (encrypted /data does not compress, but discarded blocks read as zeros).
 * tools/zskip.py decodes it on the PC (sha256, restore image).
 *
 *   zskip DEVICE [START_BYTES]
 *
 * Stream: "ZSKP1\n" u32 chunk, u64 start, then records
 *   'Z' u32 n          n zero chunks
 *   'D' u32 len data   len bytes (len == chunk except the last)
 *   'E' u64 end        end offset of the device, stream complete
 * Little endian. Static aarch64:
 *   aarch64-linux-gnu-gcc -static -O2 -o zskip zskip.c
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHUNK (64u << 10)
#define READ  (4u << 20)

static void
out(const void *p, size_t n)
{
	const char *c = p;
	while (n) {
		ssize_t w = write(1, c, n);
		if (w < 0) {
			if (errno == EINTR) {
				continue;
			}
			perror("write");
			exit(1);
		}
		c += w;
		n -= (size_t)w;
	}
}

static int
zero(const uint8_t *p, size_t n)
{
	const uint64_t *q = (const uint64_t *)p;
	for (size_t i = 0; i < n / 8; i++) {
		if (q[i]) {
			return 0;
		}
	}
	for (size_t i = n & ~7ul; i < n; i++) {
		if (p[i]) {
			return 0;
		}
	}
	return 1;
}

static uint32_t zrun;

static void
flush_zero(void)
{
	if (zrun) {
		uint8_t r[5] = { 'Z' };
		memcpy(r + 1, &zrun, 4);
		out(r, 5);
		zrun = 0;
	}
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: zskip DEVICE [START_BYTES]\n");
		return 2;
	}
	uint64_t pos = argc > 2 ? strtoull(argv[2], NULL, 0) : 0;
	if (pos % CHUNK) {
		fprintf(stderr, "start must be a multiple of %u\n", CHUNK);
		return 2;
	}
	int fd = open(argv[1], O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		perror(argv[1]);
		return 1;
	}
	uint8_t *buf = aligned_alloc(4096, READ);
	uint32_t chunk = CHUNK;
	out("ZSKP1\n", 6);
	out(&chunk, 4);
	out(&pos, 8);
	for (;;) {
		ssize_t n = pread(fd, buf, READ, (off_t)pos);
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			fprintf(stderr, "read at %llu: %s\n", (unsigned long long)pos, strerror(errno));
			return 1;
		}
		if (n == 0) {
			break;
		}
		for (size_t o = 0; o < (size_t)n; o += CHUNK) {
			uint32_t len = (size_t)n - o < CHUNK ? (uint32_t)((size_t)n - o) : CHUNK;
			if (len == CHUNK && zero(buf + o, len)) {
				zrun++;
				continue;
			}
			flush_zero();
			uint8_t r[5] = { 'D' };
			memcpy(r + 1, &len, 4);
			out(r, 5);
			out(buf + o, len);
		}
		pos += (uint64_t)n;
	}
	flush_zero();
	uint8_t r[9] = { 'E' };
	memcpy(r + 1, &pos, 8);
	out(r, 9);
	return 0;
}

/*
 * Dual boot: one boot image carries the shim, a stock Android kernel Image
 * and the xnu payload. Default is Android; the "iOS" SukiSU module action
 * writes DUAL_REQ into /dev/pmsg0 (ramoops pmsg zone, survives the warm
 * reboot) and only then do we boot iOS. The request is erased here, so the
 * next reset (power key hold in iOS) lands in Android again.
 *
 * Layout behind the shim, at the first 4K boundary after _end:
 *   struct dual_hdr                      ("DUALBOOT")
 *   Android Image at android_off (2 MB aligned from _head, i.e. already at
 *   a valid Linux load address since ABL loads us 2 MB aligned)
 *   SWEETXNU payload at payload_off
 */
#include <stdint.h>

struct dual_hdr {
	char magic[8];
	uint64_t android_off, android_size, payload_off, payload_size;
};

#define PSTORE_BASE	0x81f20000UL
#define PSTORE_SIZE	0x400000UL

extern char _head[], _end[];
extern uintptr_t payload_at;

static const char dual_req[16] = "IOS:BOOT:REQ:V1!";

static int dual_magic(const volatile char *m)
{
	static const char want[] = "DUALBOOT";
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

/* Scan the whole ramoops region with 64-bit reads (MMU off: every access is Device memory). */
static uintptr_t find_req(void)
{
	uint64_t first = 0;
	for (int i = 0; i < 8; i++)
		first |= (uint64_t)(uint8_t)dual_req[i] << (8 * i);
	volatile const uint64_t *w = (volatile const uint64_t *)PSTORE_BASE;
	uint64_t n = PSTORE_SIZE / 8;
	uint64_t cur = w[0];
	for (uint64_t i = 0; i + 1 < n; i++) {
		uint64_t nxt = w[i + 1];
		for (int sh = 0; sh < 8; sh++) {
			uint64_t v = sh ? (cur >> (8 * sh)) | (nxt << (64 - 8 * sh)) : cur;
			if (v != first)
				continue;
			uintptr_t a = PSTORE_BASE + i * 8 + sh;
			if (a + 16 > PSTORE_BASE + PSTORE_SIZE)
				continue;
			volatile const char *c = (volatile const char *)a;
			int ok = 1;
			for (int k = 8; k < 16; k++)
				if (c[k] != dual_req[k]) {
					ok = 0;
					break;
				}
			if (ok)
				return a;
		}
		cur = nxt;
	}
	return 0;
}

typedef void (*linux_entry_t)(uint64_t dtb, uint64_t x1, uint64_t x2, uint64_t x3);

/* Returns only when iOS was requested (payload_at is set then). */
void dual_select(uint64_t dtb)
{
	uintptr_t base = (uintptr_t)_head;
	const volatile struct dual_hdr *h =
		(const volatile struct dual_hdr *)(((uintptr_t)_end + 0xfff) & ~0xfffUL);
	if (!dual_magic(h->magic))
		return;

	uintptr_t req = find_req();
	if (req) {
		volatile char *c = (volatile char *)req;
		for (int k = 0; k < 16; k++)
			c[k] = 0;
		__asm__ volatile("dsb sy" ::: "memory");
		payload_at = base + h->payload_off;
		return;
	}

	/* Android: the Image must sit at a 2 MB boundary (text_offset 0). */
	uintptr_t src = base + h->android_off;
	uintptr_t dst = (src + 0x1fffff) & ~0x1fffffUL;
	if (dst != src) {
		/* move up (backwards copy); image_size has 2 MB of slack for this */
		volatile uint64_t *d = (volatile uint64_t *)dst;
		volatile const uint64_t *s = (volatile const uint64_t *)src;
		for (uint64_t i = (h->android_size + 7) / 8; i-- > 0;)
			d[i] = s[i];
	}
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
	((linux_entry_t)dst)(dtb, 0, 0, 0);
	for (;;)
		__asm__ volatile("wfe");
}

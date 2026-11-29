/*
 * Minimal text console on the ABL splash framebuffer. With the MMU off
 * every access is Device memory, so stay aligned (-mstrict-align).
 */
#include "console.h"
#include "font.h"

#define SCALE		3
#define CH_W		(8 * SCALE)
#define CH_H		(16 * SCALE)
#define MARGIN		24
#define LABEL_COLS	8

volatile uint32_t *con_fb = (volatile uint32_t *)FB_BASE;
static uint32_t con_bg;
static int row;

/*
 * volcano: mirror every line into the ramoops console zone so Android can
 * read it after the reset (/sys/fs/pstore/console-ramoops-0). Phone's live
 * ramoops: 0x400000@0x81f20000, ecc 0, record-size 0, console-size 0x200000
 * -> the console zone is the first 2 MB. struct persistent_ram_buffer:
 * u32 sig ("DBGC"), u32 start, u32 size, u8 data[].
 */
#define RAMOOPS_CON	0x81f20000UL
#define RAMOOPS_SIG	0x43474244U
#define RAMOOPS_DATA	(0x200000U - 12)
static uint32_t log_len;
static int log_on;

#ifdef __aarch64__
#define LOG_DSB() __asm__ volatile("dsb sy" ::: "memory")
static inline void log_wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" : : "rZ"(v), "r"(a) : "memory"); }
static inline void log_wr8(uintptr_t a, uint8_t v) { __asm__ volatile("strb %w0, [%1]" : : "rZ"(v), "r"(a) : "memory"); }
#else
#define LOG_DSB() do { } while (0)
static inline void log_wr32(uintptr_t a, uint32_t v) { (void)a; (void)v; }
static inline void log_wr8(uintptr_t a, uint8_t v) { (void)a; (void)v; }
#endif

static void log_putc(char c)
{
	if (!log_on || log_len >= RAMOOPS_DATA)
		return;
	log_wr8(RAMOOPS_CON + 12 + log_len, (uint8_t)c);
	log_len++;
	log_wr32(RAMOOPS_CON + 4, log_len);	/* start: write position */
	log_wr32(RAMOOPS_CON + 8, log_len);	/* size: bytes valid */
	LOG_DSB();
}

void con_log_init(void)
{
	log_len = 0;
	log_wr32(RAMOOPS_CON + 4, 0);
	log_wr32(RAMOOPS_CON + 8, 0);
	log_wr32(RAMOOPS_CON, RAMOOPS_SIG);
	LOG_DSB();
	log_on = 1;
}

static void log_str(const char *s)
{
	while (*s)
		log_putc(*s++);
}

void con_clear(uint32_t bg)
{
	for (int y = 0; y < FB_H; y++) {
		volatile uint32_t *line = con_fb + y * (FB_STRIDE / 4);
		for (int x = 0; x < FB_W; x++)
			line[x] = bg;
	}
	con_bg = bg;
	row = 0;
}

static void put_char(int col, char ch, uint32_t fg)
{
	if (ch < 0x20 || ch > 0x7e)
		ch = '?';
	const unsigned char *g = font8x16[ch - 0x20];
	int x0 = MARGIN + col * CH_W, y0 = MARGIN + row * CH_H;
	if (x0 + CH_W > FB_W || y0 + CH_H > FB_H)
		return;
	for (int gy = 0; gy < 16; gy++)
		for (int gx = 0; gx < 8; gx++) {
			uint32_t c = (g[gy] & (0x80 >> gx)) ? fg : con_bg;
			for (int sy = 0; sy < SCALE; sy++) {
				volatile uint32_t *p = con_fb + (y0 + gy * SCALE + sy) * (FB_STRIDE / 4)
						       + x0 + gx * SCALE;
				for (int sx = 0; sx < SCALE; sx++)
					p[sx] = c;
			}
		}
}

static int put_str(int col, const char *s, uint32_t fg)
{
	while (*s)
		put_char(col++, *s++, fg);
	return col;
}

static void fmt_hex(char *buf, uint64_t v, int digits)
{
	static const char hex[] = "0123456789ABCDEF";
	for (int i = 0; i < digits; i++)
		buf[i] = hex[(v >> (4 * (digits - 1 - i))) & 0xf];
	buf[digits] = 0;
}

void con_skip(void)
{
	log_putc('\n');
	row++;
}

void con_str(const char *label, const char *s)
{
	put_str(0, label, YELLOW);
	put_str(LABEL_COLS, s, WHITE);
	log_str(label); log_putc(' '); log_str(s); log_putc('\n');
	row++;
}

void con_hex(const char *label, uint64_t v)
{
	char buf[17];
	fmt_hex(buf, v, 16);
	con_str(label, buf);
}

void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb)
{
	char buf[9];
	int col = put_str(0, label, YELLOW);
	col = col < LABEL_COLS ? LABEL_COLS : col + 1;
	col = put_str(col, a, YELLOW);
	fmt_hex(buf, va, 8);
	col = put_str(col, buf, WHITE);
	if (b) {
		col = put_str(col + 1, b, YELLOW);
		fmt_hex(buf, vb, 8);
		put_str(col, buf, WHITE);
	}
	log_str(label); log_putc(' '); log_str(a);
	fmt_hex(buf, va, 8); log_str(buf);
	if (b) {
		log_putc(' '); log_str(b);
		fmt_hex(buf, vb, 8); log_str(buf);
	}
	log_putc('\n');
	row++;
}

/*
 * sweet_glyph.c: Nothing Phone 3a (volcano) Glyph LEDs.
 * AW20036 36-channel LED matrix driver on QUP1 SE0 (Linux i2c-7) at 0x3a.
 * HWEN/reset is TLMM gpio54. Page register 0xF0: 0xC0 config, 0xC1 DIM, 0xC2 PWM.
 */
#if defined(ARM64_BOARD_CONFIG_SWEET)
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <kern/locks.h>
#include <kern/clock.h>
#include <machine/machine_routines.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern int sweet_i2c7_init(void);
extern int sweet_i2c7_read(uint8_t addr, uint8_t reg, uint8_t *buf, unsigned len);
extern int sweet_i2c7_write(uint8_t addr, uint8_t reg, uint8_t val);
int sweet_glyph_init(void);
int sweet_glyph_set(unsigned level);
int sweet_glyph_led(unsigned idx, unsigned level);
void sweet_glyph_test(void);

#define AW_ADDR         0x3au
#define AW_PAGE         0xf0u
#define AW_P0           0xc0u
#define AW_P1           0xc1u
#define AW_P2           0xc2u
#define AW_NLED         36u
#define GLYPH_GPIO_PA   (0x0f100000u + 54u * 0x1000u)

static vm_offset_t glyph_gpio;
static bool glyph_ready;
static int glyph_level;

static int
aw_w(uint8_t reg, uint8_t val)
{
	int e = sweet_i2c7_write(AW_ADDR, reg, val);
	if (e) {
		e = sweet_i2c7_write(AW_ADDR, reg, val);
	}
	return e;
}

static void
hwen(bool on)
{
	volatile uint32_t *g = (volatile uint32_t *)glyph_gpio;
	g[1] = on ? 2u : 0u;                 /* IO: output value */
	g[0] = (g[0] & ~0x3ffu) | (1u << 9); /* CFG: func 0 gpio, 2 mA, no pull, OE */
	g[1] = on ? 2u : 0u;
}

int
sweet_glyph_init(void)
{
	if (glyph_ready) {
		return 0;
	}
	int e = sweet_i2c7_init();
	if (e) {
		printf("SWEET GLYPH: i2c7 init %d\n", e);
		return e;
	}
	if (!glyph_gpio) {
		glyph_gpio = ml_io_map(GLYPH_GPIO_PA, 0x1000);
		if (!glyph_gpio) {
			return ENOMEM;
		}
	}
	uint32_t cfg0 = ((volatile uint32_t *)glyph_gpio)[0], io0 = ((volatile uint32_t *)glyph_gpio)[1];
	hwen(false);
	delay(1000);
	hwen(true);
	delay(2500);
	uint8_t id = 0;
	e = aw_w(AW_PAGE, AW_P0);
	int r = e ? -1 : sweet_i2c7_read(AW_ADDR, 0x00, &id, 1);
	printf("SWEET GLYPH: gpio54 cfg %#x io %#x -> %#x; page %d id %d %#x\n", cfg0, io0,
	    ((volatile uint32_t *)glyph_gpio)[1], e, r, id);
	if (e || r || id != 0x18) {
		return EIO;
	}
	e |= aw_w(0x02, 0x01);               /* SWRST */
	delay(2500);
	e |= aw_w(AW_PAGE, AW_P0);
	e |= aw_w(0x03, 0x38);               /* GCCR: imax (Android WHITE profile) */
	e |= aw_w(0x80, 0x02);
	e |= aw_w(0x01, 0x00);               /* GCR: chip on */
	e |= aw_w(AW_PAGE, AW_P1);
	for (unsigned i = 0; i < AW_NLED; i++) {
		e |= aw_w((uint8_t)i, i == 0x14 ? 0x16 : i == 0x21 ? 0x2a : 0x02);
	}
	e |= aw_w(AW_PAGE, AW_P2);
	for (unsigned i = 0; i < AW_NLED; i++) {
		e |= aw_w((uint8_t)i, 0);
	}
	printf("SWEET GLYPH: AW20036 ready (err %d)\n", e);
	if (e) {
		return EIO;
	}
	glyph_ready = true;
	return 0;
}

int
sweet_glyph_led(unsigned idx, unsigned level)
{
	if (!glyph_ready || idx >= AW_NLED) {
		return ENXIO;
	}
	int e = aw_w(AW_PAGE, AW_P2);
	return e | aw_w((uint8_t)idx, (uint8_t)(level > 255 ? 255 : level));
}

int
sweet_glyph_set(unsigned level)
{
	int e = sweet_glyph_init();
	if (e) {
		return e;
	}
	e = aw_w(AW_PAGE, AW_P2);
	for (unsigned i = 0; i < AW_NLED; i++) {
		e |= aw_w((uint8_t)i, (uint8_t)(level > 255 ? 255 : level));
	}
	glyph_level = (int)level;
	return e;
}

void
sweet_glyph_test(void)
{
	int e = sweet_glyph_init();
	for (int k = 0; k < 4; k++) {
		printf("@@G@@ glyph init %d\n", e);
	}
	if (e) {
		return;
	}
	/* chase each LED, then all on, then off */
	for (unsigned i = 0; i < AW_NLED; i++) {
		sweet_glyph_led(i, 255);
		delay(60000);
		sweet_glyph_led(i, 0);
	}
	e = sweet_glyph_set(255);
	delay(1500000);
	e |= sweet_glyph_set(0);
	for (int k = 0; k < 4; k++) {
		printf("@@G@@ glyph test done %d\n", e);
	}
}

static int
sysctl_sweet_glyph SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int v = glyph_level, changed = 0;
	int e = sysctl_io_number(req, v, sizeof(v), &v, &changed);
	if (e || !changed) {
		return e;
	}
	if (v < 0 || v > 255) {
		return EINVAL;
	}
	return sweet_glyph_set((unsigned)v) ? EIO : 0;
}

SYSCTL_PROC(_kern, OID_AUTO, sweet_glyph, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
    0, 0, sysctl_sweet_glyph, "I", "glyph LED brightness 0..255");
#endif /* ARM64_BOARD_CONFIG_SWEET */

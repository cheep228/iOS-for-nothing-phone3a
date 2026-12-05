/*
 * gl_test: one triangle through the OpenGL ES library of the image (lib/libOSMesa.8.dylib: Mesa,
 * with its Adreno driver when the kernel has kept the GPU on -- boot-arg adreno_keep=1 -- and its
 * software one when not), read back and put on the panel. It says which driver drew, how long
 * it took and what a few pixels are, so that the picture need not be seen to be believed.
 *
 *   gl_test [SECONDS [WIDTH HEIGHT]]   keep the picture on the panel for so long (default 6: the
 *                                      window server draws over it with its next frame)
 *   gl_test fill [WIDTH HEIGHT]        no picture: how long the GPU takes over a frame of that size
 *                                      (default 1125 x 2436, what the window server draws), by what
 *                                      is in it -- see fill()
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/sysctl.h>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;

/* the kernel ring state (kern.sweet_gpu, VolcanoAdreno.cpp) */
static void
ring(const char *when)
{
	char s[1024] = "";
	size_t n = sizeof(s) - 1;
	if (sysctlbyname("kern.sweet_gpu", s, &n, NULL, 0) != 0) {
		snprintf(s, sizeof(s), "no kern.sweet_gpu");
	}
	printf("gl_test: ring %s: %s\n", when, s);
}

/* the first submission's command buffers, as the kernel kept them (kern.sweet_gpu_ib) */
static void
ib_dump(void)
{
	static uint32_t w[4096];
	size_t n = sizeof(w);
	if (sysctlbyname("kern.sweet_gpu_ib", w, &n, NULL, 0) != 0) {
		printf("gl_test: no kern.sweet_gpu_ib\n");
		return;
	}
	printf("gl_test: ib words %zu\n", n / 4);
	for (size_t i = 0; i < n / 4; i += 8) {
		printf("ib %04zx:", i);
		for (size_t k = i; k < i + 8 && k < n / 4; k++) {
			printf(" %08x", w[k]);
		}
		printf("\n");
	}
}

/* what the GPU sees at the A2D destinations (RB_A2D_DEST_BUFFER_BASE 0x8c18, flags 0x8c20) of the first submission */
static void
peek_dests(void)
{
	static uint32_t w[4096];
	size_t n = sizeof(w);
	if (sysctlbyname("kern.sweet_gpu_ib", w, &n, NULL, 0) != 0) {
		return;
	}
	int shown = 0;
	if (n / 4 > 4 && w[0] == 0xd00d0001) {         /* sanity: the first IB itself, should read back its words */
		uint64_t va = w[1] | ((uint64_t)w[2] << 32);
		uint32_t out[9] = { 0 };
		size_t on = sizeof(out);
		int r = sysctlbyname("kern.sweet_gpu_peek", out, &on, &va, sizeof(va));
		printf("gl_test: peek ib va %llx r %d ret %d: %08x %08x %08x %08x (want %08x %08x %08x %08x)\n", (unsigned long long)va, r,
		    (int)out[8], out[0], out[1], out[2], out[3], w[4], w[5], w[6], w[7]);
	}
	for (size_t i = 0; i + 1 < n / 4 && shown < 6; i++) {
		if ((w[i] == 0x8c18 || w[i] == 0x8c20) && (w[i + 1] & 0xf0000000) == 0x40000000) {
			uint64_t va = w[i + 1] | ((uint64_t)w[i + 3] << 32);
			uint32_t out[9] = { 0 };
			size_t on = sizeof(out);
			int r = sysctlbyname("kern.sweet_gpu_peek", out, &on, &va, sizeof(va));
			printf("gl_test: peek reg %04x va %llx r %d ret %d: %08x %08x %08x %08x %08x %08x %08x %08x\n", w[i],
			    (unsigned long long)va, r, (int)out[8], out[0], out[1], out[2], out[3], out[4], out[5], out[6], out[7]);
			shown++;
		}
	}
}

/* GPU register snapshots (kern.sweet_gpu_regs) and the kernel's own fill (kern.sweet_gpu_test mode 0) */
static uint32_t regs_before[0x2c00], regs_after[0x2c00];
static size_t regs_n;

static uint32_t
reg_of(size_t k)
{
	return k < 0x1000 ? 0x8000 + k : k < 0x2000 ? 0x9000 + (k - 0x1000) : k < 0x2800 ? 0xa800 + (k - 0x2000) : 0xb000 + (k - 0x2800);
}

static void
selftest0(const char *when)
{
	uint32_t out[10] = { 0 }, mode = 0;
	size_t on = sizeof(out);
	int r = sysctlbyname("kern.sweet_gpu_test", out, &on, &mode, sizeof(mode));
	printf("gl_test: selftest0 %s r %d ret %d changed %u: %08x %08x\n", when, r, (int)out[9], out[8], out[0], out[1]);
}

static void
regs_snap(uint32_t *w)
{
	size_t n = 0x2c00 * 4;
	int r = sysctlbyname("kern.sweet_gpu_regs", w, &n, NULL, 0);
	regs_n = r == 0 ? n / 4 : 0;
	printf("gl_test: regs snapshot r %d n %zu\n", r, regs_n);
}

static void
regs_diff(void)
{
	int shown = 0;
	for (size_t k = 0; k < regs_n; k++) {
		if (regs_before[k] != regs_after[k] && shown < 400) {
			printf("gl_test: regdiff %05x %08x -> %08x\n", reg_of(k), regs_before[k], regs_after[k]);
			shown++;
		}
	}
	printf("gl_test: regdiff shown %d\n", shown);
}

/* bisect: Mesa leaves CP state (not registers) that makes every later A2D fill write zeros. Reset candidate CP states one by one,
 * cumulatively, via raw PM4 in the kernel's selftest (mode bit 16), and see after which one the fill is right again. */
static uint32_t bis_in[1 + 2 * 512];

static uint32_t
par(uint32_t v)
{
	v ^= v >> 16; v ^= v >> 8; v ^= v >> 4;
	return (~(0x6996u >> (v & 0xf))) & 1;
}

static uint32_t
pk7(uint32_t op, uint32_t cnt)
{
	return 0x70000000u | cnt | (par(cnt) << 15) | (op << 16) | (par(op) << 23);
}

static int
bis_raw(const char *name, const uint32_t *w, size_t n)
{
	uint32_t out[10] = { 0 };
	size_t on = sizeof(out), m = 0;
	bis_in[0] = 0x10000;
	for (size_t i = 0; i < n; i++) {
		bis_in[1 + m++] = w[i];
	}
	while (m & 1) {
		bis_in[1 + m++] = 0x70000000u | (par(0) << 15) | (0x10u << 16) | (par(0x10) << 23);   /* CP_NOP, 0 dwords */
	}
	int r = sysctlbyname("kern.sweet_gpu_test", out, &on, bis_in, 4 + 4 * m);
	printf("gl_test: bisect %-12s n %zu r %d ret %d changed %u px %08x\n", name, n, r, (int)out[9], out[8], out[0]);
	fflush(stdout);
	if (r != 0 || out[9] != 0) {
		return -1;
	}
	return out[0] == 0xff4080ff;
}

static int
bis_block(uint32_t lo, uint32_t hi, const char *name)
{
	uint32_t out[10] = { 0 };
	size_t on = sizeof(out), m = 0;
	bis_in[0] = 0;
	for (size_t k = 0; k < regs_n && m < 512; k++) {
		uint32_t reg = reg_of(k);
		if (regs_before[k] != regs_after[k] && reg >= lo && reg <= hi) {
			bis_in[1 + 2 * m] = reg;
			bis_in[2 + 2 * m] = regs_before[k];
			m++;
		}
	}
	int r = sysctlbyname("kern.sweet_gpu_test", out, &on, bis_in, 4 + 8 * m);
	printf("gl_test: bisect %-10s %05x-%05x n %zu r %d ret %d changed %u px %08x\n", name, lo, hi, m, r, (int)out[9], out[8], out[0]);
	fflush(stdout);
	if (r != 0 || out[9] != 0) {
		return -1;
	}
	return out[0] == 0xff4080ff;
}

#include "mesa_replay.h"

static uint32_t
pk4(uint32_t reg, uint32_t cnt)
{
	return 0x40000000u | cnt | (par(cnt) << 7) | (reg << 8) | (par(reg) << 27);
}

/* which part of "RB_CCU_CACHE_CNTL = Mesa's + CCU_INVALIDATE_COLOR" breaks the fill, and which event repairs it */
static void
ccu_probe(const char *when)
{
	uint32_t ccu[] = { pk4(0x88e5, 1), 0x006800a8 };
	uint32_t ccu0[] = { pk4(0x88e5, 1), 0 };
	uint32_t inv[] = { pk7(0x46, 1), 0x19 };
	uint32_t both[] = { pk4(0x88e5, 1), 0x006800a8, pk7(0x46, 1), 0x21, pk7(0x46, 1), 0x19 };
	printf("gl_test: ccu probe %s\n", when);
	bis_raw("ccu-mesa", ccu, 2);
	bis_raw("ccu-0", ccu0, 2);
	bis_raw("inv-ccu0", inv, 2);
	bis_raw("ccu+inv", both, 6);
	bis_raw("ccu-0", ccu0, 2);
	static const struct { uint32_t ev; const char *name; } fix[] = {
		{ 0x1a, "ev-resolve-clean" }, { 0x1b, "ev-cch-fc-clean" }, { 0x1d, "ev-ccu-flush-col" }, { 0x32, "ev-cache-flush7" },
		{ 0x1f, "ev-end-resolve" }, { 0x30, "ev-cache-reset" },
	};
	for (size_t i = 0; i < sizeof(fix) / sizeof(fix[0]); i++) {
		uint32_t w[] = { pk7(0x46, 1), fix[i].ev };
		if (bis_raw(fix[i].name, w, 2) == 1) {
			break;
		}
	}
}

/* replay Mesa's first IB packet by packet before Mesa runs; the first packet after which the fill goes wrong is the culprit */
/* which CCU colour-cache GMEM offsets survive a CCU invalidate: the largest one that works bounds the real GMEM size */
static void
gmem_probe(void)
{
	static const uint32_t off[] = { 0x08, 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80, 0x90, 0xa8, 0xc0, 0xe0 };
	for (size_t i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
		uint32_t t[] = { pk4(0x88e5, 1), off[i], pk7(0x46, 1), 0x21, pk7(0x46, 1), 0x19 };
		uint32_t fix[] = { pk4(0x88e5, 1), 0, pk7(0x46, 1), 0x1a, pk7(0x46, 1), 0x1b, pk7(0x46, 1), 0x1d };
		char name[32];
		snprintf(name, sizeof(name), "ccu-off-%05x", off[i] << 12);
		bis_raw(name, t, 6);
		bis_raw("  repair", fix, 8);
	}
}

static void
replay_mesa(void)
{
	size_t np = sizeof(mesa_rp_op) / sizeof(mesa_rp_op[0]);
	for (size_t k = 0; k < np; k++) {
		const uint32_t *w = mesa_rp + mesa_rp_off[k];
		size_t n = mesa_rp_off[k + 1] - mesa_rp_off[k];
		char name[32];
		snprintf(name, sizeof(name), "rp%02zu-op%03x", k, mesa_rp_op[k]);
		int a = bis_raw(name, w, n);
		if (a != 1) {
			printf("gl_test: replay broke at %zu:", k);
			for (size_t i = 0; i < n && i < 40; i++) {
				printf(" %08x", w[i]);
			}
			printf("\n");
			break;
		}
	}
}

static void
bisect_regs(void)
{
	static const struct { uint32_t lo, hi; const char *name; } blk[] = {
		{ 0x9b00, 0x9b00, "9b00-mode" }, { 0x9802, 0x9802, "9802" }, { 0x980b, 0x980b, "980b" }, { 0x9814, 0x9815, "9814-5" },
		{ 0x9b16, 0x9b18, "9b16-8" }, { 0x9e04, 0x9e04, "9e04-dma" },
	};
	for (size_t i = 0; i < sizeof(blk) / sizeof(blk[0]); i++) {
		int a = bis_block(blk[i].lo, blk[i].hi, blk[i].name);
		if (a != 0) {
			printf("gl_test: bisect stop at %s -> %d\n", blk[i].name, a);
			break;
		}
	}
}

/* GL/osmesa.h and GLES2/gl2.h of Mesa, as far as they are used here */
typedef struct osmesa_context *OSMesaContext;
extern OSMesaContext OSMesaCreateContextAttribs(const int *attributes, OSMesaContext share);
extern unsigned char OSMesaMakeCurrent(OSMesaContext context, void *buffer, unsigned type, int width, int height);

extern const unsigned char *glGetString(unsigned name);
extern unsigned glGetError(void);
extern void glGenTextures(int n, unsigned *names);
extern void glBindTexture(unsigned target, unsigned texture);
extern void glTexImage2D(unsigned target, int level, int internal, int width, int height, int border, unsigned format,
    unsigned type, const void *pixels);
extern void glTexParameteri(unsigned target, unsigned name, int value);
extern void glGenFramebuffers(int n, unsigned *names);
extern void glBindFramebuffer(unsigned target, unsigned framebuffer);
extern void glFramebufferTexture2D(unsigned target, unsigned attachment, unsigned textarget, unsigned texture, int level);
extern unsigned glCheckFramebufferStatus(unsigned target);
extern void glViewport(int x, int y, int width, int height);
extern void glClearColor(float red, float green, float blue, float alpha);
extern void glClear(unsigned mask);
extern unsigned glCreateShader(unsigned type);
extern void glShaderSource(unsigned shader, int count, const char *const *strings, const int *lengths);
extern void glCompileShader(unsigned shader);
extern void glGetShaderiv(unsigned shader, unsigned name, int *value);
extern unsigned glCreateProgram(void);
extern void glAttachShader(unsigned program, unsigned shader);
extern void glBindAttribLocation(unsigned program, unsigned index, const char *name);
extern void glLinkProgram(unsigned program);
extern void glGetProgramiv(unsigned program, unsigned name, int *value);
extern void glUseProgram(unsigned program);
extern void glVertexAttribPointer(unsigned index, int size, unsigned type, unsigned char normalized, int stride,
    const void *pointer);
extern void glEnableVertexAttribArray(unsigned index);
extern void glDrawArrays(unsigned mode, int first, int count);
extern void glFinish(void);
extern void glEnable(unsigned what);
extern void glDisable(unsigned what);
extern void glBlendFunc(unsigned source, unsigned destination);
extern int glGetUniformLocation(unsigned program, const char *name);
extern void glUniform1i(int location, int value);
extern void glUniform4f(int location, float x, float y, float z, float w);
extern void glReadPixels(int x, int y, int width, int height, unsigned format, unsigned type, void *pixels);

#define OSMESA_RGBA                     0x1908
#define OSMESA_FORMAT                   0x22
#define OSMESA_PROFILE                  0x33
#define OSMESA_CONTEXT_MAJOR_VERSION    0x36
#define OSMESA_ES_PROFILE               0x38
#define GL_TRIANGLES                    0x0004
#define GL_TRIANGLE_STRIP               0x0005
#define GL_ONE                          1
#define GL_ONE_MINUS_SRC_ALPHA          0x0303
#define GL_BLEND                        0x0be2
#define GL_LINEAR                       0x2601
#define GL_TEXTURE_2D                   0x0de1
#define GL_UNSIGNED_BYTE                0x1401
#define GL_FLOAT                        0x1406
#define GL_RGBA                         0x1908
#define GL_VENDOR                       0x1f00
#define GL_RENDERER                     0x1f01
#define GL_VERSION                      0x1f02
#define GL_NEAREST                      0x2600
#define GL_TEXTURE_MAG_FILTER           0x2800
#define GL_TEXTURE_MIN_FILTER           0x2801
#define GL_COLOR_BUFFER_BIT             0x4000
#define GL_FRAGMENT_SHADER              0x8b30
#define GL_VERTEX_SHADER                0x8b31
#define GL_COMPILE_STATUS               0x8b81
#define GL_LINK_STATUS                  0x8b82
#define GL_FRAMEBUFFER_COMPLETE         0x8cd5
#define GL_COLOR_ATTACHMENT0            0x8ce0
#define GL_FRAMEBUFFER                  0x8d40

/* the kernel's GPU service takes pixels for the panel (drivers/gpu/hakios.gpu.cpp: kHakiosShow) */
struct show {
	uint64_t pixels;
	uint32_t width, height, row_bytes, pad;
};

static uint64_t
now_us(void)
{
	static mach_timebase_info_data_t base;

	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	return mach_absolute_time() * base.numer / base.denom / 1000;
}

static uint64_t
now_ms(void)
{
	static mach_timebase_info_data_t base;

	if (base.denom == 0) {
		mach_timebase_info(&base);
	}
	return mach_absolute_time() * base.numer / base.denom / 1000000;
}

static unsigned
shader(unsigned type, const char *text)
{
	unsigned name = glCreateShader(type);
	int good = 0;

	glShaderSource(name, 1, &text, NULL);
	glCompileShader(name);
	glGetShaderiv(name, GL_COMPILE_STATUS, &good);
	if (!good) {
		printf("gl_test: a shader does not compile\n");
	}
	return name;
}

/*
 * What a frame costs by what is in it. Each kind of frame is drawn sixteen times into a texture
 * of the size given, each time waited for (glFinish), and the shortest time is the one told:
 * the window server draws its own frames meanwhile, and they are in the way of some.
 *   - nothing but a clear: what a frame costs before anything is drawn in it (the GPU draws a
 *     picture of this size in pieces, in memory of its own, and writes each piece out);
 *   - no clear, one small rectangle: the same, and the picture as it was has to be read in first;
 *   - a clear and 1, 2, 4, 8 rectangles over all of it, in one colour: what covering every pixel
 *     once costs;
 *   - the same with a texture of the same size and blending, which is what a layer of the
 *     window server's is.
 * From these it can be told what a slow frame is slow at: the pieces written to memory and read
 * from it, or the pixels drawn.
 */
static void
fill(int width, int height)
{
	static const float all[] = { -1, -1, 1, -1, -1, 1, 1, 1 }, some[] = { -0.1f, -0.1f, 0.1f, -0.1f, -0.1f, 0.1f, 0.1f, 0.1f };
	static const struct {
		const char *what;
		int clear, layers, textured, small;
	} kinds[] = {
		{ "a clear and nothing else", 1, 0, 0, 0 },
		{ "no clear, one small rectangle", 0, 1, 0, 1 },
		{ "a clear, 1 rectangle over all of it", 1, 1, 0, 0 },
		{ "a clear, 2 rectangles", 1, 2, 0, 0 },
		{ "a clear, 4 rectangles", 1, 4, 0, 0 },
		{ "a clear, 8 rectangles", 1, 8, 0, 0 },
		{ "a clear, 1 rectangle with a texture, blended", 1, 1, 1, 0 },
		{ "a clear, 2 such", 1, 2, 1, 0 },
		{ "a clear, 4 such", 1, 4, 1, 0 },
		{ "a clear, 8 such", 1, 8, 1, 0 },
	};
	unsigned target = 0, source = 0, framebuffer = 0, program;
	uint32_t *pixels = malloc((size_t)width * (size_t)height * 4);
	int textured, colour, good = 0;

	if (pixels == NULL) {
		return;
	}
	for (size_t i = 0; i < (size_t)width * (size_t)height; i++) {
		pixels[i] = 0x80404040u + ((uint32_t)i * 2654435761u >> 28);
	}
	glGenTextures(1, &source);
	glBindTexture(GL_TEXTURE_2D, source);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
	free(pixels);
	glGenTextures(1, &target);
	glBindTexture(GL_TEXTURE_2D, target);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &framebuffer);
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
	program = glCreateProgram();
	glAttachShader(program, shader(GL_VERTEX_SHADER,
	    "attribute vec2 where; varying vec2 at;\n"
	    "void main() { gl_Position = vec4(where, 0.0, 1.0); at = where * 0.5 + 0.5; }\n"));
	glAttachShader(program, shader(GL_FRAGMENT_SHADER,
	    "precision mediump float; varying vec2 at; uniform sampler2D picture; uniform int textured; uniform vec4 colour;\n"
	    "void main() { gl_FragColor = textured != 0 ? texture2D(picture, at) * colour : colour; }\n"));
	glBindAttribLocation(program, 0, "where");
	glLinkProgram(program);
	glGetProgramiv(program, GL_LINK_STATUS, &good);
	if (!good || glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		printf("gl_test: fill: no program or no framebuffer\n");
		return;
	}
	glUseProgram(program);
	textured = glGetUniformLocation(program, "textured");
	colour = glGetUniformLocation(program, "colour");
	glUniform1i(glGetUniformLocation(program, "picture"), 0);
	glBindTexture(GL_TEXTURE_2D, source);
	glViewport(0, 0, width, height);
	glEnableVertexAttribArray(0);
	glClearColor(0.1f, 0.1f, 0.2f, 1.0f);
	printf("gl_test: fill: frames of %d x %d (%d KB), the shortest of 16 each:\n", width, height, width * height / 256);
	for (unsigned k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
		uint64_t least = ~0ull, most = 0;

		glUniform1i(textured, kinds[k].textured);
		if (kinds[k].textured) {
			glEnable(GL_BLEND);
			glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		} else {
			glDisable(GL_BLEND);
		}
		glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, kinds[k].small ? some : all);
		for (int frame = 0; frame < 16; frame++) {
			uint64_t began = now_us(), took;

			if (kinds[k].clear) {
				glClear(GL_COLOR_BUFFER_BIT);
			}
			for (int layer = 0; layer < kinds[k].layers; layer++) {
				glUniform4f(colour, 0.2f + 0.1f * (float)layer, 0.5f, 0.3f, 0.5f);
				glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
			}
			glFinish();
			took = now_us() - began;
			least = took < least ? took : least;
			most = took > most ? took : most;
		}
		printf("gl_test: fill: %-46s %5llu us (the longest %llu)\n", kinds[k].what, least, most);
	}
	printf("gl_test: fill: error %#x\n", glGetError());
}

extern void glGenerateMipmap(unsigned target);
extern void glTexSubImage2D(unsigned target, int level, int x, int y, int w, int h, unsigned format, unsigned type, const void *p);
extern void glDeleteTextures(int n, const unsigned *t);
extern void glDeleteFramebuffers(int n, const unsigned *t);
typedef unsigned GLuint;
typedef unsigned GLenum;
#ifndef GL_NEAREST_MIPMAP_NEAREST
#define GL_NEAREST_MIPMAP_NEAREST 0x2700
#endif
#ifndef GL_TEXTURE_WRAP_S
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_TRIANGLE_STRIP
#define GL_TRIANGLE_STRIP 5
#endif
/* mip probe: fill each level of a WxH texture with its own pattern (glTexImage2D per level, or
 * level 0 + glGenerateMipmap), sample each level by drawing a quad of exactly that level's size
 * with NEAREST_MIPMAP_NEAREST (so LOD = level), compare. */
static unsigned
mp_pat(int level, int x, int y, int c)
{
	return c == 0 ? (unsigned)(level * 37 + 20) & 255 : c == 1 ? (unsigned)(x * 7 + y) & 255 : c == 2 ? (unsigned)(y * 5 + x * 3) & 255 : 255;
}

static void
mip_probe2(int w, int h, int gen, GLenum minf, GLenum fmt, int sub);
static void
mip_probe(int w, int h, int gen, GLenum minf)
{
	mip_probe2(w, h, gen, minf, 0x1908, 0);
}
static void
mip_probe2(int w, int h, int gen, GLenum minf, GLenum fmt, int sub)
{
	static GLuint prog;
	GLuint tex, fb, out;
	int levels = 1, mw = w, mh = h;
	while (mw > 1 || mh > 1) { mw = mw > 1 ? mw / 2 : 1; mh = mh > 1 ? mh / 2 : 1; levels++; }
	if (!prog) {
		prog = glCreateProgram();
		glAttachShader(prog, shader(GL_VERTEX_SHADER, "attribute vec2 p; varying vec2 t; void main() { gl_Position = vec4(p, 0.0, 1.0); t = p * 0.5 + 0.5; }\n"));
		glAttachShader(prog, shader(GL_FRAGMENT_SHADER, "precision highp float; varying vec2 t; uniform sampler2D s; void main() { gl_FragColor = texture2D(s, t); }\n"));
		glBindAttribLocation(prog, 0, "p");
		glLinkProgram(prog);
	}
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	uint8_t *buf = malloc((size_t)w * h * 4), *rd = malloc((size_t)w * h * 4);
	for (int l = 0; l < levels; l++) {
		int lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
		if (gen && l > 0) break;
		for (int y = 0; y < lh; y++) for (int x = 0; x < lw; x++) for (int c = 0; c < 4; c++)
			buf[((size_t)y * lw + x) * 4 + c] = (uint8_t)mp_pat(l, x, y, c);
		if (fmt != 0x1908) for (size_t i = 0; i < (size_t)lw * lh; i++) { uint8_t t = buf[4 * i]; buf[4 * i] = buf[4 * i + 2]; buf[4 * i + 2] = t; }
		if (sub) {
			glTexImage2D(GL_TEXTURE_2D, l, fmt, lw, lh, 0, fmt, GL_UNSIGNED_BYTE, NULL);
			glTexSubImage2D(GL_TEXTURE_2D, l, 0, 0, lw, lh, fmt, GL_UNSIGNED_BYTE, buf);
		} else {
			glTexImage2D(GL_TEXTURE_2D, l, fmt, lw, lh, 0, fmt, GL_UNSIGNED_BYTE, buf);
		}
	}
	if (gen) glGenerateMipmap(GL_TEXTURE_2D);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, minf);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	static const float quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	char line[600]; int n = 0;
	n += snprintf(line + n, sizeof(line) - n, "mipprobe %dx%d %s %s %s%s:", w, h, gen ? "gen" : "upload", minf == GL_NEAREST_MIPMAP_NEAREST ? "nmn" : "lml", fmt == 0x1908 ? "rgba" : "bgra", sub ? " sub" : "");
	for (int l = 1; l < levels && l < 8; l++) {
		int lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
		glGenTextures(1, &out);
		glBindTexture(GL_TEXTURE_2D, out);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, lw, lh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glGenFramebuffers(1, &fb);
		glBindFramebuffer(GL_FRAMEBUFFER, fb);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out, 0);
		glBindTexture(GL_TEXTURE_2D, tex);
		glUseProgram(prog);
		glViewport(0, 0, lw, lh);
		glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, quad);
		glEnableVertexAttribArray(0);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		memset(rd, 0, (size_t)lw * lh * 4);
		glReadPixels(0, 0, lw, lh, GL_RGBA, GL_UNSIGNED_BYTE, rd);
		int bad = 0, fx = -1, fy = -1, rowbad = -1;
		for (int y = 0; y < lh; y++) for (int x = 0; x < lw; x++) {
			const uint8_t *p = rd + ((size_t)y * lw + x) * 4;
			int ok;
			if (gen) {
				/* average of the level-0 footprint of this texel (box filter approx), tolerance 12 */
				int sx = w / lw, sy = h / lh; unsigned a1 = 0, a2 = 0, k = 0;
				for (int yy = y * sy; yy < y * sy + sy && yy < h; yy++) for (int xx = x * sx; xx < x * sx + sx && xx < w; xx++) { a1 += mp_pat(0, xx, yy, 1); a2 += mp_pat(0, xx, yy, 2); k++; }
				a1 = k ? a1 / k : 0; a2 = k ? a2 / k : 0;
				ok = p[0] == mp_pat(0, 0, 0, 0) && (w % lw || h % lh || ((int)p[1] - (int)a1 < 12 && (int)a1 - (int)p[1] < 12 && (int)p[2] - (int)a2 < 12 && (int)a2 - (int)p[2] < 12));
			}
			else ok = p[0] == mp_pat(l, x, y, 0) && p[1] == mp_pat(l, x, y, 1) && p[2] == mp_pat(l, x, y, 2);
			if (!ok) { if (!bad++) { fx = x; fy = y; } if (rowbad < 0 || y < rowbad) rowbad = y; }
		}
		const uint8_t *q = fx >= 0 ? rd + ((size_t)fy * lw + fx) * 4 : rd;
		n += snprintf(line + n, sizeof(line) - n, " L%d(%dx%d) bad %d", l, lw, lh, bad);
		if (bad && n < 480) n += snprintf(line + n, sizeof(line) - n, " @%d,%d got %u,%u,%u want %u,%u,%u", fx, fy, q[0], q[1], q[2],
		    gen ? mp_pat(0,0,0,0) : mp_pat(l, fx, fy, 0), mp_pat(l, fx, fy, 1), mp_pat(l, fx, fy, 2));
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		glDeleteFramebuffers(1, &fb);
		glDeleteTextures(1, &out);
	}
	printf("%s; err %#x\n", line, glGetError());
	glDeleteTextures(1, &tex);
	free(buf); free(rd);
}

/* render-target mips: (a) draw level 0 through an FBO, glGenerateMipmap, check every level;
 * (b) allocate all levels, draw a solid colour into each level L through an FBO, check each. */
static void
rt_probe(int w, int h)
{
	static GLuint pp, sp;
	static const float quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	GLuint tex, fb, out, fb2;
	int levels = 1, mw = w, mh = h;
	while (mw > 1 || mh > 1) { mw = mw > 1 ? mw / 2 : 1; mh = mh > 1 ? mh / 2 : 1; levels++; }
	if (!pp) {
		pp = glCreateProgram();
		glAttachShader(pp, shader(GL_VERTEX_SHADER, "attribute vec2 p; void main() { gl_Position = vec4(p, 0.0, 1.0); }\n"));
		glAttachShader(pp, shader(GL_FRAGMENT_SHADER, "precision highp float; uniform vec4 k; void main() { vec2 f = floor(gl_FragCoord.xy); gl_FragColor = k.w > 0.5 ? vec4(k.xyz, 1.0) : vec4(k.x, mod(f.x, 256.0) / 255.0, mod(f.y, 256.0) / 255.0, 1.0); }\n"));
		glBindAttribLocation(pp, 0, "p");
		glLinkProgram(pp);
		sp = glCreateProgram();
		glAttachShader(sp, shader(GL_VERTEX_SHADER, "attribute vec2 p; varying vec2 t; void main() { gl_Position = vec4(p, 0.0, 1.0); t = p * 0.5 + 0.5; }\n"));
		glAttachShader(sp, shader(GL_FRAGMENT_SHADER, "precision highp float; varying vec2 t; uniform sampler2D s; void main() { gl_FragColor = texture2D(s, t); }\n"));
		glBindAttribLocation(sp, 0, "p");
		glLinkProgram(sp);
	}
	uint8_t *rd = malloc((size_t)w * h * 4);
	glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, quad);
	glEnableVertexAttribArray(0);
	for (int mode = 0; mode < 2; mode++) {
		char line[1400]; int n = 0;
		n += snprintf(line + n, sizeof(line) - n, "rtprobe %dx%d %s:", w, h, mode ? "draw-each-level" : "draw0+gen");
		glGenTextures(1, &tex);
		glBindTexture(GL_TEXTURE_2D, tex);
		for (int l = 0; l < (mode ? levels : 1); l++) {
			int lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
			glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, lw, lh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		}
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glGenFramebuffers(1, &fb);
		glBindFramebuffer(GL_FRAMEBUFFER, fb);
		glUseProgram(pp);
		int kl = glGetUniformLocation(pp, "k");
		for (int l = 0; l < (mode ? levels : 1); l++) {
			int lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, l);
			if (l == 0 && glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) n += snprintf(line + n, sizeof(line) - n, " incomplete");
			glViewport(0, 0, lw, lh);
			if (mode) glUniform4f(kl, (float)((l * 37 + 20) & 255) / 255.0f, (float)l / 255.0f, 0.5f, 1.0f);
			else glUniform4f(kl, 20.0f / 255.0f, 0, 0, 0);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
			{       /* straight back from the attachment, no sampler */
				uint8_t px[4] = { 1, 2, 3, 4 }, px2[4] = { 1, 2, 3, 4 };
				glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
				glReadPixels(lw > 3 ? 3 : 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px2);
				if (n < 1200) n += snprintf(line + n, sizeof(line) - n, " w%d=%u,%u,%u|%u,%u,%u", l, px[0], px[1], px[2], px2[0], px2[1], px2[2]);
			}
		}
		if (mode) {     /* level 0 read back through an attachment after all the levels were drawn */
			uint8_t px[4] = { 1, 2, 3, 4 };
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
			glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 2);
			uint8_t q[4] = { 1, 2, 3, 4 };
			glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, q);
			n += snprintf(line + n, sizeof(line) - n, " after: L0=%u,%u,%u L2=%u,%u,%u;", px[0], px[1], px[2], q[0], q[1], q[2]);
		}
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		if (!mode) { glBindTexture(GL_TEXTURE_2D, tex); glGenerateMipmap(GL_TEXTURE_2D); }
		for (int l = 0; l < levels && l < 9; l++) {
			int lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1, s = w / lw;
			glGenTextures(1, &out);
			glBindTexture(GL_TEXTURE_2D, out);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, lw, lh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			glGenFramebuffers(1, &fb2);
			glBindFramebuffer(GL_FRAMEBUFFER, fb2);
			glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out, 0);
			glBindTexture(GL_TEXTURE_2D, tex);
			glUseProgram(sp);
			glViewport(0, 0, lw, lh);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
			glReadPixels(0, 0, lw, lh, GL_RGBA, GL_UNSIGNED_BYTE, rd);
			int bad = 0, fx = 0, fy = 0; unsigned w0 = 0, w1 = 0, w2 = 0;
			for (int y = 0; y < lh; y++) for (int x = 0; x < lw; x++) {
				const uint8_t *p = rd + ((size_t)y * lw + x) * 4;
				unsigned e0, e1, e2;
				if (mode) { e0 = (unsigned)(l * 37 + 20) & 255; e1 = (unsigned)l; e2 = 128; }
				else { e0 = 20; e1 = (unsigned)((x * s * 2 + s - 1) / 2) & 255; e2 = (unsigned)((y * s * 2 + s - 1) / 2) & 255; }
				int d1 = (int)p[1] - (int)e1, d2 = (int)p[2] - (int)e2;
				if (p[0] != e0 && (int)p[0] - (int)e0 > 1) goto badpx;
				if ((int)e0 - (int)p[0] > 1) goto badpx;
				if (d1 > 2 || d1 < -2 || d2 > 2 || d2 < -2) goto badpx;
				continue;
			badpx:
				if (!bad++) { fx = x; fy = y; w0 = e0; w1 = e1; w2 = e2; }
			}
			n += snprintf(line + n, sizeof(line) - n, " L%d bad %d", l, bad);
			if (bad && n < 1200) { const uint8_t *q = rd + ((size_t)fy * lw + fx) * 4; n += snprintf(line + n, sizeof(line) - n, " @%d,%d %u,%u,%u/%u,%u,%u", fx, fy, q[0], q[1], q[2], w0, w1, w2); }
			glBindFramebuffer(GL_FRAMEBUFFER, 0);
			glDeleteFramebuffers(1, &fb2);
			glDeleteTextures(1, &out);
		}
		printf("%s; err %#x\n", line, glGetError());
		glDeleteFramebuffers(1, &fb);
		glDeleteTextures(1, &tex);
	}
	free(rd);
}

extern void glDrawElements(unsigned mode, int count, unsigned type, const void *indices);
extern void glUniform4fv(int location, int count, const float *v);
extern void glUniformMatrix4fv(int location, int count, unsigned char transpose, const float *v);
extern void glFlush(void);
extern void glGenBuffers(int n, unsigned *b);
extern void glBindBuffer(unsigned target, unsigned b);
extern void glBufferData(unsigned target, long size, const void *data, unsigned usage);
extern void glDeleteBuffers(int n, const unsigned *b);
extern void glDisableVertexAttribArray(unsigned index);
/*
 * uniform probe, the way CoreAnimation draws: one client array of 48-byte vertices (position at 0,
 * texture coordinate at 16, colour at 32), quads by client indices, two programs taking turns with
 * their own uniforms (texmat0 as CA's vertex shader uses it), N draws into cells of a 320 x 320
 * target, each cell checked after.
 */
static void
uniform_probe2(int draws, int flush_every, int mode);
static void
uniform_probe(int draws, int flush_every)
{
	uniform_probe2(draws, flush_every, 0);
}
/* mode 0: client interleaved array, client indices; 1: the vertices in a VBO; 2: glDrawArrays (6 a quad, client);
 * 3: separate tight client arrays; 4: texture coordinate read as a vec4 */
static void
uniform_probe2(int draws, int flush_every, int mode)
{
	static GLuint pav[3], pbv[3];
	static int mav[3], mbv[3], tav[3], tbv[3], kav[3], kbv[3];
	int vi = mode == 5 ? 1 : mode == 6 ? 2 : 0;
	GLuint pa = pav[vi], pb = pbv[vi];
	int ma, mb, ta, tb, ka, kb;
	enum { W = 320, CELL = 16, PER = W / CELL };
	GLuint out, fb;
	float *v = malloc(sizeof(float) * 12 * 4 * (size_t)draws);
	uint16_t *ix = malloc(sizeof(uint16_t) * 6 * (size_t)draws);
	uint8_t *rd = malloc(W * W * 4);
	const char *vs = "uniform highp mat4 vertex_matrix; uniform highp vec4 texmat0; attribute highp vec4 vertex_position; "
	    "attribute highp vec2 vertex_texcoord0; varying highp vec2 t; void main() { gl_Position = vertex_matrix * vertex_position; "
	    "t = vertex_texcoord0 * texmat0.xy + texmat0.zw; }\n";
	if (vi == 1) vs = "uniform highp mat4 vertex_matrix; uniform highp vec4 texmat0; attribute highp vec4 vertex_position; "
	    "attribute highp vec2 vertex_texcoord0; varying highp vec2 t; void main() { gl_Position = vertex_matrix * vertex_position; "
	    "t = texmat0.xy * 0.25 + texmat0.zw; }\n";
	if (vi == 2) vs = "uniform highp mat4 vertex_matrix; uniform highp vec4 texmat0; attribute highp vec4 vertex_position; "
	    "attribute highp vec2 vertex_texcoord0; varying highp vec2 t; void main() { gl_Position = vertex_matrix * vertex_position; "
	    "t = vertex_texcoord0; }\n";
	if (!pa) {
		for (int k = 0; k < 2; k++) {
			GLuint pr = glCreateProgram();
			glAttachShader(pr, shader(GL_VERTEX_SHADER, vs));
			glAttachShader(pr, shader(GL_FRAGMENT_SHADER, k == 0 ?
			    "precision highp float; varying highp vec2 t; uniform vec4 k; void main() { gl_FragColor = vec4(t, k.x, 1.0); }\n" :
			    "precision highp float; varying highp vec2 t; uniform vec4 k; void main() { gl_FragColor = vec4(t.y, t.x, k.y, 1.0); }\n"));
			glBindAttribLocation(pr, 0, "vertex_position");
			glBindAttribLocation(pr, 2, "vertex_texcoord0");
			glLinkProgram(pr);
			if (k == 0) { pa = pr; ma = glGetUniformLocation(pr, "vertex_matrix"); ta = glGetUniformLocation(pr, "texmat0"); ka = glGetUniformLocation(pr, "k"); }
			else { pb = pr; mb = glGetUniformLocation(pr, "vertex_matrix"); tb = glGetUniformLocation(pr, "texmat0"); kb = glGetUniformLocation(pr, "k"); }
		}
		pav[vi] = pa; pbv[vi] = pb; mav[vi] = ma; mbv[vi] = mb; tav[vi] = ta; tbv[vi] = tb; kav[vi] = ka; kbv[vi] = kb;
	}
	ma = mav[vi]; mb = mbv[vi]; ta = tav[vi]; tb = tbv[vi]; ka = kav[vi]; kb = kbv[vi];
	/* vertices in pixels of the target; the matrix takes them to -1..1 */
	for (int i = 0; i < draws; i++) {
		int cx = (i % PER) * CELL, cy = ((i / PER) % PER) * CELL;
		for (int c = 0; c < 4; c++) {
			float *q = v + ((size_t)i * 4 + (size_t)c) * 12;
			memset(q, 0, 48);
			q[0] = (float)(cx + ((c & 1) ? CELL : 0));
			q[1] = (float)(cy + ((c & 2) ? CELL : 0));
			q[2] = 0; q[3] = 1;
			q[4] = (c & 1) ? 1.0f : 0.0f;     /* texture coordinate */
			q[5] = (c & 2) ? 1.0f : 0.0f;
		}
		uint16_t b = (uint16_t)(i * 4);
		ix[i * 6 + 0] = b; ix[i * 6 + 1] = b + 1; ix[i * 6 + 2] = b + 2;
		ix[i * 6 + 3] = b + 2; ix[i * 6 + 4] = b + 1; ix[i * 6 + 5] = b + 3;
	}
	static const float m[16] = { 2.0f / W, 0, 0, 0, 0, 2.0f / W, 0, 0, 0, 0, 1, 0, -1, -1, 0, 1 };
	glGenTextures(1, &out);
	glBindTexture(GL_TEXTURE_2D, out);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, W, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out, 0);
	glViewport(0, 0, W, W);
	glClearColor(0, 0, 0, 0);
	glClear(0x4000);
	GLuint vbo = 0;
	float *v6 = NULL, *pos = NULL, *tc = NULL;
	if (mode == 1) {
		glGenBuffers(1, &vbo);
		glBindBuffer(0x8892, vbo);
		glBufferData(0x8892, (long)(48 * 4 * (size_t)draws), v, 0x88E4);
		glVertexAttribPointer(0, 4, 0x1406, 0, 48, (const void *)0);
		glVertexAttribPointer(2, 2, 0x1406, 0, 48, (const void *)16);
	} else if (mode == 2) {
		v6 = malloc(48 * 6 * (size_t)draws);
		for (int i = 0; i < draws; i++) for (int c = 0; c < 6; c++) memcpy(v6 + ((size_t)i * 6 + (size_t)c) * 12, v + (size_t)ix[i * 6 + c] * 12, 48);
		glVertexAttribPointer(0, 4, 0x1406, 0, 48, v6);
		glVertexAttribPointer(2, 2, 0x1406, 0, 48, v6 + 4);
	} else if (mode == 3) {
		pos = malloc(16 * 4 * (size_t)draws);
		tc = malloc(8 * 4 * (size_t)draws);
		for (int i = 0; i < 4 * draws; i++) { memcpy(pos + 4 * i, v + 12 * i, 16); memcpy(tc + 2 * i, v + 12 * i + 4, 8); }
		glVertexAttribPointer(0, 4, 0x1406, 0, 0, pos);
		glVertexAttribPointer(2, 2, 0x1406, 0, 0, tc);
	} else {
		glVertexAttribPointer(0, 4, 0x1406, 0, 48, v);
		glVertexAttribPointer(2, mode == 4 ? 4 : 2, 0x1406, 0, 48, v + 4);
	}
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(2);
	int n = draws < PER * PER ? draws : PER * PER;
	for (int i = 0; i < n; i++) {
		/* A: texmat (1,1,0,0) -> a gradient; B: texmat (0,0,s,u), a colour of its own per draw */
		if (i % 2 == 0) {
			glUseProgram(pa);
			glUniformMatrix4fv(ma, 1, 0, m);
			float tm[4] = { 1, 1, 0, 0 }, k[4] = { (float)(i % 7) / 8.0f, 0, 0, 0 };
			glUniform4fv(ta, 1, tm);
			glUniform4fv(ka, 1, k);
		} else {
			glUseProgram(pb);
			glUniformMatrix4fv(mb, 1, 0, m);
			float tm[4] = { 0.001f, 0.002f, (float)(i % 5) / 8.0f + 0.25f, (float)(i % 3) / 8.0f + 0.25f }, k[4] = { 0, 0.5f, 0, 0 };
			glUniform4fv(tb, 1, tm);
			glUniform4fv(kb, 1, k);
		}
		if (mode == 2) glDrawArrays(4, i * 6, 6);
		else glDrawElements(4, 6, 0x1403, ix + i * 6);
		if (flush_every && (i + 1) % flush_every == 0) glFlush();
	}
	glReadPixels(0, 0, W, W, GL_RGBA, GL_UNSIGNED_BYTE, rd);
	int bad = 0, first = -1, firstx = 0, firsty = 0; uint8_t got[4] = { 0 }, want[4] = { 0 };
	for (int i = 0; i < n; i++) {
		int cx = (i % PER) * CELL, cy = ((i / PER) % PER) * CELL, cellbad = 0;
		for (int y = 1; y < CELL - 1 && !cellbad; y += 3) for (int x = 1; x < CELL - 1 && !cellbad; x += 3) {
			const uint8_t *q = rd + ((size_t)(cy + y) * W + (size_t)(cx + x)) * 4;
			float tx = (x + 0.5f) / CELL, ty = (y + 0.5f) / CELL;
			int e0, e1, e2;
			if (vi == 1) tx = ty = 0.25f;
			if (i % 2 == 0) { e0 = (int)(tx * 255 + 0.5f); e1 = (int)(ty * 255 + 0.5f); e2 = (int)((float)(i % 7) / 8.0f * 255 + 0.5f); }
			else if (vi == 2) { e0 = (int)(ty * 255 + 0.5f); e1 = (int)(tx * 255 + 0.5f); e2 = 128; }
			else { float sx = (vi == 1 ? 0.00025f : 0.001f * tx) + (float)(i % 5) / 8.0f + 0.25f, sy = (vi == 1 ? 0.0005f : 0.002f * ty) + (float)(i % 3) / 8.0f + 0.25f;
				e0 = (int)(sy * 255 + 0.5f); e1 = (int)(sx * 255 + 0.5f); e2 = 128; }
			if (abs(q[0] - e0) > 3 || abs(q[1] - e1) > 3 || abs(q[2] - e2) > 3) {
				cellbad = 1;
				if (first < 0) { first = i; firstx = x; firsty = y; memcpy(got, q, 4); want[0] = (uint8_t)e0; want[1] = (uint8_t)e1; want[2] = (uint8_t)e2; }
			}
		}
		bad += cellbad;
	}
	printf("uniformprobe %d draws flush %d mode %d: %d of %d cells bad", draws, flush_every, mode, bad, n);
	if (first >= 0) printf(", first draw %d @%d,%d got %u,%u,%u want %u,%u,%u", first, firstx, firsty, got[0], got[1], got[2], want[0], want[1], want[2]);
	printf("; err %#x\n", glGetError());
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDeleteFramebuffers(1, &fb);
	glDeleteTextures(1, &out);
	if (vbo) { glBindBuffer(0x8892, 0); glDeleteBuffers(1, &vbo); }
	glDisableVertexAttribArray(2);
	free(v6); free(pos); free(tc);
	free(v); free(ix); free(rd);
}

/* basic probe: (a) a varying straight to colour, (b) a 64x64 texture (no mips) sampled 1:1 */
static void
basic_probe(const char *when)
{
	static GLuint vp, tp;
	static const float quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	GLuint tex, out, fb;
	uint8_t *rd = malloc(64 * 64 * 4), *buf = malloc(64 * 64 * 4);
	if (!vp) {
		vp = glCreateProgram();
		glAttachShader(vp, shader(GL_VERTEX_SHADER, "attribute vec2 p; varying vec2 t; void main() { gl_Position = vec4(p, 0.0, 1.0); t = p * 0.5 + 0.5; }\n"));
		glAttachShader(vp, shader(GL_FRAGMENT_SHADER, "precision highp float; varying vec2 t; void main() { gl_FragColor = vec4(t, 0.5, 1.0); }\n"));
		glBindAttribLocation(vp, 0, "p");
		glLinkProgram(vp);
		tp = glCreateProgram();
		glAttachShader(tp, shader(GL_VERTEX_SHADER, "attribute vec2 p; varying vec2 t; void main() { gl_Position = vec4(p, 0.0, 1.0); t = p * 0.5 + 0.5; }\n"));
		glAttachShader(tp, shader(GL_FRAGMENT_SHADER, "precision highp float; varying vec2 t; uniform sampler2D s; void main() { gl_FragColor = texture2D(s, t); }\n"));
		glBindAttribLocation(tp, 0, "p");
		glLinkProgram(tp);
	}
	glGenTextures(1, &out);
	glBindTexture(GL_TEXTURE_2D, out);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, out, 0);
	glViewport(0, 0, 64, 64);
	glVertexAttribPointer(0, 2, GL_FLOAT, 0, 0, quad);
	glEnableVertexAttribArray(0);
	glUseProgram(vp);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, rd);
	int vbad = 0, vx = -1, vy = -1;
	for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) {
		const uint8_t *q = rd + (y * 64 + x) * 4;
		int ex = (int)(((x + 0.5) / 64.0) * 255.0 + 0.5), ey = (int)(((y + 0.5) / 64.0) * 255.0 + 0.5);
		if (q[0] - ex > 2 || ex - q[0] > 2 || q[1] - ey > 2 || ey - q[1] > 2) { if (!vbad++) { vx = x; vy = y; } }
	}
	const uint8_t *vq = vx >= 0 ? rd + (vy * 64 + vx) * 4 : rd;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	for (int i = 0; i < 64 * 64; i++) { buf[4 * i] = (uint8_t)(i & 63) * 4; buf[4 * i + 1] = (uint8_t)(i >> 6) * 4; buf[4 * i + 2] = 99; buf[4 * i + 3] = 255; }
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, buf);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glUseProgram(tp);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	glReadPixels(0, 0, 64, 64, GL_RGBA, GL_UNSIGNED_BYTE, rd);
	int tbad = 0, tx = -1, ty = -1;
	for (int i = 0; i < 64 * 64; i++) if (memcmp(rd + 4 * i, buf + 4 * i, 3)) { if (!tbad++) { tx = i & 63; ty = i >> 6; } }
	const uint8_t *tq = tx >= 0 ? rd + (ty * 64 + tx) * 4 : rd;
	printf("basicprobe %s: varying bad %d @%d,%d %u,%u,%u; texture bad %d @%d,%d %u,%u,%u; err %#x\n", when, vbad, vx, vy, vq[0], vq[1], vq[2],
	    tbad, tx, ty, tq[0], tq[1], tq[2], glGetError());
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glDeleteFramebuffers(1, &fb);
	glDeleteTextures(1, &out);
	glDeleteTextures(1, &tex);
	free(rd); free(buf);
}

int
main(int argc, char **argv)
{
	static const int attributes[] = { OSMESA_FORMAT, OSMESA_RGBA, OSMESA_PROFILE, OSMESA_ES_PROFILE,
		                          OSMESA_CONTEXT_MAJOR_VERSION, 2, 0 };
	static const float corners[] = {
		/* where, and what colour */
		-0.8f, -0.6f, 1, 0, 0,
		0.8f, -0.6f, 0, 1, 0,
		0.0f, 0.7f, 0, 0, 1,
	};
	static unsigned char window[16 * 16 * 4];
	int seconds = argc > 1 ? atoi(argv[1]) : 6, width = argc > 3 ? atoi(argv[2]) : 1080;
	int height = argc > 3 ? atoi(argv[3]) : 2400;
	unsigned texture = 0, framebuffer = 0, program, coloured = 0;
	uint8_t *drawn, *shown;
	uint64_t began, drew, read;
	io_service_t service;
	io_connect_t connection = 0;
	OSMesaContext context;
	int good = 0;

	setvbuf(stdout, NULL, _IONBF, 0);
	{
		char ba[512] = "";
		size_t bl = sizeof(ba) - 1;
		sysctlbyname("kern.bootargs", ba, &bl, NULL, 0);
		printf("gl_test: start, boot-args %s\n", ba);
	}
	if (argc == 1 && getenv("FD_MESA_DEBUG") == NULL) {
		setenv("FD_MESA_DEBUG", "sysmem,noubwc,nolrz", 1);
	}
	printf("gl_test: FD_MESA_DEBUG=%s\n", getenv("FD_MESA_DEBUG") ? getenv("FD_MESA_DEBUG") : "");
	if (argc > 1 && strcmp(argv[1], "uprobe") == 0) {
		/* a child of sweetinit's run: the uniform probe alone, with the environment it was given */
		context = OSMesaCreateContextAttribs(attributes, NULL);
		if (context == NULL || !OSMesaMakeCurrent(context, window, GL_UNSIGNED_BYTE, 16, 16)) {
			printf("gl_test: uprobe: no context\n");
			return 1;
		}
		printf("uprobe env: FD_MESA_DEBUG=%s FD_DRAWINV=%s IR3_SHADER_DEBUG=%s FD_FENCE7=%s\n", getenv("FD_MESA_DEBUG"),
		    getenv("FD_DRAWINV") ? getenv("FD_DRAWINV") : "-", getenv("IR3_SHADER_DEBUG") ? getenv("IR3_SHADER_DEBUG") : "-",
		    getenv("FD_FENCE7") ? getenv("FD_FENCE7") : "-");
		uniform_probe(400, 0);
		uniform_probe(400, 0);
		uniform_probe(400, 0);
		return 0;
	}
	ring("before");
	selftest0("before mesa");
	selftest0("before mesa 2");
	// gmem_probe();
	regs_snap(regs_before);
	context = OSMesaCreateContextAttribs(attributes, NULL);
	if (context == NULL || !OSMesaMakeCurrent(context, window, GL_UNSIGNED_BYTE, 16, 16)) {
		printf("gl_test: no OpenGL ES context\n");
		return 1;
	}
	printf("gl_test: %s; %s; %s\n", (const char *)glGetString(GL_VENDOR), (const char *)glGetString(GL_RENDERER),
	    (const char *)glGetString(GL_VERSION));
	{
		uint64_t t0 = now_ms();
		unsigned char px[4] = { 7, 7, 7, 7 };
		glClearColor(1.0f, 0.5f, 0.25f, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		glFinish();
		uint64_t t1 = now_ms();
		ring("after a 16x16 clear");
		glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
		printf("gl_test: 16x16 clear %llu ms, pixel %u %u %u %u (want 255 128 64 255), window %u %u %u %u\n", t1 - t0, px[0], px[1],
		    px[2], px[3], window[0], window[1], window[2], window[3]);
		peek_dests();
		regs_snap(regs_after);
		regs_diff();
		for (uint32_t mode = 0; mode < 16; mode += 15) {
			uint32_t out[10] = { 0 };
			size_t on = sizeof(out);
			int r = sysctlbyname("kern.sweet_gpu_test", out, &on, &mode, sizeof(mode));
			printf("gl_test: selftest mode %u%s%s%s%s r %d ret %d changed %u: %08x %08x %08x %08x\n", mode, (mode & 1) ? " tiled" : "",
			    (mode & 2) ? " mesa-ccu" : "", (mode & 4) ? " bunch" : "", (mode & 8) ? " pitch256" : "", r, (int)out[9], out[8],
			    out[0], out[1], out[2], out[3]);
		}
		ib_dump();
	}
	if (argc == 1) {
		basic_probe("first");
		uniform_probe(400, 0);
		uniform_probe(400, 0);
		uniform_probe(400, 50);
		uniform_probe(400, 0);
		/* (mode 5/6 split done: g492) */
		if (0) {
			static const char *variants[][3] = {
{ "FD_MESA_GMEM=524288", NULL, NULL },				{ "FD_MESA_GMEM=524288", "FD_SYSVPC=0x4000,0x3000,0x5000", NULL },				{ "FD_MESA_GMEM=393216", "FD_SYSVPC=0x4000,0x3000,0x5000", NULL },				{ "FD_MESA_GMEM=262144", "FD_SYSVPC=0x4000,0x3000,0x5000", NULL },				{ "FD_SYSVPC=0x40000,0x20000,0x8000", NULL, NULL },
			};
			for (unsigned v = 0; v < sizeof(variants) / sizeof(variants[0]); v++) {
				char *env[256];
				unsigned ne = 0;
				for (char **e = environ; *e != NULL && ne < 240; e++) {
					int skip = 0;
					for (unsigned k = 0; k < 3 && variants[v][k] != NULL; k++) {
						size_t l = strcspn(variants[v][k], "=") + 1;
						if (strncmp(*e, variants[v][k], l) == 0) skip = 1;
					}
					if (!skip) env[ne++] = *e;
				}
				for (unsigned k = 0; k < 3 && variants[v][k] != NULL; k++) env[ne++] = (char *)variants[v][k];
				if (getenv("FD_MESA_DEBUG") == NULL || strncmp(variants[v][0], "FD_MESA_DEBUG", 13) != 0) {
					/* (FD_MESA_DEBUG is in the environment already: setenv above) */
				}
				env[ne] = NULL;
				char *args[] = { "rgprobe", "uprobe", NULL };
				pid_t pid;
				int st = 0;
				if (posix_spawn(&pid, "/usr/libexec/rgprobe", NULL, NULL, args, env) == 0) {
					waitpid(pid, &st, 0);
					printf("uprobe variant %s: exit %d\n", variants[v][0], st);
				} else {
					printf("uprobe variant %s: spawn failed\n", variants[v][0]);
				}
			}
		}
		mip_probe(256, 256, 0, GL_NEAREST_MIPMAP_NEAREST);
		basic_probe("after mip256");
		rt_probe(128, 128);
		basic_probe("after rt128");
		rt_probe(256, 256);
		basic_probe("after rt256");
		mip_probe(256, 256, 0, GL_NEAREST_MIPMAP_NEAREST);
		rt_probe(240, 240);
		basic_probe("after rt240");
		static const int sz[][2] = { { 256, 256 } };
		for (unsigned i = 0; i < sizeof(sz) / sizeof(sz[0]); i++) {
			mip_probe(sz[i][0], sz[i][1], 0, GL_NEAREST_MIPMAP_NEAREST);
			mip_probe(sz[i][0], sz[i][1], 1, GL_NEAREST_MIPMAP_NEAREST);
			mip_probe2(sz[i][0], sz[i][1], 0, GL_NEAREST_MIPMAP_NEAREST, 0x80E1, 0);
			mip_probe2(sz[i][0], sz[i][1], 1, GL_NEAREST_MIPMAP_NEAREST, 0x80E1, 0);
			mip_probe2(sz[i][0], sz[i][1], 1, GL_NEAREST_MIPMAP_NEAREST, 0x80E1, 1);
			mip_probe2(sz[i][0], sz[i][1], 1, GL_NEAREST_MIPMAP_NEAREST, 0x1908, 1);
		}
	}
	if (argc > 1 && strcmp(argv[1], "fill") == 0) {
		fill(argc > 3 ? atoi(argv[2]) : 1125, argc > 3 ? atoi(argv[3]) : 2436);
		return 0;
	}

	began = now_ms();
	glGenTextures(1, &texture);
	glBindTexture(GL_TEXTURE_2D, texture);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &framebuffer);
	glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
		printf("gl_test: the framebuffer is not complete\n");
		return 1;
	}
	program = glCreateProgram();
	glAttachShader(program, shader(GL_VERTEX_SHADER,
	    "attribute vec2 where; attribute vec3 colour; varying vec3 c;\n"
	    "void main() { gl_Position = vec4(where, 0.0, 1.0); c = colour; }\n"));
	glAttachShader(program, shader(GL_FRAGMENT_SHADER,
	    "precision mediump float; varying vec3 c;\n"
	    "void main() { gl_FragColor = vec4(c, 1.0); }\n"));
	glBindAttribLocation(program, 0, "where");
	glBindAttribLocation(program, 1, "colour");
	glLinkProgram(program);
	glGetProgramiv(program, GL_LINK_STATUS, &good);
	if (!good) {
		printf("gl_test: the program does not link\n");
		return 1;
	}
	glUseProgram(program);
	glViewport(0, 0, width, height);
	glClearColor(0.1f, 0.1f, 0.2f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glVertexAttribPointer(0, 2, GL_FLOAT, 0, 5 * sizeof(float), corners);
	glVertexAttribPointer(1, 3, GL_FLOAT, 0, 5 * sizeof(float), corners + 2);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glFinish();
	drew = now_ms();
	ring("after the triangle");
	ib_dump();

	drawn = malloc((size_t)width * (size_t)height * 4);
	shown = malloc((size_t)width * (size_t)height * 4);
	if (drawn == NULL || shown == NULL) {
		return 1;
	}
	memset(drawn, 0x55, (size_t)width * (size_t)height * 4);
	glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, drawn);
	read = now_ms();
	/* the panel's rows go down and its pixels are blue first */
	for (int y = 0; y < height; y++) {
		const uint8_t *from = drawn + (size_t)(height - 1 - y) * (size_t)width * 4;
		uint8_t *to = shown + (size_t)y * (size_t)width * 4;

		for (int x = 0; x < width; x++) {
			to[4 * x] = from[4 * x + 2];
			to[4 * x + 1] = from[4 * x + 1];
			to[4 * x + 2] = from[4 * x];
			to[4 * x + 3] = 255;
			coloured += from[4 * x] > 60 || from[4 * x + 1] > 60 || from[4 * x + 2] > 60;
		}
	}
#define PIXEL(x, y) drawn[((size_t)(y) * (size_t)width + (size_t)(x)) * 4], drawn[((size_t)(y) * (size_t)width + (size_t)(x)) * 4 + 1], \
	    drawn[((size_t)(y) * (size_t)width + (size_t)(x)) * 4 + 2], drawn[((size_t)(y) * (size_t)width + (size_t)(x)) * 4 + 3]
	printf("gl_test: %d x %d drawn in %llu ms, read back in %llu ms; error %#x; red green blue alpha: a corner %u %u %u %u, "
	    "the middle %u %u %u %u, near the red corner %u %u %u %u, near the green %u %u %u %u, near the blue %u %u %u %u; "
	    "%u of %u pixels inside the triangle (%u%%; 26%% by geometry)\n", width, height, drew - began, read - drew,
	    glGetError(), PIXEL(2, 2), PIXEL(width / 2, height / 2), PIXEL(width * 15 / 100, height * 22 / 100),
	    PIXEL(width * 85 / 100, height * 22 / 100), PIXEL(width / 2, height * 80 / 100), coloured,
	    (unsigned)(width * height), (unsigned)((uint64_t)coloured * 100 / (uint64_t)(width * height)));

	service = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
	if (service == 0 || IOServiceOpen(service, mach_task_self(), 0, &connection) != 0) {
		printf("gl_test: no GPU service in this kernel to put the picture on the panel with\n");
		fflush(stdout);
		if (argc == 1) {        /* sweetinit's run (as /usr/libexec/rgprobe): also the frame timing */
			fill(1080, 2400);
		}
		return 0;
	}
	for (int i = 0; i < seconds * 5; i++) {
		struct show show = { (uint64_t)(uintptr_t)shown, (uint32_t)width, (uint32_t)height, (uint32_t)width * 4, 0 };
		kern_return_t result = IOConnectCallStructMethod(connection, 0x7f, &show, sizeof(show), NULL, NULL);

		if (i == 0) {
			printf("gl_test: the picture is on the panel (%#x), for %d seconds\n", result, seconds);
		}
		usleep(200000);
	}
	return 0;
}

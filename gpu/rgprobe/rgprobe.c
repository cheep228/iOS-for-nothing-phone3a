/*
 * rgprobe: the RedwoodGPU user client from userland, the way Mesa's freedreno (redwood-drm) uses it.
 * GET_PARAM (gpu id / chip id), GEM_NEW a command buffer and a target buffer, map both
 * (IOConnectMapMemory64, type = handle), GET_IOVA, a CP_MEM_WRITE of a magic into the target,
 * GEM_SUBMIT, WAIT_FENCE, check; then a burst. Prints "RGPROBE ..." lines to stdout and the console.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <IOKit/IOKitLib.h>

enum {
	kMsmGetParam = 0x40, kMsmGemNew = 0x42, kMsmGemInfo = 0x43, kMsmGemSubmit = 0x46, kMsmWaitFence = 0x47,
};
struct msm_timespec { int64_t seconds, nanoseconds; };
struct msm_param { uint32_t pipe, param; uint64_t value; uint32_t len, pad; };
struct msm_gem_new { uint64_t size; uint32_t flags, handle; };
struct msm_gem_info { uint32_t handle, info; uint64_t value; uint32_t len, pad; };
struct msm_gem_submit_cmd { uint32_t type, submit_idx, submit_offset, size, pad, nr_relocs; uint64_t relocs; };
struct msm_gem_submit_bo { uint32_t flags, handle; uint64_t presumed; };
struct msm_gem_submit {
	uint32_t flags, fence, nr_bos, nr_cmds;
	uint64_t bos, cmds;
	int32_t fence_fd;
	uint32_t queueid;
	uint64_t in_syncobjs, out_syncobjs;
	uint32_t nr_in_syncobjs, nr_out_syncobjs, syncobj_stride, pad;
};
struct msm_wait_fence { uint32_t fence, flags; struct msm_timespec timeout; uint32_t queueid; };

#define MSM_PARAM_GPU_ID        0x01
#define MSM_PARAM_GMEM_SIZE     0x02
#define MSM_PARAM_CHIP_ID       0x03
#define MSM_INFO_GET_IOVA       1
#define MSM_SUBMIT_CMD_BUF      1
#define MSM_SUBMIT_BO_READ      0x0001
#define MSM_SUBMIT_BO_WRITE     0x0002
#define MAGIC                   0x5eed0002u

static io_connect_t conn;

static void
say(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	fputs(line, stdout);
	fflush(stdout);
	FILE *c = fopen("/dev/console", "w");
	if (c != NULL) {
		fputs(line, c);
		fclose(c);
	}
}

static kern_return_t
call(uint32_t sel, void *data, size_t size)
{
	size_t out = size;
	return IOConnectCallStructMethod(conn, sel, data, size, data, &out);
}

static int
bo_new(uint64_t size, uint32_t *handle, uint64_t *iova, volatile uint32_t **cpu)
{
	struct msm_gem_new n = { .size = size };
	kern_return_t r = call(kMsmGemNew, &n, sizeof(n));
	if (r != KERN_SUCCESS) {
		say("RGPROBE gem_new %llu failed %#x\n", (unsigned long long)size, r);
		return -1;
	}
	struct msm_gem_info i = { .handle = n.handle, .info = MSM_INFO_GET_IOVA };
	r = call(kMsmGemInfo, &i, sizeof(i));
	if (r != KERN_SUCCESS) {
		say("RGPROBE get_iova failed %#x\n", r);
		return -1;
	}
	mach_vm_address_t a = 0;
	mach_vm_size_t s = 0;
	r = IOConnectMapMemory64(conn, n.handle, mach_task_self(), &a, &s, kIOMapAnywhere);
	if (r != KERN_SUCCESS) {
		say("RGPROBE map handle %u failed %#x\n", n.handle, r);
		return -1;
	}
	*handle = n.handle;
	*iova = i.value;
	*cpu = (volatile uint32_t *)a;
	return 0;
}

static uint32_t
pkt7(uint32_t op, uint32_t cnt)
{
	/* freedreno pm4_pkt7_hdr / pm4_odd_parity_bit */
#define ODD(v) ((~0x6996u >> (((v) ^ ((v) >> 16) ^ ((v) >> 8) ^ ((v) >> 4)) & 0xf)) & 1)
	return 0x70000000u | cnt | (ODD(cnt) << 15) | ((op & 0x7f) << 16) | (ODD(op) << 23);
#undef ODD
}

static int
submit_one(uint32_t cmd_h, uint64_t cmd_iova, volatile uint32_t *cmd, uint32_t tgt_h, uint64_t tgt_iova, uint32_t value,
    uint32_t *fence)
{
	uint32_t n = 0;
	(void)cmd_iova;
	cmd[n++] = pkt7(61 /* CP_MEM_WRITE */, 3);
	cmd[n++] = (uint32_t)tgt_iova;
	cmd[n++] = (uint32_t)(tgt_iova >> 32);
	cmd[n++] = value;
	cmd[n++] = pkt7(0x26 /* CP_WAIT_FOR_IDLE */, 0);
	struct msm_gem_submit_bo bos[2] = {
		{ .flags = MSM_SUBMIT_BO_READ, .handle = cmd_h },
		{ .flags = MSM_SUBMIT_BO_WRITE, .handle = tgt_h },
	};
	struct msm_gem_submit_cmd c = { .type = MSM_SUBMIT_CMD_BUF, .submit_idx = 0, .submit_offset = 0, .size = n * 4 };
	struct msm_gem_submit s = {
		.nr_bos = 2, .nr_cmds = 1, .bos = (uint64_t)(uintptr_t)bos, .cmds = (uint64_t)(uintptr_t)&c, .fence_fd = -1,
	};
	kern_return_t r = call(kMsmGemSubmit, &s, sizeof(s));
	if (r != KERN_SUCCESS) {
		say("RGPROBE submit failed %#x\n", r);
		return -1;
	}
	*fence = s.fence;
	return 0;
}

static int
wait_fence(uint32_t fence)
{
	/* absolute, on mach_continuous_time (RedwoodGPU millisecondsUntil) */
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	uint64_t ns = mach_continuous_time() * tb.numer / tb.denom + 2000000000ull;
	struct msm_wait_fence w = { .fence = fence, .timeout = { .seconds = (int64_t)(ns / 1000000000ull),
	    .nanoseconds = (int64_t)(ns % 1000000000ull) } };
	return call(kMsmWaitFence, &w, sizeof(w)) == KERN_SUCCESS ? 0 : -1;
}

static uint64_t
us_now(void)
{
	static mach_timebase_info_data_t tb;
	if (tb.denom == 0) {
		mach_timebase_info(&tb);
	}
	return mach_absolute_time() * tb.numer / tb.denom / 1000;
}

int
main(void)
{
	io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedwoodGPU"));
	if (svc == 0) {
		say("RGPROBE no RedwoodGPU service\n");
		return 1;
	}
	kern_return_t r = IOServiceOpen(svc, mach_task_self(), 0, &conn);
	IOObjectRelease(svc);
	if (r != KERN_SUCCESS) {
		say("RGPROBE open failed %#x\n", r);
		return 1;
	}
	uint32_t which[] = { MSM_PARAM_GPU_ID, MSM_PARAM_CHIP_ID, MSM_PARAM_GMEM_SIZE };
	for (unsigned k = 0; k < 3; k++) {
		struct msm_param p = { .pipe = 1, .param = which[k] };
		r = call(kMsmGetParam, &p, sizeof(p));
		say("RGPROBE param %u = %#llx (ret %#x)\n", which[k], (unsigned long long)p.value, r);
	}
	uint32_t ch, th;
	uint64_t ci, ti;
	volatile uint32_t *cc, *tc;
	if (bo_new(0x4000, &ch, &ci, &cc) || bo_new(0x4000, &th, &ti, &tc)) {
		return 1;
	}
	say("RGPROBE bos cmd %u iova %#llx target %u iova %#llx\n", ch, (unsigned long long)ci, th, (unsigned long long)ti);
	tc[0] = 0;
	uint32_t f;
	uint64_t t0 = us_now();
	if (submit_one(ch, ci, cc, th, ti, MAGIC, &f)) {
		return 1;
	}
	int ok = wait_fence(f);
	uint64_t t1 = us_now();
	say("RGPROBE fence %u %s in %llu us, target %#x (want %#x) %s\n", f, ok == 0 ? "DONE" : "TIMEOUT",
	    (unsigned long long)(t1 - t0), tc[0], MAGIC, tc[0] == MAGIC ? "OK" : "BAD");
	t0 = us_now();
	for (uint32_t i = 0; i < 100; i++) {
		if (submit_one(ch, ci, cc, th, ti, MAGIC + 1 + i, &f)) {
			return 1;
		}
		wait_fence(f);
	}
	t1 = us_now();
	say("RGPROBE burst100 %llu us, last target %#x (want %#x) %s\n", (unsigned long long)(t1 - t0), tc[0], MAGIC + 100,
	    tc[0] == MAGIC + 100 ? "OK" : "BAD");
	IOServiceClose(conn);
	return 0;
}

/*
 * SweetAudio.driver: an AudioServerPlugIn for the Nothing Phone 3a iOS port. One output device, 48 kHz stereo,
 * Float32 for the HAL; WriteMix turns the mix into 16-bit frames and write()s them to /dev/topaz-audio
 * (xnu TopazAudio: a never-blocking ring the ADSP pulls to the TFA9873 speaker amps).
 * Modelled on Apple's NullAudio sample; objects: plug-in 1, device 2, output stream 3.
 */
#include "asp.h"
#include <fcntl.h>
#include <os/log.h>
#include <notify.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <sys/ioctl.h>

#define kPlugIn   kAudioObjectPlugInObject
#define kDevice   2
#define kStream   3
#define kInStream 4                /* silent microphone: VA Device_Codec_Aspen needs an input stream (a183) */
#define kRate     48000.0
#define kChannels 2
#define kRing     16384            /* frames between zero time stamps */
#define kDevUID   "Speaker"         /* VirtualAudio DeviceFactory: "Speaker" -> Device_Speaker_Aspen; "Codec" needs data source controls (a184) */
#define kHasInput 0                 /* the silent input stream, only for the "Codec" variant */
#ifndef kHidden
#define kHidden 1                   /* 0: visible, the HAL default output when VirtualAudio is off (a186) */
#endif
#define kModelUID "SweetAudio:Model"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static AudioServerPlugInHostRef g_host;
static UInt32 g_refs;
static UInt64 g_io_running;
static Float64 g_ticks_per_frame;
static UInt64 g_anchor, g_cycles;
static int g_fd = -1;
static UInt64 g_frames_out;
static UInt64 g_n_zts, g_n_will, g_n_begin, g_n_do, g_n_end; /* a193: IO cycle trace */
static UInt32 g_ops_seen;

static void
slog(const char *fmt, ...)
{
	char b[256];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	if (n < 0) {
		return;
	}
	if (n > (int)sizeof(b) - 1) {
		n = (int)sizeof(b) - 1;
	}
	os_log(OS_LOG_DEFAULT, "SweetAudio: %{public}s", b);
	int fd = open("/dev/console", O_WRONLY | O_NOCTTY);
	if (fd >= 0) {
		write(fd, "SweetAudio: ", 12);
		write(fd, b, (size_t)n);
		write(fd, "\n", 1);
		close(fd);
	}
}

static unsigned g_trace;

/* the first queries the HAL makes, with what we answered (os_log only, captured by sweetms) */
static void
trace(const char *what, AudioObjectID obj, const AudioObjectPropertyAddress *a, long r, UInt32 n)
{
	if (g_trace >= 600 || a == NULL) {
		return;
	}
	g_trace++;
	UInt32 s = a->mSelector, sc = a->mScope;
	os_log(OS_LOG_DEFAULT, "SweetAudio: %{public}s obj %u '%c%c%c%c' scope '%c%c%c%c' el %u -> %ld size %u", what, obj,
	    (char)(s >> 24), (char)(s >> 16), (char)(s >> 8), (char)s, (char)(sc >> 24), (char)(sc >> 16), (char)(sc >> 8), (char)sc,
	    a->mElement, r, n);
}

static AudioStreamBasicDescription
fmt(void)
{
	AudioStreamBasicDescription f;
	memset(&f, 0, sizeof(f));
	f.mSampleRate = kRate;
	f.mFormatID = kAudioFormatLinearPCM;
	f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
	f.mBytesPerPacket = 4 * kChannels;
	f.mFramesPerPacket = 1;
	f.mBytesPerFrame = 4 * kChannels;
	f.mChannelsPerFrame = kChannels;
	f.mBitsPerChannel = 32;
	return f;
}

/* ---------------------------------------------------------------- IUnknown */

static AudioServerPlugInDriverInterface g_iface;
static AudioServerPlugInDriverInterface *g_iface_ptr = &g_iface;
static AudioServerPlugInDriverRef g_driver = &g_iface_ptr;

static HRESULT
QueryInterface(void *drv, REFIID iid, LPVOID *out)
{
	CFUUIDRef req = CFUUIDCreateFromUUIDBytes(NULL, iid);
	HRESULT r = E_NOINTERFACE;
	if (out == NULL) {
		r = E_POINTER;
	} else if (CFEqual(req, IUnknownUUID) || CFEqual(req, kAudioServerPlugInDriverInterfaceUUID)) {
		pthread_mutex_lock(&g_lock);
		g_refs++;
		pthread_mutex_unlock(&g_lock);
		*out = g_driver;
		r = S_OK;
	}
	if (req) {
		CFRelease(req);
	}
	(void)drv;
	return r;
}

static ULONG
AddRef(void *drv)
{
	(void)drv;
	pthread_mutex_lock(&g_lock);
	ULONG r = ++g_refs;
	pthread_mutex_unlock(&g_lock);
	return r;
}

static ULONG
Release(void *drv)
{
	(void)drv;
	pthread_mutex_lock(&g_lock);
	ULONG r = g_refs > 0 ? --g_refs : 0;
	pthread_mutex_unlock(&g_lock);
	return r;
}

/* ---------------------------------------------------------------- basic operations */

static OSStatus
Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host)
{
	(void)d;
	g_host = host;
	mach_timebase_info_data_t tb;
	mach_timebase_info(&tb);
	Float64 ticks_per_sec = 1e9 * (Float64)tb.denom / (Float64)tb.numer;
	g_ticks_per_frame = ticks_per_sec / kRate;
	int fd = open("/dev/topaz-audio", O_WRONLY | O_NONBLOCK);
	slog("Initialize: host %p, /dev/topaz-audio %s", host, fd >= 0 ? "opens" : "does not open");
	if (fd >= 0) {
		close(fd);
	}
	/*
	 * No ring/silent switch on this phone. VirtualAudio reads the switch from this notify state
	 * during its deferred init (right after us); until SpringBoard posts it (~6 s later) it counts as
	 * silent, culls pap->pspk and stays on the Null route even after the switch update (a181).
	 */
	int tok;
	if (notify_register_check("com.apple.springboard.ringerstate", &tok) == NOTIFY_STATUS_OK) {
		uint64_t st = 0;
		notify_get_state(tok, &st);
		if (st == 0) {
			uint32_t r = notify_set_state(tok, 1);
			notify_post("com.apple.springboard.ringerstate");
			slog("ringer state 0 -> 1 (%u)", r);
		}
		notify_cancel(tok);
	}
	return 0;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *ci, AudioObjectID *out)
{ (void)d; (void)desc; (void)ci; (void)out; return kAudioHardwareUnsupportedOperationError; }
static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID id)
{ (void)d; (void)id; return kAudioHardwareUnsupportedOperationError; }
static OSStatus AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci)
{ (void)d; (void)id; (void)ci; return 0; }
static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci)
{ (void)d; (void)id; (void)ci; return 0; }
static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *i)
{ (void)d; (void)id; (void)a; (void)i; return 0; }
static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 a, void *i)
{ (void)d; (void)id; (void)a; (void)i; return 0; }

/* ---------------------------------------------------------------- properties */

static Boolean
has(AudioObjectID obj, const AudioObjectPropertyAddress *a)
{
	switch (obj) {
	case kPlugIn:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
		case kAudioObjectPropertyManufacturer: case kAudioObjectPropertyOwnedObjects: case kAudioPlugInPropertyDeviceList:
		case kAudioPlugInPropertyTranslateUIDToDevice: case kAudioPlugInPropertyResourceBundle:
			return true;
		}
		return false;
	case kDevice:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
		case kAudioObjectPropertyName: case kAudioObjectPropertyManufacturer: case kAudioObjectPropertyOwnedObjects:
		case kAudioDevicePropertyDeviceUID: case kAudioDevicePropertyModelUID: case kAudioDevicePropertyTransportType:
		case kAudioDevicePropertyRelatedDevices: case kAudioDevicePropertyClockDomain: case kAudioDevicePropertyDeviceIsAlive:
		case kAudioDevicePropertyDeviceIsRunning: case kAudioObjectPropertyControlList:
		case kAudioDevicePropertyNominalSampleRate: case kAudioDevicePropertyAvailableNominalSampleRates:
		case kAudioDevicePropertyIsHidden: case kAudioDevicePropertyZeroTimeStampPeriod: case kAudioDevicePropertyStreams:
		case kAudioDevicePropertyClockIsStable:
			return true;
		/* asked for every scope while the HAL builds the device: an error here aborts it (a178) */
		case kAudioDevicePropertyDeviceCanBeDefaultDevice: case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
		case kAudioDevicePropertyLatency: case kAudioDevicePropertySafetyOffset:
			return true;
		case kAudioDevicePropertyPreferredChannelsForStereo: case kAudioDevicePropertyPreferredChannelLayout:
			return a->mScope == kAudioObjectPropertyScopeOutput || a->mScope == kAudioObjectPropertyScopeGlobal;
		}
		return false;
	case kStream:
	case kInStream:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: case kAudioObjectPropertyClass: case kAudioObjectPropertyOwner:
		case kAudioObjectPropertyOwnedObjects: case kAudioStreamPropertyIsActive: case kAudioStreamPropertyDirection:
		case kAudioStreamPropertyTerminalType: case kAudioStreamPropertyStartingChannel: case kAudioStreamPropertyLatency:
		case kAudioStreamPropertyVirtualFormat: case kAudioStreamPropertyPhysicalFormat:
		case kAudioStreamPropertyAvailableVirtualFormats: case kAudioStreamPropertyAvailablePhysicalFormats:
			return true;
		}
		return false;
	}
	return false;
}

static Boolean
HasProperty(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a)
{
	(void)d; (void)pid;
	Boolean r = a != NULL && has(obj, a);
	trace("Has", obj, a, r, 0);
	return r;
}

static OSStatus
IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a, Boolean *out)
{
	(void)d; (void)pid;
	if (a == NULL || out == NULL) {
		return kAudioHardwareIllegalOperationError;
	}
	if (!has(obj, a)) {
		trace("Settable?", obj, a, -1, 0);
		return kAudioHardwareUnknownPropertyError;
	}
	*out = false;
	return 0;
}

/* writes the property value into buf (if not NULL), returns its size or 0 if unknown */
static UInt32
prop(AudioObjectID obj, const AudioObjectPropertyAddress *a, const void *qual, UInt32 qsize, void *buf, UInt32 cap)
{
	union {
		UInt32 u;
		Float64 f;
		CFStringRef s;
		AudioObjectID ids[2];
		AudioValueRange r;
		AudioStreamBasicDescription asbd;
		AudioStreamRangedDescriptionX rd;
		AudioChannelLayout cl[2];
	} v;
	UInt32 n = 0;
	memset(&v, 0, sizeof(v));
#define U32(x) do { v.u = (x); n = 4; } while (0)
#define STR(x) do { v.s = CFSTR(x); n = sizeof(CFStringRef); } while (0)
#define ID1(x) do { v.ids[0] = (x); n = 4; } while (0)
	bool outscope = a->mScope == kAudioObjectPropertyScopeOutput || a->mScope == kAudioObjectPropertyScopeGlobal;

	switch (obj) {
	case kPlugIn:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: U32(kAudioObjectClassID); break;
		case kAudioObjectPropertyClass: U32(kAudioPlugInClassID); break;
		case kAudioObjectPropertyOwner: U32(kAudioObjectUnknown); break;
		case kAudioObjectPropertyManufacturer: STR("Sweet"); break;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioPlugInPropertyDeviceList: ID1(kDevice); break;
		case kAudioPlugInPropertyTranslateUIDToDevice: {
			CFStringRef uid = (qual != NULL && qsize == sizeof(CFStringRef)) ? *(const CFStringRef *)qual : NULL;
			U32(uid != NULL && CFStringCompare(uid, CFSTR(kDevUID), 0) == kCFCompareEqualTo ? kDevice : kAudioObjectUnknown);
			break;
		}
		case kAudioPlugInPropertyResourceBundle: STR(""); break;
		}
		break;
	case kDevice:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: U32(kAudioObjectClassID); break;
		case kAudioObjectPropertyClass: U32(kAudioDeviceClassID); break;
		case kAudioObjectPropertyOwner: U32(kPlugIn); break;
		case kAudioObjectPropertyName: STR("Speaker"); break;
		case kAudioObjectPropertyManufacturer: STR("Sweet"); break;
		case kAudioObjectPropertyOwnedObjects:
		case kAudioDevicePropertyStreams:
			if (a->mScope == kAudioObjectPropertyScopeGlobal) {
				v.ids[0] = kStream;
				v.ids[1] = kInStream;
				n = kHasInput ? 8 : 4;
			} else if (a->mScope == kAudioObjectPropertyScopeOutput) {
				ID1(kStream);
			} else if (a->mScope == kAudioObjectPropertyScopeInput && kHasInput) {
				ID1(kInStream);
			} else {
				n = 0xFFFFFFFF;                 /* known, empty */
			}
			break;
		case kAudioDevicePropertyDeviceUID: STR(kDevUID); break;
		case kAudioDevicePropertyModelUID: STR(kModelUID); break;
		case kAudioDevicePropertyTransportType: U32(kAudioDeviceTransportTypeBuiltIn); break;
		case kAudioDevicePropertyRelatedDevices: ID1(kDevice); break;
		case kAudioDevicePropertyClockDomain: U32(0); break;
		case kAudioDevicePropertyDeviceIsAlive: U32(1); break;
		case kAudioDevicePropertyDeviceIsRunning: U32(g_io_running > 0); break;
		case kAudioDevicePropertyDeviceCanBeDefaultDevice: U32(outscope ? 1 : 0); break;
		case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: U32(outscope ? 1 : 0); break;
		case kAudioDevicePropertyLatency: U32(0); break;
		case kAudioDevicePropertySafetyOffset: U32(0); break;
		case kAudioObjectPropertyControlList: n = 0xFFFFFFFF; break;
		case kAudioDevicePropertyNominalSampleRate: v.f = kRate; n = 8; break;
		case kAudioDevicePropertyAvailableNominalSampleRates: v.r.mMinimum = kRate; v.r.mMaximum = kRate; n = sizeof(v.r); break;
		case kAudioDevicePropertyIsHidden: U32(kHidden); break;
		case kAudioDevicePropertyZeroTimeStampPeriod: U32(kRing); break;
		case kAudioDevicePropertyClockIsStable: U32(1); break;
		case kAudioDevicePropertyPreferredChannelsForStereo: v.ids[0] = 1; v.ids[1] = 2; n = 8; break;
		case kAudioDevicePropertyPreferredChannelLayout:
			v.cl[0].mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
			v.cl[0].mNumberChannelDescriptions = 2;
			v.cl[0].mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
			v.cl[0].mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
			n = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription));
			break;
		}
		break;
	case kStream:
	case kInStream:
		switch (a->mSelector) {
		case kAudioObjectPropertyBaseClass: U32(kAudioObjectClassID); break;
		case kAudioObjectPropertyClass: U32(kAudioStreamClassID); break;
		case kAudioObjectPropertyOwner: U32(kDevice); break;
		case kAudioObjectPropertyOwnedObjects: n = 0xFFFFFFFF; break;
		case kAudioStreamPropertyIsActive: U32(1); break;
		case kAudioStreamPropertyDirection: U32(obj == kInStream ? 1 : 0); break;      /* 0 = output, 1 = input */
		case kAudioStreamPropertyTerminalType: U32(obj == kInStream ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker); break;
		case kAudioStreamPropertyStartingChannel: U32(1); break;
		case kAudioStreamPropertyLatency: U32(0); break;
		case kAudioStreamPropertyVirtualFormat:
		case kAudioStreamPropertyPhysicalFormat: v.asbd = fmt(); n = sizeof(v.asbd); break;
		case kAudioStreamPropertyAvailableVirtualFormats:
		case kAudioStreamPropertyAvailablePhysicalFormats:
			v.rd.mFormat = fmt();
			v.rd.mSampleRateRange.mMinimum = kRate;
			v.rd.mSampleRateRange.mMaximum = kRate;
			n = sizeof(v.rd);
			break;
		}
		break;
	}
	if (n == 0xFFFFFFFF) {
		return 0xFFFFFFFF;
	}
	if (n != 0 && buf != NULL) {
		memcpy(buf, &v, n < cap ? n : cap);
	}
	return n;
}

static OSStatus
GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qs,
    const void *q, UInt32 *out)
{
	(void)d; (void)pid;
	if (a == NULL || out == NULL) {
		return kAudioHardwareIllegalOperationError;
	}
	if (obj != kPlugIn && obj != kDevice && obj != kStream && obj != kInStream) {
		return kAudioHardwareBadObjectError;
	}
	if (!has(obj, a)) {
		trace("Size?", obj, a, -1, 0);
		return kAudioHardwareUnknownPropertyError;
	}
	UInt32 n = prop(obj, a, q, qs, NULL, 0);
	*out = n == 0xFFFFFFFF ? 0 : n;
	trace("Size", obj, a, 0, *out);
	return 0;
}

static OSStatus
GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qs,
    const void *q, UInt32 in, UInt32 *out, void *data)
{
	(void)d; (void)pid;
	if (a == NULL || out == NULL || data == NULL) {
		return kAudioHardwareIllegalOperationError;
	}
	if (obj != kPlugIn && obj != kDevice && obj != kStream && obj != kInStream) {
		return kAudioHardwareBadObjectError;
	}
	if (!has(obj, a)) {
		trace("Get?", obj, a, -1, in);
		return kAudioHardwareUnknownPropertyError;
	}
	UInt32 n = prop(obj, a, q, qs, NULL, 0);
	if (n == 0xFFFFFFFF) {
		*out = 0;
		return 0;
	}
	/* lists may be asked for with a smaller buffer: give what fits */
	bool list = a->mSelector == kAudioObjectPropertyOwnedObjects || a->mSelector == kAudioPlugInPropertyDeviceList ||
	    a->mSelector == kAudioDevicePropertyStreams || a->mSelector == kAudioDevicePropertyRelatedDevices ||
	    a->mSelector == kAudioDevicePropertyAvailableNominalSampleRates ||
	    a->mSelector == kAudioStreamPropertyAvailableVirtualFormats || a->mSelector == kAudioStreamPropertyAvailablePhysicalFormats;
	if (in < n && !list) {
		trace("Get-small", obj, a, in, n);
		return kAudioHardwareBadPropertySizeError;
	}
	UInt32 give = in < n ? in : n;
	prop(obj, a, q, qs, data, give);
	*out = give;
	trace("Get", obj, a, 0, give);
	return 0;
}

static OSStatus
SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *a, UInt32 qs,
    const void *q, UInt32 in, const void *data)
{
	(void)d; (void)pid; (void)qs; (void)q; (void)in; (void)data;
	if (a == NULL) {
		return kAudioHardwareIllegalOperationError;
	}
	if (!has(obj, a)) {
		return kAudioHardwareUnknownPropertyError;
	}
	/* the only settable-looking ones are fixed: accept the same value quietly */
	if (a->mSelector == kAudioDevicePropertyNominalSampleRate || a->mSelector == kAudioStreamPropertyVirtualFormat ||
	    a->mSelector == kAudioStreamPropertyPhysicalFormat) {
		return 0;
	}
	return kAudioHardwareUnsupportedOperationError;
}

/* ---------------------------------------------------------------- IO */

static OSStatus
StartIO(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client)
{
	(void)d; (void)client;
	if (dev != kDevice) {
		return kAudioHardwareBadObjectError;
	}
	pthread_mutex_lock(&g_lock);
	if (g_io_running++ == 0) {
		g_anchor = mach_absolute_time();
		g_cycles = 0;
		if (g_fd < 0) {
			g_fd = open("/dev/topaz-audio", O_WRONLY | O_NONBLOCK);
		}
		slog("StartIO: fd %d", g_fd);
	}
	pthread_mutex_unlock(&g_lock);
	return 0;
}

static OSStatus
StopIO(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client)
{
	(void)d; (void)client;
	if (dev != kDevice) {
		return kAudioHardwareBadObjectError;
	}
	pthread_mutex_lock(&g_lock);
	if (g_io_running > 0 && --g_io_running == 0) {
		slog("StopIO: %llu frames out; zts %llu will %llu begin %llu do %llu end %llu ops %x cycles %llu", g_frames_out,
		    g_n_zts, g_n_will, g_n_begin, g_n_do, g_n_end, g_ops_seen, g_cycles);
	}
	pthread_mutex_unlock(&g_lock);
	return 0;
}

static OSStatus
GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, Float64 *st, UInt64 *ht, UInt64 *seed)
{
	(void)d; (void)client; (void)dev;
	pthread_mutex_lock(&g_lock);
	if (g_n_zts++ < 3) {
		slog("GetZeroTimeStamp dev %u client %u", dev, client);
	}
	UInt64 now = mach_absolute_time();
	Float64 ring_ticks = g_ticks_per_frame * kRing;
	UInt64 next = g_anchor + (UInt64)((Float64)(g_cycles + 1) * ring_ticks);
	if (now >= next) {
		g_cycles++;
	}
	*st = (Float64)g_cycles * kRing;
	*ht = g_anchor + (UInt64)((Float64)g_cycles * ring_ticks);
	*seed = 1;
	pthread_mutex_unlock(&g_lock);
	return 0;
}

static OSStatus
WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 client, UInt32 op, Boolean *will, Boolean *inplace)
{
	(void)d; (void)dev; (void)client;
	g_n_will++;
	if (op < 32) {
		g_ops_seen |= 1u << op;
	}
	Boolean w = op == kAudioServerPlugInIOOperationWriteMix || op == kAudioServerPlugInIOOperationReadInput;
	if (g_n_will <= 24) {
		slog("WillDoIO op %c%c%c%c -> %d", (char)(op >> 24), (char)(op >> 16), (char)(op >> 8), (char)op, w);
	}
	if (will) {
		*will = w;
	}
	if (inplace) {
		*inplace = true;
	}
	return 0;
}

static OSStatus
BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 c, UInt32 op, UInt32 n, const AudioServerPlugInIOCycleInfo *ci)
{
	(void)d; (void)dev; (void)c; (void)ci;
	if (g_n_begin++ < 12) {
		slog("BeginIO op %c%c%c%c frames %u out %.0f", (char)(op >> 24), (char)(op >> 16), (char)(op >> 8), (char)op, n,
		    ci ? ci->mOutputTime.mSampleTime : -1.0);
	}
	return 0;
}
static OSStatus
EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, UInt32 c, UInt32 op, UInt32 n, const AudioServerPlugInIOCycleInfo *ci)
{ (void)d; (void)dev; (void)c; (void)op; (void)n; (void)ci; g_n_end++; return 0; }

static OSStatus
DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID dev, AudioObjectID stream, UInt32 client, UInt32 op, UInt32 frames,
    const AudioServerPlugInIOCycleInfo *ci, void *main, void *sec)
{
	(void)d; (void)dev; (void)stream; (void)client; (void)ci; (void)sec;
	if (g_n_do++ < 4) {
		slog("DoIO op %u frames %u stream %u main %p", op, frames, stream, main);
	}
	if (op == kAudioServerPlugInIOOperationReadInput && main != NULL) {
		memset(main, 0, (size_t)frames * 4 * kChannels);       /* no microphone yet */
		return 0;
	}
	if (op != kAudioServerPlugInIOOperationWriteMix || main == NULL) {
		return 0;
	}
	if (g_fd < 0) {
		static UInt64 tries;
		if ((tries++ & 255) == 0) {
			g_fd = open("/dev/topaz-audio", O_WRONLY | O_NONBLOCK);
			slog("WriteMix: late open -> %d", g_fd);
		}
		if (g_fd < 0) {
			return 0;
		}
	}
	static int16_t out[4096 * kChannels];
	const float *in = (const float *)main;
	UInt32 done = 0;
	while (done < frames) {
		UInt32 n = frames - done;
		if (n > 4096) {
			n = 4096;
		}
		for (UInt32 i = 0; i < n * kChannels; i++) {
			float s = in[done * kChannels + i];
			if (s > 1.0f) {
				s = 1.0f;
			} else if (s < -1.0f) {
				s = -1.0f;
			}
			out[i] = (int16_t)(s * 32767.0f);
		}
		(void)write(g_fd, out, n * kChannels * sizeof(int16_t));
		done += n;
	}
	if (g_frames_out == 0) {
		slog("first WriteMix: %u frames", frames);
	}
	g_frames_out += frames;
	return 0;
}

/* ---------------------------------------------------------------- factory */

void *SweetAudio_Create(CFAllocatorRef alloc, CFUUIDRef type);

void *
SweetAudio_Create(CFAllocatorRef alloc, CFUUIDRef type)
{
	(void)alloc;
	slog("factory called");
	if (!CFEqual(type, kAudioServerPlugInTypeUUID)) {
		return NULL;
	}
	g_iface._reserved = NULL;
	g_iface.QueryInterface = QueryInterface;
	g_iface.AddRef = AddRef;
	g_iface.Release = Release;
	g_iface.Initialize = Initialize;
	g_iface.CreateDevice = CreateDevice;
	g_iface.DestroyDevice = DestroyDevice;
	g_iface.AddDeviceClient = AddDeviceClient;
	g_iface.RemoveDeviceClient = RemoveDeviceClient;
	g_iface.PerformDeviceConfigurationChange = PerformDeviceConfigurationChange;
	g_iface.AbortDeviceConfigurationChange = AbortDeviceConfigurationChange;
	g_iface.HasProperty = HasProperty;
	g_iface.IsPropertySettable = IsPropertySettable;
	g_iface.GetPropertyDataSize = GetPropertyDataSize;
	g_iface.GetPropertyData = GetPropertyData;
	g_iface.SetPropertyData = SetPropertyData;
	g_iface.StartIO = StartIO;
	g_iface.StopIO = StopIO;
	g_iface.GetZeroTimeStamp = GetZeroTimeStamp;
	g_iface.WillDoIOOperation = WillDoIOOperation;
	g_iface.BeginIOOperation = BeginIOOperation;
	g_iface.DoIOOperation = DoIOOperation;
	g_iface.EndIOOperation = EndIOOperation;
	g_refs = 1;
	return g_driver;
}

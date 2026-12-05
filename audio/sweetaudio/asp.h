/*
 * asp.h: the parts of the AudioServerPlugIn / AudioHardwareBase API that SweetAudio.driver uses
 * (the iOS SDK ships neither header). Layouts and four-char codes as in the public macOS SDK.
 */
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include <CoreFoundation/CFPlugInCOM.h>
#include <CoreAudioTypes/CoreAudioTypes.h>
#include <mach/mach_time.h>

typedef UInt32 AudioObjectID;
typedef UInt32 AudioClassID;
typedef UInt32 AudioObjectPropertySelector;
typedef UInt32 AudioObjectPropertyScope;
typedef UInt32 AudioObjectPropertyElement;

typedef struct AudioObjectPropertyAddress {
	AudioObjectPropertySelector mSelector;
	AudioObjectPropertyScope    mScope;
	AudioObjectPropertyElement  mElement;
} AudioObjectPropertyAddress;

#ifndef AudioStreamRangedDescription_defined
typedef struct AudioStreamRangedDescriptionX {
	AudioStreamBasicDescription mFormat;
	AudioValueRange             mSampleRateRange;
} AudioStreamRangedDescriptionX;
#endif

#define FCC(a, b, c, d) ((UInt32)(((UInt32)(a) << 24) | ((UInt32)(b) << 16) | ((UInt32)(c) << 8) | (UInt32)(d)))

enum {
	kAudioObjectUnknown = 0,
	kAudioObjectPlugInObject = 1,

	kAudioObjectPropertyScopeGlobal = FCC('g','l','o','b'),
	kAudioObjectPropertyScopeInput = FCC('i','n','p','t'),
	kAudioObjectPropertyScopeOutput = FCC('o','u','t','p'),
	kAudioObjectPropertyElementMain = 0,

	kAudioObjectClassID = FCC('a','o','b','j'),
	kAudioPlugInClassID = FCC('a','p','l','g'),
	kAudioDeviceClassID = FCC('a','d','e','v'),
	kAudioStreamClassID = FCC('a','s','t','r'),

	kAudioObjectPropertyBaseClass = FCC('b','c','l','s'),
	kAudioObjectPropertyClass = FCC('c','l','a','s'),
	kAudioObjectPropertyOwner = FCC('s','t','d','v'),
	kAudioObjectPropertyName = FCC('l','n','a','m'),
	kAudioObjectPropertyModelName = FCC('l','m','o','d'),
	kAudioObjectPropertyManufacturer = FCC('l','m','a','k'),
	kAudioObjectPropertyOwnedObjects = FCC('o','w','n','d'),

	kAudioPlugInPropertyDeviceList = FCC('d','e','v','#'),
	kAudioPlugInPropertyTranslateUIDToDevice = FCC('u','i','d','d'),
	kAudioPlugInPropertyResourceBundle = FCC('r','s','r','c'),

	kAudioDevicePropertyDeviceUID = FCC('u','i','d',' '),
	kAudioDevicePropertyModelUID = FCC('m','u','i','d'),
	kAudioDevicePropertyTransportType = FCC('t','r','a','n'),
	kAudioDevicePropertyRelatedDevices = FCC('a','k','i','n'),
	kAudioDevicePropertyClockDomain = FCC('c','l','k','d'),
	kAudioDevicePropertyDeviceIsAlive = FCC('l','i','v','n'),
	kAudioDevicePropertyDeviceIsRunning = FCC('g','o','i','n'),
	kAudioDevicePropertyDeviceCanBeDefaultDevice = FCC('d','f','l','t'),
	kAudioDevicePropertyDeviceCanBeDefaultSystemDevice = FCC('s','f','l','t'),
	kAudioDevicePropertyLatency = FCC('l','t','n','c'),
	kAudioDevicePropertyStreams = FCC('s','t','m','#'),
	kAudioObjectPropertyControlList = FCC('c','t','r','l'),
	kAudioDevicePropertySafetyOffset = FCC('s','a','f','t'),
	kAudioDevicePropertyNominalSampleRate = FCC('n','s','r','t'),
	kAudioDevicePropertyAvailableNominalSampleRates = FCC('n','s','r','#'),
	kAudioDevicePropertyIsHidden = FCC('h','i','d','n'),
	kAudioDevicePropertyPreferredChannelsForStereo = FCC('d','c','h','2'),
	kAudioDevicePropertyPreferredChannelLayout = FCC('s','r','n','d'),
	kAudioDevicePropertyZeroTimeStampPeriod = FCC('r','i','n','g'),
	kAudioDevicePropertyClockIsStable = FCC('c','s','t','b'),

	kAudioStreamPropertyIsActive = FCC('s','a','c','t'),
	kAudioStreamPropertyDirection = FCC('s','d','i','r'),
	kAudioStreamPropertyTerminalType = FCC('t','e','r','m'),
	kAudioStreamPropertyStartingChannel = FCC('s','c','h','n'),
	kAudioStreamPropertyLatency = FCC('l','t','n','c'),
	kAudioStreamPropertyVirtualFormat = FCC('s','f','m','t'),
	kAudioStreamPropertyAvailableVirtualFormats = FCC('s','f','m','a'),
	kAudioStreamPropertyPhysicalFormat = FCC('p','f','t',' '),
	kAudioStreamPropertyAvailablePhysicalFormats = FCC('p','f','t','a'),

	kAudioDeviceTransportTypeBuiltIn = FCC('b','l','t','n'),
	kAudioStreamTerminalTypeSpeaker = FCC('s','p','k','r'),
	kAudioStreamTerminalTypeMicrophone = FCC('m','i','c','r'),

	kAudioServerPlugInIOOperationThread = FCC('t','h','r','d'),
	kAudioServerPlugInIOOperationCycle = FCC('c','y','c','l'),
	kAudioServerPlugInIOOperationReadInput = FCC('r','e','a','d'),
	kAudioServerPlugInIOOperationConvertInput = FCC('c','i','n','p'),
	kAudioServerPlugInIOOperationProcessInput = FCC('p','i','n','p'),
	kAudioServerPlugInIOOperationProcessOutput = FCC('p','o','u','t'),
	kAudioServerPlugInIOOperationMixOutput = FCC('m','i','x','o'),
	kAudioServerPlugInIOOperationProcessMix = FCC('p','m','i','x'),
	kAudioServerPlugInIOOperationConvertMix = FCC('c','m','i','x'),
	kAudioServerPlugInIOOperationWriteMix = FCC('r','i','t','e'),	/* a194: HAL sends 'rite' */

	kAudioHardwareNoError = 0,
	kAudioHardwareUnspecifiedError = FCC('w','h','a','t'),
	kAudioHardwareUnknownPropertyError = FCC('w','h','o','?'),
	kAudioHardwareBadPropertySizeError = FCC('!','s','i','z'),
	kAudioHardwareIllegalOperationError = FCC('n','o','p','e'),
	kAudioHardwareBadObjectError = FCC('!','o','b','j'),
	kAudioHardwareUnsupportedOperationError = FCC('u','n','o','p'),
};

typedef struct AudioServerPlugInIOCycleInfo {
	UInt64         mIOCycleCounter;
	UInt32         mNominalIOBufferFrameSize;
	AudioTimeStamp mInputTime;
	AudioTimeStamp mOutputTime;
	AudioTimeStamp mMainHostTime;
	AudioTimeStamp mCurrentTime;
	Float64        mDeviceHostTicksPerFrame;
} AudioServerPlugInIOCycleInfo;

typedef struct AudioServerPlugInClientInfo {
	UInt32      mClientID;
	pid_t       mProcessID;
	Boolean     mIsNativeEndian;
	CFStringRef mBundleID;
} AudioServerPlugInClientInfo;

typedef struct AudioServerPlugInHostInterface AudioServerPlugInHostInterface;
typedef const AudioServerPlugInHostInterface *AudioServerPlugInHostRef;
struct AudioServerPlugInHostInterface {
	OSStatus (*PropertiesChanged)(AudioServerPlugInHostRef, AudioObjectID, UInt32, const AudioObjectPropertyAddress *);
	OSStatus (*CopyFromStorage)(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef *);
	OSStatus (*WriteToStorage)(AudioServerPlugInHostRef, CFStringRef, CFPropertyListRef);
	OSStatus (*DeleteFromStorage)(AudioServerPlugInHostRef, CFStringRef);
	OSStatus (*RequestDeviceConfigurationChange)(AudioServerPlugInHostRef, AudioObjectID, UInt64, void *);
};

typedef struct AudioServerPlugInDriverInterface AudioServerPlugInDriverInterface;
typedef AudioServerPlugInDriverInterface **AudioServerPlugInDriverRef;
struct AudioServerPlugInDriverInterface {
	void *_reserved;
	HRESULT (*QueryInterface)(void *, REFIID, LPVOID *);
	ULONG (*AddRef)(void *);
	ULONG (*Release)(void *);
	OSStatus (*Initialize)(AudioServerPlugInDriverRef, AudioServerPlugInHostRef);
	OSStatus (*CreateDevice)(AudioServerPlugInDriverRef, CFDictionaryRef, const AudioServerPlugInClientInfo *, AudioObjectID *);
	OSStatus (*DestroyDevice)(AudioServerPlugInDriverRef, AudioObjectID);
	OSStatus (*AddDeviceClient)(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
	OSStatus (*RemoveDeviceClient)(AudioServerPlugInDriverRef, AudioObjectID, const AudioServerPlugInClientInfo *);
	OSStatus (*PerformDeviceConfigurationChange)(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
	OSStatus (*AbortDeviceConfigurationChange)(AudioServerPlugInDriverRef, AudioObjectID, UInt64, void *);
	Boolean (*HasProperty)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *);
	OSStatus (*IsPropertySettable)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, Boolean *);
	OSStatus (*GetPropertyDataSize)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32,
	    const void *, UInt32 *);
	OSStatus (*GetPropertyData)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32,
	    const void *, UInt32, UInt32 *, void *);
	OSStatus (*SetPropertyData)(AudioServerPlugInDriverRef, AudioObjectID, pid_t, const AudioObjectPropertyAddress *, UInt32,
	    const void *, UInt32, const void *);
	OSStatus (*StartIO)(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
	OSStatus (*StopIO)(AudioServerPlugInDriverRef, AudioObjectID, UInt32);
	OSStatus (*GetZeroTimeStamp)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, Float64 *, UInt64 *, UInt64 *);
	OSStatus (*WillDoIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, Boolean *, Boolean *);
	OSStatus (*BeginIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *);
	OSStatus (*DoIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, AudioObjectID, UInt32, UInt32, UInt32,
	    const AudioServerPlugInIOCycleInfo *, void *, void *);
	OSStatus (*EndIOOperation)(AudioServerPlugInDriverRef, AudioObjectID, UInt32, UInt32, UInt32, const AudioServerPlugInIOCycleInfo *);
};

/* 443ABAB8-E7B3-491A-B985-BEB9187030DB */
#define kAudioServerPlugInTypeUUID CFUUIDGetConstantUUIDWithBytes(NULL, 0x44, 0x3A, 0xBA, 0xB8, 0xE7, 0xB3, 0x49, 0x1A, \
	0xB9, 0x85, 0xBE, 0xB9, 0x18, 0x70, 0x30, 0xDB)
/* EEA5773D-CC43-49F1-8E00-8F96E7D23B17 */
#define kAudioServerPlugInDriverInterfaceUUID CFUUIDGetConstantUUIDWithBytes(NULL, 0xEE, 0xA5, 0x77, 0x3D, 0xCC, 0x43, \
	0x49, 0xF1, 0x8E, 0x00, 0x8F, 0x96, 0xE7, 0xD2, 0x3B, 0x17)

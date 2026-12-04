/*
 * LavenderAudio.driver — iOS 16 CoreAudio AudioServerPlugIn HAL for
 * Xiaomi Redmi Note 7 (lavender, SDM660) backed by /dev/lavender-audio.
 *
 * Exposes a duplex 48 kHz device:
 *   - Output stream (Speaker): 2ch Float32 -> S16_LE write() to /dev/lavender-audio
 *   - Input stream (Microphone): S16_LE read() from /dev/lavender-audio -> 1ch Float32
 *
 * Compiles with Apple's iPhoneOS SDK without requiring macOS-only
 * <CoreAudio/AudioServerPlugIn.h>.
 */

#include <CoreFoundation/CoreFoundation.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef int32_t  OSStatus;
typedef uint32_t UInt32;
typedef uint64_t UInt64;
typedef float    Float32;
typedef double   Float64;
typedef uint32_t AudioObjectID;
typedef uint32_t AudioClassID;
typedef uint32_t AudioObjectPropertySelector;
typedef uint32_t AudioObjectPropertyScope;
typedef uint32_t AudioObjectPropertyElement;

#define FOURCC(a,b,c,d) (((uint32_t)(a)<<24)|((uint32_t)(b)<<16)|((uint32_t)(c)<<8)|(uint32_t)(d))

/* Standard AudioHardware / AudioServerPlugIn constants */
enum {
    kAudioHardwareNoError                   = 0,
    kAudioHardwareNotRunningError           = FOURCC('s','t','o','p'),
    kAudioHardwareUnspecifiedError          = FOURCC('w','h','a','t'),
    kAudioHardwareUnknownPropertyError      = FOURCC('w','h','o','?'),
    kAudioHardwareBadPropertySizeError      = FOURCC('!','s','i','z'),
    kAudioHardwareIllegalOperationError     = FOURCC('n','o','p','e'),
    kAudioHardwareBadObjectError            = FOURCC('!','o','b','j'),
    kAudioHardwareBadDeviceError            = FOURCC('!','d','e','v'),
    kAudioHardwareUnsupportedOperationError = FOURCC('u','n','o','p'),
};

enum {
    kAudioObjectUnknown                     = 0,
    kAudioObjectPlugInObject                = 1,
    kAudioObjectPropertyScopeGlobal         = FOURCC('g','l','o','b'),
    kAudioObjectPropertyScopeInput          = FOURCC('i','n','p','t'),
    kAudioObjectPropertyScopeOutput         = FOURCC('o','u','t','p'),
    kAudioObjectPropertyElementMain         = 0,
};

enum {
    kAudioObjectClassID                     = FOURCC('a','o','b','j'),
    kAudioPlugInClassID                     = FOURCC('a','p','l','g'),
    kAudioDeviceClassID                     = FOURCC('a','d','e','v'),
    kAudioStreamClassID                     = FOURCC('a','s','t','r'),
    kAudioControlClassID                    = FOURCC('a','c','t','l'),
    kAudioLevelControlClassID               = FOURCC('l','e','v','l'),
    kAudioVolumeControlClassID              = FOURCC('v','l','m','e'),
    kAudioBooleanControlClassID             = FOURCC('t','o','g','l'),
    kAudioMuteControlClassID                = FOURCC('m','u','t','e'),
};

enum {
    kAudioObjectPropertyBaseClass           = FOURCC('b','c','l','s'),
    kAudioObjectPropertyClass               = FOURCC('c','l','a','s'),
    kAudioObjectPropertyOwner               = FOURCC('s','t','d','v'),
    kAudioObjectPropertyName                = FOURCC('l','n','a','m'),
    kAudioObjectPropertyManufacturer        = FOURCC('l','m','a','k'),
    kAudioObjectPropertyOwnedObjects        = FOURCC('o','w','n','d'),
    kAudioObjectPropertyControlList         = FOURCC('c','t','r','l'),
    kAudioPlugInPropertyDeviceList          = FOURCC('d','e','v','#'),
    kAudioPlugInPropertyTranslateUIDToDevice= FOURCC('u','i','d','d'),
    kAudioPlugInPropertyResourceBundle      = FOURCC('r','s','r','c'),
    kAudioDevicePropertyDeviceUID           = FOURCC('u','i','d',' '),
    kAudioDevicePropertyModelUID            = FOURCC('m','u','i','d'),
    kAudioDevicePropertyTransportType       = FOURCC('t','r','a','n'),
    kAudioDevicePropertyRelatedDevices      = FOURCC('a','k','i','n'),
    kAudioDevicePropertyClockDomain         = FOURCC('c','l','k','d'),
    kAudioDevicePropertyDeviceIsAlive       = FOURCC('l','i','v','n'),
    kAudioDevicePropertyDeviceIsRunning     = FOURCC('g','o','i','n'),
    kAudioDevicePropertyDeviceCanBeDefaultDevice       = FOURCC('d','f','l','t'),
    kAudioDevicePropertyDeviceCanBeDefaultSystemDevice = FOURCC('s','f','l','t'),
    kAudioDevicePropertyLatency             = FOURCC('l','t','n','c'),
    kAudioDevicePropertyStreams             = FOURCC('s','t','m','#'),
    kAudioDevicePropertySafetyOffset        = FOURCC('s','a','f','t'),
    kAudioDevicePropertyNominalSampleRate   = FOURCC('n','s','r','t'),
    kAudioDevicePropertyAvailableNominalSampleRates = FOURCC('n','s','r','#'),
    kAudioDevicePropertyIsHidden            = FOURCC('h','i','d','n'),
    kAudioDevicePropertyZeroTimeStampPeriod = FOURCC('r','i','n','g'),
    kAudioDevicePropertyPreferredChannelsForStereo = FOURCC('d','c','h','2'),
    kAudioDevicePropertyPreferredChannelLayout     = FOURCC('s','r','n','d'),
    kAudioDeviceTransportTypeBuiltIn        = FOURCC('b','l','t','n'),
    kAudioStreamPropertyIsActive            = FOURCC('s','a','c','t'),
    kAudioStreamPropertyDirection           = FOURCC('s','d','i','r'),
    kAudioStreamPropertyTerminalType        = FOURCC('t','e','r','m'),
    kAudioStreamPropertyStartingChannel     = FOURCC('s','c','h','n'),
    kAudioStreamPropertyLatency             = FOURCC('l','t','n','c'),
    kAudioStreamPropertyVirtualFormat       = FOURCC('s','f','m','t'),
    kAudioStreamPropertyPhysicalFormat      = FOURCC('p','f','t',' '),
    kAudioStreamPropertyAvailableVirtualFormats  = FOURCC('s','f','m','a'),
    kAudioStreamPropertyAvailablePhysicalFormats = FOURCC('p','f','t','a'),
    kAudioStreamTerminalTypeSpeaker         = 0x0301,
    kAudioStreamTerminalTypeMicrophone      = 0x0201,
    kAudioControlPropertyScope              = FOURCC('c','s','c','p'),
    kAudioControlPropertyElement            = FOURCC('c','e','l','m'),
    kAudioLevelControlPropertyScalarValue   = FOURCC('l','c','s','v'),
    kAudioLevelControlPropertyDecibelValue  = FOURCC('l','c','d','v'),
    kAudioLevelControlPropertyDecibelRange  = FOURCC('l','c','d','r'),
    kAudioLevelControlPropertyConvertScalarToDecibels = FOURCC('l','c','s','d'),
    kAudioLevelControlPropertyConvertDecibelsToScalar = FOURCC('l','c','d','s'),
    kAudioBooleanControlPropertyValue       = FOURCC('b','c','v','l'),
    kAudioFormatLinearPCM                   = FOURCC('l','p','c','m'),
    kAudioFormatFlagIsFloat                 = (1u << 0),
    kAudioFormatFlagIsPacked                = (1u << 3),
    kAudioServerPlugInIOOperationReadInput  = FOURCC('r','e','a','d'),
    kAudioServerPlugInIOOperationWriteMix   = FOURCC('m','i','x','w'),
};

typedef struct {
    AudioObjectPropertySelector mSelector;
    AudioObjectPropertyScope    mScope;
    AudioObjectPropertyElement  mElement;
} AudioObjectPropertyAddress;

typedef struct {
    Float64 mMinimum;
    Float64 mMaximum;
} AudioValueRange;

typedef struct {
    Float64 mSampleRate;
    UInt32  mFormatID;
    UInt32  mFormatFlags;
    UInt32  mBytesPerPacket;
    UInt32  mFramesPerPacket;
    UInt32  mBytesPerFrame;
    UInt32  mChannelsPerFrame;
    UInt32  mBitsPerChannel;
    UInt32  mReserved;
} AudioStreamBasicDescription;

typedef struct {
    AudioStreamBasicDescription mFormat;
    AudioValueRange             mSampleRateRange;
} AudioStreamRangedDescription;

typedef struct {
    UInt32      mClientID;
    pid_t       mProcessID;
    Boolean     mIsNativeEndian;
    CFStringRef mBundleID;
} AudioServerPlugInClientInfo;

typedef struct {
    UInt64  mIOCycleCounter;
    UInt32  mNominalIOBufferFrameSize;
    Float64 mCurrentTime_mSampleTime;
    UInt64  mCurrentTime_mHostTime;
    Float64 mCurrentTime_mRateScalar;
    UInt64  mCurrentTime_mWordClockTime;
    UInt32  mCurrentTime_mSMPTETime[6];
    UInt32  mCurrentTime_mFlags;
    UInt32  mCurrentTime_mReserved;
    UInt8   mRest[128];
} AudioServerPlugInIOCycleInfo;

typedef struct AudioServerPlugInHostInterface AudioServerPlugInHostInterface;
typedef struct AudioServerPlugInDriverInterface AudioServerPlugInDriverInterface;
typedef AudioServerPlugInDriverInterface **AudioServerPlugInDriverRef;

struct AudioServerPlugInDriverInterface {
    void     *_reserved;
    HRESULT (*QueryInterface)(void *inDriver, CFUUIDBytes inUUID, void **outInterface);
    ULONG   (*AddRef)(void *inDriver);
    ULONG   (*Release)(void *inDriver);
    OSStatus (*Initialize)(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostInterface *inHost);
    OSStatus (*CreateDevice)(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID);
    OSStatus (*DestroyDevice)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
    OSStatus (*AddDeviceClient)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
    OSStatus (*RemoveDeviceClient)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
    OSStatus (*PerformDeviceConfigurationChange)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
    OSStatus (*AbortDeviceConfigurationChange)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
    Boolean  (*HasProperty)(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress);
    OSStatus (*IsPropertySettable)(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable);
    OSStatus (*GetPropertyDataSize)(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize);
    OSStatus (*GetPropertyData)(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData);
    OSStatus (*SetPropertyData)(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData);
    OSStatus (*StartIO)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
    OSStatus (*StopIO)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
    OSStatus (*GetZeroTimeStamp)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed);
    OSStatus (*WillDoIOOperation)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace);
    OSStatus (*BeginIOOperation)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
    OSStatus (*DoIOOperation)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer);
    OSStatus (*EndIOOperation)(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
};

/* Object IDs exposed to mediaserverd / coreaudiod */
enum {
    kObj_PlugIn     = kAudioObjectPlugInObject,
    kObj_Device     = 2,
    kObj_StreamOut  = 3,
    kObj_StreamIn   = 4,
    kObj_VolOut     = 5,
    kObj_MuteOut    = 6,
};

#define LAV_SAMPLE_RATE     48000.0
#define LAV_RING_FRAMES     4096u
#define LAV_DEV_PATH        "/dev/lavender-audio"

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_refcount = 1;
static int             g_dev_fd = -1;
static uint32_t        g_io_clients = 0;
static uint64_t        g_anchor_host_time = 0;
static Float64         g_host_ticks_per_frame = 0.0;
static Float32         g_volume = 1.0f;
static uint32_t        g_muted = 0;

/* kAudioServerPlugInDriverInterfaceUUID: EEA5773D-CC43-49F1-8E00-8F96E7D23B17 */
static const CFUUIDBytes kDriverUUID = {
    0xEE,0xA5,0x77,0x3D, 0xCC,0x43, 0x49,0xF1, 0x8E,0x00, 0x8F,0x96,0xE7,0xD2,0x3B,0x17
};
/* IUnknownUUID: 00000000-0000-0000-C000-000000000046 */
static const CFUUIDBytes kIUnknownUUID = {
    0x00,0x00,0x00,0x00, 0x00,0x00, 0x00,0x00, 0xC0,0x00, 0x00,0x00,0x00,0x00,0x00,0x46
};

static AudioStreamBasicDescription make_asbd(uint32_t channels)
{
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof(f));
    f.mSampleRate       = LAV_SAMPLE_RATE;
    f.mFormatID         = kAudioFormatLinearPCM;
    f.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket   = channels * sizeof(Float32);
    f.mFramesPerPacket  = 1;
    f.mBytesPerFrame    = channels * sizeof(Float32);
    f.mChannelsPerFrame = channels;
    f.mBitsPerChannel   = 32;
    return f;
}

static void lav_ensure_fd(void)
{
    if (g_dev_fd < 0) {
        g_dev_fd = open(LAV_DEV_PATH, O_RDWR);
    }
}

static HRESULT lav_QueryInterface(void *inDriver, CFUUIDBytes inUUID, void **outInterface)
{
    if (outInterface == NULL) return 0x80004003; /* E_POINTER */
    if (memcmp(&inUUID, &kDriverUUID, sizeof(CFUUIDBytes)) == 0 ||
        memcmp(&inUUID, &kIUnknownUUID, sizeof(CFUUIDBytes)) == 0) {
        g_refcount++;
        *outInterface = inDriver;
        return 0;
    }
    *outInterface = NULL;
    return 0x80004002; /* E_NOINTERFACE */
}

static ULONG lav_AddRef(void *inDriver)  { (void)inDriver; return ++g_refcount; }
static ULONG lav_Release(void *inDriver) { (void)inDriver; return g_refcount > 1 ? --g_refcount : 1; }

static OSStatus lav_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostInterface *inHost)
{
    (void)inDriver; (void)inHost;
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    Float64 ticks_per_sec = (1000000000.0 * (Float64)tb.denom) / (Float64)tb.numer;
    g_host_ticks_per_frame = ticks_per_sec / LAV_SAMPLE_RATE;
    lav_ensure_fd();
    return kAudioHardwareNoError;
}

static OSStatus lav_CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc, const AudioServerPlugInClientInfo *ci, AudioObjectID *out)
{ (void)d; (void)desc; (void)ci; (void)out; return kAudioHardwareUnsupportedOperationError; }
static OSStatus lav_DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID id)
{ (void)d; (void)id; return kAudioHardwareUnsupportedOperationError; }
static OSStatus lav_AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci)
{ (void)d; (void)id; (void)ci; return kAudioHardwareNoError; }
static OSStatus lav_RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID id, const AudioServerPlugInClientInfo *ci)
{ (void)d; (void)id; (void)ci; return kAudioHardwareNoError; }
static OSStatus lav_PerformCfg(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 act, void *info)
{ (void)d; (void)id; (void)act; (void)info; return kAudioHardwareNoError; }
static OSStatus lav_AbortCfg(AudioServerPlugInDriverRef d, AudioObjectID id, UInt64 act, void *info)
{ (void)d; (void)id; (void)act; (void)info; return kAudioHardwareNoError; }

static Boolean lav_HasProperty(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *addr)
{
    (void)d; (void)pid;
    if (!addr) return false;
    switch (obj) {
    case kObj_PlugIn:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
        case kAudioPlugInPropertyTranslateUIDToDevice:
        case kAudioPlugInPropertyResourceBundle:
            return true;
        }
        return false;
    case kObj_Device:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioObjectPropertyName:
        case kAudioObjectPropertyManufacturer:
        case kAudioObjectPropertyOwnedObjects:
        case kAudioObjectPropertyControlList:
        case kAudioDevicePropertyDeviceUID:
        case kAudioDevicePropertyModelUID:
        case kAudioDevicePropertyTransportType:
        case kAudioDevicePropertyRelatedDevices:
        case kAudioDevicePropertyClockDomain:
        case kAudioDevicePropertyDeviceIsAlive:
        case kAudioDevicePropertyDeviceIsRunning:
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertyStreams:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyNominalSampleRate:
        case kAudioDevicePropertyAvailableNominalSampleRates:
        case kAudioDevicePropertyIsHidden:
        case kAudioDevicePropertyZeroTimeStampPeriod:
        case kAudioDevicePropertyPreferredChannelsForStereo:
            return true;
        }
        return false;
    case kObj_StreamOut:
    case kObj_StreamIn:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioStreamPropertyIsActive:
        case kAudioStreamPropertyDirection:
        case kAudioStreamPropertyTerminalType:
        case kAudioStreamPropertyStartingChannel:
        case kAudioStreamPropertyLatency:
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats:
            return true;
        }
        return false;
    case kObj_VolOut:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioLevelControlPropertyScalarValue:
        case kAudioLevelControlPropertyDecibelValue:
        case kAudioLevelControlPropertyDecibelRange:
        case kAudioLevelControlPropertyConvertScalarToDecibels:
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            return true;
        }
        return false;
    case kObj_MuteOut:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass:
        case kAudioObjectPropertyClass:
        case kAudioObjectPropertyOwner:
        case kAudioControlPropertyScope:
        case kAudioControlPropertyElement:
        case kAudioBooleanControlPropertyValue:
            return true;
        }
        return false;
    }
    return false;
}

static OSStatus lav_IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *addr, Boolean *out)
{
    (void)d; (void)pid;
    if (!addr || !out) return kAudioHardwareIllegalOperationError;
    *out = false;
    if (obj == kObj_VolOut && (addr->mSelector == kAudioLevelControlPropertyScalarValue ||
                               addr->mSelector == kAudioLevelControlPropertyDecibelValue)) {
        *out = true;
    } else if (obj == kObj_MuteOut && addr->mSelector == kAudioBooleanControlPropertyValue) {
        *out = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus lav_GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *addr, UInt32 qsz, const void *q, UInt32 *outSize)
{
    (void)d; (void)pid; (void)qsz; (void)q;
    if (!addr || !outSize) return kAudioHardwareIllegalOperationError;
    switch (addr->mSelector) {
    case kAudioObjectPropertyName:
    case kAudioObjectPropertyManufacturer:
    case kAudioPlugInPropertyResourceBundle:
    case kAudioDevicePropertyDeviceUID:
    case kAudioDevicePropertyModelUID:
        *outSize = sizeof(CFStringRef); return kAudioHardwareNoError;
    case kAudioObjectPropertyOwnedObjects:
        if (obj == kObj_PlugIn) { *outSize = sizeof(AudioObjectID); return kAudioHardwareNoError; }
        if (obj == kObj_Device) {
            if (addr->mScope == kAudioObjectPropertyScopeInput)  *outSize = sizeof(AudioObjectID);
            else if (addr->mScope == kAudioObjectPropertyScopeOutput) *outSize = 3 * sizeof(AudioObjectID);
            else *outSize = 4 * sizeof(AudioObjectID);
            return kAudioHardwareNoError;
        }
        *outSize = 0; return kAudioHardwareNoError;
    case kAudioObjectPropertyControlList:
        *outSize = (addr->mScope == kAudioObjectPropertyScopeInput) ? 0 : 2 * sizeof(AudioObjectID);
        return kAudioHardwareNoError;
    case kAudioDevicePropertyStreams:
        if (addr->mScope == kAudioObjectPropertyScopeInput || addr->mScope == kAudioObjectPropertyScopeOutput)
            *outSize = sizeof(AudioObjectID);
        else
            *outSize = 2 * sizeof(AudioObjectID);
        return kAudioHardwareNoError;
    case kAudioDevicePropertyNominalSampleRate:
        *outSize = sizeof(Float64); return kAudioHardwareNoError;
    case kAudioDevicePropertyAvailableNominalSampleRates:
    case kAudioLevelControlPropertyDecibelRange:
        *outSize = sizeof(AudioValueRange); return kAudioHardwareNoError;
    case kAudioDevicePropertyPreferredChannelsForStereo:
        *outSize = 2 * sizeof(UInt32); return kAudioHardwareNoError;
    case kAudioStreamPropertyVirtualFormat:
    case kAudioStreamPropertyPhysicalFormat:
        *outSize = sizeof(AudioStreamBasicDescription); return kAudioHardwareNoError;
    case kAudioStreamPropertyAvailableVirtualFormats:
    case kAudioStreamPropertyAvailablePhysicalFormats:
        *outSize = sizeof(AudioStreamRangedDescription); return kAudioHardwareNoError;
    default:
        *outSize = sizeof(UInt32); return kAudioHardwareNoError;
    }
}

static OSStatus lav_GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *addr, UInt32 qsz, const void *q, UInt32 inSize, UInt32 *outSize, void *outData)
{
    (void)d; (void)pid; (void)qsz; (void)q;
    if (!addr || !outSize || !outData) return kAudioHardwareIllegalOperationError;
    switch (obj) {
    case kObj_PlugIn:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass: *(AudioClassID*)outData = kAudioObjectClassID; *outSize = 4; return 0;
        case kAudioObjectPropertyClass:     *(AudioClassID*)outData = kAudioPlugInClassID; *outSize = 4; return 0;
        case kAudioObjectPropertyOwner:     *(AudioObjectID*)outData = kAudioObjectUnknown; *outSize = 4; return 0;
        case kAudioObjectPropertyManufacturer: *(CFStringRef*)outData = CFSTR("Lavender"); *outSize = sizeof(CFStringRef); return 0;
        case kAudioPlugInPropertyResourceBundle: *(CFStringRef*)outData = CFSTR(""); *outSize = sizeof(CFStringRef); return 0;
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:
            *(AudioObjectID*)outData = kObj_Device; *outSize = 4; return 0;
        case kAudioPlugInPropertyTranslateUIDToDevice:
            *(AudioObjectID*)outData = kObj_Device; *outSize = 4; return 0;
        }
        return kAudioHardwareUnknownPropertyError;

    case kObj_Device:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass: *(AudioClassID*)outData = kAudioObjectClassID; *outSize = 4; return 0;
        case kAudioObjectPropertyClass:     *(AudioClassID*)outData = kAudioDeviceClassID; *outSize = 4; return 0;
        case kAudioObjectPropertyOwner:     *(AudioObjectID*)outData = kObj_PlugIn; *outSize = 4; return 0;
        case kAudioObjectPropertyName:      *(CFStringRef*)outData = CFSTR("Speaker"); *outSize = sizeof(CFStringRef); return 0;
        case kAudioObjectPropertyManufacturer: *(CFStringRef*)outData = CFSTR("Lavender"); *outSize = sizeof(CFStringRef); return 0;
        case kAudioDevicePropertyDeviceUID: *(CFStringRef*)outData = CFSTR("LavenderAudio_Speaker_Mic"); *outSize = sizeof(CFStringRef); return 0;
        case kAudioDevicePropertyModelUID:  *(CFStringRef*)outData = CFSTR("LavenderAudio_PM660L"); *outSize = sizeof(CFStringRef); return 0;
        case kAudioDevicePropertyTransportType: *(UInt32*)outData = kAudioDeviceTransportTypeBuiltIn; *outSize = 4; return 0;
        case kAudioDevicePropertyRelatedDevices: *(AudioObjectID*)outData = kObj_Device; *outSize = 4; return 0;
        case kAudioDevicePropertyClockDomain: *(UInt32*)outData = 0; *outSize = 4; return 0;
        case kAudioDevicePropertyDeviceIsAlive: *(UInt32*)outData = 1; *outSize = 4; return 0;
        case kAudioDevicePropertyDeviceIsRunning: *(UInt32*)outData = g_io_clients > 0 ? 1 : 0; *outSize = 4; return 0;
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
            *(UInt32*)outData = 1; *outSize = 4; return 0;
        case kAudioDevicePropertyLatency:
        case kAudioDevicePropertySafetyOffset:
        case kAudioDevicePropertyIsHidden:
            *(UInt32*)outData = 0; *outSize = 4; return 0;
        case kAudioDevicePropertyZeroTimeStampPeriod:
            *(UInt32*)outData = LAV_RING_FRAMES; *outSize = 4; return 0;
        case kAudioDevicePropertyNominalSampleRate:
            *(Float64*)outData = LAV_SAMPLE_RATE; *outSize = 8; return 0;
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r = { LAV_SAMPLE_RATE, LAV_SAMPLE_RATE };
            memcpy(outData, &r, sizeof(r)); *outSize = sizeof(r); return 0;
        }
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            UInt32 ch[2] = { 1, 2 };
            memcpy(outData, ch, sizeof(ch)); *outSize = sizeof(ch); return 0;
        }
        case kAudioDevicePropertyStreams: {
            AudioObjectID *ids = (AudioObjectID *)outData;
            if (addr->mScope == kAudioObjectPropertyScopeInput) { ids[0] = kObj_StreamIn; *outSize = 4; }
            else if (addr->mScope == kAudioObjectPropertyScopeOutput) { ids[0] = kObj_StreamOut; *outSize = 4; }
            else { ids[0] = kObj_StreamOut; ids[1] = kObj_StreamIn; *outSize = 8; }
            return 0;
        }
        case kAudioObjectPropertyControlList: {
            if (addr->mScope == kAudioObjectPropertyScopeInput) { *outSize = 0; return 0; }
            AudioObjectID *ids = (AudioObjectID *)outData;
            ids[0] = kObj_VolOut; ids[1] = kObj_MuteOut; *outSize = 8; return 0;
        }
        case kAudioObjectPropertyOwnedObjects: {
            AudioObjectID *ids = (AudioObjectID *)outData;
            if (addr->mScope == kAudioObjectPropertyScopeInput) {
                ids[0] = kObj_StreamIn; *outSize = 4;
            } else if (addr->mScope == kAudioObjectPropertyScopeOutput) {
                ids[0] = kObj_StreamOut; ids[1] = kObj_VolOut; ids[2] = kObj_MuteOut; *outSize = 12;
            } else {
                ids[0] = kObj_StreamOut; ids[1] = kObj_StreamIn; ids[2] = kObj_VolOut; ids[3] = kObj_MuteOut;
                *outSize = inSize < 16 ? inSize : 16;
            }
            return 0;
        }
        }
        return kAudioHardwareUnknownPropertyError;

    case kObj_StreamOut:
    case kObj_StreamIn: {
        uint32_t is_in = (obj == kObj_StreamIn) ? 1u : 0u;
        uint32_t ch = is_in ? 1u : 2u;
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass: *(AudioClassID*)outData = kAudioObjectClassID; *outSize = 4; return 0;
        case kAudioObjectPropertyClass:     *(AudioClassID*)outData = kAudioStreamClassID; *outSize = 4; return 0;
        case kAudioObjectPropertyOwner:     *(AudioObjectID*)outData = kObj_Device; *outSize = 4; return 0;
        case kAudioStreamPropertyIsActive:  *(UInt32*)outData = 1; *outSize = 4; return 0;
        case kAudioStreamPropertyDirection: *(UInt32*)outData = is_in; *outSize = 4; return 0;
        case kAudioStreamPropertyTerminalType: *(UInt32*)outData = is_in ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker; *outSize = 4; return 0;
        case kAudioStreamPropertyStartingChannel: *(UInt32*)outData = 1; *outSize = 4; return 0;
        case kAudioStreamPropertyLatency:   *(UInt32*)outData = 0; *outSize = 4; return 0;
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat: {
            AudioStreamBasicDescription f = make_asbd(ch);
            memcpy(outData, &f, sizeof(f)); *outSize = sizeof(f); return 0;
        }
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription r;
            r.mFormat = make_asbd(ch);
            r.mSampleRateRange.mMinimum = LAV_SAMPLE_RATE;
            r.mSampleRateRange.mMaximum = LAV_SAMPLE_RATE;
            memcpy(outData, &r, sizeof(r)); *outSize = sizeof(r); return 0;
        }
        }
        return kAudioHardwareUnknownPropertyError;
    }

    case kObj_VolOut:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass: *(AudioClassID*)outData = kAudioLevelControlClassID; *outSize = 4; return 0;
        case kAudioObjectPropertyClass:     *(AudioClassID*)outData = kAudioVolumeControlClassID; *outSize = 4; return 0;
        case kAudioObjectPropertyOwner:     *(AudioObjectID*)outData = kObj_Device; *outSize = 4; return 0;
        case kAudioControlPropertyScope:    *(UInt32*)outData = kAudioObjectPropertyScopeOutput; *outSize = 4; return 0;
        case kAudioControlPropertyElement:  *(UInt32*)outData = 0; *outSize = 4; return 0;
        case kAudioLevelControlPropertyScalarValue: *(Float32*)outData = g_volume; *outSize = 4; return 0;
        case kAudioLevelControlPropertyDecibelValue: *(Float32*)outData = (g_volume <= 0.001f) ? -96.0f : 20.0f * log10f(g_volume); *outSize = 4; return 0;
        case kAudioLevelControlPropertyDecibelRange: { AudioValueRange r = { -96.0, 0.0 }; memcpy(outData, &r, sizeof(r)); *outSize = sizeof(r); return 0; }
        case kAudioLevelControlPropertyConvertScalarToDecibels: { Float32 s = *(Float32*)outData; *(Float32*)outData = (s <= 0.001f) ? -96.0f : 20.0f * log10f(s); *outSize = 4; return 0; }
        case kAudioLevelControlPropertyConvertDecibelsToScalar: { Float32 db = *(Float32*)outData; *(Float32*)outData = (db <= -96.0f) ? 0.0f : powf(10.0f, db / 20.0f); *outSize = 4; return 0; }
        }
        return kAudioHardwareUnknownPropertyError;

    case kObj_MuteOut:
        switch (addr->mSelector) {
        case kAudioObjectPropertyBaseClass: *(AudioClassID*)outData = kAudioBooleanControlClassID; *outSize = 4; return 0;
        case kAudioObjectPropertyClass:     *(AudioClassID*)outData = kAudioMuteControlClassID; *outSize = 4; return 0;
        case kAudioObjectPropertyOwner:     *(AudioObjectID*)outData = kObj_Device; *outSize = 4; return 0;
        case kAudioControlPropertyScope:    *(UInt32*)outData = kAudioObjectPropertyScopeOutput; *outSize = 4; return 0;
        case kAudioControlPropertyElement:  *(UInt32*)outData = 0; *outSize = 4; return 0;
        case kAudioBooleanControlPropertyValue: *(UInt32*)outData = g_muted; *outSize = 4; return 0;
        }
        return kAudioHardwareUnknownPropertyError;
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus lav_SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID obj, pid_t pid, const AudioObjectPropertyAddress *addr, UInt32 qsz, const void *q, UInt32 sz, const void *data)
{
    (void)d; (void)pid; (void)qsz; (void)q;
    if (!addr || !data) return kAudioHardwareIllegalOperationError;
    if (obj == kObj_VolOut && sz >= 4) {
        if (addr->mSelector == kAudioLevelControlPropertyScalarValue) {
            Float32 v = *(const Float32*)data;
            g_volume = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
            return 0;
        }
        if (addr->mSelector == kAudioLevelControlPropertyDecibelValue) {
            Float32 db = *(const Float32*)data;
            g_volume = (db <= -96.0f) ? 0.0f : (db >= 0.0f ? 1.0f : powf(10.0f, db / 20.0f));
            return 0;
        }
    } else if (obj == kObj_MuteOut && addr->mSelector == kAudioBooleanControlPropertyValue && sz >= 4) {
        g_muted = (*(const UInt32*)data) ? 1u : 0u;
        return 0;
    }
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus lav_StartIO(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 clientID)
{
    (void)d; (void)id; (void)clientID;
    pthread_mutex_lock(&g_lock);
    if (g_io_clients == 0) {
        g_anchor_host_time = mach_absolute_time();
        lav_ensure_fd();
    }
    g_io_clients++;
    pthread_mutex_unlock(&g_lock);
    return kAudioHardwareNoError;
}

static OSStatus lav_StopIO(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 clientID)
{
    (void)d; (void)id; (void)clientID;
    pthread_mutex_lock(&g_lock);
    if (g_io_clients > 0) g_io_clients--;
    pthread_mutex_unlock(&g_lock);
    return kAudioHardwareNoError;
}

static OSStatus lav_GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 cid, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed)
{
    (void)d; (void)id; (void)cid;
    uint64_t now = mach_absolute_time();
    Float64 ticks_per_ring = g_host_ticks_per_frame * (Float64)LAV_RING_FRAMES;
    uint64_t rings = (now > g_anchor_host_time && ticks_per_ring > 0.0)
        ? (uint64_t)((Float64)(now - g_anchor_host_time) / ticks_per_ring) : 0;
    *outSampleTime = (Float64)(rings * LAV_RING_FRAMES);
    *outHostTime   = g_anchor_host_time + (uint64_t)((Float64)rings * ticks_per_ring);
    *outSeed       = 1;
    return kAudioHardwareNoError;
}

static OSStatus lav_WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 cid, UInt32 op, Boolean *outWillDo, Boolean *outInPlace)
{
    (void)d; (void)id; (void)cid;
    Boolean ok = (op == kAudioServerPlugInIOOperationWriteMix || op == kAudioServerPlugInIOOperationReadInput);
    if (outWillDo)  *outWillDo = ok;
    if (outInPlace) *outInPlace = true;
    return kAudioHardwareNoError;
}

static OSStatus lav_BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 cid, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *ci)
{ (void)d; (void)id; (void)cid; (void)op; (void)frames; (void)ci; return kAudioHardwareNoError; }

static OSStatus lav_DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, AudioObjectID stream, UInt32 cid, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *ci, void *ioMain, void *ioSec)
{
    (void)d; (void)id; (void)stream; (void)cid; (void)ci; (void)ioSec;
    if (!ioMain || frames == 0) return kAudioHardwareNoError;
    if (g_dev_fd < 0) lav_ensure_fd();
    if (g_dev_fd < 0) {
        if (op == kAudioServerPlugInIOOperationReadInput) memset(ioMain, 0, frames * sizeof(Float32));
        return kAudioHardwareNoError;
    }

    if (op == kAudioServerPlugInIOOperationWriteMix) {
        const Float32 *src = (const Float32 *)ioMain;
        int16_t pcm[2048]; /* up to 1024 stereo frames per chunk */
        Float32 gain = g_muted ? 0.0f : g_volume;
        uint32_t done = 0;
        while (done < frames) {
            uint32_t chunk = frames - done;
            if (chunk > 1024u) chunk = 1024u;
            for (uint32_t i = 0; i < chunk * 2u; i++) {
                Float32 s = src[done * 2u + i] * gain;
                if (s > 1.0f) s = 1.0f;
                else if (s < -1.0f) s = -1.0f;
                pcm[i] = (int16_t)(s * 32767.0f);
            }
            (void)write(g_dev_fd, pcm, chunk * 4u);
            done += chunk;
        }
    } else if (op == kAudioServerPlugInIOOperationReadInput) {
        Float32 *dst = (Float32 *)ioMain;
        int16_t pcm[2048];
        uint32_t done = 0;
        while (done < frames) {
            uint32_t chunk = frames - done;
            if (chunk > 2048u) chunk = 2048u;
            ssize_t got = read(g_dev_fd, pcm, chunk * 2u);
            uint32_t n = (got > 0) ? (uint32_t)(got / 2) : 0u;
            for (uint32_t i = 0; i < n; i++) {
                dst[done + i] = (Float32)pcm[i] / 32768.0f;
            }
            for (uint32_t i = n; i < chunk; i++) {
                dst[done + i] = 0.0f;
            }
            done += chunk;
        }
    }
    return kAudioHardwareNoError;
}

static OSStatus lav_EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID id, UInt32 cid, UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *ci)
{ (void)d; (void)id; (void)cid; (void)op; (void)frames; (void)ci; return kAudioHardwareNoError; }

static AudioServerPlugInDriverInterface g_driver_vtable = {
    NULL,
    lav_QueryInterface,
    lav_AddRef,
    lav_Release,
    lav_Initialize,
    lav_CreateDevice,
    lav_DestroyDevice,
    lav_AddDeviceClient,
    lav_RemoveDeviceClient,
    lav_PerformCfg,
    lav_AbortCfg,
    lav_HasProperty,
    lav_IsPropertySettable,
    lav_GetPropertyDataSize,
    lav_GetPropertyData,
    lav_SetPropertyData,
    lav_StartIO,
    lav_StopIO,
    lav_GetZeroTimeStamp,
    lav_WillDoIOOperation,
    lav_BeginIOOperation,
    lav_DoIOOperation,
    lav_EndIOOperation,
};

static AudioServerPlugInDriverInterface *g_driver_ptr = &g_driver_vtable;

__attribute__((visibility("default")))
void *LavenderAudioPlugInFactory(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID)
{
    (void)inAllocator;
    (void)inRequestedTypeUUID;
    return &g_driver_ptr;
}

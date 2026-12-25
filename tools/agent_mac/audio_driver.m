#import <CoreAudio/AudioServerPlugIn.h>
#import <CoreFoundation/CFPlugInCOM.h>
#include <mach/mach_time.h>
#include <sys/mman.h>
#include <time.h>
#include <xpc/xpc.h>
#include "audio.h"

typedef AudioServerPlugInDriverRef Driver;
typedef const AudioObjectPropertyAddress *Address;
enum { Plugin = kAudioObjectPlugInObject, Mic = 2, Input = 3, Speakers = 4, Output = 5, Period = 16384 };
#define MIC_UID CFSTR("com.appsandbox.audio.input")
#define SPEAKER_UID CFSTR("com.appsandbox.audio.output")

static AudioServerPlugInDriverInterface interface;
static AudioServerPlugInDriverInterface *driver = &interface;
static _Atomic UInt32 references;
static AudioServerPlugInHostRef host;
static AsbAudioBuffer *buffer;
static xpc_connection_t connection;
static Float64 ticks_per_frame;
static UInt64 anchor;
static _Atomic Boolean input_active = true, output_active = true;
static _Atomic unsigned playback_clients;
static _Atomic bool primed;

static ULONG add_ref(void *self)
{
    return atomic_fetch_add(&references, 1) + 1;
}

static ULONG release_ref(void *self)
{
    return atomic_fetch_sub(&references, 1) - 1;
}

static HRESULT query(void *self, REFIID id, LPVOID *result)
{
    if (!result) return E_POINTER;
    CFUUIDRef uuid = CFUUIDCreateFromUUIDBytes(NULL, id);
    Boolean supported = CFEqual(uuid, IUnknownUUID) || CFEqual(uuid, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(uuid);
    *result = supported ? &driver : NULL;
    if (supported) add_ref(self);
    return supported ? S_OK : E_NOINTERFACE;
}

__attribute__((visibility("default")))
void *AsbAudioFactory(CFAllocatorRef allocator, CFUUIDRef type)
{
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    add_ref(&driver);
    return &driver;
}

static void register_buffer(void)
{
    xpc_object_t message = xpc_dictionary_create_empty();
    xpc_object_t memory = xpc_shmem_create(buffer, sizeof(*buffer));
    if (!memory) return;
    xpc_dictionary_set_value(message, ASB_AUDIO_BUFFER_KEY, memory);
    xpc_connection_send_message(connection, message);
}

static void connect_agent(void)
{
    connection = xpc_connection_create_mach_service(ASB_AUDIO_SERVICE, NULL, XPC_CONNECTION_MACH_SERVICE_PRIVILEGED);
    xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
        if (xpc_get_type(event) == XPC_TYPE_ERROR) buffer->discard = buffer->written;
        if (event == XPC_ERROR_CONNECTION_INVALID) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                connect_agent();
            });
        } else if (event == XPC_ERROR_CONNECTION_INTERRUPTED) {
            register_buffer();
        }
    });
    xpc_connection_activate(connection);
    register_buffer();
}

static OSStatus initialize(Driver self, AudioServerPlugInHostRef owner)
{
    host = owner;
    mach_timebase_info_data_t timebase;
    mach_timebase_info(&timebase);
    ticks_per_frame = 1e9 * timebase.denom / timebase.numer / ASB_MIC_RATE;
    anchor = mach_absolute_time();
    buffer = mmap(NULL, sizeof(*buffer), PROT_READ | PROT_WRITE, MAP_ANON | MAP_SHARED, -1, 0);
    if (buffer == MAP_FAILED) return kAudioHardwareUnspecifiedError;
    memset(buffer, 0, sizeof(*buffer));
    connect_agent();
    return noErr;
}

static OSStatus create_device(Driver self, CFDictionaryRef description,
    const AudioServerPlugInClientInfo *info, AudioObjectID *device)
{
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus destroy_device(Driver self, AudioObjectID device)
{
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus client(Driver self, AudioObjectID device, const AudioServerPlugInClientInfo *info)
{
    return (device == Mic || device == Speakers) ? noErr : kAudioHardwareBadDeviceError;
}

static OSStatus configuration(Driver self, AudioObjectID device, UInt64 action, void *info)
{
    return kAudioHardwareUnsupportedOperationError;
}

static const AudioStreamBasicDescription mono = {
    .mSampleRate = ASB_MIC_RATE, .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagsNativeFloatPacked, .mBytesPerPacket = sizeof(float),
    .mFramesPerPacket = 1, .mBytesPerFrame = sizeof(float), .mChannelsPerFrame = 1, .mBitsPerChannel = 32
};

static OSStatus property(AudioObjectID object, Address address, UInt32 qualifier_size,
    const void *qualifier, UInt32 capacity, UInt32 *size, void *data)
{
    if (object < Plugin || object > Output) return kAudioHardwareBadObjectError;
    UInt32 value = 0;
    Float64 rate = ASB_MIC_RATE;
    AudioValueRange range = { ASB_MIC_RATE, ASB_MIC_RATE };
    bool mic = object == Mic || object == Input;
    bool device = object == Mic || object == Speakers;
    bool matching = address->mScope == kAudioObjectPropertyScopeGlobal ||
        address->mScope == (mic ? kAudioObjectPropertyScopeInput : kAudioObjectPropertyScopeOutput);
    AudioObjectID devices[] = {Mic, Speakers};
    AudioStreamBasicDescription format = mono;
    if (!mic) {
        format.mChannelsPerFrame = 2;
        format.mBytesPerFrame = format.mBytesPerPacket = 2 * sizeof(float);
    }
    AudioStreamRangedDescription available = { format, range };
    CFStringRef string = NULL;
    const void *source = &value;
    *size = sizeof(value);
    switch (address->mSelector) {
        case kAudioObjectPropertyBaseClass: value = kAudioObjectClassID; break;
        case kAudioObjectPropertyClass:
            value = object == Plugin ? kAudioPlugInClassID : device ? kAudioDeviceClassID : kAudioStreamClassID;
            break;
        case kAudioObjectPropertyOwner: value = object == Plugin ? kAudioObjectUnknown : device ? Plugin : object - 1; break;
        case kAudioObjectPropertyName: string = mic ? CFSTR("App Sandbox Virtual Microphone") : CFSTR("App Sandbox Virtual Speakers"); break;
        case kAudioObjectPropertyManufacturer: string = CFSTR("App Sandbox"); break;
        case kAudioObjectPropertyOwnedObjects:
            if (object == Plugin) { source = devices; *size = sizeof(devices); }
            else if (device && matching) value = object + 1;
            else *size = 0;
            break;
        default:
            if (object == Plugin) {
                switch (address->mSelector) {
                    case kAudioPlugInPropertyDeviceList: source = devices; *size = sizeof(devices); break;
                    case kAudioPlugInPropertyTranslateUIDToDevice:
                        if (data) {
                            if (qualifier_size != sizeof(CFStringRef) || !qualifier || !*(CFStringRef *)qualifier)
                                return kAudioHardwareBadPropertySizeError;
                            CFStringRef uid = *(CFStringRef *)qualifier;
                            value = CFEqual(uid, MIC_UID) ? Mic : CFEqual(uid, SPEAKER_UID) ? Speakers : kAudioObjectUnknown;
                        }
                        break;
                    case kAudioPlugInPropertyResourceBundle: string = CFSTR(""); break;
                    default: return kAudioHardwareUnknownPropertyError;
                }
            } else if (device) {
                switch (address->mSelector) {
                    case kAudioDevicePropertyDeviceUID: string = mic ? MIC_UID : SPEAKER_UID; break;
                    case kAudioDevicePropertyModelUID: string = CFSTR("com.appsandbox.audio"); break;
                    case kAudioDevicePropertyTransportType: value = kAudioDeviceTransportTypeVirtual; break;
                    case kAudioDevicePropertyClockDomain:
                    case kAudioDevicePropertyIsHidden:
                    case kAudioDevicePropertyLatency:
                    case kAudioDevicePropertySafetyOffset: break;
                    case kAudioDevicePropertyDeviceIsAlive: value = 1; break;
                    case kAudioDevicePropertyDeviceIsRunning: value = mic ? buffer->clients != 0 : playback_clients != 0; break;
                    case kAudioDevicePropertyDeviceCanBeDefaultDevice: value = matching; break;
                    case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: value = !mic && matching; break;
                    case kAudioDevicePropertyStreams: value = object + 1; if (!matching) *size = 0; break;
                    case kAudioObjectPropertyControlList: *size = 0; break;
                    case kAudioDevicePropertyNominalSampleRate: source = &rate; *size = sizeof(rate); break;
                    case kAudioDevicePropertyAvailableNominalSampleRates: source = &range; *size = sizeof(range); break;
                    case kAudioDevicePropertyZeroTimeStampPeriod: value = Period; break;
                    case kAudioDevicePropertyClockAlgorithm: value = kAudioDeviceClockAlgorithmRaw; break;
                    default: return kAudioHardwareUnknownPropertyError;
                }
            } else {
                switch (address->mSelector) {
                    case kAudioStreamPropertyIsActive: value = mic ? input_active : output_active; break;
                    case kAudioStreamPropertyDirection: value = mic; break;
                    case kAudioStreamPropertyStartingChannel: value = 1; break;
                    case kAudioStreamPropertyTerminalType: value = mic ? kAudioStreamTerminalTypeMicrophone : kAudioStreamTerminalTypeSpeaker; break;
                    case kAudioStreamPropertyLatency: break;
                    case kAudioStreamPropertyVirtualFormat:
                    case kAudioStreamPropertyPhysicalFormat: source = &format; *size = sizeof(format); break;
                    case kAudioStreamPropertyAvailableVirtualFormats:
                    case kAudioStreamPropertyAvailablePhysicalFormats:
                        source = &available; *size = sizeof(available); break;
                    default: return kAudioHardwareUnknownPropertyError;
                }
            }
    }
    if (string) { source = &string; *size = sizeof(string); }
    if (data) {
        if (capacity < *size) {
            if (source != devices) return kAudioHardwareBadPropertySizeError;
            *size = capacity / sizeof(AudioObjectID) * sizeof(AudioObjectID);
        }
        if (string) CFRetain(string);
        memcpy(data, source, *size);
    }
    return noErr;
}

static Boolean has_property(Driver self, AudioObjectID object, pid_t pid, Address address)
{
    UInt32 size;
    return property(object, address, 0, NULL, 0, &size, NULL) == noErr;
}

static OSStatus settable(Driver self, AudioObjectID object, pid_t pid, Address address, Boolean *result)
{
    if (!has_property(self, object, pid, address)) return kAudioHardwareUnknownPropertyError;
    *result = (object == Input || object == Output) && address->mSelector == kAudioStreamPropertyIsActive;
    return noErr;
}

static OSStatus property_size(Driver self, AudioObjectID object, pid_t pid, Address address,
    UInt32 qualifier_size, const void *qualifier, UInt32 *size)
{
    return property(object, address, qualifier_size, qualifier, 0, size, NULL);
}

static OSStatus get_property(Driver self, AudioObjectID object, pid_t pid, Address address,
    UInt32 qualifier_size, const void *qualifier, UInt32 capacity, UInt32 *size, void *data)
{
    return property(object, address, qualifier_size, qualifier, capacity, size, data);
}

static OSStatus set_property(Driver self, AudioObjectID object, pid_t pid, Address address,
    UInt32 qualifier_size, const void *qualifier, UInt32 size, const void *data)
{
    if ((object != Input && object != Output) || address->mSelector != kAudioStreamPropertyIsActive)
        return kAudioHardwareUnknownPropertyError;
    if (size != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
    Boolean enabled = *(const UInt32 *)data != 0;
    if (atomic_exchange(object == Input ? &input_active : &output_active, enabled) != enabled) {
        if (object == Input) buffer->discard = buffer->written;
        host->PropertiesChanged(host, object, 1, address);
    }
    return noErr;
}

static OSStatus start(Driver self, AudioObjectID device, UInt32 client_id)
{
    if (device == Speakers) { ++playback_clients; return noErr; }
    if (device != Mic) return kAudioHardwareBadDeviceError;
    if (atomic_fetch_add(&buffer->clients, 1) == 0) {
        buffer->read = buffer->written;
        primed = false;
    }
    return noErr;
}

static OSStatus stop(Driver self, AudioObjectID device, UInt32 client_id)
{
    if (device == Speakers) { --playback_clients; return noErr; }
    if (device != Mic) return kAudioHardwareBadDeviceError;
    if (atomic_fetch_sub(&buffer->clients, 1) == 1) {
        buffer->input_time = 0;
        buffer->read = buffer->written;
    }
    return noErr;
}

static OSStatus timestamp(Driver self, AudioObjectID device, UInt32 client_id,
    Float64 *sample_time, UInt64 *host_time, UInt64 *seed)
{
    UInt64 periods = (mach_absolute_time() - anchor) / (ticks_per_frame * (double)Period);
    *sample_time = periods * Period;
    *host_time = anchor + (UInt64)(*sample_time * ticks_per_frame);
    *seed = 1;
    return noErr;
}

static OSStatus will_do(Driver self, AudioObjectID device, UInt32 client_id, UInt32 operation,
    Boolean *perform, Boolean *in_place)
{
    *perform = (device == Mic && operation == kAudioServerPlugInIOOperationReadInput) ||
        (device == Speakers && operation == kAudioServerPlugInIOOperationWriteMix);
    *in_place = true;
    return noErr;
}

static OSStatus boundary(Driver self, AudioObjectID device, UInt32 client_id, UInt32 operation,
    UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle)
{
    return noErr;
}

static OSStatus audio_io(Driver self, AudioObjectID device, AudioObjectID stream, UInt32 client_id,
    UInt32 operation, UInt32 frames, const AudioServerPlugInIOCycleInfo *cycle, void *data, void *secondary)
{
    if (operation == kAudioServerPlugInIOOperationWriteMix && stream == Output) {
        uint64_t tail = buffer->produced;
        if (!output_active || frames > ASB_AUDIO_CAPACITY ||
            tail - buffer->played > ASB_AUDIO_CAPACITY - frames) return noErr;
        size_t offset = tail % ASB_AUDIO_CAPACITY;
        size_t first = frames < ASB_AUDIO_CAPACITY - offset ? frames : ASB_AUDIO_CAPACITY - offset;
        memcpy(buffer->speakers + offset * 2, data, first * 2 * sizeof(float));
        memcpy(buffer->speakers, (float *)data + first * 2, (frames - first) * 2 * sizeof(float));
        buffer->produced = tail + frames;
        return noErr;
    }
    if (operation != kAudioServerPlugInIOOperationReadInput || stream != Input)
        return kAudioHardwareUnsupportedOperationError;
    float *samples = data;
    memset(samples, 0, frames * sizeof(float));
    uint64_t pos = buffer->read, discard = buffer->discard, tail = buffer->written;
    if (pos <= discard) { pos = discard; primed = false; }
    if (!input_active) {
        buffer->read = tail;
        buffer->input_time = 0;
        primed = false;
        return noErr;
    }
    buffer->input_time = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint64_t count = tail - pos;
    bool final = buffer->end == tail;
    if (!primed && !final && count < (frames > 3 * ASB_MIC_FRAMES ? frames : 3 * ASB_MIC_FRAMES)) {
        buffer->read = pos;
        return noErr;
    }
    unsigned n = count < frames ? (unsigned)count : frames;
    for (unsigned i = 0; i < n; i++) samples[i] = buffer->samples[(pos + i) % ASB_AUDIO_CAPACITY] / 32768.0f;
    if (buffer->discard > pos) memset(samples, 0, frames * sizeof(float));
    if (n < frames && !final && primed) buffer->underrun = ASB_MIC_UNDERRUN;
    primed = n == frames && !(final && n == count);
    buffer->read = pos + n;
    return noErr;
}

static AudioServerPlugInDriverInterface interface = {
    .QueryInterface = query, .AddRef = add_ref, .Release = release_ref,
    .Initialize = initialize, .CreateDevice = create_device, .DestroyDevice = destroy_device,
    .AddDeviceClient = client, .RemoveDeviceClient = client,
    .PerformDeviceConfigurationChange = configuration, .AbortDeviceConfigurationChange = configuration,
    .HasProperty = has_property, .IsPropertySettable = settable, .GetPropertyDataSize = property_size,
    .GetPropertyData = get_property, .SetPropertyData = set_property,
    .StartIO = start, .StopIO = stop, .GetZeroTimeStamp = timestamp,
    .WillDoIOOperation = will_do, .BeginIOOperation = boundary, .DoIOOperation = audio_io,
    .EndIOOperation = boundary
};

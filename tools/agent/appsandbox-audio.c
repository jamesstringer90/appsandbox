/*
 * appsandbox-audio.exe — Guest-side audio capture for AppSandbox.
 *
 * Runs as SYSTEM in the console session, spawned by the agent service.
 * Listens on AF_HYPERV socket (GUID :0004) for the host IDD display to
 * connect, then captures audio from the "App Sandbox Virtual Audio" render
 * endpoint via WASAPI loopback and streams raw PCM frames to the host.
 *
 * Low-latency path: VAD (kernel) → WASAPI loopback → HvSocket → host.
 * Socket writes are basically memcpy on the virtual bus so each packet
 * costs almost nothing; we poll the capture client at 5 ms and drain.
 *
 * Wire protocol:
 *   Once per connection: AudioHeader { magic, rate, ch, bits, fmt, rsvd }
 *   Then repeating:      AudioFrameHeader { bytes } + raw PCM bytes
 *
 * Logs to C:\Windows\AppSandbox\audio.log.
 */

#define COBJMACROS
#include <winsock2.h>
#include <windows.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <wtsapi32.h>
#include <stdio.h>
#include <stdarg.h>
#include <setupapi.h>
#include "../vad/microphone.h"
#include "../transport/asb_transport.h"   /* AF_HYPERV on PC, ivshmem on Mac */

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "wtsapi32.lib")

/* ---- GUID storage (materialize COM + KS GUIDs locally) ---- */

DEFINE_GUID(APPSANDBOX_CLSID_MMDeviceEnumerator,
    0xBCDE0395, 0xE52F, 0x467C, 0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E);
DEFINE_GUID(APPSANDBOX_IID_IMMDeviceEnumerator,
    0xA95664D2, 0x9614, 0x4F35, 0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6);
DEFINE_GUID(APPSANDBOX_IID_IAudioClient,
    0x1CB9AD4C, 0xDBFA, 0x4C32, 0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2);
DEFINE_GUID(APPSANDBOX_IID_IAudioCaptureClient,
    0xC8ADBD64, 0xE71E, 0x48A0, 0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17);
DEFINE_GUID(APPSANDBOX_IID_IAudioSessionManager2,
    0x77AA99A0, 0x1BD6, 0x484F, 0x8B, 0xC7, 0x2C, 0x65, 0x4C, 0x9A, 0x9B, 0x6F);
DEFINE_GUID(APPSANDBOX_KSDATAFORMAT_SUBTYPE_PCM,
    0x00000001, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);
DEFINE_GUID(APPSANDBOX_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT,
    0x00000003, 0x0000, 0x0010, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71);

static const GUID VadCaptureCategory = { STATIC_KSCATEGORY_CAPTURE };
static const wchar_t VAD_DEVICE_NAME[] = L"App Sandbox Virtual Audio";

/* Capture poll interval — 5 ms gives good latency without burning CPU. */
#define AUDIO_POLL_MS       5

/* WASAPI requested buffer size (100-ns units). 40 ms = 400000. */
#define AUDIO_BUFFER_HNS    400000

/* ---- Logging ---- */

static void audio_log(const char *fmt, ...)
{
    FILE *f;
    va_list ap;
    SYSTEMTIME st;

    if (fopen_s(&f, "C:\\Windows\\AppSandbox\\audio.log", "a") != 0 || !f)
        return;
    GetLocalTime(&st);
    fprintf(f, "[%04d-%02d-%02d %02d:%02d:%02d] ",
            st.wYear, st.wMonth, st.wDay,
            st.wHour, st.wMinute, st.wSecond);
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

/* ---- Reliable send ---- */

static BOOL send_all(AsbConn *c, const void *buf, int len)
{
    return asb_send(c, buf, len) == len;
}

static IMMDevice *find_vad_device(EDataFlow flow)
{
    IMMDeviceEnumerator *pEnum = NULL;
    IMMDeviceCollection *pColl = NULL;
    IMMDevice *pFound = NULL;
    UINT count = 0;
    UINT i;
    HRESULT hr;

    hr = CoCreateInstance(&APPSANDBOX_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL,
                          &APPSANDBOX_IID_IMMDeviceEnumerator, (void **)&pEnum);
    if (FAILED(hr)) {
        audio_log("CoCreateInstance(MMDeviceEnumerator) failed (0x%08lx).", hr);
        return NULL;
    }

    hr = pEnum->lpVtbl->EnumAudioEndpoints(pEnum, flow, DEVICE_STATE_ACTIVE, &pColl);
    if (FAILED(hr)) {
        audio_log("EnumAudioEndpoints failed (0x%08lx).", hr);
        pEnum->lpVtbl->Release(pEnum);
        return NULL;
    }

    pColl->lpVtbl->GetCount(pColl, &count);
    audio_log("Enumerated %u active %s endpoints.", count, flow == eRender ? "render" : "capture");

    for (i = 0; i < count; i++) {
        IMMDevice *pDev = NULL;
        IPropertyStore *pProps = NULL;
        PROPVARIANT name;

        PropVariantInit(&name);

        if (FAILED(pColl->lpVtbl->Item(pColl, i, &pDev)))
            continue;

        if (FAILED(pDev->lpVtbl->OpenPropertyStore(pDev, STGM_READ, &pProps))) {
            pDev->lpVtbl->Release(pDev);
            continue;
        }

        if (SUCCEEDED(pProps->lpVtbl->GetValue(pProps, &PKEY_Device_FriendlyName, &name)) &&
            name.vt == VT_LPWSTR && name.pwszVal != NULL) {
            audio_log("  [%u] %ls", i, name.pwszVal);
            /* Endpoint friendly names look like "Speakers (App Sandbox Virtual Audio)" —
               substring match so we tolerate the class prefix and any dup index. */
            if (wcsstr(name.pwszVal, VAD_DEVICE_NAME) != NULL) {
                pFound = pDev;
                pDev = NULL;  /* transfer ownership */
            }
        }

        PropVariantClear(&name);
        pProps->lpVtbl->Release(pProps);
        if (pDev) pDev->lpVtbl->Release(pDev);

        if (pFound) break;
    }

    pColl->lpVtbl->Release(pColl);
    pEnum->lpVtbl->Release(pEnum);

    if (!pFound)
        audio_log("VAD endpoint '%ls' not found.", VAD_DEVICE_NAME);

    return pFound;
}

/* ---- Resolve the wire format tag (PCM=1, float=3) from a WAVEFORMATEX ---- */

static UINT16 wfx_format_tag(const WAVEFORMATEX *wfx)
{
    if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
        wfx->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const WAVEFORMATEXTENSIBLE *ext = (const WAVEFORMATEXTENSIBLE *)wfx;
        if (IsEqualGUID(&ext->SubFormat, &APPSANDBOX_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT))
            return WAVE_FORMAT_IEEE_FLOAT;
        if (IsEqualGUID(&ext->SubFormat, &APPSANDBOX_KSDATAFORMAT_SUBTYPE_PCM))
            return WAVE_FORMAT_PCM;
    }
    return wfx->wFormatTag;
}

/* ---- Initialize loopback capture on the given device ---- */

static BOOL init_capture(IMMDevice *pDevice,
                         IAudioClient **outClient,
                         IAudioCaptureClient **outCapture,
                         WAVEFORMATEX **outFmt)
{
    IAudioClient *pClient = NULL;
    IAudioCaptureClient *pCapture = NULL;
    WAVEFORMATEX *pwfx = NULL;
    HRESULT hr;

    hr = pDevice->lpVtbl->Activate(pDevice, &APPSANDBOX_IID_IAudioClient, CLSCTX_ALL, NULL,
                                   (void **)&pClient);
    if (FAILED(hr)) {
        audio_log("IMMDevice::Activate(IAudioClient) failed (0x%08lx).", hr);
        return FALSE;
    }

    hr = pClient->lpVtbl->GetMixFormat(pClient, &pwfx);
    if (FAILED(hr) || !pwfx) {
        audio_log("GetMixFormat failed (0x%08lx).", hr);
        pClient->lpVtbl->Release(pClient);
        return FALSE;
    }

    audio_log("Mix format: %u Hz, %u ch, %u bit, tag=0x%04x (wire tag=%u).",
              pwfx->nSamplesPerSec, pwfx->nChannels, pwfx->wBitsPerSample,
              pwfx->wFormatTag, wfx_format_tag(pwfx));

    hr = pClient->lpVtbl->Initialize(pClient, AUDCLNT_SHAREMODE_SHARED,
                                     AUDCLNT_STREAMFLAGS_LOOPBACK,
                                     AUDIO_BUFFER_HNS, 0, pwfx, NULL);
    if (FAILED(hr)) {
        audio_log("IAudioClient::Initialize failed (0x%08lx).", hr);
        CoTaskMemFree(pwfx);
        pClient->lpVtbl->Release(pClient);
        return FALSE;
    }

    hr = pClient->lpVtbl->GetService(pClient, &APPSANDBOX_IID_IAudioCaptureClient,
                                     (void **)&pCapture);
    if (FAILED(hr)) {
        audio_log("GetService(IAudioCaptureClient) failed (0x%08lx).", hr);
        CoTaskMemFree(pwfx);
        pClient->lpVtbl->Release(pClient);
        return FALSE;
    }

    hr = pClient->lpVtbl->Start(pClient);
    if (FAILED(hr)) {
        audio_log("IAudioClient::Start failed (0x%08lx).", hr);
        pCapture->lpVtbl->Release(pCapture);
        CoTaskMemFree(pwfx);
        pClient->lpVtbl->Release(pClient);
        return FALSE;
    }

    *outClient  = pClient;
    *outCapture = pCapture;
    *outFmt     = pwfx;
    return TRUE;
}

static void teardown_capture(IAudioClient *pClient,
                             IAudioCaptureClient *pCapture,
                             WAVEFORMATEX *pwfx)
{
    if (pClient)  pClient->lpVtbl->Stop(pClient);
    if (pCapture) pCapture->lpVtbl->Release(pCapture);
    if (pClient)  pClient->lpVtbl->Release(pClient);
    if (pwfx)     CoTaskMemFree(pwfx);
}

static HANDLE microphone_open(void)
{
    HDEVINFO set = SetupDiGetClassDevsW(&VadCaptureCategory, NULL, NULL, DIGCF_DEVICEINTERFACE | DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    SP_DEVICE_INTERFACE_DATA iface = { sizeof(iface) };
    HANDLE mic = INVALID_HANDLE_VALUE;
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, NULL, &VadCaptureCategory, i, &iface); ++i) {
        DWORD size = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &iface, NULL, 0, &size, NULL);
        if (size < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W)) continue;
        PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail = malloc(size);
        if (!detail) break;
        detail->cbSize = sizeof(*detail);
        if (SetupDiGetDeviceInterfaceDetailW(set, &iface, detail, size, NULL, NULL)) {
            wchar_t *ref = wcsrchr(detail->DevicePath, L'\\');
            if (ref && !_wcsicmp(ref + 1, ASB_VAD_MIC_WAVE))
                mic = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        }
        free(detail);
        if (mic != INVALID_HANDLE_VALUE) break;
    }
    SetupDiDestroyDeviceInfoList(set);
    return mic;
}

struct AsbMicDevice {
    HANDLE filter;
    IAudioSessionManager2 *sessions;
};

unsigned asb_mic_capture_state(AsbMicDevice *device)
{
    IAudioSessionEnumerator *list = NULL;
    if (!device->sessions || FAILED(IAudioSessionManager2_GetSessionEnumerator(device->sessions, &list))) return 0;
    int count = 0;
    unsigned result = SUCCEEDED(IAudioSessionEnumerator_GetCount(list, &count)) ? ASB_MIC_CAPTURE_IDLE : 0;
    for (int i = 0; i < count; ++i) {
        IAudioSessionControl *session = NULL;
        if (FAILED(IAudioSessionEnumerator_GetSession(list, i, &session))) {
            result = 0;
            continue;
        }
        AudioSessionState state;
        HRESULT hr = IAudioSessionControl_GetState(session, &state);
        IAudioSessionControl_Release(session);
        if (FAILED(hr)) result = 0;
        else if (state == AudioSessionStateActive) {
            result = ASB_MIC_CAPTURE_ACTIVE;
            break;
        }
    }
    IAudioSessionEnumerator_Release(list);
    return result;
}

int asb_mic_write(AsbMicDevice *device, const int16_t *pcm, unsigned frames, int final)
{
    if (device->filter == INVALID_HANDLE_VALUE) {
        device->filter = microphone_open();
        if (device->filter == INVALID_HANDLE_VALUE) return -1;
        IMMDevice *input = find_vad_device(eCapture);
        if (input) {
            IMMDevice_Activate(input, &APPSANDBOX_IID_IAudioSessionManager2, CLSCTX_ALL, NULL, (void **)&device->sessions);
            IMMDevice_Release(input);
        }
    }
    static const GUID set = ASB_VAD_MIC_SET;
    KSPROPERTY request = {0};
    request.Set = set;
    request.Id = !frames ? ASB_VAD_MIC_RESET : final ? ASB_VAD_MIC_FINAL : ASB_VAD_MIC_WRITE;
    request.Flags = KSPROPERTY_TYPE_SET;
    DWORD done = 0;
    int16_t zero = 0;
    if (DeviceIoControl(device->filter, IOCTL_KS_PROPERTY, &request, sizeof(request),
                        frames ? (void *)pcm : &zero, frames ? frames * 2 : sizeof(zero), &done, NULL)) {
        DWORD level = 0;
        request.Id = ASB_VAD_MIC_LEVEL;
        request.Flags = KSPROPERTY_TYPE_GET;
        if (DeviceIoControl(device->filter, IOCTL_KS_PROPERTY, &request, sizeof(request),
                            &level, sizeof(level), &done, NULL) && done == sizeof(level)) return (int)level;
    }
    audio_log("Microphone endpoint rejected audio (%lu)", GetLastError());
    CloseHandle(device->filter);
    device->filter = INVALID_HANDLE_VALUE;
    if (device->sessions) IAudioSessionManager2_Release(device->sessions);
    device->sessions = NULL;
    return -1;
}

static BOOL stream_loop(AsbConn *s, AsbMicDevice *mic,
                        IAudioCaptureClient *pCapture,
                        const WAVEFORMATEX *pwfx)
{
    /* Silence buffer for AUDCLNT_BUFFERFLAGS_SILENT packets — zero once. */
    static BYTE silence[64 * 1024];
    AsbMicReceiver rx = {0};

    for (;;) {
        UINT32 packetLen = 0;
        HRESULT hr;

        Sleep(AUDIO_POLL_MS);

        if (asb_mic_receive(s, &rx, mic) < 0) return FALSE;

        /* Drain everything that's queued right now. */
        for (;;) {
            BYTE *pData = NULL;
            UINT32 numFrames = 0;
            DWORD flags = 0;
            UINT32 bytes;
            AudioFrameHeader fh;

            hr = pCapture->lpVtbl->GetNextPacketSize(pCapture, &packetLen);
            if (FAILED(hr)) {
                audio_log("GetNextPacketSize failed (0x%08lx).", hr);
                return FALSE;
            }
            if (packetLen == 0) break;

            hr = pCapture->lpVtbl->GetBuffer(pCapture, &pData, &numFrames,
                                             &flags, NULL, NULL);
            if (FAILED(hr)) {
                audio_log("GetBuffer failed (0x%08lx).", hr);
                return FALSE;
            }

            bytes = numFrames * pwfx->nBlockAlign;
            fh.bytes = bytes;

            if (!send_all(s, &fh, sizeof(fh))) {
                pCapture->lpVtbl->ReleaseBuffer(pCapture, numFrames);
                return FALSE;
            }

            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                UINT32 remaining = bytes;
                while (remaining > 0) {
                    UINT32 chunk = remaining > sizeof(silence) ? (UINT32)sizeof(silence) : remaining;
                    if (!send_all(s, silence, (int)chunk)) {
                        pCapture->lpVtbl->ReleaseBuffer(pCapture, numFrames);
                        return FALSE;
                    }
                    remaining -= chunk;
                }
            } else {
                if (!send_all(s, pData, (int)bytes)) {
                    pCapture->lpVtbl->ReleaseBuffer(pCapture, numFrames);
                    return FALSE;
                }
            }

            pCapture->lpVtbl->ReleaseBuffer(pCapture, numFrames);
        }
    }
}

/* ---- Handle one connected host ---- */

static void handle_client(AsbConn *s)
{
    IMMDevice *pDevice = NULL;
    IAudioClient *pClient = NULL;
    IAudioCaptureClient *pCapture = NULL;
    WAVEFORMATEX *pwfx = NULL;
    AudioHeader hdr;

    pDevice = find_vad_device(eRender);
    if (!pDevice) {
        audio_log("VAD device unavailable, dropping client.");
        return;
    }

    if (!init_capture(pDevice, &pClient, &pCapture, &pwfx)) {
        pDevice->lpVtbl->Release(pDevice);
        return;
    }

    /* Release device now that the client holds a reference. */
    pDevice->lpVtbl->Release(pDevice);
    pDevice = NULL;

    hdr.magic           = AUDIO_HEADER_MAGIC;
    hdr.sample_rate     = pwfx->nSamplesPerSec;
    hdr.channels        = pwfx->nChannels;
    hdr.bits_per_sample = pwfx->wBitsPerSample;
    hdr.format_tag      = wfx_format_tag(pwfx);
    hdr.block_align     = pwfx->nBlockAlign;

    if (!send_all(s, &hdr, sizeof(hdr))) {
        audio_log("Failed to send header (%d).", WSAGetLastError());
        teardown_capture(pClient, pCapture, pwfx);
        return;
    }

    audio_log("Capture started: %u Hz, %u ch, %u bit, tag=%u.",
              hdr.sample_rate, hdr.channels, hdr.bits_per_sample, hdr.format_tag);

    AsbMicDevice mic = { INVALID_HANDLE_VALUE, NULL };
    stream_loop(s, &mic, pCapture, pwfx);
    if (mic.filter != INVALID_HANDLE_VALUE) {
        asb_mic_write(&mic, NULL, 0, 0);
        if (mic.filter != INVALID_HANDLE_VALUE) CloseHandle(mic.filter);
    }
    if (mic.sessions) IAudioSessionManager2_Release(mic.sessions);

    audio_log("Stream loop ended (host disconnected or error).");
    teardown_capture(pClient, pCapture, pwfx);
}

/* ---- Main ---- */

int main(void)
{
    HRESULT hr;
    AsbListener *l;

    audio_log("Starting (PID=%lu, session=%lu).",
              GetCurrentProcessId(),
              WTSGetActiveConsoleSessionId());

    hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (FAILED(hr)) {
        audio_log("CoInitializeEx failed (0x%08lx).", hr);
        return 1;
    }

    if (asb_transport_init() != 0) {
        audio_log("asb_transport_init failed.");
        CoUninitialize();
        return 1;
    }

    l = asb_listen(ASB_CH_AUDIO);
    if (!l) {
        audio_log("asb_listen(ASB_CH_AUDIO) failed.");
        CoUninitialize();
        return 1;
    }
    audio_log("Listening on audio channel (transport=%s).",
              asb_transport_is_ivshmem() ? "ivshmem" : "hyperv");

    for (;;) {
        AsbConn *c = asb_accept(l, -1);
        if (!c) {
            Sleep(100);
            continue;
        }
        audio_log("Host connected.");
        asb_set_timeout(c, 0, 2000);
        handle_client(c);
        asb_close(c);
        audio_log("Host disconnected.");
    }
}

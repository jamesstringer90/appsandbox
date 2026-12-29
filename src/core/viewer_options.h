#pragma once

#include "audio_session.h"
#include <stdio.h>

enum {
    ASB_VIEWER_SAS = 1u << 0,
    ASB_VIEWER_MATCH = 1u << 1,
    ASB_VIEWER_CLIPBOARD = 1u << 2,
    ASB_VIEWER_HOTKEYS = 1u << 3,
    ASB_VIEWER_MUTE = 1u << 4,
    ASB_VIEWER_FILES = 1u << 5,
    ASB_VIEWER_HDR = 1u << 6,
    ASB_VIEWER_FULLSCREEN = 1u << 7,
    ASB_VIEWER_AUTO_DISPLAYS = 1u << 8,
    ASB_VIEWER_LOG = 1u << 9,
    ASB_VIEWER_MICROPHONE = 1u << 10,
    ASB_VIEWER_MIC_ENABLED = 1u << 11,
    ASB_VIEWER_MIC_ACTIVE = 1u << 12,
    ASB_VIEWER_MIC_IDLE = 1u << 13,
    ASB_VIEWER_MIC_IN_USE = 1u << 14,
    ASB_VIEWER_USB_INDEX = 15,
    ASB_VIEWER_USB = 1u << ASB_VIEWER_USB_INDEX,
    ASB_VIEWER_HOST_SYNC_INDEX = 19,
    ASB_VIEWER_HALF_RATE_INDEX = 20,
    ASB_VIEWER_EXTRA_BUFFER_INDEX = 21,
    ASB_VIEWER_HOST_SYNC = 1u << ASB_VIEWER_HOST_SYNC_INDEX,
    ASB_VIEWER_HALF_RATE = 1u << ASB_VIEWER_HALF_RATE_INDEX,
    ASB_VIEWER_EXTRA_BUFFER = 1u << ASB_VIEWER_EXTRA_BUFFER_INDEX,
    ASB_VIEWER_TOOLBAR = ASB_VIEWER_CLIPBOARD | ASB_VIEWER_MUTE | ASB_VIEWER_FILES | ASB_VIEWER_MICROPHONE | ASB_VIEWER_USB
};

static const uint32_t asb_viewer_toolbar_order[] = {
    ASB_VIEWER_MICROPHONE, ASB_VIEWER_MUTE, ASB_VIEWER_USB, ASB_VIEWER_CLIPBOARD, ASB_VIEWER_FILES,
    ASB_VIEWER_HOTKEYS, ASB_VIEWER_SAS, ASB_VIEWER_MATCH, ASB_VIEWER_FULLSCREEN
};

#define ASB_SHUTDOWN_WARNING_SIZE 384
#define ASB_FORCE_STOP_WARNING "Force Stop immediately powers off the VM and can corrupt its data."

static inline void asb_shutdown_warning(char *text, int transfers, int storage, int downloading)
{
    snprintf(text, ASB_SHUTDOWN_WARNING_SIZE, "%s%s%s%s%s",
        transfers ? "Active and queued file transfers will be canceled." : "",
        transfers && storage ? "\n\n" : "",
        storage ? "Eject USB storage inside the VM first. Unfinished writes can cause data loss." : "",
        downloading && (transfers || storage) ? "\n\n" : "",
        downloading ? "An OS image download is in progress. Quitting interrupts VM creation. "
                      "App Sandbox can resume the download when you recreate the VM if the same image is available." : "");
}

static inline uint32_t asb_viewer_sharing_state(AsbMicrophoneStatus mic, int audio, int muted, int clipboard, int files, int usb)
{
    uint32_t enabled = ASB_VIEWER_CLIPBOARD, checked = 0;
    if (audio) enabled |= ASB_VIEWER_MUTE;
    if (files) enabled |= ASB_VIEWER_FILES;
    if (usb >= 0) enabled |= ASB_VIEWER_USB;
    if (usb > 0) checked |= ASB_VIEWER_USB;
    if (mic.supported && !mic.injecting) enabled |= ASB_VIEWER_MICROPHONE;
    if (clipboard) checked |= ASB_VIEWER_CLIPBOARD;
    if (muted) checked |= ASB_VIEWER_MUTE;
    if (mic.authorized) checked |= ASB_VIEWER_MICROPHONE;
    if (mic.enabled) checked |= ASB_VIEWER_MIC_ENABLED;
    if (mic.enabled && mic.guest_capture == ASB_MIC_CAPTURE_IDLE) checked |= ASB_VIEWER_MIC_IDLE;
    if (mic.active) {
        checked |= ASB_VIEWER_MIC_ACTIVE;
        if (mic.guest_capture == ASB_MIC_CAPTURE_ACTIVE) checked |= ASB_VIEWER_MIC_IN_USE;
    }
    return enabled | (checked << 16);
}

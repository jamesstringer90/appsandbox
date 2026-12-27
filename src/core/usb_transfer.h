#pragma once

#include "protocol.h"

#define ASB_USB_ENDPOINTS 32
#define ASB_USB_INTERFACES 256
#define ASB_USB_MAX_TRANSFER (1024u * 1024u)
#define ASB_USB_GIP_RECONNECT_MS 6000
#define ASB_USB_CONFIGURE_MS 1000

uint32_t asb_usb_select_port(unsigned occupied, unsigned matches, int connect, int targeted, unsigned *index);
uint64_t asb_usb_now_ms(void);
unsigned asb_usb_remaining_ms(uint64_t deadline);
uint64_t asb_usb_wait_for_arrival(uint64_t previous, uint64_t deadline,
                                  uint64_t (*arrival)(void *context), void *context);

typedef struct {
    UsbStorageKey key;
    UsbStorageState state;
    uint64_t deadline;
} AsbUsbStorage;

static inline const char *asb_usb_storage_state(UsbStorageState state)
{
    switch (state) {
    case USB_STORAGE_EJECTING: return "ejecting";
    case USB_STORAGE_BUSY: return "busy";
    case USB_STORAGE_EJECTED: return "ejected";
    case USB_STORAGE_RELEASING: return "releasing";
    case USB_STORAGE_MANUAL: return "manual";
    case USB_STORAGE_OFFLINE: return "offline";
    case USB_STORAGE_FAILED: return "failed";
    default: return "connected";
    }
}

UsbStorageState asb_usb_state(AsbUsbStorage **drives, unsigned count, AsbUsbStorage *drive, int supported);
static inline int asb_usb_returning(UsbStorageState state)
{
    return state == USB_STORAGE_EJECTED || state == USB_STORAGE_RELEASING;
}

static inline const char *asb_usb_action(const char *state, int *disabled)
{
    *disabled = 0;
    if (!state) return "Disconnect";
    if (!strcmp(state, "ejected") || !strcmp(state, "releasing")) {
        *disabled = 1;
        return "Returning to host...";
    }
    if (!strcmp(state, "ejecting")) return "Ejecting...";
    if (!strcmp(state, "offline")) return "Agent offline...";
    if (!strcmp(state, "busy")) return "Drive busy...";
    if (!strcmp(state, "failed")) return "Eject failed...";
    if (!strcmp(state, "manual")) return "Disconnect...";
    return "Eject and disconnect";
}

static inline const char *asb_usb_eject_warning(const char *state, int pending, int *retry)
{
    *retry = 0;
    if (!state) return NULL;
    if (!strcmp(state, "connected")) {
        if (!pending) return NULL;
        *retry = 1;
        return "This VM has pending file transfers. Disconnecting now can interrupt transfers and corrupt data on the drive.";
    }
    *retry = !strcmp(state, "busy") || !strcmp(state, "failed");
    if (!strcmp(state, "busy"))
        return "The drive is busy. Close files in the VM and retry. Disconnecting now can interrupt transfers and corrupt data.";
    if (!strcmp(state, "ejecting"))
        return "The VM is still ejecting the drive. Disconnecting now can interrupt transfers and corrupt data.";
    return "Safe ejection is unconfirmed. Disconnecting now can interrupt transfers and corrupt data.";
}

UsbStorageState asb_usb_request(AsbUsbStorage **drives, unsigned count, AsbUsbStorage *drive, int supported, int force);
int asb_usb_command(AsbUsbStorage **drives, unsigned count, char *watch, char *command, uint64_t now);
AsbUsbStorage *asb_usb_report(AsbUsbStorage **drives, unsigned count, const char *line);

typedef struct {
    uint8_t type, request;
    uint16_t value, index, length;
} AsbUsbSetup;

typedef struct {
    uint8_t descriptor[18];
    const uint8_t *configuration;
    unsigned length;
    uint8_t value, active, storage, gip_in, gip_out;
    uint8_t interfaces[ASB_USB_INTERFACES];
    uint8_t alternate[ASB_USB_INTERFACES];
    uint8_t owner[ASB_USB_ENDPOINTS];
    uint8_t type[ASB_USB_ENDPOINTS];
    uint8_t pipe[ASB_USB_ENDPOINTS];
} AsbUsbConfig;

typedef int (*AsbUsbSelect)(void *context, const AsbUsbConfig *config, unsigned index);

enum {
    ASB_USB_COMPLETE,
    ASB_USB_FORWARD,
    ASB_USB_CLEAR_HALT,
    ASB_USB_STALL,
    ASB_USB_DISCONNECTED,
    ASB_USB_ERROR
};

static inline unsigned asb_usb_endpoint(uint8_t address)
{
    return (address & 15u) * 2u + (address >> 7);
}

static inline uint8_t asb_usb_address(unsigned endpoint)
{
    return (uint8_t)((endpoint >> 1) | ((endpoint & 1) << 7));
}

static inline int asb_usb_gip_interface(unsigned index, unsigned endpoints, unsigned cls, unsigned subclass, unsigned protocol)
{
    return index == 0 && endpoints == 2 && cls == 0xff && subclass == 0x47 && protocol == 0xd0;
}

static inline int asb_usb_endpoint_active(const AsbUsbConfig *config, unsigned ep, unsigned type)
{
    return ep > 1 && ep < ASB_USB_ENDPOINTS && config->active && type && config->type[ep] == type;
}

typedef uint32_t (*AsbUsbGipPacket)(void *context, uint8_t address, uint8_t *data, unsigned size,
                                    unsigned timeout, unsigned *actual);
uint32_t asb_usb_restart_gip(const AsbUsbConfig *config, AsbUsbGipPacket packet, void *context);

int asb_usb_excluded(unsigned cls, unsigned subclass, unsigned protocol);
int asb_usb_parse_config(AsbUsbConfig *config, const uint8_t *device, const uint8_t *data, unsigned length);
int asb_usb_set_configuration(AsbUsbConfig *config, unsigned value, AsbUsbSelect select_interface, void *context);
int asb_usb_prepare_transfer(AsbUsbConfig *config, unsigned ep, AsbUsbSetup setup, uint8_t *data,
                             unsigned length, unsigned *actual, AsbUsbSelect select_interface, void *context);

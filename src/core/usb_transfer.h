#pragma once

#include <stdint.h>

#define ASB_USB_ENDPOINTS 32
#define ASB_USB_INTERFACES 256
#define ASB_USB_PORTS 12u
#define ASB_USB_MAX_TRANSFER (1024u * 1024u)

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

extern const uint8_t asb_usb_gip_restart[2][5];

void asb_usb_prepare_output(const AsbUsbConfig *config, unsigned ep, uint8_t *data, unsigned length);
int asb_usb_excluded(unsigned cls, unsigned subclass, unsigned protocol);
int asb_usb_parse_config(AsbUsbConfig *config, const uint8_t *device, const uint8_t *data, unsigned length);
int asb_usb_set_configuration(AsbUsbConfig *config, unsigned value, AsbUsbSelect select_interface, void *context);
int asb_usb_control(AsbUsbConfig *config, AsbUsbSetup setup, uint8_t *data, unsigned *actual,
                    AsbUsbSelect select_interface, void *context);

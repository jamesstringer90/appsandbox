#include "usb_transfer.h"
#include "../../tools/transport/asb_automation.h"
#include <string.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <time.h>
#include <unistd.h>
#endif

uint32_t asb_usb_select_port(unsigned occupied, unsigned matches, int connect, int targeted, unsigned *index)
{
    unsigned candidates = connect ? ~occupied : targeted ? matches : occupied;
    *index = ASB_USB_PORTS;
    if (!connect && (candidates & (candidates - 1))) return ASB_INVALID;
    for (unsigned i = 0; i < ASB_USB_PORTS; ++i) {
        if (!(candidates & (1u << i))) continue;
        *index = i;
        return ASB_OK;
    }
    return connect ? ASB_BUSY : targeted ? ASB_NOT_FOUND : ASB_OK;
}

uint64_t asb_usb_now_ms(void)
{
#ifdef _WIN32
    return GetTickCount64();
#else
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000;
#endif
}

unsigned asb_usb_remaining_ms(uint64_t deadline)
{
    if (!deadline) return 0;
    uint64_t now = asb_usb_now_ms();
    return now < deadline ? (unsigned)(deadline - now) : 0;
}

uint64_t asb_usb_wait_for_arrival(uint64_t previous, uint64_t deadline,
                                  uint64_t (*arrival)(void *context), void *context)
{
    unsigned remaining;
    while ((remaining = asb_usb_remaining_ms(deadline)) != 0) {
        unsigned delay = remaining < 40 ? remaining : 40;
#ifdef _WIN32
        Sleep(delay);
#else
        usleep(delay * 1000);
#endif
        uint64_t current = arrival(context);
        if (current && current != previous) return current;
    }
    return 0;
}

UsbStorageState asb_usb_state(AsbUsbStorage **drives, unsigned count, AsbUsbStorage *drive, int supported)
{
    if (asb_usb_returning(drive->state)) return drive->state;
    if (!supported) return USB_STORAGE_OFFLINE;
    for (unsigned i = 0; i < count; ++i)
        if (drives[i] != drive && drives[i]->key.vendor == drive->key.vendor &&
            drives[i]->key.product == drive->key.product) return USB_STORAGE_MANUAL;
    return drive->state;
}

UsbStorageState asb_usb_request(AsbUsbStorage **drives, unsigned count, AsbUsbStorage *drive, int supported, int force)
{
    UsbStorageState state = asb_usb_state(drives, count, drive, supported);
    if (asb_usb_returning(state)) return state;
    if (!force && (state == USB_STORAGE_MANUAL || state == USB_STORAGE_OFFLINE || state == USB_STORAGE_EJECTING))
        return state;
    drive->deadline = 0;
    drive->state = force ? USB_STORAGE_RELEASING : USB_STORAGE_EJECTING;
    return drive->state;
}

int asb_usb_command(AsbUsbStorage **drives, unsigned count, char *watch, char *command, uint64_t now)
{
    if (count > ASB_USB_PORTS) return 0;
    memcpy(command, USB_WATCH, sizeof(USB_WATCH));
    size_t pos = sizeof(USB_WATCH) - 1;
    AsbUsbStorage *request = NULL;
    int expired = 0;
    for (unsigned i = 0; i < count; ++i) {
        AsbUsbStorage *drive = drives[i];
        if (drive->state == USB_STORAGE_EJECTING && drive->deadline && (!*watch || now >= drive->deadline)) {
            drive->state = USB_STORAGE_FAILED;
            drive->deadline = 0;
            expired = 1;
        }
        UsbStorageState state = asb_usb_state(drives, count, drive, 1);
        if (state == USB_STORAGE_MANUAL || asb_usb_returning(state)) continue;
        usb_key_write(command + pos, drive->key);
        pos += USB_KEY_LENGTH;
        if (state == USB_STORAGE_EJECTING && !drive->deadline) request = drive;
    }
    if ((*watch || pos > sizeof(USB_WATCH) - 1) && strcmp(watch, command)) {
        memcpy(watch, command, pos + 1);
        return 1;
    }
    if (!request) return expired ? -1 : 0;
    memcpy(command, USB_EJECT, sizeof(USB_EJECT));
    usb_key_write(command + sizeof(USB_EJECT) - 1, request->key);
    request->deadline = now + 30000;
    return 1;
}

AsbUsbStorage *asb_usb_report(AsbUsbStorage **drives, unsigned count, const char *line)
{
    UsbStorageKey key;
    if (strncmp(line, USB_REPORT, sizeof(USB_REPORT) - 1)) return NULL;
    UsbStorageState state = (UsbStorageState)line[sizeof(USB_REPORT) - 1];
    if (state != USB_STORAGE_EJECTED && state != USB_STORAGE_BUSY &&
        state != USB_STORAGE_MANUAL && state != USB_STORAGE_FAILED) return NULL;
    if (usb_keys_read(line + sizeof(USB_REPORT), &key, 1) != 1) return NULL;
    for (unsigned i = 0; i < count; ++i) {
        AsbUsbStorage *drive = drives[i];
        if (!usb_key_equal(key, drive->key)) continue;
        if (asb_usb_returning(drive->state) || asb_usb_state(drives, count, drive, 1) == USB_STORAGE_MANUAL ||
            (state != USB_STORAGE_EJECTED && state != USB_STORAGE_MANUAL && drive->state != USB_STORAGE_EJECTING)) break;
        drive->state = state;
        drive->deadline = 0;
        return drive;
    }
    return NULL;
}

enum { GIP_SET_STATE = 0x05, GIP_STOP = 0x01, GIP_OFF = 0x04, GIP_QUIESCE = 0x05, GIP_RESET = 0x07 };

uint32_t asb_usb_restart_gip(const AsbUsbConfig *config, AsbUsbGipPacket packet, void *context)
{
    uint8_t commands[][5] = {
        { GIP_SET_STATE, 0x20, 0x01, 0x01, 0x00 },
        { GIP_SET_STATE, 0x20, 0x02, 0x01, GIP_RESET }
    };
    for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        unsigned bytes = 0;
        uint32_t error = packet(context, config->gip_out, commands[i], sizeof(commands[i]), 1000, &bytes);
        if (error) return error;
        if (bytes != sizeof(commands[i])) return ASB_WRITE;
        uint64_t deadline = asb_usb_now_ms() + 500;
        for (;;) {
            uint8_t reply[64];
            unsigned remaining = asb_usb_remaining_ms(deadline);
            if (!remaining || packet(context, config->gip_in, reply, sizeof(reply), remaining, &bytes)) break;
            if (bytes >= 5 && reply[0] == 0x03 && reply[1] == 0x20) break;
        }
    }
    return 0;
}

int asb_usb_excluded(unsigned cls, unsigned subclass, unsigned protocol)
{
    return cls == 9 ||
           (cls == 2 && (subclass == 6 || subclass == 7 || (subclass >= 0x0c && subclass <= 0x0e))) ||
           (cls == 0xe0 && subclass == 1 && protocol == 3) ||
           (cls == 0xef && subclass == 4);
}

static int map_interfaces(AsbUsbConfig *config)
{
    const uint8_t *data = config->configuration;
    unsigned count = 0, pipe = 0;
    int interface = -1, gip = 0;
    config->gip_in = config->gip_out = 0;
    memset(config->interfaces, 0, sizeof(config->interfaces));
    memset(config->type, 0, sizeof(config->type));
    for (unsigned pos = 0; pos < config->length;) {
        const uint8_t *d = data + pos;
        if (config->length - pos < 2 || d[0] < 2 || d[0] > config->length - pos) return 0;
        if (d[1] == 4) {
            if (d[0] < 9 || asb_usb_excluded(d[5], d[6], d[7])) return 0;
            if (d[5] == 8) config->storage = 1;
            interface = config->alternate[d[2]] == d[3] ? d[2] : -1;
            if (interface >= 0) {
                if (config->interfaces[interface]) return 0;
                config->interfaces[interface] = 1;
                gip = asb_usb_gip_interface(d[2], d[4], d[5], d[6], d[7]);
                count++;
                pipe = 0;
            }
        } else if (d[1] == 5 && interface >= 0) {
            if (d[0] < 7 || !(d[2] & 15) || (d[2] & 0x70) || !(d[3] & 3)) return 0;
            unsigned ep = asb_usb_endpoint(d[2]);
            if (config->type[ep]) return 0;
            config->type[ep] = d[3] & 3;
            config->owner[ep] = (uint8_t)interface;
            config->pipe[ep] = (uint8_t)pipe++;
            if (gip && config->type[ep] == 3 && d[4] == 64 && d[5] == 0) {
                if (d[2] & 0x80) config->gip_in = d[2];
                else config->gip_out = d[2];
            }
        }
        pos += d[0];
    }
    if (!config->gip_in) config->gip_out = 0;
    return count == data[4];
}

int asb_usb_parse_config(AsbUsbConfig *config, const uint8_t *device, const uint8_t *data, unsigned length)
{
    memset(config, 0, sizeof(*config));
    if (!device || device[0] != 18 || device[1] != 1 || !device[17] ||
        asb_usb_excluded(device[4], device[5], device[6]) || !data ||
        length < 9 || data[0] < 9 || data[1] != 2 || length != (data[2] | (unsigned)data[3] << 8) ||
        !data[4] || !data[5]) return 0;
    memcpy(config->descriptor, device, sizeof(config->descriptor));
    config->descriptor[17] = 1;
    config->configuration = data;
    config->length = length;
    config->value = data[5];
    config->storage = device[4] == 8;
    return map_interfaces(config);
}

static int change_setting(AsbUsbConfig *config, unsigned index, unsigned value,
                          AsbUsbSelect select_interface, void *context)
{
    AsbUsbConfig updated = *config;
    updated.alternate[index] = (uint8_t)value;
    if (!map_interfaces(&updated) || !updated.interfaces[index] ||
        !select_interface(context, &updated, index)) return ASB_USB_STALL;
    *config = updated;
    return ASB_USB_COMPLETE;
}

int asb_usb_set_configuration(AsbUsbConfig *config, unsigned value, AsbUsbSelect select_interface, void *context)
{
    if (value && value != config->value) return ASB_USB_STALL;
    for (unsigned i = 0; i < ASB_USB_INTERFACES; ++i) {
        if (config->alternate[i] && change_setting(config, i, 0, select_interface, context) != ASB_USB_COMPLETE)
            return ASB_USB_STALL;
    }
    config->active = (uint8_t)value;
    return ASB_USB_COMPLETE;
}

int asb_usb_prepare_transfer(AsbUsbConfig *config, unsigned ep, AsbUsbSetup setup, uint8_t *data,
                             unsigned length, unsigned *actual, AsbUsbSelect select_interface, void *context)
{
    *actual = 0;
    if ((length && !data) || length > ASB_USB_MAX_TRANSFER) return ASB_USB_STALL;
    if (ep != 1) {
        if (ep >= ASB_USB_ENDPOINTS || !config->active || config->type[ep] < 2) return ASB_USB_STALL;
        if (config->gip_out && ep == asb_usb_endpoint(config->gip_out) && length == 5 &&
            data[0] == GIP_SET_STATE && data[1] == 0x20 && data[3] == 1 && (data[4] == GIP_OFF || data[4] == GIP_STOP))
            data[4] = GIP_QUIESCE;
        return ASB_USB_FORWARD;
    }
    unsigned recipient = setup.type & 31;
    uint8_t index = (uint8_t)setup.index;
    if (length != setup.length || (setup.type & 0x60) == 0x60 || recipient > 3) return ASB_USB_STALL;
    if (recipient == 1 && !config->interfaces[index]) return ASB_USB_STALL;
    if (recipient == 2 && ((index & 0x70) || ((index & 15) && !config->type[asb_usb_endpoint(index)])))
        return ASB_USB_STALL;
    if (setup.type & 0x60) return ASB_USB_FORWARD;
    switch ((setup.type << 8) | setup.request) {
    case 0x8006:
        if (setup.value == 0x100 || setup.value == 0x200) {
            int device = setup.value == 0x100;
            unsigned size = device ? 18 : config->length;
            *actual = setup.length < size ? setup.length : size;
            if (*actual) memcpy(data, device ? config->descriptor : config->configuration, *actual);
            return ASB_USB_COMPLETE;
        }
        if ((setup.value >> 8) == 2 || ((setup.value >> 8) == 7 && (setup.value & 255)))
            return ASB_USB_STALL;
        return ASB_USB_FORWARD;
    case 0x0005:
        return !setup.length && !setup.index && setup.value < 128 ? ASB_USB_COMPLETE : ASB_USB_STALL;
    case 0x0009:
        if (setup.index || setup.length) return ASB_USB_STALL;
        return asb_usb_set_configuration(config, setup.value, select_interface, context);
    case 0x8008:
    case 0x810a:
        if (setup.length != 1 || setup.value || (setup.request == 10 && (!config->active || setup.index > 255)))
            return ASB_USB_STALL;
        *data = setup.request == 8 ? config->active : config->alternate[index];
        *actual = 1;
        return ASB_USB_COMPLETE;
    case 0x010b:
        if (setup.value > 255 || setup.index > 255 || setup.length || !config->active) return ASB_USB_STALL;
        return change_setting(config, index, setup.value, select_interface, context);
    case 0x0201:
        if (setup.value || setup.index > 255 || setup.length || !(index & 15)) return ASB_USB_STALL;
        return ASB_USB_CLEAR_HALT;
    case 0x0001:
    case 0x0003:
        if (setup.value == 1 && !setup.length) return ASB_USB_COMPLETE;
        return ASB_USB_STALL;
    default:
        return ASB_USB_FORWARD;
    }
}

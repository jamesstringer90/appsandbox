#include <endian.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include "virtual-keyboard.h"

static struct wl_seat *seat;
static struct zwp_virtual_keyboard_manager_v1 *manager;

static void global(void *data, struct wl_registry *registry, uint32_t name,
                   const char *interface, uint32_t version)
{
    (void)data;
    (void)version;
    if (!seat && !strcmp(interface, wl_seat_interface.name))
        seat = wl_registry_bind(registry, name, &wl_seat_interface, 1);
    if (!strcmp(interface, zwp_virtual_keyboard_manager_v1_interface.name))
        manager = wl_registry_bind(registry, name, &zwp_virtual_keyboard_manager_v1_interface, 1);
}

static void removed(void *data, struct wl_registry *registry, uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static int type_scalar(struct zwp_virtual_keyboard_v1 *keyboard, uint32_t scalar)
{
    if (scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) return 0;
    char unicode[12], map[512];
    snprintf(unicode, sizeof(unicode), "U%04X", scalar);
    const char *symbol = scalar == '\n' || scalar == '\r' ? "Return" : scalar == '\t' ? "Tab" : unicode;
    int len = snprintf(map, sizeof(map),
        "xkb_keymap { xkb_keycodes { <ASB> = %d; };"
        " xkb_types { type \"ONE_LEVEL\" { modifiers = None; }; };"
        " xkb_compatibility {}; xkb_symbols { name[Group1]=\"AppSandbox\"; key <ASB> { repeat=no, [ %s ] }; }; };",
        KEY_UNKNOWN + 8, symbol);
    if (len < 0 || (size_t)len >= sizeof(map)) return 0;
    int fd = memfd_create("appsandbox-keymap", MFD_CLOEXEC);
    if (fd < 0) return 0;
    int ok = write(fd, map, len + 1) == len + 1;
    if (ok) zwp_virtual_keyboard_v1_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, len + 1);
    close(fd);
    if (!ok) return 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    uint32_t ms = now.tv_sec * 1000 + now.tv_nsec / 1000000;
    zwp_virtual_keyboard_v1_key(keyboard, ms, KEY_UNKNOWN, WL_KEYBOARD_KEY_STATE_PRESSED);
    zwp_virtual_keyboard_v1_key(keyboard, ms, KEY_UNKNOWN, WL_KEYBOARD_KEY_STATE_RELEASED);
    return 1;
}

int main(void)
{
    struct wl_display *display = wl_display_connect(NULL);
    if (!display) return 1;
    struct wl_registry *registry = wl_display_get_registry(display);
    static const struct wl_registry_listener listener = { global, removed };
    wl_registry_add_listener(registry, &listener, NULL);
    if (wl_display_roundtrip(display) < 0 || !seat || !manager) return 1;
    struct zwp_virtual_keyboard_v1 *keyboard[2];
    for (int i = 0; i < 2; i++) {
        keyboard[i] = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(manager, seat);
        if (!keyboard[i]) return 1;
    }
    int current = 0;
    uint32_t value;
    while (fread(&value, sizeof(value), 1, stdin) == 1) {
        if (value) {
            current ^= 1;
            if (!type_scalar(keyboard[current], le32toh(value))) return 1;
        }
        if (wl_display_roundtrip(display) < 0 || putchar(1) == EOF || fflush(stdout)) return 1;
    }
    for (int i = 0; i < 2; i++) zwp_virtual_keyboard_v1_destroy(keyboard[i]);
    wl_display_flush(display);
    wl_display_disconnect(display);
    return 0;
}

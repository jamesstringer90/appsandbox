# App Sandbox Linux guest daemons — builds the in-VM binaries that match
# the wire protocol the Windows host stack expects. See
# docs/linux-idd-implementation-plan.md for architecture.

CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra -pthread -D_GNU_SOURCE
LDFLAGS ?=
TRANSPORT_SRC = $(CAPTURE_DIR)/asb_transport.c
TRANSPORT_HEADERS = $(CAPTURE_DIR)/asb_transport.h $(CAPTURE_DIR)/asb_shm_layout.h $(CAPTURE_DIR)/asb_atomics.h
CAPTURE_DIR := $(if $(wildcard ../../transport/asb_capture_socket.c),../../transport,transport)

PREFIX        ?= /usr/local
DESTDIR       ?=
BINDIR        := $(PREFIX)/bin
SYSTEMDDIR    := /etc/systemd/system
USERUNITDIR   := /etc/systemd/user
POINTER_EXT   := appsandbox-pointer@appsandbox
EXTENSIONDIR  := /usr/share/gnome-shell/extensions/$(POINTER_EXT)

# Daemons get added here as each phase lands.
BINS := appsandbox-agent appsandbox-display appsandbox-input appsandbox-audio appsandbox-clipboard

SYSTEM_UNITS := systemd/appsandbox-agent.service \
                systemd/appsandbox-display.service \
                systemd/appsandbox-input.service \
                systemd/appsandbox-audio.service
# No clipboard systemd unit — the agent owns the clipboard helper's
# lifecycle (spawn_clipboard_helper in appsandbox-agent.c). Same
# pattern as the Windows agent which spawns clipboard.exe /
# clipboard-reader.exe.
USER_UNITS   :=

WAYLAND_XML := /usr/share/wayland-protocols/staging/ext-data-control/ext-data-control-v1.xml
ifneq ($(shell pkg-config --exists wayland-client && command -v wayland-scanner),)
ifneq ($(wildcard $(WAYLAND_XML)),)
WAYLAND_SRC := ext-data-control.c
WAYLAND_FLAGS := -DASB_WAYLAND -lwayland-client -lsystemd
endif
ifneq ($(wildcard ../omarchy/setup/wayland-text.c),)
BINS += appsandbox-wayland-text
endif
endif

all: $(BINS)

appsandbox-agent: appsandbox-agent.c session-socket.h $(CAPTURE_DIR)/asb_usb_storage.h $(wildcard protocol.h ../../../src/core/protocol.h) $(TRANSPORT_HEADERS) $(TRANSPORT_SRC) $(CAPTURE_DIR)/asb_files.c $(CAPTURE_DIR)/asb_files.h $(CAPTURE_DIR)/asb_files_posix.c $(CAPTURE_DIR)/asb_files_posix.h $(CAPTURE_DIR)/asb_socket_io.h $(CAPTURE_DIR)/asb_automation.h
	$(CC) $(CFLAGS) -I$(CAPTURE_DIR) -I../../../src/core -o $@ appsandbox-agent.c $(CAPTURE_DIR)/asb_files.c $(CAPTURE_DIR)/asb_files_posix.c $(TRANSPORT_SRC) $(LDFLAGS) -lsystemd

# Display daemon needs libdrm for drmModeGetFB2 + drmPrimeHandleToFD.
appsandbox-display: appsandbox-display.c $(TRANSPORT_HEADERS) $(TRANSPORT_SRC) display-gpu.c display-gpu.h $(CAPTURE_DIR)/asb_capture_socket.c $(CAPTURE_DIR)/asb_capture_socket.h $(CAPTURE_DIR)/asb_capture_service.c $(CAPTURE_DIR)/asb_capture_service.h $(CAPTURE_DIR)/asb_automation.h $(wildcard protocol.h ../../../src/core/protocol.h) \
                    $(wildcard ../asb_drm/asb_drm_uapi.h ../asb_drm-src/asb_drm_uapi.h) \
                    $(wildcard ../dxgkrnl/.source/src/include/uapi/misc/d3dkmthk.h ../dxgkrnl-src/include/uapi/misc/d3dkmthk.h)
	$(CC) $(CFLAGS) $(shell pkg-config --cflags libdrm DirectX-Headers) \
	       -I$(CAPTURE_DIR) -I../../../src/core -I../asb_drm -I../dxgkrnl/.source/src/include/uapi/misc \
	       -I../asb_drm-src -I../dxgkrnl-src/include/uapi/misc \
	       -o $@ appsandbox-display.c display-gpu.c $(CAPTURE_DIR)/asb_capture_socket.c $(CAPTURE_DIR)/asb_capture_service.c \
	       $(TRANSPORT_SRC) $(LDFLAGS) $(shell pkg-config --libs libdrm) -ldl -lsystemd -lm

appsandbox-input: appsandbox-input.c session-socket.h $(CAPTURE_DIR)/asb_socket_io.h $(CAPTURE_DIR)/asb_gamepad_worker.h $(TRANSPORT_HEADERS) $(TRANSPORT_SRC) $(wildcard protocol.h ../../../src/core/protocol.h)
	$(CC) $(CFLAGS) -I$(CAPTURE_DIR) -I../../../src/core -o $@ $< $(TRANSPORT_SRC) $(LDFLAGS) -lsystemd

# Audio daemon uses libasound to talk to the kernel snd-aloop driver.
appsandbox-audio: appsandbox-audio.c $(TRANSPORT_HEADERS) $(TRANSPORT_SRC) $(CAPTURE_DIR)/asb_audio.h $(CAPTURE_DIR)/asb_microphone.c
	$(CC) $(CFLAGS) -I$(CAPTURE_DIR) -o $@ $< $(TRANSPORT_SRC) $(CAPTURE_DIR)/asb_microphone.c $(LDFLAGS) -lasound

ifneq ($(WAYLAND_SRC),)
ext-data-control.c: $(WAYLAND_XML)
	wayland-scanner private-code $< $@
ext-data-control.h: $(WAYLAND_XML)
	wayland-scanner client-header $< $@
appsandbox-clipboard: ext-data-control.h $(WAYLAND_SRC)
endif

virtual-keyboard.c: ../omarchy/setup/virtual-keyboard.xml
	wayland-scanner private-code $< $@
virtual-keyboard.h: ../omarchy/setup/virtual-keyboard.xml
	wayland-scanner client-header $< $@
appsandbox-wayland-text: ../omarchy/setup/wayland-text.c virtual-keyboard.h virtual-keyboard.c
	$(CC) $(CFLAGS) -I. -o $@ $< virtual-keyboard.c $(LDFLAGS) -lwayland-client

# Clipboard daemon: XCB (with XFIXES) for X11 selection ownership,
# libc iconv for text format conversion. libpng would be added when
# we wire the DIB ↔ PNG path; today CF_DIB → image/bmp is header-munge.
appsandbox-clipboard: appsandbox-clipboard.c $(TRANSPORT_HEADERS) $(TRANSPORT_SRC) $(CAPTURE_DIR)/asb_clipboard_temp.c $(CAPTURE_DIR)/asb_clipboard_temp.h
	$(CC) $(CFLAGS) -I$(CAPTURE_DIR) -o $@ appsandbox-clipboard.c $(CAPTURE_DIR)/asb_clipboard_temp.c $(TRANSPORT_SRC) $(WAYLAND_SRC) $(LDFLAGS) -lxcb -lxcb-xfixes $(WAYLAND_FLAGS)

install-pointer:
	install -d $(DESTDIR)$(EXTENSIONDIR)
	install -m 0644 gnome/$(POINTER_EXT)/metadata.json gnome/$(POINTER_EXT)/extension.js $(DESTDIR)$(EXTENSIONDIR)/

install: $(BINS) $(if $(wildcard gnome/$(POINTER_EXT)),install-pointer)
	install -d $(DESTDIR)$(BINDIR)
	install -m 0755 $(BINS) $(DESTDIR)$(BINDIR)/
	install -d $(DESTDIR)$(SYSTEMDDIR)
	for u in $(SYSTEM_UNITS); do \
	    install -m 0644 $$u $(DESTDIR)$(SYSTEMDDIR)/; \
	done
	@if [ -n "$(USER_UNITS)" ]; then \
	    install -d $(DESTDIR)$(USERUNITDIR); \
	    for u in $(USER_UNITS); do \
	        install -m 0644 $$u $(DESTDIR)$(USERUNITDIR)/; \
	    done; \
	fi

# Convenience: install + enable all units in one shot. Requires root.
enable: install
	systemctl daemon-reload
	systemctl enable --now appsandbox-agent.service
	systemctl enable --now appsandbox-display.service
	systemctl enable --now appsandbox-input.service

disable:
	-systemctl disable --now appsandbox-input.service
	-systemctl disable --now appsandbox-display.service
	-systemctl disable --now appsandbox-agent.service

clean:
	rm -f $(BINS) ext-data-control.h ext-data-control.c virtual-keyboard.h virtual-keyboard.c

.PHONY: all install install-pointer enable disable clean

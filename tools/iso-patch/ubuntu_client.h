#ifndef ASB_UBUNTU_CLIENT_H
#define ASB_UBUNTU_CLIENT_H

#define UBUNTU_AGENT_BUILD_PACKAGES(X) \
    X("build-essential") X("libxcb1-dev") X("libxcb-xfixes0-dev") X("libasound2-dev") \
    X("libdrm-dev") X("libsystemd-dev") X("pkg-config") X("directx-headers-dev")

#define UBUNTU_CLIENT_SOURCES(X) \
    X("tools/linux/agent/Makefile", "agent-src/Makefile") \
    X("tools/linux/agent/appsandbox-agent.c", "agent-src/appsandbox-agent.c") \
    X("tools/linux/agent/appsandbox-clipboard.c", "agent-src/appsandbox-clipboard.c") \
    X("tools/linux/agent/appsandbox-audio.c", "agent-src/appsandbox-audio.c") \
    X("tools/linux/agent/appsandbox-display.c", "agent-src/appsandbox-display.c") \
    X("tools/linux/agent/appsandbox-input.c", "agent-src/appsandbox-input.c") \
    X("src/core/protocol.h", "agent-src/protocol.h")

#define UBUNTU_CLIENT_SESSION_FILES(X) \
    X("tools/linux/agent/session-socket.h", "agent-src/session-socket.h")

#define UBUNTU_CLIENT_OMARCHY_FILES(X) \
    X("tools/linux/omarchy/appsandbox-init", "omarchy/appsandbox-init") \
    X("tools/linux/omarchy/hooks/appsandbox", "omarchy/hooks/appsandbox") \
    X("tools/linux/omarchy/setup/firstboot", "omarchy/setup/firstboot") \
    X("tools/linux/omarchy/setup/hyprland-session", "omarchy/setup/hyprland-session") \
    X("tools/linux/omarchy/setup/appsandbox-session.service", "omarchy/setup/appsandbox-session.service") \
    X("tools/linux/omarchy/setup/wayland-text.c", "omarchy/setup/wayland-text.c") \
    X("tools/linux/omarchy/setup/virtual-keyboard.xml", "omarchy/setup/virtual-keyboard.xml")

#define UBUNTU_CLIENT_GAMEPAD_FILES(X) \
    X("tools/transport/asb_gamepad_worker.h", "agent-src/transport/asb_gamepad_worker.h")

#define UBUNTU_CLIENT_USB_FILES(X) \
    X("tools/transport/asb_usb_storage.h", "agent-src/transport/asb_usb_storage.h")

#define UBUNTU_CLIENT_DISPLAY_GPU_FILES(X) \
    X("tools/linux/agent/display-gpu.c", "agent-src/display-gpu.c") \
    X("tools/linux/agent/display-gpu.h", "agent-src/display-gpu.h")

#define UBUNTU_CLIENT_CAPTURE_FILES(X) \
    X("tools/transport/asb_capture_socket.c", "agent-src/transport/asb_capture_socket.c") \
    X("tools/transport/asb_capture_socket.h", "agent-src/transport/asb_capture_socket.h") \
    X("tools/transport/asb_capture_service.c", "agent-src/transport/asb_capture_service.c") \
    X("tools/transport/asb_capture_service.h", "agent-src/transport/asb_capture_service.h") \
    X("tools/transport/asb_automation.h", "agent-src/transport/asb_automation.h")

#define UBUNTU_CLIENT_CLIPBOARD_FILES(X) \
    X("tools/transport/asb_clipboard_temp.c", "agent-src/transport/asb_clipboard_temp.c") \
    X("tools/transport/asb_clipboard_temp.h", "agent-src/transport/asb_clipboard_temp.h")

#define UBUNTU_CLIENT_MICROPHONE_FILES(X) \
    X("tools/transport/asb_audio.h", "agent-src/transport/asb_audio.h") \
    X("tools/transport/asb_microphone.c", "agent-src/transport/asb_microphone.c")

#define UBUNTU_CLIENT_IVSHMEM_FILES(X) \
    X("tools/transport/asb_transport.c", "agent-src/transport/asb_transport.c") \
    X("tools/transport/asb_transport.h", "agent-src/transport/asb_transport.h") \
    X("tools/transport/asb_shm_layout.h", "agent-src/transport/asb_shm_layout.h") \
    X("tools/transport/asb_atomics.h", "agent-src/transport/asb_atomics.h")

#define UBUNTU_CLIENT_TRANSFER_FILES(X) \
    X("tools/transport/asb_files.c", "agent-src/transport/asb_files.c") \
    X("tools/transport/asb_files.h", "agent-src/transport/asb_files.h") \
    X("tools/transport/asb_files_posix.c", "agent-src/transport/asb_files_posix.c") \
    X("tools/transport/asb_files_posix.h", "agent-src/transport/asb_files_posix.h") \
    X("tools/transport/asb_socket_io.h", "agent-src/transport/asb_socket_io.h")

#define UBUNTU_CLIENT_GNOME_FILES(X) \
    X("tools/linux/wsl-mesa/org.gnome.Shell-no-gpu.conf", "org.gnome.Shell-no-gpu.conf")

#define UBUNTU_CLIENT_POINTER_FILES(X) \
    X("tools/linux/agent/gnome/appsandbox-pointer@appsandbox/metadata.json", "agent-src/gnome/appsandbox-pointer@appsandbox/metadata.json") \
    X("tools/linux/agent/gnome/appsandbox-pointer@appsandbox/extension.js", "agent-src/gnome/appsandbox-pointer@appsandbox/extension.js")

#define UBUNTU_CLIENT_UNITS(X) \
    X("tools/linux/agent/systemd/appsandbox-agent.service", "systemd/appsandbox-agent.service") \
    X("tools/linux/agent/systemd/appsandbox-audio.service", "systemd/appsandbox-audio.service") \
    X("tools/linux/agent/systemd/appsandbox-display.service", "systemd/appsandbox-display.service") \
    X("tools/linux/agent/systemd/appsandbox-input.service", "systemd/appsandbox-input.service") \
    X("tools/linux/agent/systemd/appsandbox-clipboard.service", "systemd/appsandbox-clipboard.service") \
    X("tools/linux/agent/modules-load.d-snd-aloop.conf", "systemd/modules-load.d-snd-aloop.conf")

#define UBUNTU_CLIENT_CONFIG_FILES(X) \
    X("tools/linux/asb_drm/systemd-asb-evict-simpledrm.service", "systemd/asb-evict-simpledrm.service") \
    X("tools/linux/asb_drm/modules-load.d-asb_drm.conf", "systemd/modules-load.d-asb_drm.conf") \
    X("tools/linux/asb_drm/modprobe.d-asb_drm.conf", "modprobe.d-asb_drm.conf") \
    X("tools/linux/wsl-mesa/50-appsandbox-gpu", "50-appsandbox-gpu") \
    X("tools/linux/wsl-mesa/appsandbox-gpu", "appsandbox-gpu")

#endif

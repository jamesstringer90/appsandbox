/*
 * asb_core_mac.h -- macOS orchestrator public API.
 *
 * Mirrors asb_core.h on Windows: owns the in-memory VM array, INI-style
 * persistence (vms.cfg), lifecycle (create/start/stop/delete), and config
 * editing. ui.m calls these functions directly.
 */

#ifndef ASB_CORE_MAC_H
#define ASB_CORE_MAC_H

#import <Foundation/Foundation.h>
#include "asb_vm_id.h"
#include "asb_template_id.h"

@class VzVm, VzDisplayWindow, VmAgentMac, VmSshProxyMac, AsbUsbPort;

#define ASB_MAX_VMS 32
#define ASB_MAC_METAL_GPU_ID @"appsandbox-metal"
#define ASB_MAC_METAL_GPU_NAME @"App Sandbox Metal GPU"

typedef struct {
    AsbVmId unique_id;
    char    name[256];
    char    os_type[32];
    char    disk_directory[1024];  /* Optional disk parent; metadata stays in Application Support. */
    char    admin_user[64];
    char    keyboard_source[256];
    char    admin_pass[512];       /* UTF-8 storage for up to 127 Windows UTF-16 units. */
    int     ram_mb;
    int     hdd_gb;
    int     cpu_cores;
    int     windows_storage_controller;
    BOOL    windows_gpu_pv;
    int     gpu_memory_mb;
    int     gpu_mode;
    int     network_mode;
    char    mac_address[18];
    BOOL    test_mode;             /* Windows guest: Secure Boot off + test-signing on. Set at create,
                                      persisted, read at start. Our guest drivers are test-signed, so a
                                      Windows-on-Mac VM normally needs this — but it is NOT forced. */
    BOOL    is_template;
    BOOL    template_ready;
    BOOL    template_cancelled;
    AsbVmId template_source;
    BOOL    running;
    BOOL    starting;
    uint64_t run_id;
    BOOL    shutting_down;
    BOOL    display_suppressed;
    BOOL    install_complete;
    BOOL    mac_provisioning_pending;
    BOOL    mac_hal_audio;

    BOOL    disk_built;            /* disk is built + bootable — gates start (asb_mac_vm_start). Set at
                                      build/stage end for BOTH OSes, distinct from install_complete so a
                                      Windows VM can boot while its first boot is still "installing". */
    BOOL    agent_online;
    uint32_t agent_version;
    BOOL    disk_resize_supported;
    BOOL    legacy_state_pending;
    BOOL    state_save_pending;
    BOOL    state_migrating;
    BOOL    idd_ready;              /* Windows guest: VDD driver up (from the agent's idd_status);
                                       gates display_ready. macOS guests leave this NO. */
    uint64_t agent_last_heartbeat_ms;
    BOOL    ssh_enabled;            /* user-configured at create time */
    int     ssh_port;               /* host loopback port, 0 = unassigned */
    int     ssh_state;              /* 0=off 1=installing 2=ready 3=failed
                                       (reported as 4 when ready && ssh_key_deployed) */
    BOOL    ssh_deploy_key;         /* TRUE = deploy the AppSandbox public key to the guest */
    BOOL    ssh_key_deployed;       /* TRUE once the guest agent has written authorized_keys
                                       (volatile: reset on stop -- re-deployed each boot) */
    char    ssh_pubkey[512];        /* AppSandbox public-key line to deploy (ed25519) */
    int     install_progress;
    char    install_status[128];
    int     download_kbps;
    int     download_eta;
    VzVm            *__unsafe_unretained vz_handle;
    VzDisplayWindow *__unsafe_unretained display;
    VmAgentMac      *__unsafe_unretained agent;
    VmSshProxyMac   *__unsafe_unretained ssh_proxy;
    BOOL    resizing_disk;
} AsbVmMac;

void asb_mac_init(void);
void asb_mac_cleanup(void);

int          asb_mac_vm_count(void);
AsbVmMac    *asb_mac_vm_get(int index);
AsbVmMac    *asb_mac_vm_find(const char *name);
AsbVmMac    *asb_mac_vm_find_by_id(AsbVmId vm_id);
AsbUsbPort  *asb_mac_vm_usb(AsbVmId vm_id);
BOOL         asb_mac_usb_storage(AsbVmId vm_id);
BOOL asb_mac_vm_is_building(const AsbVmMac *vm);
BOOL asb_mac_vm_display_ready(const AsbVmMac *vm);
const char *asb_mac_vm_state(const AsbVmMac *vm);
NSDictionary *asb_mac_vm_snapshot(const AsbVmMac *vm);
NSDictionary *asb_mac_template_snapshot(const AsbVmMac *vm);
NSArray<NSDictionary *> *asb_mac_templates(NSMutableArray *building);

NSString *asb_mac_validate_username(NSString *os_type, id username, NSString *vm_name);

NSString *asb_mac_validate_password(NSString *os_type, id password);
NSString *asb_mac_validate_ram(NSString *os, int ram_mb);
NSArray<NSDictionary *> *asb_mac_gpu_choices(void);
NSString *asb_mac_validate_gpu_selection(NSString *os, int mode, NSString *gpu_id,
                                          int memory_mb, int ram_mb, BOOL is_template);
NSString *asb_mac_validate_gpu_memory_edit(const AsbVmMac *vm, int memory_mb);

int  asb_mac_vm_create(const char *name, const char *os_type,
                        int ram_mb, int hdd_gb, int cpu_cores,
                        int gpu_mode, const char *gpu_id, int gpu_memory_mb, int network_mode,
                        const char *image_path,
                        const char *disk_directory,
                        const char *admin_user,
                        const char *admin_pass,
                        BOOL ssh_enabled,
                        BOOL ssh_deploy_key,
                        BOOL test_mode,
                        BOOL is_template,
                        AsbTemplateId template_id,
                        const char *template_name);
int  asb_mac_vm_start(AsbVmId vm_id);
int  asb_mac_vm_stop(AsbVmId vm_id, int force);
int  asb_mac_vm_delete(AsbVmId vm_id);
int asb_mac_template_delete(AsbTemplateId template_id);
int  asb_mac_vm_edit(AsbVmId vm_id, const char *field, const char *value);
int  asb_mac_vm_set_gpu(AsbVmId vm_id, int mode, NSString *gpu_id, int memory_mb);
void asb_mac_vm_set_disk_size(AsbVmId vm_id, const char *value, void (^completion)(int result, NSString *error));

int asb_mac_get_api_port(void);

/* Send a mute/unmute command to the VM's guest agent. Called from the
 * display window's open/close hooks so the guest stops/starts driving
 * audio when nobody is watching. No-op if the agent isn't online. */
void asb_mac_vm_set_audio_muted(AsbVmId vm_id, BOOL muted);

/* Toggle per-VM clipboard syncing. The display window flips this on
 * becomeKey / resignKey so host clipboard data is only shared with the
 * guest while the user is actually using the VM — avoids background
 * leakage when the user is working in other apps on the host. */
void asb_mac_vm_set_clipboard_sync(AsbVmId vm_id, BOOL enabled);
BOOL asb_mac_vm_clipboard_sharing_enabled(AsbVmId vm_id);
BOOL asb_mac_vm_set_clipboard_sharing_enabled(AsbVmId vm_id, BOOL enabled);
int asb_mac_vm_display_monitor_state(AsbVmId vm_id);
int asb_mac_vm_set_display_monitor_enabled(AsbVmId vm_id, BOOL enabled);
int asb_mac_vm_display_hdr_state(AsbVmId vm_id);
int asb_mac_vm_set_display_hdr_enabled(AsbVmId vm_id, BOOL enabled);
BOOL asb_mac_vm_sas_supported(AsbVmId vm_id);
int asb_mac_vm_send_sas(AsbVmId vm_id);

/* Headless mode -- call BEFORE asb_mac_init / any VM start. Gates the parts of
 * the core that need a GUI login session:
 *   - the per-VM NSWindow + VZVirtualMachineView created on the Running
 *     transition (the one window-server dependency in the VM path);
 *   - the clipboard channel (NSPasteboard is per-Aqua-session, and the host
 *     poll/serve machinery must not run in a daemon);
 *   - the VM's audio devices (host microphone capture would hang on a TCC
 *     prompt no daemon can show, and output would play on the host speakers).
 * Display/clipboard teardown paths are nil-guarded no-ops. Mirrors Windows,
 * where the display/clipboard layers live in the GUI app and simply never
 * activate under --headless. */
void asb_mac_set_headless(BOOL headless);

/* ---- Display window (opened on demand by the headless daemon) ----
 * In the GUI the per-VM display NSWindow is created automatically on the Running
 * transition; under --headless it is created only on an explicit request, after
 * two gates. All three run ON THE MAIN QUEUE (the caller marshals) -- the window
 * and the in-process VZVirtualMachine both live there. */

/* A-gate: is there a console (on-console) Aqua login session this process can
 * show a window in? FALSE over SSH / in a launchd service session, where the
 * daemon must refuse to open a display rather than spawn an invisible window. */
BOOL asb_mac_have_gui_session(void);

/* Open (or focus, if already open) the VM's display window. Returns BACKEND_OK,
 * or: BACKEND_ERR_NO_DISPLAY (no GUI session), BACKEND_ERR_NOT_FOUND,
 * BACKEND_ERR_NOT_RUNNING, BACKEND_ERR_NOT_READY (agent not online yet). macOS
 * binds the in-process framebuffer directly (no frame channel / display driver),
 * so readiness is simply running && agent_online -- nothing to probe. */
int  asb_mac_open_display(AsbVmId vm_id);
@class NSWindow;
void asb_mac_set_grid_host(NSWindow *host);
void asb_mac_place_display(AsbVmId vm_id, NSRect frame);

/* Close the VM's display window if open (no-op otherwise). */
void asb_mac_close_display(AsbVmId vm_id);
BOOL asb_mac_display_fullscreen(AsbVmId vm_id);
BOOL asb_mac_set_display_fullscreen(AsbVmId vm_id, BOOL enabled);
void asb_mac_display_did_close(AsbVmId vm_id, id controller);

/* Path of the AppSandbox SSH private key (~/Library/Application Support/
 * AppSandbox/ssh/id_appsandbox); pair .pub is deployed into guests created
 * with ssh_deploy_key. Returns the path whether or not the key exists yet. */
NSString *asb_mac_ssh_key_path(void);

#endif

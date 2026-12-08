#ifndef VM_GAMEPAD_H
#define VM_GAMEPAD_H

#include <windows.h>
#include "hcs_vm.h"

/*
 * Host-side gamepad passthrough for AppSandbox VMs.
 *
 * Polls physical XInput controllers on the host and streams their state to
 * the guest over the AppSandbox gamepad service (ASB_CH_GAMEPAD, port 10,
 * see tools/transport/asb_transport.h). The in-guest agent
 * (appsandbox-gamepad.exe) applies the state to a virtual Xbox 360
 * controller (ViGEmBus), so games inside the VM see a real XInput gamepad.
 *
 * HCS provides no USB passthrough (same layer as WSL2/Windows Sandbox), so
 * this is a paravirtual channel -- the same architecture Sunshine uses for
 * its ViGEmBus gamepad backend, adapted to the VM boundary.
 *
 * Lifecycle mirrors vm_agent: call vm_gamepad_start() after the VM boots
 * and vm_gamepad_stop() when it stops. The pump thread re-resolves the VM
 * by stable id each tick (survives g_vms[] compaction) and exits on its own
 * when the VM is no longer running. Template VMs are skipped, as are
 * non-Windows guests (the gamepad agent is a Windows exe, so Linux guests
 * have no listener on the channel).
 */
void vm_gamepad_start(VmInstance *instance);
void vm_gamepad_stop(VmInstance *instance);

#endif /* VM_GAMEPAD_H */
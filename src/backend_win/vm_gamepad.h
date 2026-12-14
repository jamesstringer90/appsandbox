#pragma once
#include "headless_vm.h"

typedef struct VmGamepads VmGamepads;
VmGamepads *vm_gamepads_open(void);
BOOL vm_gamepads_poll(VmGamepads *pads,AsbInputSession *input,const AsbInputStatus *status,BOOL focused);
void vm_gamepads_close(VmGamepads *pads,AsbInputSession *input);

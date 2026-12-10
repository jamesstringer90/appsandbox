#pragma once

#include <mach/mach.h>
#include <stdint.h>

#define ASB_GPU_RENDEZVOUS_SLOT_ENV "ASB_GPU_RENDEZVOUS_SLOT"
#define ASB_GPU_RENDEZVOUS_VERSION_ARG "--asb-gpu-rendezvous-version"
#define ASB_GPU_RENDEZVOUS_VERSION_TEXT "1\n"
#define ASB_GPU_RENDEZVOUS_QEMU 0x41534251
#define ASB_GPU_RENDEZVOUS_WORKER 0x41534257
#define ASB_GPU_RENDEZVOUS_REPLY 0x41534252
#define ASB_GPU_MACH_EXTERNAL_HEAP 0x41534248

typedef struct AsbGpuMachPortMessage {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t port;
} AsbGpuMachPortMessage;

typedef struct AsbGpuMachExternalHeapMessage {
    AsbGpuMachPortMessage port;
    uint64_t epoch, client, sequence, bytes;
} AsbGpuMachExternalHeapMessage;

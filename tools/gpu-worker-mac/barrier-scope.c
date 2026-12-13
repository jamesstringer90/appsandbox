#include "barrier-scope.h"

static const uint32_t scopes[4][32] = {
    { [3]=0x10417, [6]=0x405, [7]=0x402, [10]=0x12008, [11]=0x2008 },
    { [2]=0x11002, [3]=0x10407, [4]=0x11002, [5]=0x1002, [6]=0x405, [7]=0x402,
      [10]=0x12008, [11]=0x2008, [12]=0x1300a, [13]=0x300a, [24]=0x402 },
    { [0]=0x307, [1]=0x111, [3]=0x10417, [6]=0x415, [7]=0x402, [8]=0x10401,
      [9]=0x805, [10]=0x12008, [11]=0x2008 },
    { [3]=0x10417 }
};

uint32_t asb_barrier_scope_from_state(uint8_t resource_type, uint32_t states)
{
    static const uint32_t supported_states[] = {0xcc8, 0x01003cfc, 0xfcb, 0x8};
    if (!states) return 0x1ff1f;
    if (resource_type >= sizeof(supported_states) / sizeof(supported_states[0])) return 0;
    states &= supported_states[resource_type];
    uint32_t scope = 0;
    for (; states; states &= states - 1)
        scope |= scopes[resource_type][__builtin_ctz(states)];
    return scope & 0xffffffu;
}

uint8_t asb_barrier_stages_from_sync(uint8_t resource_type, uint32_t sync)
{
    if (sync & 0x80000000u) return 0;
    uint8_t stages = 0;
    if (sync & 0x0001u) stages |= 0x1f;
    if (sync & 0x0002u) stages |= 0x03;
    if (sync & 0x0008u) stages |= 0x01;
    if (sync & 0x0010u) stages |= 0x02;
    if (sync & 0x0080u) stages |= 0x04;
    if (sync & 0x0200u) stages |= 0x08;
    if (sync & 0x9000u) stages |= 0x07;
    if (sync & 0x2000u) stages |= 0x05;
    if (!(resource_type & 0xfdu)) {
        if (sync & 0x0004u) stages |= 0x01;
        if (sync & 0x0800u) stages |= 0x05;
    }
    if (resource_type < 2) {
        if (sync & 0x0060u) stages |= 0x02;
        if (sync & 0x0400u) stages |= 0x0a;
    }
    if (!resource_type || resource_type == 3) {
        if (sync & 0x0100u) stages |= 0x14;
        if (sync & 0x1804000u) stages |= 0x10;
    }
    return stages;
}

uint16_t asb_barrier_semantic_from_access(uint32_t in)
{
    uint32_t x = 0;
    if (in & 0x00003u) x |= 0x008u;
    if (in & 0x00004u) x |= 0x010u;
    if (in & 0x00008u) x |= 0x002u;
    if (in & 0x00090u) x |= 0x001u;
    if (in & 0x00060u) x |= 0x004u;
    if (in & 0x00100u) x |= 0x100u;
    if (in & 0x00200u) x |= 0x080u;
    if (in & 0x00c00u) x |= 0x020u;
    if (in & 0x01000u) x |= 0x040u;
    if (in & 0x02000u) x |= 0x041u;
    if (in & 0x0c000u) x |= 0x401u;
    if (in & 0x10000u) x |= 0x200u;
    return (uint16_t)(x ? x : 0x800u);
}

#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t asb_barrier_scope_from_state(uint8_t resource_type, uint32_t states);
uint8_t asb_barrier_stages_from_sync(uint8_t resource_type, uint32_t sync);
uint16_t asb_barrier_semantic_from_access(uint32_t access);

#ifdef __cplusplus
}
#endif

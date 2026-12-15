#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
[[noreturn]] void asb_gpu_abort(void);
#else
_Noreturn void asb_gpu_abort(void);
#endif

void asb_gpu_error(const char *message);
uint64_t asb_gpu_thread_id(void);
uint32_t asb_resolve_mode_to_metal(uint32_t mode);

#ifdef __cplusplus
}
#endif

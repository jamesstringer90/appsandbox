#include "native-diagnostics.h"
#include <dispatch/dispatch.h>

static dispatch_once_t resolve_once;

static void report_unsupported(void *context)
{
    (void)context;
    asb_gpu_error("Unsupported resolve mode");
}

uint32_t asb_resolve_mode_to_metal(uint32_t mode)
{
    static const uint32_t shader_modes[]={1,2,0};
    const uint32_t index=mode-1;
    if(index<3)return shader_modes[index];
    dispatch_once_f(&resolve_once,NULL,report_unsupported);
    return 0;
}

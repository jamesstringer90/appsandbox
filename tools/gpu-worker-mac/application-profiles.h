#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ASBApplicationProfile {
    const char *name;
    uint64_t length;
    uint64_t properties[6];
} ASBApplicationProfile;

extern const ASBApplicationProfile asb_default_application_profile;
const ASBApplicationProfile *asb_application_profile(const char *name,size_t size);

static inline uint8_t asb_application_profile_byte(const ASBApplicationProfile *profile,unsigned offset)
{
    return (uint8_t)(profile->properties[(offset-16)/8]>>(((offset-16)%8)*8));
}

#ifdef __cplusplus
}
#endif

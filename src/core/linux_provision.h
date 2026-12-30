#ifndef ASB_LINUX_PROVISION_H
#define ASB_LINUX_PROVISION_H

#include <stddef.h>
#include <stdint.h>

int asb_linux_password_hash(const char *utf8, size_t length, char *out, size_t capacity);
const wchar_t *asb_linux_validate_username(const wchar_t *username, size_t length, int omarchy);

void asb_linux_locale_from_tag(const char *tag, char *out, size_t capacity);
const char *asb_linux_xkb_layout(uint32_t klid, const char **variant);

#ifdef _WIN32
typedef wchar_t AsbLinuxHostPath;
#else
typedef char AsbLinuxHostPath;
#endif

typedef struct {
    const char *user, *password_hash, *hostname, *timezone;
    const char *locale, *keyboard, *keyboard_variant, *input_method;
    int ssh_enabled;
} AsbLinuxProvisioning;

int asb_linux_write_manifest(const AsbLinuxHostPath *directory, const AsbLinuxHostPath *manifest,
                             const AsbLinuxProvisioning *settings);

#endif

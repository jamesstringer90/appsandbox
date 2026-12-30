#ifndef GL_VK_PROVISION_H
#define GL_VK_PROVISION_H

#include <windows.h>

BOOL gpu_prefers_system_opengl(void);
BOOL gpu_graphics_driver_ready(void);
BOOL gpu_replace_file(const wchar_t *source, const wchar_t *target);
BOOL gpu_verify_signed_file(const wchar_t *path, HANDLE input);
BOOL gl_vk_provision_runtime(const wchar_t *dir, const wchar_t *native_dir,
                             const wchar_t *sys, BOOL *native_runtime);
BOOL nvidia_runtime_provision(const wchar_t *native_dir, void (*log)(const char *, ...));
BOOL nvidia_shim_repair_filter(const wchar_t *dir, const char *names, char *filter, size_t capacity);
BOOL nvidia_shim_commit_copy(const wchar_t *source, const wchar_t *target);
BOOL nvidia_opencl_copy_target(const wchar_t *path, wchar_t target[MAX_PATH]);
BOOL nvidia_opencl_commit_copy(const wchar_t *source, const wchar_t *target);

#endif

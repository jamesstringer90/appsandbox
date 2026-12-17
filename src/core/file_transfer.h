#pragma once
#include "../../tools/transport/asb_files.h"
#ifdef _WIN32
#include "../backend_win/headless_vm.h"
typedef AsbHeadlessTarget AsbFilesTarget;
#else
#include "../backend_mac/headless_vm.h"
#define ASB_API
typedef AsbMacHeadlessTarget AsbFilesTarget;
#endif

#include "api_operations.h"
#include "api_json.h"

typedef struct { const char *name,*mode; } AsbFileItem;

typedef struct {
    const char *operation,*side,*path,*direction,*mode,*host_path,*guest_path;
    uint64_t transfer_id;
    unsigned offset,limit;
    int hide_hidden;
    const AsbFileItem *items;
    unsigned item_count;
    const char *search,*exact_name,*sort,*min_size,*max_size,*min_modified,*max_modified;
    int hide_cleared,skip_symbolic_links,remember_directory;
} AsbFileRequest;

#define ASB_FILES_AGENT_UNSUPPORTED 0x10004u

ASB_API uint32_t asb_file_execute(const AsbFilesTarget *,const AsbFileRequest *,char **);
ASB_API void asb_file_free(char *);
ASB_API void asb_file_forget(uint64_t);
ASB_API int asb_file_pending(uint64_t);
ASB_API int asb_file_supported(uint64_t);
ASB_API const char *asb_file_error(uint32_t);
ASB_API int asb_file_http_status(uint32_t);
ASB_API const char *asb_file_http_error_code(uint32_t);
ASB_API uint64_t asb_file_id_parse(const char *);
#ifndef _WIN32
void asb_file_set_host_user(unsigned,unsigned);
void asb_file_activate(uint64_t,const uint64_t *);
int asb_file_set_supported(uint64_t,const uint64_t *,int);
#else
void asb_file_activate(uint64_t,const GUID *);
int asb_file_set_supported(uint64_t,const GUID *,int);
ASB_API void asb_file_init(void);
#endif
ASB_API uint32_t asb_file_execute_parsed(const AsbFilesTarget *,const wchar_t *,const ApiJson *,uint64_t,char **);
ASB_API uint32_t asb_file_execute_json(const AsbFilesTarget *,const wchar_t *,const wchar_t *,uint64_t,char **);
#ifndef _WIN32
uint32_t asb_file_execute_utf8(const AsbFilesTarget *,const char *,const char *,uint64_t,char **);
#ifdef __OBJC__
uint32_t asb_mac_file_execute(const AsbFilesTarget *,const char *,const char *,uint64_t,id *);
#endif
#endif

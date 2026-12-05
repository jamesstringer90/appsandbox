#pragma once
#include <stddef.h>
#include <stdint.h>
#include "asb_automation.h"

#define ASB_CH_FILES 9
#define ASB_FILES_MAX_CONNECTIONS 2u
#define ASB_FILES_CAPABILITY "file_transfer:supported"
#define ASB_FILES_PATH_MAX 4096
#define ASB_FILES_FILE 1u
#define ASB_FILES_DIRECTORY 2u
#define ASB_FILES_OTHER 3u
#define ASB_FILES_SYMLINK 7u
#define ASB_FILES_LIST 1u
#define ASB_FILES_SEND 2u
#define ASB_FILES_RECEIVE 3u
#define ASB_FILES_LIST_METADATA 1u
#define ASB_FILES_MODIFIED_UNKNOWN INT64_MIN
#define ASB_FILES_LINKS_SKIP 2
#define ASB_FILES_LINKS_REJECT 3

enum {
    ASB_FILES_OK=ASB_OK, ASB_FILES_DENIED=ASB_DENIED, ASB_FILES_MEMORY=ASB_MEMORY,
    ASB_FILES_DATA=ASB_DATA, ASB_FILES_NOT_READY=ASB_NOT_READY, ASB_FILES_WRITE=ASB_WRITE,
    ASB_FILES_UNSUPPORTED=ASB_NOT_SUPPORTED, ASB_FILES_INVALID=ASB_INVALID, ASB_FILES_PIPE=ASB_PIPE,
    ASB_FILES_BUSY=ASB_BUSY, ASB_FILES_EXISTS=ASB_EXISTS, ASB_FILES_NOT_FOUND=ASB_NOT_FOUND,
    ASB_FILES_CANCELLED=ASB_CANCELLED, ASB_FILES_TIMEOUT=ASB_TIMEOUT,
    ASB_FILES_LINKS_PRESENT=0x10002u, ASB_FILES_LIMIT=0x10003u
};

typedef struct {
    void *context;
    int (*read)(void *,void *,size_t);
    int (*write)(void *,const void *,size_t);
    int (*cancelled)(void *);
    void (*progress)(void *,uint64_t,uint64_t,uint64_t);
} AsbFilesStream;

typedef struct {
    uint32_t type,hidden;
    uint64_t size;
    int64_t modified_ms;
} AsbFilesInfo;

typedef int (*AsbFilesEntry)(void *,const char *,const AsbFilesInfo *);

int asb_files_join_path(char *,const char *,const char *,int,char);
int asb_files_valid_child(const char *,int);
uint32_t asb_files_resolve(const char *,const char *,char *);
uint32_t asb_files_list(const char *,AsbFilesEntry,void *);
uint32_t asb_files_check_links(const char *,int (*)(void *),void *);
uint32_t asb_files_check_destination(const char *);
uint32_t asb_files_remote_list(AsbFilesStream *,const char *,char *,size_t,AsbFilesEntry,void *);
uint32_t asb_files_transfer(AsbFilesStream *,uint32_t,uint32_t,const char *,const char *,int,uint64_t *);
uint32_t asb_files_serve(AsbFilesStream *,const char *,int (*)(void *));

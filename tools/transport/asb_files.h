#pragma once
#include <stddef.h>
#include <stdint.h>

#define ASB_CH_FILES 9
#define ASB_FILES_PATH_MAX 4096
#define ASB_FILES_FILE 1u
#define ASB_FILES_DIRECTORY 2u
#define ASB_FILES_OTHER 3u
#define ASB_FILES_LIST 1u
#define ASB_FILES_SEND 2u
#define ASB_FILES_RECEIVE 3u
#define ASB_FILES_LIST_METADATA 1u
#define ASB_FILES_MODIFIED_UNKNOWN INT64_MIN

enum {
    ASB_FILES_OK=0, ASB_FILES_DENIED=5, ASB_FILES_MEMORY=8,
    ASB_FILES_DATA=13, ASB_FILES_NOT_READY=21, ASB_FILES_WRITE=29,
    ASB_FILES_UNSUPPORTED=50, ASB_FILES_INVALID=87, ASB_FILES_PIPE=109,
    ASB_FILES_BUSY=170, ASB_FILES_EXISTS=183, ASB_FILES_NOT_FOUND=1168,
    ASB_FILES_CANCELLED=1223, ASB_FILES_TIMEOUT=1460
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

uint32_t asb_files_resolve(const char *,const char *,char *);
uint32_t asb_files_list(const char *,AsbFilesEntry,void *);
uint32_t asb_files_remote_list(AsbFilesStream *,const char *,char *,AsbFilesEntry,void *,int,int *);
uint32_t asb_files_transfer(AsbFilesStream *,uint32_t,uint32_t,const char *,const char *);
uint32_t asb_files_serve(AsbFilesStream *,const char *);

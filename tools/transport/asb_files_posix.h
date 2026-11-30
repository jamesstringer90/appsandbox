#pragma once
#include <sys/types.h>

typedef struct { int control;pid_t pid; } AsbFilesProcess;
AsbFilesProcess asb_files_posix_start(const char *);
void asb_files_posix_stop(AsbFilesProcess);
int asb_files_posix_run(int,const char *,uid_t,gid_t);

#pragma once
#include <sys/types.h>

void asb_files_posix_start(const char *);
void asb_files_posix_stop(void);
int asb_files_posix_run(int,const char *,uid_t,gid_t);

#include "asb_files_posix.h"
#include "asb_files.h"
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

AsbFilesProcess asb_files_posix_start(const char *executable)
{
    AsbFilesProcess process={-1,0};int pipefd[2];
    if (pipe(pipefd)) return process;
    fcntl(pipefd[0],F_SETFD,FD_CLOEXEC);fcntl(pipefd[1],F_SETFD,FD_CLOEXEC);
    posix_spawn_file_actions_t actions;posix_spawnattr_t attr;
    int error=posix_spawn_file_actions_init(&actions);
    if (!error) {
        error=posix_spawnattr_init(&attr);
        if (!error) {
#ifdef __APPLE__
            error=posix_spawnattr_setflags(&attr,POSIX_SPAWN_CLOEXEC_DEFAULT);
            if (!error) error=posix_spawn_file_actions_addinherit_np(&actions,STDOUT_FILENO);
            if (!error) error=posix_spawn_file_actions_addinherit_np(&actions,STDERR_FILENO);
#endif
            if (!error) error=posix_spawn_file_actions_adddup2(&actions,pipefd[0],STDIN_FILENO);
            if (!error && pipefd[0]!=STDIN_FILENO) error=posix_spawn_file_actions_addclose(&actions,pipefd[0]);
            if (!error) error=posix_spawn_file_actions_addclose(&actions,pipefd[1]);
            char *args[]={(char *)executable,"--file-transfer-service",NULL};
            if (!error) error=posix_spawn(&process.pid,executable,&actions,&attr,args,environ);
            posix_spawnattr_destroy(&attr);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    close(pipefd[0]);
    if (error) { close(pipefd[1]);process.pid=0; }
    else process.control=pipefd[1];
    return process;
}

void asb_files_posix_stop(AsbFilesProcess process)
{
    if (process.control>=0) close(process.control);
    if (process.pid>0) while (waitpid(process.pid,NULL,0)<0 && errno==EINTR) {}
}

static int stopped(void *context)
{
    (void)context;struct pollfd control={STDIN_FILENO,POLLIN,0};
    return poll(&control,1,0)>0;
}

static int transfer(void *context,void *buffer,size_t length,int sending)
{
    int fd=*(int *)context;unsigned char *p=buffer;
    while (length) {
        struct pollfd pending[]={{fd,sending?POLLOUT:POLLIN,0},{STDIN_FILENO,POLLIN,0}};
        int ready=poll(pending,2,120000);
        if (ready<0 && errno==EINTR) continue;
        if (pending[1].revents) return ASB_FILES_CANCELLED;
        if (!ready) return ASB_FILES_TIMEOUT;
        if (ready<0) return ASB_FILES_PIPE;
        ssize_t n=sending?send(fd,p,length,MSG_DONTWAIT):recv(fd,p,length,MSG_DONTWAIT);
        if (n<0 && (errno==EINTR || errno==EAGAIN || errno==EWOULDBLOCK)) continue;
        if (n<=0) return ASB_FILES_PIPE;
        p+=n;length-=(size_t)n;
    }
    return 0;
}
static int receive(void *context,void *data,size_t size) { return transfer(context,data,size,0); }
static int send_data(void *context,const void *data,size_t size) { return transfer(context,(void *)data,size,1); }

int asb_files_posix_run(int listener,const char *home,uid_t uid,gid_t gid)
{
    signal(SIGPIPE,SIG_IGN);
    struct passwd *user=getpwuid(uid);
    if (!uid || !user || initgroups(user->pw_name,gid) || setgid(gid) || setuid(uid) || geteuid()!=uid) {
        close(listener);return 1;
    }
    fcntl(listener,F_SETFD,FD_CLOEXEC);
    while (!stopped(NULL)) {
        struct pollfd pending[]={{listener,POLLIN,0},{STDIN_FILENO,POLLIN,0}};
        int ready=poll(pending,2,-1);
        if (ready<0 && errno==EINTR) continue;
        if (ready<=0 || pending[1].revents || !(pending[0].revents&POLLIN)) break;
        int client=accept(listener,NULL,NULL);if (client<0) continue;
        AsbFilesStream stream={&client,receive,send_data,stopped,NULL};
        asb_files_serve(&stream,home);
        close(client);
    }
    close(listener);return 0;
}

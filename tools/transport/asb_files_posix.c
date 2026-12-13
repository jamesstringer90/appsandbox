#include "asb_files_posix.h"
#include "asb_files.h"
#include "asb_socket_io.h"
#ifdef __linux__
#include "asb_transport.h"
#endif
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

typedef struct { int control;pid_t pid; } AsbFilesProcess;
static pthread_mutex_t process_lock=PTHREAD_MUTEX_INITIALIZER;
static AsbFilesProcess files_process={-1,0};
static int files_stopping;

static AsbFilesProcess spawn_files(const char *executable)
{
    AsbFilesProcess process={-1,0};int pipefd[2];
#ifdef __linux__
    if (pipe2(pipefd,O_CLOEXEC)) return process;
    int listener=asb_posix_listen(ASB_CH_FILES);
    if (listener<0) { close(pipefd[0]);close(pipefd[1]);return process; }
#else
    if (pipe(pipefd)) return process;
    fcntl(pipefd[0],F_SETFD,FD_CLOEXEC);fcntl(pipefd[1],F_SETFD,FD_CLOEXEC);
#endif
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
#ifdef __linux__
            if (!error) error=posix_spawn_file_actions_adddup2(&actions,listener,STDERR_FILENO+1);
            if (!error) error=posix_spawn_file_actions_addclosefrom_np(&actions,STDERR_FILENO+2);
#endif
            char *args[]={(char *)executable,"--file-transfer-service",NULL};
            if (!error) error=posix_spawn(&process.pid,executable,&actions,&attr,args,environ);
            posix_spawnattr_destroy(&attr);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
#ifdef __linux__
    close(listener);
#endif
    close(pipefd[0]);
    if (error) { close(pipefd[1]);process.pid=0; }
    else process.control=pipefd[1];
    return process;
}

static void stop_files(AsbFilesProcess process)
{
    if (process.control>=0) close(process.control);
    if (process.pid>0) waitpid(process.pid,NULL,WNOHANG);
}

static void *monitor_files(void *context)
{
    const char *executable=context;
    for (;;) {
        pthread_mutex_lock(&process_lock);
        if (files_stopping) { pthread_mutex_unlock(&process_lock);break; }
        if (files_process.pid>0) {
            pid_t finished=waitpid(files_process.pid,NULL,WNOHANG);
            struct pollfd peer={files_process.control,0,0};
            if (finished==files_process.pid || (finished<0 && errno==ECHILD && poll(&peer,1,0)>0)) {
                close(files_process.control);files_process=(AsbFilesProcess){-1,0};
            }
        }
        int start=!files_process.pid;
        pthread_mutex_unlock(&process_lock);
        if (start) {
            AsbFilesProcess child=spawn_files(executable);
            pthread_mutex_lock(&process_lock);
            if (files_stopping) { pthread_mutex_unlock(&process_lock);stop_files(child);break; }
            files_process=child;
            pthread_mutex_unlock(&process_lock);
        }
        sleep(3);
    }
    return NULL;
}

void asb_files_posix_start(const char *executable)
{
    pthread_t thread;
    if (!pthread_create(&thread,NULL,monitor_files,(void *)executable)) pthread_detach(thread);
}

void asb_files_posix_stop(void)
{
    pthread_mutex_lock(&process_lock);
    files_stopping=1;stop_files(files_process);files_process=(AsbFilesProcess){-1,0};
    pthread_mutex_unlock(&process_lock);
}

static int stopped(void *context)
{
    (void)context;struct pollfd control={STDIN_FILENO,POLLIN,0};
    return poll(&control,1,0)>0;
}

static int scan_cancelled(void *context)
{
    if (stopped(context)) return 1;
    struct pollfd peer={*(int *)context,POLLIN,0};
    int ready=poll(&peer,1,0);
    return ready>0 || (ready<0 && errno!=EINTR);
}

static int transfer(void *context,void *buffer,size_t length,int sending)
{
    int fd=*(int *)context;unsigned char *p=buffer;
    while (length) {
        ssize_t n=asb_socket_io(fd,STDIN_FILENO,p,length,sending,120000,NULL,NULL);
        if (n<0) return errno==ECANCELED?ASB_FILES_CANCELLED:errno==ETIMEDOUT?ASB_FILES_TIMEOUT:ASB_FILES_PIPE;
        if (!n) return ASB_FILES_PIPE;
        p+=n;length-=(size_t)n;
    }
    return 0;
}
static int receive(void *context,void *data,size_t size) { return transfer(context,data,size,0); }
static int send_data(void *context,const void *data,size_t size) { return transfer(context,(void *)data,size,1); }

typedef struct { int fd;char home[ASB_FILES_PATH_MAX]; } FilesConnection;
static unsigned files_workers;

static void *files_worker(void *context)
{
    FilesConnection *connection=context;
    AsbFilesStream stream={&connection->fd,receive,send_data,stopped,NULL};
    asb_files_serve(&stream,connection->home,scan_cancelled);
    close(connection->fd);free(connection);
    __atomic_sub_fetch(&files_workers,1,__ATOMIC_RELEASE);return NULL;
}

int asb_files_posix_run(int listener,const char *home,uid_t uid,gid_t gid)
{
    signal(SIGPIPE,SIG_IGN);
    struct passwd *user=getpwuid(uid);
    if (!uid || !user || initgroups(user->pw_name,gid) || setgid(gid) || setuid(uid) || geteuid()!=uid) {
        close(listener);return 1;
    }
    fcntl(listener,F_SETFD,FD_CLOEXEC);
    while (!stopped(NULL)) {
        if (__atomic_load_n(&files_workers,__ATOMIC_ACQUIRE)>=ASB_FILES_MAX_CONNECTIONS) {
            struct pollfd control={STDIN_FILENO,POLLIN,0};poll(&control,1,100);continue;
        }
        struct pollfd pending[]={{listener,POLLIN,0},{STDIN_FILENO,POLLIN,0}};
        int ready=poll(pending,2,-1);
        if (ready<0 && errno==EINTR) continue;
        if (ready<=0 || pending[1].revents || !(pending[0].revents&POLLIN)) break;
        int client=accept(listener,NULL,NULL);if (client<0) continue;
        FilesConnection *connection=malloc(sizeof(*connection));
        if (connection) {
            connection->fd=client;memcpy(connection->home,home,strlen(home)+1);
            __atomic_add_fetch(&files_workers,1,__ATOMIC_RELEASE);
            pthread_t worker;
            if (!pthread_create(&worker,NULL,files_worker,connection)) { pthread_detach(worker);continue; }
            __atomic_sub_fetch(&files_workers,1,__ATOMIC_RELEASE);free(connection);
        }
        close(client);
    }
    close(listener);return 0;
}

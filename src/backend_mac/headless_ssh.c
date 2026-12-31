#include "headless_vm.h"
#include "../core/ssh_registry.h"
#include <sys/ioctl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <spawn.h>
#include <signal.h>
#include <poll.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern char **environ;

struct SshSession {
    atomic_int references;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    pthread_t writer;
    pid_t pid;
    int input,output,error,closing,close_input,exited;
    uint32_t exit_code,input_error,head,tail;
    unsigned char pending[65536];
};

static void retain(SshSession *s) { atomic_fetch_add(&s->references,1); }

static void release(SshSession *s)
{
    if (atomic_fetch_sub(&s->references,1)!=1) return;
    if (s->input>=0) close(s->input);
    close(s->output);close(s->error);
    pthread_mutex_destroy(&s->lock);pthread_cond_destroy(&s->changed);free(s);
}

static void check_exit(SshSession *s)
{
    if (s->exited) return;
    int code=0;pid_t result=waitpid(s->pid,&code,WNOHANG);
    if (result==s->pid) {
        s->exited=1;s->exit_code=WIFEXITED(code)?(uint32_t)WEXITSTATUS(code):(uint32_t)(128+WTERMSIG(code));
        pthread_cond_broadcast(&s->changed);
    }
}

static int session_exited(SshSession *s)
{
    if (pthread_mutex_trylock(&s->lock)) return 0;
    check_exit(s);int exited=s->exited;
    pthread_mutex_unlock(&s->lock);return exited;
}

static void *writer(void *context)
{
    sigset_t blocked;sigemptyset(&blocked);sigaddset(&blocked,SIGPIPE);pthread_sigmask(SIG_BLOCK,&blocked,NULL);
    SshSession *s=context;
    pthread_mutex_lock(&s->lock);
    while (!s->closing && !s->exited && !s->input_error) {
        while (!s->closing && !s->exited && s->head==s->tail && !s->close_input) pthread_cond_wait(&s->changed,&s->lock);
        if (s->closing || s->exited) break;
        size_t count=s->tail-s->head;
        if (!count) {
            if (s->input>=0) { close(s->input);s->input=-1; }
            break;
        }
        unsigned char bytes[4096];if (count>sizeof(bytes)) count=sizeof(bytes);
        for (size_t i=0;i<count;++i) bytes[i]=s->pending[(s->head+i)%sizeof(s->pending)];
        int fd=s->input;pthread_mutex_unlock(&s->lock);
        struct pollfd pending={fd,POLLOUT,0};int result=poll(&pending,1,100);
        ssize_t written=result>0?write(fd,bytes,count):-1;int error=errno;
        pthread_mutex_lock(&s->lock);
        if (written>0) s->head+=(uint32_t)written;
        else if (result<0 && error!=EINTR) s->input_error=ASB_WRITE;
        else if (result>0 && error!=EINTR && error!=EAGAIN) s->input_error=ASB_PIPE;
    }
    pthread_mutex_unlock(&s->lock);release(s);return NULL;
}

static int make_pipe(int pair[2])
{
    if (pipe(pair)) return 0;
    fcntl(pair[0],F_SETFD,FD_CLOEXEC);fcntl(pair[1],F_SETFD,FD_CLOEXEC);return 1;
}

static void stop_session(SshSession *s)
{
    pthread_mutex_lock(&s->lock);s->closing=1;
    if (!s->exited) { kill(-s->pid,SIGKILL);while (waitpid(s->pid,NULL,0)<0 && errno==EINTR) {} s->exited=1; }
    pthread_cond_broadcast(&s->changed);pthread_mutex_unlock(&s->lock);
    pthread_join(s->writer,NULL);release(s);
}

uint32_t asb_mac_ssh_open(const AsbMacHeadlessTarget *target,const char *command,int pty,uint64_t *id)
{
    if (!target->ssh_port || !target->user[0] || access(target->key,R_OK)) return ASB_NOT_READY;
    uint64_t session=asb_vm_id_new();
    SshSession *abandoned;
    if (!reserve_session(target->id,session,command,&abandoned)) return ASB_SSH_SESSION_LIMIT;
    if (abandoned) stop_session(abandoned);
    int in[2]={-1,-1},out[2]={-1,-1},err[2]={-1,-1};
    if (!make_pipe(in) || !make_pipe(out) || !make_pipe(err)) goto failed;
    char port[16],destination[160],known[2100];
    snprintf(port,sizeof(port),"%u",target->ssh_port);
    snprintf(destination,sizeof(destination),"%s@127.0.0.1",target->user);
    snprintf(known,sizeof(known),"UserKnownHostsFile=%s",target->known_hosts);
    char *args[]={"/usr/bin/ssh",pty?"-tt":"-T","-e","none","-o","BatchMode=yes","-o","StrictHostKeyChecking=accept-new",
        "-o",known,"-i",(char *)target->key,"-p",port,"--",destination,(char *)(command && *command?command:NULL),NULL};
    posix_spawn_file_actions_t actions;posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions,in[0],STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions,out[1],STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions,err[1],STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions,in[1]);posix_spawn_file_actions_addclose(&actions,out[0]);posix_spawn_file_actions_addclose(&actions,err[0]);
    posix_spawn_file_actions_addclose(&actions,in[0]);posix_spawn_file_actions_addclose(&actions,out[1]);posix_spawn_file_actions_addclose(&actions,err[1]);
    posix_spawnattr_t attributes;posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes,POSIX_SPAWN_CLOEXEC_DEFAULT|POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attributes,0);
    pid_t pid;int result=posix_spawn(&pid,args[0],&actions,&attributes,args,environ);
    posix_spawnattr_destroy(&attributes);posix_spawn_file_actions_destroy(&actions);
    if (result) goto failed;
    close(in[0]);close(out[1]);close(err[1]);in[0]=out[1]=err[1]=-1;
    SshSession *s=calloc(1,sizeof(*s));
    if (!s) { kill(-pid,SIGKILL);waitpid(pid,NULL,0);goto failed; }
    atomic_init(&s->references,2);pthread_mutex_init(&s->lock,NULL);pthread_cond_init(&s->changed,NULL);
    s->pid=pid;s->input=in[1];s->output=out[0];s->error=err[0];
    fcntl(s->input,F_SETFL,fcntl(s->input,F_GETFL)|O_NONBLOCK);
    fcntl(s->output,F_SETFL,fcntl(s->output,F_GETFL)|O_NONBLOCK);fcntl(s->error,F_SETFL,fcntl(s->error,F_GETFL)|O_NONBLOCK);
    if (pthread_create(&s->writer,NULL,writer,s)) {
        remove_session(target->id,session);
        kill(-pid,SIGKILL);while (waitpid(pid,NULL,0)<0 && errno==EINTR) {}
        release(s);release(s);return ASB_BUSY;
    }
    if (!publish_session(target->id,session,s)) { stop_session(s);return ASB_NOT_READY; }
    *id=session;return 0;
failed:
    remove_session(target->id,session);
    for (int i=0;i<2;++i) { if (in[i]>=0) close(in[i]);if (out[i]>=0) close(out[i]);if (err[i]>=0) close(err[i]); }
    return ASB_NOT_READY;
}

static uint32_t read_pipe(int fd,unsigned char **bytes,uint32_t *size,int *drained)
{
    *bytes=malloc(65536);*size=0;if (!*bytes) return ASB_MEMORY;
    while (*size<65536) {
        ssize_t count=read(fd,*bytes+*size,65536-*size);
        if (count>0) { *size+=(uint32_t)count;continue; }
        if (count<0 && errno==EINTR) continue;
        if (count<0 && errno!=EAGAIN && errno!=EWOULDBLOCK) return ASB_PIPE;
        if (count<0) *drained=0;
        break;
    }
    if (*drained && *size==65536) {
        int remaining=0;
        if (ioctl(fd,FIONREAD,&remaining)<0 || remaining) *drained=0;
    }
    return 0;
}

uint32_t asb_mac_ssh_read(uint64_t vm,uint64_t id,unsigned timeout,AsbMacSshOutput *out)
{
    memset(out,0,sizeof(*out));if (timeout>10000) return ASB_INVALID;
    SshExit status={0};
    SshSession *s=find_session(vm,id,&status);
    if (!s) {
        if (!status.id) return ASB_NOT_FOUND;
        if (status.reclaimed) return ASB_SSH_SESSION_RECLAIMED;
        out->exit_code=status.exit_code;out->stdin_error=status.stdin_error;return 0;
    }
    struct pollfd pending[2]={{s->output,POLLIN,0},{s->error,POLLIN,0}};
    if (timeout) poll(pending,2,(int)timeout);
    pthread_mutex_lock(&s->lock);
    uint32_t error=s->closing?ASB_NOT_FOUND:0;
    check_exit(s);
    int drained=s->exited;
    if (!error) error=read_pipe(s->output,&out->stdout_bytes,&out->stdout_size,&drained);
    if (!error) error=read_pipe(s->error,&out->stderr_bytes,&out->stderr_size,&drained);
    int finished=!error && drained && finish_session(vm,id,s->exit_code,s->input_error);
    out->running=!s->exited;out->exit_code=s->exited?s->exit_code:259;out->stdin_error=s->input_error;
    pthread_mutex_unlock(&s->lock);
    if (finished) { pthread_join(s->writer,NULL);release(s); }
    release(s);
    if (error) asb_mac_ssh_output_free(out);
    return error;
}

uint32_t asb_mac_ssh_write(uint64_t vm,uint64_t id,const void *data,size_t size,int close_input)
{
    if ((!data && size) || size>65536) return ASB_INVALID;
    SshExit status={0};
    SshSession *s=find_session(vm,id,&status);
    if (!s) return status.reclaimed?ASB_SSH_SESSION_RECLAIMED:ASB_NOT_FOUND;
    pthread_mutex_lock(&s->lock);
    uint32_t error=s->closing?ASB_NOT_FOUND:s->exited || s->close_input || s->input_error?ASB_PIPE:
        size>sizeof(s->pending)-(s->tail-s->head)?ASB_BUSY:0;
    if (!error) {
        for (size_t i=0;i<size;++i) s->pending[(s->tail+i)%sizeof(s->pending)]=((const unsigned char *)data)[i];
        s->tail+=(uint32_t)size;if (close_input) s->close_input=1;pthread_cond_broadcast(&s->changed);
    }
    pthread_mutex_unlock(&s->lock);release(s);return error;
}

uint32_t asb_mac_ssh_close(uint64_t vm,uint64_t id)
{
    if (!vm || !id) return ASB_NOT_FOUND;
    SshSession *s=remove_session(vm,id);
    if (s) stop_session(s);
    return 0;
}

int asb_mac_ssh_list(AsbSshInfo out[ASB_MAX_SSH_SESSIONS]) { return list_sessions(out); }

void asb_mac_ssh_output_free(AsbMacSshOutput *out)
{
    free(out->stdout_bytes);free(out->stderr_bytes);memset(out,0,sizeof(*out));
}

void asb_mac_ssh_shutdown(uint64_t vm)
{
    SshSession *s;
    while ((s=remove_session(vm,0))!=NULL) stop_session(s);
}

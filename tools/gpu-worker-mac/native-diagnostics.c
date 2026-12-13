#include "native-diagnostics.h"
#include <dispatch/dispatch.h>
#include <os/log.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

static os_log_t log_handle;
static dispatch_once_t log_once;

static void initialize_log(void *context)
{
    (void)context;
    log_handle=os_log_create("asb.metal","driver");
}

uint64_t asb_gpu_thread_id(void)
{
    uint64_t thread=0;
    pthread_threadid_np(pthread_self(),&thread);
    return thread;
}

static int signal_current_thread(int signal)
{
    return pthread_kill(pthread_self(),signal);
}

_Noreturn void asb_gpu_abort(void)
{
    signal_current_thread(SIGABRT);
    usleep(1000);
    __builtin_trap();
}

void asb_gpu_error(const char *message)
{
    dispatch_once_f(&log_once,NULL,initialize_log);
    os_log_error(log_handle,"%{public}s",message);
    printf("[App Sandbox Metal GPU:%llX] %s\n",(unsigned long long)asb_gpu_thread_id(),message);
}

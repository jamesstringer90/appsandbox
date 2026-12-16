#pragma once
#include "asb_types.h"
#include "asb_vm_id.h"
#ifdef _WIN32
static SRWLOCK registry=SRWLOCK_INIT;
static void registry_lock(void) { AcquireSRWLockExclusive(&registry); }
static void registry_unlock(void) { ReleaseSRWLockExclusive(&registry); }
#else
#include <pthread.h>
static pthread_mutex_t registry=PTHREAD_MUTEX_INITIALIZER;
static void registry_lock(void) { pthread_mutex_lock(&registry); }
static void registry_unlock(void) { pthread_mutex_unlock(&registry); }
#endif

typedef struct SshSession SshSession;
static void retain(SshSession *s);

typedef struct {
    uint64_t vm,id;
    SshSession *session;
} SshSlot;

typedef struct {
    uint64_t vm,id;
    uint32_t exit_code,stdin_error;
} SshExit;

static SshSlot sessions[ASB_MAX_SSH_SESSIONS];
static SshExit completed[ASB_MAX_SSH_SESSIONS];
static unsigned next_exit;

static int reserve_session(uint64_t vm,uint64_t id)
{
    registry_lock();
    for (int i=0;i<ASB_MAX_SSH_SESSIONS;++i) if (!sessions[i].id) {
        sessions[i]=(SshSlot){vm,id,NULL};
        registry_unlock();return 1;
    }
    registry_unlock();return 0;
}

static int publish_session(uint64_t vm,uint64_t id,SshSession *s)
{
    registry_lock();
    for (int i=0;i<ASB_MAX_SSH_SESSIONS;++i) if (sessions[i].vm==vm && sessions[i].id==id) {
        sessions[i].session=s;
        registry_unlock();return 1;
    }
    registry_unlock();return 0;
}

static SshSession *find_session(uint64_t vm,uint64_t id,SshExit *status)
{
    SshSession *s=NULL;
    registry_lock();
    for (int i=0;i<ASB_MAX_SSH_SESSIONS;++i) {
        if (sessions[i].vm==vm && sessions[i].id==id) {
            s=sessions[i].session;if (s) retain(s);break;
        }
        if (status && completed[i].vm==vm && completed[i].id==id) { *status=completed[i];break; }
    }
    registry_unlock();return s;
}

static int finish_session(uint64_t vm,uint64_t id,uint32_t code,uint32_t error)
{
    registry_lock();
    for (int i=0;i<ASB_MAX_SSH_SESSIONS;++i) if (sessions[i].vm==vm && sessions[i].id==id) {
        completed[next_exit++%ASB_MAX_SSH_SESSIONS]=(SshExit){vm,id,code,error};
        sessions[i]=(SshSlot){0};
        registry_unlock();return 1;
    }
    registry_unlock();return 0;
}

static SshSession *remove_session(uint64_t vm,uint64_t id)
{
    SshSession *s=NULL;
    registry_lock();
    for (int i=0;i<ASB_MAX_SSH_SESSIONS;++i) {
        if ((!vm || completed[i].vm==vm) && (!id || completed[i].id==id)) completed[i]=(SshExit){0};
        if (!s && (!vm || sessions[i].vm==vm) && (!id || sessions[i].id==id)) {
            s=sessions[i].session;sessions[i]=(SshSlot){0};
        }
    }
    registry_unlock();return s;
}

#pragma once
#include "asb_types.h"
#include "asb_vm_id.h"
#ifdef _WIN32
static SRWLOCK registry=SRWLOCK_INIT;
static void registry_lock(void) { AcquireSRWLockExclusive(&registry); }
static void registry_unlock(void) { ReleaseSRWLockExclusive(&registry); }
static uint64_t awake_ms(void) { ULONGLONG t=0;QueryUnbiasedInterruptTime(&t);return t/10000; }
#else
#include <pthread.h>
#include <time.h>
static pthread_mutex_t registry=PTHREAD_MUTEX_INITIALIZER;
static void registry_lock(void) { pthread_mutex_lock(&registry); }
static void registry_unlock(void) { pthread_mutex_unlock(&registry); }
static uint64_t awake_ms(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW)/1000000; }
#endif

/* How long a session must go without a request before a full table may reclaim it.
   Time asleep does not count. A request lasts at most about 10 seconds (the ssh_read
   limit), so a session with a request in progress never qualifies. */
#define SSH_EXITED_IDLE_MS (5*60*1000ull)
#define SSH_RUNNING_IDLE_MS (60*60*1000ull)

typedef struct SshSession SshSession;
static void retain(SshSession *s);
/* Called under the registry lock: must not wait for the session lock. */
static int session_exited(SshSession *s);

typedef struct {
    uint64_t vm,id,last_request;
    SshSession *session;
} SshSlot;

typedef struct {
    uint64_t vm,id;
    uint32_t exit_code,stdin_error,reclaimed;
} SshExit;

static SshSlot sessions[ASB_MAX_SSH_SESSIONS];
static SshExit completed[ASB_MAX_SSH_SESSIONS];
static unsigned next_exit;

/* When every slot is taken, takes over an abandoned one: exited sessions first, then
   the longest idle. The caller must stop the session returned in *abandoned. */
static int reserve_session(uint64_t vm,uint64_t id,SshSession **abandoned)
{
    int slot=-1,slot_exited=0;
    uint64_t slot_idle=0;
    *abandoned=NULL;
    registry_lock();
    uint64_t now=awake_ms();
    for (int i=0;i<ASB_MAX_SSH_SESSIONS;++i) if (!sessions[i].id) { slot=i;break; }
    if (slot<0) {
        for (int i=0;i<ASB_MAX_SSH_SESSIONS;++i) {
            uint64_t idle=now-sessions[i].last_request;
            if (!sessions[i].session || idle<SSH_EXITED_IDLE_MS) continue;
            int exited=session_exited(sessions[i].session);
            if (!exited && idle<SSH_RUNNING_IDLE_MS) continue;
            if (slot<0 || exited>slot_exited || (exited==slot_exited && idle>slot_idle)) {
                slot=i;slot_exited=exited;slot_idle=idle;
            }
        }
        if (slot<0) { registry_unlock();return 0; }
        *abandoned=sessions[slot].session;
        completed[next_exit++%ASB_MAX_SSH_SESSIONS]=(SshExit){sessions[slot].vm,sessions[slot].id,0,0,1};
    }
    sessions[slot]=(SshSlot){vm,id,now,NULL};
    registry_unlock();return 1;
}

static int publish_session(uint64_t vm,uint64_t id,SshSession *s)
{
    registry_lock();
    for (int i=0;i<ASB_MAX_SSH_SESSIONS;++i) if (sessions[i].vm==vm && sessions[i].id==id) {
        sessions[i].session=s;sessions[i].last_request=awake_ms();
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
            s=sessions[i].session;sessions[i].last_request=awake_ms();if (s) retain(s);break;
        }
        if (status && completed[i].vm==vm && completed[i].id==id) { *status=completed[i];break; }
    }
    registry_unlock();return s;
}

static int finish_session(uint64_t vm,uint64_t id,uint32_t code,uint32_t error)
{
    registry_lock();
    for (int i=0;i<ASB_MAX_SSH_SESSIONS;++i) if (sessions[i].vm==vm && sessions[i].id==id) {
        completed[next_exit++%ASB_MAX_SSH_SESSIONS]=(SshExit){vm,id,code,error,0};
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

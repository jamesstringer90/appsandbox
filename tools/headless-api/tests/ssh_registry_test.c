/* ssh_registry_test.c -- a full SSH session table must reclaim only idle, exited sessions; listing them. */
#include "../../../src/core/ssh_registry.h"
#include <stdio.h>
#include <stdlib.h>

struct SshSession { int refs,exited; };
static void retain(SshSession *s) { ++s->refs; }
static int session_exited(SshSession *s) { return s->exited; }

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n",__LINE__,#x);exit(1); } } while (0)
#define VM 7
#define SECOND 1000ull

static SshSession table[ASB_MAX_SSH_SESSIONS];

/* Fill every slot with ids 1..16, all idle for the given time. */
static void fill(int exited,uint64_t idle)
{
    SshSession *abandoned;
    while (remove_session(0,0)) {}
    for (int i=0;i<ASB_MAX_SSH_SESSIONS;++i) {
        table[i]=(SshSession){1,exited};
        CHECK(reserve_session(VM,i+1,"make",&abandoned) && !abandoned);
        CHECK(publish_session(VM,i+1,&table[i]));
        sessions[i].last_request=awake_ms()-idle;
    }
}

int main(void)
{
    SshSession *abandoned;SshExit status={0};

    /* Exited but never read: kept during the grace period, then reclaimed. */
    fill(1,SSH_EXITED_IDLE_MS-60*SECOND);
    CHECK(!reserve_session(VM,100,NULL,&abandoned) && !abandoned);
    fill(1,SSH_EXITED_IDLE_MS);
    CHECK(reserve_session(VM,100,NULL,&abandoned) && abandoned==&table[0]);
    CHECK(!find_session(VM,1,&status) && status.id==1 && status.reclaimed);

    /* Quiet but still running: never reclaimed. */
    fill(0,7*24*3600*SECOND);
    CHECK(!reserve_session(VM,100,NULL,&abandoned) && !abandoned);

    /* Any request restarts the idle time. */
    fill(1,SSH_EXITED_IDLE_MS);
    for (int i=0;i<ASB_MAX_SSH_SESSIONS;++i) CHECK(find_session(VM,i+1,NULL)==&table[i]);
    CHECK(!reserve_session(VM,100,NULL,&abandoned));

    /* Only exited sessions are taken, the longest idle first. */
    fill(0,2*SSH_EXITED_IDLE_MS);
    table[4].exited=table[9].exited=1;
    sessions[4].last_request=awake_ms()-SSH_EXITED_IDLE_MS;
    sessions[9].last_request=awake_ms()-SSH_EXITED_IDLE_MS-60*SECOND;
    CHECK(reserve_session(VM,100,NULL,&abandoned) && abandoned==&table[9]);
    CHECK(reserve_session(VM,101,NULL,&abandoned) && abandoned==&table[4]);
    CHECK(!reserve_session(VM,102,NULL,&abandoned));

    /* A session that is still being opened is never taken. */
    fill(1,SSH_EXITED_IDLE_MS);
    sessions[0].session=NULL;
    CHECK(reserve_session(VM,100,NULL,&abandoned) && abandoned==&table[1]);

    /* A drained session still reports its exit status. */
    fill(1,0);status=(SshExit){0};
    CHECK(finish_session(VM,3,42,0));
    CHECK(!find_session(VM,3,&status) && status.exit_code==42 && !status.reclaimed);

    /* Listing shows every session and does not count as a request. */
    static AsbSshInfo list[ASB_MAX_SSH_SESSIONS];
    fill(1,SSH_EXITED_IDLE_MS);table[2].exited=0;
    CHECK(list_sessions(list)==ASB_MAX_SSH_SESSIONS && list[2].running && !list[3].running);
    CHECK(list[3].id==4 && list[3].vm==VM && list[3].idle_ms>=SSH_EXITED_IDLE_MS && !strcmp(list[3].command,"make"));
    CHECK(reserve_session(VM,100,NULL,&abandoned) && abandoned==&table[0]);

    /* A long command is cut between UTF-8 characters. */
    char text[ASB_SSH_COMMAND_PREVIEW+2]={0};
    memset(text,'a',ASB_SSH_COMMAND_PREVIEW-2);memcpy(text+ASB_SSH_COMMAND_PREVIEW-2,"\xc3\xa9",2);
    while (remove_session(0,0)) {}
    CHECK(reserve_session(VM,1,text,&abandoned) && list_sessions(list)==1);
    CHECK(strlen(list[0].command)==ASB_SSH_COMMAND_PREVIEW-2);

    puts("PASS");return 0;
}

#include "file_transfer.h"
#include "asb_vm_id.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include "api_contract.h"
#ifdef _WIN32
#include <userenv.h>
#else
#include <pthread.h>
#include <pwd.h>
#include <unistd.h>
#include <sys/socket.h>
#include <poll.h>
#include <time.h>
#include <CoreFoundation/CoreFoundation.h>
#endif

#define FILE_LIST_OFFSET_MAX 10000000u
#define FILE_JSON_MAX (8u*1024u*1024u)

typedef struct Job {
    struct Job *next;
    AsbFilesTarget target;
    uint64_t id,sequence,started,ended,bytes,total,files,current,current_total,links_skipped;
    uint32_t direction,mode,error;
    int running,queued,cancelled,total_known,cleared,link_policy;
    char host[ASB_FILES_PATH_MAX],guest[ASB_FILES_PATH_MAX];
} Job;

static Job *jobs;
static uint64_t sequence;
typedef struct Browse {
    struct Browse *next;
    uint64_t id;
    int guest,cancelled;
} Browse;
static Browse *browsing;
static unsigned browse_count;
static int stopping;
#ifdef _WIN32
typedef GUID RunId;
#define FILE_VM_COUNT ASB_MAX_VMS
#define FILE_BROWSE_MAX 4u
#else
typedef uint64_t RunId;
#define FILE_VM_COUNT 32
#define FILE_BROWSE_MAX 32u
#endif
static struct { uint64_t id;RunId run;int supported;char directories[2][ASB_FILES_PATH_MAX]; } active_runs[FILE_VM_COUNT];
#ifdef _WIN32
static SRWLOCK registry=SRWLOCK_INIT;
static CONDITION_VARIABLE changed=CONDITION_VARIABLE_INIT;
static HANDLE host_token;
static char host_profile[ASB_FILES_PATH_MAX];
static void wait_changed(unsigned timeout) { SleepConditionVariableSRW(&changed,&registry,timeout,0); }
static void signal_changed(void) { WakeAllConditionVariable(&changed); }
static void lock(void) { AcquireSRWLockExclusive(&registry); }
static void unlock(void) { ReleaseSRWLockExclusive(&registry); }
static uint64_t milliseconds(void) { return GetTickCount64(); }
typedef SOCKET Channel;
#define BAD_CHANNEL INVALID_SOCKET
static Channel connect_channel(const AsbFilesTarget *t) { return asb_channel_connect(t,ASB_CH_FILES,3000); }
static void close_channel(Channel c) { closesocket(c); }
static int host_access(void) { return host_token && ImpersonateLoggedOnUser(host_token); }
static void host_access_end(int access) { if (access) RevertToSelf(); }
static int host_home(char *out)
{
    if (!host_profile[0]) return 0;
    memcpy(out,host_profile,strlen(host_profile)+1);return 1;
}

ASB_API void asb_file_init(void)
{
    lock();stopping=0;memset(active_runs,0,sizeof(active_runs));int initialized=host_token!=NULL;unlock();
    if (initialized) return;
    host_profile[0]=0;
    HANDLE process=NULL,token=NULL,linked=NULL;
    DWORD pid=0,session=0,shell_session=0,bytes=0;
    HWND shell=GetShellWindow();
    if (shell) GetWindowThreadProcessId(shell,&pid);
    if (pid && ProcessIdToSessionId(pid,&shell_session) &&
        ProcessIdToSessionId(GetCurrentProcessId(),&session) && session==shell_session)
        process=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid);
    if (!process && shell) return;
    HANDLE source=process?process:GetCurrentProcess();
    if (OpenProcessToken(source,TOKEN_QUERY|TOKEN_DUPLICATE,&token)) {
        TOKEN_ELEVATION_TYPE elevation;
        if (GetTokenInformation(token,TokenElevationType,&elevation,sizeof(elevation),&bytes)) {
            HANDLE selected=token;
            if (elevation==TokenElevationTypeFull) {
                TOKEN_LINKED_TOKEN info;
                if (GetTokenInformation(token,TokenLinkedToken,&info,sizeof(info),&bytes)) selected=linked=info.LinkedToken;
                else selected=NULL;
            }
            TOKEN_ELEVATION elevated;
            if (selected && GetTokenInformation(selected,TokenElevation,&elevated,sizeof(elevated),&bytes) && !elevated.TokenIsElevated &&
                DuplicateTokenEx(selected,TOKEN_QUERY|TOKEN_IMPERSONATE,NULL,SecurityImpersonation,TokenImpersonation,&host_token)) {
                wchar_t wide[ASB_FILES_PATH_MAX];DWORD length=ARRAYSIZE(wide);
                if (!GetUserProfileDirectoryW(selected,wide,&length) ||
                    !WideCharToMultiByte(CP_UTF8,WC_ERR_INVALID_CHARS,wide,-1,host_profile,ASB_FILES_PATH_MAX,NULL,NULL)) {
                    CloseHandle(host_token);host_token=NULL;
                }
            }
        }
    }
    if (linked) CloseHandle(linked);
    if (token) CloseHandle(token);
    if (process) CloseHandle(process);
}
#else
static pthread_mutex_t registry=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static void wait_changed(unsigned timeout)
{
    struct timespec interval={(time_t)(timeout/1000),(long)(timeout%1000)*1000000L};
    pthread_cond_timedwait_relative_np(&changed,&registry,&interval);
}
static void signal_changed(void) { pthread_cond_broadcast(&changed); }
static uid_t owner_uid;static gid_t owner_gid;
void asb_file_set_host_user(unsigned uid,unsigned gid) { owner_uid=(uid_t)uid;owner_gid=(gid_t)gid;stopping=0;memset(active_runs,0,sizeof(active_runs)); }
static void lock(void) { pthread_mutex_lock(&registry); }
static void unlock(void) { pthread_mutex_unlock(&registry); }
static uint64_t milliseconds(void) { return asb_mac_milliseconds(); }
typedef int Channel;
#define BAD_CHANNEL (-1)
static Channel connect_channel(const AsbFilesTarget *t) { return asb_mac_channel_connect(t,ASB_CH_FILES,3000); }
static void close_channel(Channel c) { close(c); }
static int host_access(void)
{
    if (!owner_uid) return 0;
    if (geteuid()==owner_uid) return 1;
    return geteuid()==0 && !pthread_setugid_np(owner_uid,owner_gid)?2:0;
}
static void host_access_end(int access) { if (access==2) pthread_setugid_np((uid_t)-1,(gid_t)-1); }
static int host_home(char *out)
{
    struct passwd storage,*user=NULL;char buffer[16384];
    if (!owner_uid || getpwuid_r(owner_uid,&storage,buffer,sizeof(buffer),&user) || !user || !user->pw_dir || strlen(user->pw_dir)>=ASB_FILES_PATH_MAX) return 0;
    strcpy(out,user->pw_dir);return 1;
}
#endif

#ifdef _WIN32
void asb_file_activate(uint64_t id,const GUID *run)
#else
void asb_file_activate(uint64_t id,const uint64_t *run)
#endif
{
    if (!id) return;
    lock();
    if (!stopping) {
        unsigned slot=FILE_VM_COUNT;
        for (unsigned i=0;i<FILE_VM_COUNT;++i) {
            if (active_runs[i].id==id) { slot=i;break; }
            if (!active_runs[i].id && slot==FILE_VM_COUNT) slot=i;
        }
        if (slot<FILE_VM_COUNT) {
            if (active_runs[slot].id!=id || memcmp(&active_runs[slot].run,run,sizeof(*run)))
                memset(&active_runs[slot],0,sizeof(active_runs[slot]));
            active_runs[slot].id=id;active_runs[slot].run=*run;
        }
    }
    unlock();
}

static unsigned run_slot(uint64_t id)
{
    if (id) for (unsigned i=0;i<FILE_VM_COUNT;++i) if (active_runs[i].id==id) return i;
    return FILE_VM_COUNT;
}

static unsigned active_run_slot(const AsbFilesTarget *target)
{
    if (stopping) return FILE_VM_COUNT;
    unsigned slot=run_slot(target->id);if (slot==FILE_VM_COUNT) return slot;
#ifdef _WIN32
    return IsEqualGUID(&active_runs[slot].run,&target->runtime)?slot:FILE_VM_COUNT;
#else
    return active_runs[slot].run==target->run_id?slot:FILE_VM_COUNT;
#endif
}

int asb_file_set_supported(uint64_t id,const RunId *run,int supported)
{
    lock();
    unsigned slot=run_slot(id);
    int changed=0;
    if (!stopping && slot<FILE_VM_COUNT && !memcmp(&active_runs[slot].run,run,sizeof(*run))) {
        changed=active_runs[slot].supported!=supported;
        active_runs[slot].supported=supported;
    }
    unlock();return changed;
}

ASB_API int asb_file_supported(uint64_t id)
{
    lock();
    unsigned slot=run_slot(id);
    int supported=!stopping && slot<FILE_VM_COUNT && active_runs[slot].supported;
    unlock();return supported;
}

static uint32_t availability(unsigned slot)
{
    if (slot==FILE_VM_COUNT) return ASB_FILES_CANCELLED;
    return active_runs[slot].supported?0:ASB_FILES_AGENT_UNSUPPORTED;
}

static uint32_t result(ApiJsonBuffer *j,char **out)
{
    *out=api_json_finish(j);return *out?0:ASB_FILES_MEMORY;
}

ASB_API void asb_file_free(char *value) { free(value); }
ASB_API const char *asb_file_error(uint32_t error)
{
    switch (error) {
    case 0:return "";
    case ASB_FILES_INVALID:return "Invalid file transfer path or mode.";
    case ASB_FILES_DENIED:return "Access to the selected file or directory was denied.";
    case ASB_FILES_MEMORY:return "Unable to allocate file transfer resources.";
    case ASB_FILES_DATA:return "The source changed or the transfer failed its integrity check.";
    case ASB_FILES_NOT_READY:return "The VM file service is not ready. A guest user and a compatible guest agent are required.";
    case ASB_FILES_BUSY:return "A file operation is already in progress for this VM.";
    case ASB_FILES_WRITE:return "Unable to read or write the selected files. Check disk space and permissions.";
    case ASB_FILES_UNSUPPORTED:return "File transfer is unavailable with this guest agent or file type.";
    case ASB_FILES_AGENT_UNSUPPORTED:return "File transfer is unavailable with this guest agent.";
    case ASB_FILES_EXISTS:return "The destination already exists. Choose a different destination.";
    case ASB_FILES_NOT_FOUND:return "The selected file, directory, or transfer was not found.";
    case ASB_FILES_CANCELLED:return "The transfer was cancelled.";
    case ASB_FILES_TIMEOUT:return "The file service timed out.";
    case ASB_FILES_LIMIT:return "The file operation exceeds the shared API request size limit.";
    case ASB_FILES_LINKS_PRESENT:return "The selected items or their paths contain symbolic links. Set skipSymbolicLinks to true to omit affected entries or items, or cancel the transfer.";
    default:return "The file service connection was interrupted.";
    }
}
ASB_API const char *asb_file_http_error_code(uint32_t error)
{
    return error==ASB_FILES_LINKS_PRESENT?"symbolic_links_present":error==ASB_FILES_LIMIT?"file_request_limit":
        error==ASB_FILES_AGENT_UNSUPPORTED?"file_transfer_agent_unsupported":"file_transfer_failed";
}
ASB_API int asb_file_http_status(uint32_t error)
{
    switch (error) {
    case ASB_FILES_INVALID:case ASB_FILES_DATA:case ASB_FILES_LIMIT:return 400;
    case ASB_FILES_DENIED:return 403;
    case ASB_FILES_NOT_FOUND:return 404;
    case ASB_FILES_NOT_READY:case ASB_FILES_BUSY:case ASB_FILES_EXISTS:case ASB_FILES_CANCELLED:case ASB_FILES_LINKS_PRESENT:
    case ASB_FILES_AGENT_UNSUPPORTED:return 409;
    case ASB_FILES_UNSUPPORTED:return 501;
    case ASB_FILES_TIMEOUT:return 504;
    default:return 500;
    }
}

ASB_API uint64_t asb_file_id_parse(const char *s)
{
    if (!s || strlen(s)!=19 || strncmp(s,"ft-",3)) return 0;
    char id[20];memcpy(id,"vm-",3);memcpy(id+3,s+3,17);return asb_vm_id_parse(id);
}
static void format_id(uint64_t id,char out[20]) { asb_vm_id_format(id,out);out[0]='f';out[1]='t'; }

static void job_json(ApiJsonBuffer *j,const Job *job)
{
    char id[20],vm[20],numbers[512];format_id(job->id,id);asb_vm_id_format(job->target.id,vm);
    api_json_text(j,"{\"transferId\":");api_json_quote(j,id);api_json_text(j,",\"vmId\":");api_json_quote(j,vm);
    api_json_text(j,",\"direction\":");api_json_quote(j,job->direction==ASB_FILES_SEND?"toGuest":"fromGuest");
    api_json_text(j,",\"mode\":");api_json_quote(j,job->mode==ASB_FILES_FILE?"file":"directory");
    api_json_text(j,",\"hostPath\":");api_json_quote(j,job->host);api_json_text(j,",\"guestPath\":");api_json_quote(j,job->guest);
    api_json_text(j,",\"state\":");api_json_quote(j,job->queued?"queued":job->running?(job->cancelled?"cancelling":"running"):
        job->error==ASB_FILES_CANCELLED?"cancelled":job->error?"failed":"completed");
    uint64_t now=job->ended?job->ended:milliseconds(),elapsed=job->started && now>=job->started?now-job->started:0;
    snprintf(numbers,sizeof(numbers),",\"bytesTransferred\":%llu,\"filesCompleted\":%llu,\"currentFileBytes\":%llu,\"currentFileSize\":%llu,\"elapsedMs\":%llu,\"bytesPerSecond\":%.0f,\"errorCode\":%u,\"bytesTotal\":",
        (unsigned long long)job->bytes,(unsigned long long)job->files,(unsigned long long)job->current,
        (unsigned long long)job->current_total,(unsigned long long)elapsed,elapsed?(double)job->bytes*1000.0/elapsed:0,job->error);
    api_json_text(j,numbers);
    if (job->total_known) { snprintf(numbers,sizeof(numbers),"%llu",(unsigned long long)job->total);api_json_text(j,numbers); }
    else api_json_text(j,"null");
    snprintf(numbers,sizeof(numbers),",\"symbolicLinksSkipped\":%llu",(unsigned long long)job->links_skipped);api_json_text(j,numbers);
    api_json_text(j,",\"errorName\":");api_json_quote(j,job->error?asb_file_http_error_code(job->error):"");
    api_json_text(j,",\"error\":");api_json_quote(j,asb_file_error(job->error));api_json_text(j,"}");
}

typedef struct { Channel channel;Job *job;int *cancelled; } Connection;
static int operation_cancelled(const int *flag)
{
    lock();int stop=*flag;unlock();return stop;
}
static int scan_cancelled(void *context) { return operation_cancelled(context); }
static int connection_cancelled(void *context)
{
    return operation_cancelled(((Connection *)context)->cancelled);
}
static int connection_io(Connection *c,void *data,size_t length,int sending)
{
#ifdef _WIN32
    DWORD error=asb_channel_transfer(c->channel,data,length,sending,connection_cancelled,c);
    return error==ERROR_CANCELLED?ASB_FILES_CANCELLED:error==ERROR_TIMEOUT?ASB_FILES_TIMEOUT:error?ASB_FILES_PIPE:0;
#else
    return asb_mac_channel_transfer(c->channel,data,length,sending,connection_cancelled,c);
#endif
}
static int connection_read(void *context,void *p,size_t n)
{
    return connection_io(context,p,n,0);
}
static int connection_write(void *context,const void *p,size_t n)
{
    return connection_io(context,(void *)p,n,1);
}
static void progress(void *context,uint64_t bytes,uint64_t size,uint64_t files)
{
    Job *job=((Connection *)context)->job;lock();
    if (!bytes && !files) { job->current=0;job->current_total=size; }
    if (job->mode==ASB_FILES_FILE) { job->total=size;job->total_known=1; }
    job->bytes+=bytes;job->current+=bytes;job->files+=files;unlock();
}

static int pending_job(const Job *job) { return job->running || job->queued; }

ASB_API int asb_file_pending(uint64_t id)
{
    int pending=0;
    lock();
    for (Job *job=jobs;job;job=job->next) if ((!id || job->target.id==id) && pending_job(job)) { pending=1;break; }
    unlock();return pending;
}

static void *cancel_job(Job *job)
{
    if (!pending_job(job)) return NULL;
    job->cancelled=1;
    if (job->queued) {
        job->queued=0;job->error=ASB_FILES_CANCELLED;job->ended=milliseconds();
#ifndef _WIN32
        void *channel=job->target.channel;job->target.channel=NULL;return channel;
#endif
    }
    return NULL;
}

static unsigned cancel_work(uint64_t id,void **channels)
{
    unsigned count=0;
    for (Job *job=jobs;job;job=job->next) if (!id || job->target.id==id) {
        void *channel=cancel_job(job);if (channel) channels[count++]=channel;
    }
    for (Browse *b=browsing;b;b=b->next) if (!id || b->id==id) b->cancelled=1;
    return count;
}

#ifdef _WIN32
static int pending_work(void)
{
    for (Job *job=jobs;job;job=job->next) if (pending_job(job)) return 1;
    if (browsing) return 1;
    return 0;
}
#endif

static void release_host_if_idle(void)
{
#ifdef _WIN32
    if (stopping && !pending_work() && host_token) { CloseHandle(host_token);host_token=NULL; }
#endif
}

static void trim_history(void)
{
    unsigned count=0;
    for (Job *job=jobs;job;job=job->next) if (pending_job(job)) ++count;
    Job **link=&jobs;
    while (*link) {
        Job *job=*link;
        if (!pending_job(job) && ++count>ASB_FILE_BATCH_MAX) { *link=job->next;free(job); }
        else link=&job->next;
    }
}

static Job *next_job(uint64_t vm)
{
    Job *next=NULL;
    for (Job *job=jobs;job;job=job->next)
        if (job->queued && job->target.id==vm && (!next || job->sequence<next->sequence)) next=job;
    if (next) { next->queued=0;next->running=1;next->started=milliseconds(); }
    return next;
}

static Job *run_job(Job *job)
{
    uint32_t error=0;uint64_t skipped=0;Channel channel=BAD_CHANNEL;
    int access=0;
    lock();int stop=job->cancelled;unlock();
    if (stop) error=ASB_FILES_CANCELLED;
    if (!error && job->direction==ASB_FILES_SEND && job->mode==ASB_FILES_DIRECTORY && job->link_policy==ASB_FILES_LINKS_REJECT) {
        int scan_access=host_access();
        if (!scan_access) error=ASB_FILES_DENIED;
        else { error=asb_files_check_links(job->host,scan_cancelled,&job->cancelled);host_access_end(scan_access); }
    }
    if (!error && operation_cancelled(&job->cancelled)) error=ASB_FILES_CANCELLED;
    if (!error) {
        channel=connect_channel(&job->target);
        if (channel==BAD_CHANNEL) error=ASB_FILES_NOT_READY;
    }
    if (!error && operation_cancelled(&job->cancelled)) error=ASB_FILES_CANCELLED;
    if (!error) {
        access=host_access();if (!access) error=ASB_FILES_DENIED;
    }
    if (!error) {
        Connection context={channel,job,&job->cancelled};AsbFilesStream stream={&context,connection_read,connection_write,connection_cancelled,progress};
        error=asb_files_transfer(&stream,job->direction,job->mode,job->host,job->guest,job->link_policy,&skipped);
    }
    if (access) host_access_end(access);
    if (channel!=BAD_CHANNEL) close_channel(channel);
#ifndef _WIN32
    asb_mac_channel_release(job->target.channel);
#endif
    lock();
    if (error && job->cancelled) error=ASB_FILES_CANCELLED;
    if (error==ASB_FILES_LINKS_PRESENT && job->link_policy==ASB_FILES_LINKS_SKIP) {
        error=0;++skipped;job->bytes=0;job->files=0;job->current=0;job->current_total=0;
    }
    job->error=error;job->running=0;job->ended=milliseconds();job->links_skipped=skipped;
    if (!error) { job->total=job->bytes;job->total_known=1; }
    Job *next=next_job(job->target.id);trim_history();release_host_if_idle();signal_changed();unlock();return next;
}

#ifdef _WIN32
static DWORD WINAPI job_thread(void *context) { for (Job *job=context;job;job=run_job(job)) {} return 0; }
#else
static void *job_thread(void *context) { for (Job *job=context;job;job=run_job(job)) {} return NULL; }
#endif

static int guest_browsing(uint64_t vm)
{
    for (Browse *b=browsing;b;b=b->next) if (b->guest && b->id==vm) return 1;
    return 0;
}

static uint32_t begin_browse(const AsbFilesTarget *target,Browse *browse)
{
    lock();
    uint32_t error=availability(active_run_slot(target));
    if (error) { unlock();return error; }
    if (browse_count>=FILE_BROWSE_MAX || (browse->guest && guest_browsing(target->id))) { unlock();return ASB_FILES_BUSY; }
    browse->next=browsing;browsing=browse;++browse_count;unlock();return 0;
}

static void end_browse(Browse *browse)
{
    Browse **link=&browsing;while (*link!=browse) link=&(*link)->next;
    *link=browse->next;--browse_count;release_host_if_idle();signal_changed();
}

static void free_jobs(Job *job)
{
    while (job) { Job *next=job->next;free(job);job=next; }
}

static uint32_t start_jobs(const AsbFilesTarget *target,const AsbFileRequest *request,char **out)
{
    int batch=!strcmp(request->operation,"file_transfer_batch");
    const char *direction=request->direction;
    if (!direction || !request->host_path || !*request->host_path || !request->guest_path || !*request->guest_path || strlen(request->guest_path)>=ASB_FILES_PATH_MAX ||
        (batch && (!request->items || !request->item_count || request->item_count>ASB_FILE_BATCH_MAX))) return ASB_FILES_INVALID;
    uint32_t d=!strcmp(direction,"toGuest")?ASB_FILES_SEND:!strcmp(direction,"fromGuest")?ASB_FILES_RECEIVE:0;
    if (!d) return ASB_FILES_INVALID;
    lock();uint32_t e=availability(active_run_slot(target));unlock();
    if (e) return e;
    char home[ASB_FILES_PATH_MAX],path[ASB_FILES_PATH_MAX];
    if (!host_home(home)) return ASB_FILES_DENIED;
    e=asb_files_resolve(home,request->host_path,path);if (e) return e;
#ifdef _WIN32
    int host_windows=1,guest_windows=!_wcsicmp(target->os_type,L"Windows");
#else
    int host_windows=0,guest_windows=!strcasecmp(target->os_type,"Windows");
#endif
    unsigned count=batch?request->item_count:1;Job *first=NULL,**tail=&first;
    for (unsigned i=0;i<count;++i) {
        const char *mode=batch?request->items[i].mode:request->mode;
        uint32_t m=mode && !strcmp(mode,"file")?ASB_FILES_FILE:mode && !strcmp(mode,"directory")?ASB_FILES_DIRECTORY:0;
        if (!m) { free_jobs(first);return ASB_FILES_INVALID; }
        Job *job=calloc(1,sizeof(*job));if (!job) { free_jobs(first);return ASB_FILES_MEMORY; }
        *tail=job;tail=&job->next;job->target=*target;job->direction=d;job->mode=m;job->id=asb_vm_id_new();
        job->link_policy=request->skip_symbolic_links?ASB_FILES_LINKS_SKIP:ASB_FILES_LINKS_REJECT;
        if (!job->id) { free_jobs(first);return ASB_FILES_MEMORY; }
        if (batch) {
            const char *name=request->items[i].name;
            if (!asb_files_valid_child(name,host_windows || guest_windows) ||
                !asb_files_join_path(job->host,path,name,host_windows,host_windows?'\\':'/') ||
                !asb_files_join_path(job->guest,request->guest_path,name,guest_windows,guest_windows?'\\':'/')) { free_jobs(first);return ASB_FILES_INVALID; }
        } else {
            memcpy(job->host,path,strlen(path)+1);memcpy(job->guest,request->guest_path,strlen(request->guest_path)+1);
        }
    }
    lock();
    if ((e=availability(active_run_slot(target)))!=0) { unlock();free_jobs(first);return e; }
    unsigned pending=0;int active=0;
    for (Job *job=jobs;job;job=job->next) if (pending_job(job)) { ++pending;if (job->target.id==target->id) active=1; }
    if (count>ASB_FILE_BATCH_MAX-pending) { unlock();free_jobs(first);return ASB_FILES_BUSY; }
    ApiJsonBuffer j={.limit=FILE_JSON_MAX};if (batch) api_json_text(&j,"{\"transfers\":[");
    for (Job *job=first;job;job=job->next) {
        job->sequence=++sequence;job->queued=1;
        if (!active && job==first) { job->queued=0;job->running=1;job->started=milliseconds(); }
        if (job!=first) api_json_text(&j,",");job_json(&j,job);
    }
    if (batch) api_json_text(&j,"]}");
    if (j.failed || !j.bytes) { free(j.bytes);unlock();free_jobs(first);return ASB_FILES_MEMORY; }
#ifndef _WIN32
    for (Job *job=first;job;job=job->next) asb_mac_channel_retain(job->target.channel);
    pthread_t worker;int started=active || pthread_create(&worker,NULL,job_thread,first)==0;
    if (started && !active) pthread_detach(worker);
    if (!started) for (Job *job=first;job;job=job->next) asb_mac_channel_release(job->target.channel);
#else
    HANDLE worker=active?NULL:CreateThread(NULL,0,job_thread,first,0,NULL);int started=active || worker!=NULL;if (worker) CloseHandle(worker);
#endif
    if (!started) { free(j.bytes);unlock();free_jobs(first);return ASB_FILES_MEMORY; }
    while (first) { Job *next=first->next;first->next=jobs;jobs=first;first=next; }
    trim_history();
    unlock();return result(&j,out);
}

typedef struct { char *name;AsbFilesInfo info; } ListedEntry;
typedef struct {
    ApiJsonBuffer json;Browse *browse;unsigned offset,limit,seen,returned,capacity;
    int hide_hidden,sort,windows,size_filter,date_filter;
    uint64_t min_size,max_size;int64_t min_modified,max_modified;
    const char *search,*exact_name;ListedEntry *entries;
} Listing;

typedef struct {
    Browse browse;
    AsbFilesTarget target;
    Listing listing;
    int default_path,remember_directory,done;
    unsigned refs;
    uint32_t error;
    char *result;
    char path[ASB_FILES_PATH_MAX],search[ASB_FILES_PATH_MAX],exact_name[ASB_FILES_PATH_MAX];
} BrowseWork;

static int name_matches(const char *name,const char *query,int exact,int insensitive)
{
    if (!query || !*query) return 1;
    if (!insensitive) return exact?!strcmp(name,query):strstr(name,query)!=NULL;
#ifdef _WIN32
    wchar_t wide[ASB_FILES_PATH_MAX],needle[ASB_FILES_PATH_MAX];
    int n=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,name,-1,wide,ASB_FILES_PATH_MAX),
        m=MultiByteToWideChar(CP_UTF8,MB_ERR_INVALID_CHARS,query,-1,needle,ASB_FILES_PATH_MAX);
    if (!n || !m) return 0;
    if (exact) return CompareStringOrdinal(wide,n-1,needle,m-1,TRUE)==CSTR_EQUAL;
    for (int i=0;i<=n-m;++i) if (CompareStringOrdinal(wide+i,m-1,needle,m-1,TRUE)==CSTR_EQUAL) return 1;
    return 0;
#else
    CFStringRef a=CFStringCreateWithCString(NULL,name,kCFStringEncodingUTF8),b=CFStringCreateWithCString(NULL,query,kCFStringEncodingUTF8);
    int match=a && b && (exact?CFStringCompare(a,b,kCFCompareCaseInsensitive)==kCFCompareEqualTo:CFStringFind(a,b,kCFCompareCaseInsensitive).location!=kCFNotFound);
    if (a) CFRelease(a);if (b) CFRelease(b);return match;
#endif
}

static int emit_entry(Listing *list,const char *name,const AsbFilesInfo *info)
{
    if (list->returned++) api_json_text(&list->json,",");
    api_json_text(&list->json,"{\"name\":");api_json_quote(&list->json,name);api_json_text(&list->json,",\"type\":");
    api_json_quote(&list->json,info->type==ASB_FILES_DIRECTORY?"directory":info->type==ASB_FILES_FILE?"file":"other");
    if (info->type==ASB_FILES_SYMLINK) api_json_text(&list->json,",\"symbolicLink\":true");
    char numbers[104];snprintf(numbers,sizeof(numbers),",\"size\":%llu,\"modifiedMs\":",(unsigned long long)(info->type==ASB_FILES_FILE?info->size:0));api_json_text(&list->json,numbers);
    if (info->modified_ms==ASB_FILES_MODIFIED_UNKNOWN) api_json_text(&list->json,"null}");
    else { snprintf(numbers,sizeof(numbers),"%lld}",(long long)info->modified_ms);api_json_text(&list->json,numbers); }
    return list->json.failed?ASB_FILES_MEMORY:0;
}

static int listing_entry(void *context,const char *name,const AsbFilesInfo *info)
{
    Listing *list=context;
    if (operation_cancelled(&list->browse->cancelled)) return ASB_FILES_CANCELLED;
    if (list->exact_name && *list->exact_name) {
        if (!name_matches(name,list->exact_name,1,list->windows)) return 0;
    } else if (list->hide_hidden && (info->hidden || name[0]=='.')) return 0;
    if (!name_matches(name,list->search,0,1)) return 0;
    if (list->size_filter && (info->type!=ASB_FILES_FILE || info->size<list->min_size || info->size>list->max_size)) return 0;
    if (list->date_filter && (info->modified_ms==ASB_FILES_MODIFIED_UNKNOWN || info->modified_ms<list->min_modified || info->modified_ms>list->max_modified)) return 0;
    if (list->seen==UINT_MAX) return ASB_FILES_MEMORY;
    if (!list->sort) {
        if (list->seen++<list->offset || list->returned>=list->limit) return 0;
        return emit_entry(list,name,info);
    }
    if (list->seen==list->capacity) {
        unsigned capacity=list->capacity?list->capacity*2:512;
        if (capacity<=list->capacity || (size_t)capacity>SIZE_MAX/sizeof(*list->entries)) return ASB_FILES_MEMORY;
        ListedEntry *entries=realloc(list->entries,(size_t)capacity*sizeof(*entries));if (!entries) return ASB_FILES_MEMORY;
        list->entries=entries;list->capacity=capacity;
    }
    size_t length=strlen(name)+1;char *copy=malloc(length);if (!copy) return ASB_FILES_MEMORY;memcpy(copy,name,length);
    list->entries[list->seen++]=(ListedEntry){copy,*info};return 0;
}

static int compare_entries(const ListedEntry *a,const ListedEntry *b,int size,int descending)
{
    int a_known=size?a->info.type==ASB_FILES_FILE:a->info.modified_ms!=ASB_FILES_MODIFIED_UNKNOWN;
    int b_known=size?b->info.type==ASB_FILES_FILE:b->info.modified_ms!=ASB_FILES_MODIFIED_UNKNOWN;
    if (a_known!=b_known) return a_known?-1:1;
    int order=0;
    if (a_known) order=size?(a->info.size>b->info.size)-(a->info.size<b->info.size):
        (a->info.modified_ms>b->info.modified_ms)-(a->info.modified_ms<b->info.modified_ms);
    return order?(descending?-order:order):strcmp(a->name,b->name);
}
static int size_asc(const void *a,const void *b) { return compare_entries(a,b,1,0); }
static int size_desc(const void *a,const void *b) { return compare_entries(a,b,1,1); }
static int date_asc(const void *a,const void *b) { return compare_entries(a,b,0,0); }
static int date_desc(const void *a,const void *b) { return compare_entries(a,b,0,1); }

static int size_bound(const char *value,uint64_t *out)
{
    if (!value || !*value) return 1;
    if (*value<'0' || *value>'9') return 0;
    char *end;errno=0;unsigned long long n=strtoull(value,&end,10);
    if (errno || *end) return 0;*out=n;return 1;
}

static int date_bound(const char *value,int64_t *out)
{
    if (!value || !*value) return 1;
    char *end;errno=0;long long n=strtoll(value,&end,10);
    if (errno || end==value || *end) return 0;*out=n;return 1;
}

static void listing_free(Listing *list)
{
    if (list->entries) for (unsigned i=0;i<list->seen;++i) free(list->entries[i].name);
    free(list->entries);free(list->json.bytes);
}

static uint32_t execute_browse(BrowseWork *work,char **out)
{
    const AsbFilesTarget *target=&work->target;Browse *browse=&work->browse;int guest=browse->guest;
    Listing list=work->listing;
    char path[ASB_FILES_PATH_MAX],remembered[ASB_FILES_PATH_MAX];uint32_t error=0;
    const char *input=work->path;
    if (work->remember_directory && work->default_path) {
        lock();unsigned slot=active_run_slot(target);
        if (slot<FILE_VM_COUNT) { memcpy(remembered,active_runs[slot].directories[guest],sizeof(remembered));input=remembered; }
        unlock();
    }
    if (operation_cancelled(&browse->cancelled)) error=ASB_FILES_CANCELLED;
    else if (guest) {
        Channel channel=connect_channel(target);
        if (channel==BAD_CHANNEL) error=ASB_FILES_NOT_READY;
        else {
            Connection context={channel,NULL,&browse->cancelled};AsbFilesStream stream={&context,connection_read,connection_write,connection_cancelled,NULL};
            error=asb_files_remote_list(&stream,input,path,sizeof(path),listing_entry,&list);close_channel(channel);
        }
    } else {
        char home[ASB_FILES_PATH_MAX];
        int access=host_access();
        if (!access || !host_home(home)) error=ASB_FILES_DENIED;
        else if (!(error=asb_files_resolve(home,input,path))) error=asb_files_list(path,listing_entry,&list);
        if (access) host_access_end(access);
    }
    if (operation_cancelled(&browse->cancelled)) error=ASB_FILES_CANCELLED;
    if (!error && list.sort && list.seen) {
        int (*compare)(const void *,const void *)=list.sort==1?size_asc:list.sort==2?size_desc:list.sort==3?date_asc:date_desc;
        qsort(list.entries,list.seen,sizeof(*list.entries),compare);
        for (unsigned i=list.offset;i<list.seen && list.returned<list.limit;++i) {
            if (operation_cancelled(&browse->cancelled)) { error=ASB_FILES_CANCELLED;break; }
            if ((error=emit_entry(&list,list.entries[i].name,&list.entries[i].info))!=0) break;
        }
    }
    ApiJsonBuffer j={.limit=FILE_JSON_MAX};
    if (!error) {
        api_json_text(&j,"{\"path\":");api_json_quote(&j,path);api_json_text(&j,",\"entries\":[");
        if (list.json.bytes) api_json_text(&j,list.json.bytes);
        char numbers[96];snprintf(numbers,sizeof(numbers),"],\"totalEntries\":%u,\"nextOffset\":",list.seen);api_json_text(&j,numbers);
        if (list.offset+list.returned<list.seen) { snprintf(numbers,sizeof(numbers),"%u",list.offset+list.returned);api_json_text(&j,numbers); }
        else api_json_text(&j,"null");api_json_text(&j,"}");
    }
    listing_free(&list);
    if (!error && !j.failed && work->remember_directory) {
        lock();unsigned slot=active_run_slot(target);
        if (!browse->cancelled && slot<FILE_VM_COUNT) memcpy(active_runs[slot].directories[guest],path,strlen(path)+1);
        unlock();
    }
    if (error) { free(j.bytes);return error; }
    return result(&j,out);
}

static void free_browse(BrowseWork *work) { free(work->result);free(work); }

static void finish_browse(BrowseWork *work)
{
    char *json=NULL;uint32_t error=execute_browse(work,&json);
#ifndef _WIN32
    asb_mac_channel_release(work->target.channel);
#endif
    lock();
    work->error=work->browse.cancelled?ASB_FILES_CANCELLED:error;
    work->result=json;work->done=1;end_browse(&work->browse);
    int destroy=!--work->refs;unlock();
    if (destroy) free_browse(work);
}

#ifdef _WIN32
static DWORD WINAPI browse_thread(void *context) { finish_browse(context);return 0; }
#else
static void *browse_thread(void *context) { finish_browse(context);return NULL; }
#endif

static uint32_t list_files(const AsbFilesTarget *target,const AsbFileRequest *request,char **out)
{
    int guest=request->side && !strcmp(request->side,"guest");
    if (!guest && (!request->side || strcmp(request->side,"host"))) return ASB_FILES_INVALID;
    Listing list={0};list.json.limit=FILE_JSON_MAX;list.offset=request->offset;list.limit=request->limit?request->limit:ASB_FILE_LIST_LIMIT;list.hide_hidden=request->hide_hidden;
    list.max_size=UINT64_MAX;list.min_modified=INT64_MIN;list.max_modified=INT64_MAX;
    list.size_filter=(request->min_size && *request->min_size) || (request->max_size && *request->max_size);
    list.date_filter=(request->min_modified && *request->min_modified) || (request->max_modified && *request->max_modified);
    if (!size_bound(request->min_size,&list.min_size) || !size_bound(request->max_size,&list.max_size) || list.min_size>list.max_size ||
        !date_bound(request->min_modified,&list.min_modified) || !date_bound(request->max_modified,&list.max_modified) || list.min_modified>list.max_modified) return ASB_FILES_INVALID;
    if (request->sort && *request->sort) {
        list.sort=!strcmp(request->sort,"sizeAsc")?1:!strcmp(request->sort,"sizeDesc")?2:!strcmp(request->sort,"dateAsc")?3:!strcmp(request->sort,"dateDesc")?4:0;
        if (!list.sort) return ASB_FILES_INVALID;
    }
#ifdef _WIN32
    list.windows=!guest || !_wcsicmp(target->os_type,L"Windows");
#else
    list.windows=guest && !strcasecmp(target->os_type,"Windows");
#endif
    const char *path=request->path?request->path:"",*search=request->search?request->search:"",*exact=request->exact_name?request->exact_name:"";
    if (list.limit>ASB_FILE_LIST_LIMIT || list.offset>FILE_LIST_OFFSET_MAX || strlen(path)>=ASB_FILES_PATH_MAX || strlen(search)>=ASB_FILES_PATH_MAX || strlen(exact)>=ASB_FILES_PATH_MAX) return ASB_FILES_INVALID;
    BrowseWork *work=calloc(1,sizeof(*work));if (!work) return ASB_FILES_MEMORY;
    work->target=*target;work->browse.id=target->id;work->browse.guest=guest;work->refs=2;
    work->default_path=!request->path;work->remember_directory=request->remember_directory;
    memcpy(work->path,path,strlen(path)+1);memcpy(work->search,search,strlen(search)+1);memcpy(work->exact_name,exact,strlen(exact)+1);
    list.browse=&work->browse;list.search=work->search;list.exact_name=work->exact_name;work->listing=list;
    uint32_t error=begin_browse(target,&work->browse);if (error) { free_browse(work);return error; }
#ifdef _WIN32
    HANDLE thread=CreateThread(NULL,0,browse_thread,work,0,NULL);int started=thread!=NULL;if (thread) CloseHandle(thread);
#else
    asb_mac_channel_retain(work->target.channel);
    pthread_t thread;int started=pthread_create(&thread,NULL,browse_thread,work)==0;
    if (started) pthread_detach(thread);else asb_mac_channel_release(work->target.channel);
#endif
    lock();
    if (!started) { end_browse(&work->browse);unlock();free_browse(work);return ASB_FILES_MEMORY; }
    while (!work->done && !work->browse.cancelled) wait_changed(1000);
    error=work->browse.cancelled?ASB_FILES_CANCELLED:work->error;
    if (!error) { *out=work->result;work->result=NULL; }
    int destroy=!--work->refs;unlock();
    if (destroy) free_browse(work);
    return error;
}

ASB_API uint32_t asb_file_execute(const AsbFilesTarget *target,const AsbFileRequest *request,char **out)
{
    *out=NULL;if (!target || !target->id || !request || !request->operation) return ASB_FILES_INVALID;
    if (!strcmp(request->operation,"file_list")) return list_files(target,request,out);
    if (!strcmp(request->operation,"file_transfer_start") || !strcmp(request->operation,"file_transfer_batch")) return start_jobs(target,request,out);
    int clear=!strcmp(request->operation,"file_transfer_clear"),list=clear || !strcmp(request->operation,"file_transfer_list"),cancel=!strcmp(request->operation,"file_transfer_cancel");
    if (!list && !cancel && strcmp(request->operation,"file_transfer_status")) return ASB_FILES_INVALID;
    ApiJsonBuffer j={.limit=FILE_JSON_MAX};unsigned count=0;void *channel=NULL;lock();
    if (list) api_json_text(&j,"{\"transfers\":[");
    for (Job *job=jobs;job;job=job->next) {
        if (job->target.id!=target->id || (!list && job->id!=request->transfer_id)) continue;
        if (clear && !pending_job(job)) job->cleared=1;
        if (list && (clear || request->hide_cleared) && job->cleared) continue;
        if (cancel) channel=cancel_job(job);
        if (count++) api_json_text(&j,",");job_json(&j,job);
    }
    if (list) api_json_text(&j,"]}");if (cancel) trim_history();unlock();
#ifndef _WIN32
    asb_mac_channel_release(channel);
#else
    (void)channel;
#endif
    if (!list && !count) { free(j.bytes);return ASB_FILES_NOT_FOUND; }
    return result(&j,out);
}

ASB_API void asb_file_forget(uint64_t id)
{
    void *channels[ASB_FILE_BATCH_MAX];
    lock();
    if (!id) stopping=1;
    unsigned slot=run_slot(id);
    if (slot<FILE_VM_COUNT) memset(&active_runs[slot],0,sizeof(active_runs[slot]));
    unsigned count=cancel_work(id,channels);
    trim_history();release_host_if_idle();signal_changed();
    unlock();
#ifndef _WIN32
    for (unsigned i=0;i<count;++i) asb_mac_channel_release(channels[i]);
#else
    (void)count;
#endif
}

#define FILE_REQUEST_TOKENS 128
#define FILE_ITEM_TOKENS 5
#define FILE_BATCH_TOKENS (FILE_REQUEST_TOKENS+ASB_FILE_BATCH_MAX*FILE_ITEM_TOKENS)

static uint32_t file_string(const ApiJson *json,int object,const wchar_t *name,const char **out)
{
    int token=api_json_field(json,object,name);
    if (token==-1) return 0;
    *out=api_json_string_utf8(json,token);
    if (!*out) return errno==ENOMEM?ASB_FILES_MEMORY:ASB_FILES_INVALID;
    return strlen(*out)<ASB_FILES_PATH_MAX?0:ASB_FILES_INVALID;
}

ASB_API uint32_t asb_file_execute_parsed(const AsbFilesTarget *target,const wchar_t *operation,const ApiJson *json,uint64_t id,char **out)
{
    *out=NULL;
    int batch=!wcscmp(operation,L"file_transfer_batch");
    const ApiJsonToken *tokens=json->tokens;
    if (tokens[0].type!=API_JSON_OBJECT || json->count>(batch?FILE_BATCH_TOKENS:FILE_REQUEST_TOKENS)) return ASB_FILES_INVALID;
    errno=0;
    char *op=api_json_narrow(operation,wcslen(operation));
    if (!op) return errno==ENOMEM?ASB_FILES_MEMORY:ASB_FILES_INVALID;
    if (strlen(op)>=ASB_API_OPERATION_CAPACITY) { free(op);return ASB_FILES_INVALID; }
    AsbFileRequest request={0};
    request.operation=op;
    const char *transfer=NULL;
    const struct { const wchar_t *key;const char **value; } fields[]={
        {L"side",&request.side},{L"path",&request.path},{L"direction",&request.direction},{L"mode",&request.mode},
        {L"hostPath",&request.host_path},{L"guestPath",&request.guest_path},{L"transferId",&transfer},
        {L"search",&request.search},{L"exactName",&request.exact_name},{L"sort",&request.sort},
        {L"minSize",&request.min_size},{L"maxSize",&request.max_size},{L"minModified",&request.min_modified},{L"maxModified",&request.max_modified}
    };
    uint32_t error=0;
    int offset=0,limit=0,field=api_json_field(json,0,L"offset");
    if (field!=-1 && (!api_json_int(json,field,&offset) || offset<0)) error=ASB_FILES_INVALID;
    field=api_json_field(json,0,L"limit");if (field!=-1 && (!api_json_int(json,field,&limit) || limit<1)) error=ASB_FILES_INVALID;
    field=api_json_field(json,0,L"hideHidden");if (field!=-1 && !api_json_bool(json,field,&request.hide_hidden)) error=ASB_FILES_INVALID;
    field=api_json_field(json,0,L"hideCleared");if (field!=-1 && !api_json_bool(json,field,&request.hide_cleared)) error=ASB_FILES_INVALID;
    field=api_json_field(json,0,L"skipSymbolicLinks");if (field!=-1 && !api_json_bool(json,field,&request.skip_symbolic_links)) error=ASB_FILES_INVALID;
    field=api_json_field(json,0,L"rememberDirectory");if (field!=-1 && (!api_json_bool(json,field,&request.remember_directory) || wcscmp(operation,L"file_list"))) error=ASB_FILES_INVALID;
    for (size_t i=0;!error && i<sizeof(fields)/sizeof(*fields);++i)
        error=file_string(json,0,fields[i].key,fields[i].value);
    request.transfer_id=id?id:asb_file_id_parse(transfer);
    request.offset=(unsigned)offset;request.limit=(unsigned)limit;
    AsbFileItem *items=NULL;
    if (batch && !error) {
        int array=api_json_field(json,0,L"items");
        if (array<0 || tokens[array].type!=API_JSON_ARRAY) error=ASB_FILES_INVALID;
        else if (!(items=calloc(ASB_FILE_BATCH_MAX,sizeof(*items)))) error=ASB_FILES_MEMORY;
        else for (int item=array+1;!error && item<tokens[array].next;item=tokens[item].next) {
            if (request.item_count==ASB_FILE_BATCH_MAX || tokens[item].type!=API_JSON_OBJECT) { error=ASB_FILES_INVALID;break; }
            AsbFileItem *entry=&items[request.item_count++];
            error=file_string(json,item,L"name",&entry->name);
            if (!error) error=file_string(json,item,L"mode",&entry->mode);
            if (!error && (!entry->name || !entry->mode)) error=ASB_FILES_INVALID;
        }
        request.items=items;
    }
    if (!error) error=asb_file_execute(target,&request,out);
    for (unsigned i=0;i<request.item_count;++i) { free((void *)items[i].name);free((void *)items[i].mode); }
    free(items);
    for (size_t i=0;i<sizeof(fields)/sizeof(*fields);++i) free((void *)*fields[i].value);
    free(op);return error;
}

ASB_API uint32_t asb_file_execute_json(const AsbFilesTarget *target,const wchar_t *operation,const wchar_t *body,uint64_t id,char **out)
{
    *out=NULL;
    if (body) {
        size_t length=wcslen(body);if (length>ASB_API_BODY_MAX) return ASB_FILES_LIMIT;
        errno=0;
        char *utf8=api_json_narrow(body,length);if (!utf8) return errno==ENOMEM?ASB_FILES_MEMORY:ASB_FILES_INVALID;
        size_t bytes=strlen(utf8);free(utf8);if (bytes>ASB_API_BODY_MAX) return ASB_FILES_LIMIT;
    }
    ApiJsonToken local_tokens[FILE_REQUEST_TOKENS],*tokens=local_tokens;ApiJson json;
    int batch=!wcscmp(operation,L"file_transfer_batch"),capacity=batch?FILE_BATCH_TOKENS:FILE_REQUEST_TOKENS;
    if (batch && !(tokens=calloc((size_t)capacity,sizeof(*tokens)))) return ASB_FILES_MEMORY;
    uint32_t error=api_json_parse(&json,body && *body?body:L"{}",tokens,capacity)?
        asb_file_execute_parsed(target,operation,&json,id,out):ASB_FILES_INVALID;
    if (batch) free(tokens);
    return error;
}

#ifndef _WIN32
uint32_t asb_file_execute_utf8(const AsbFilesTarget *target,const char *operation,const char *body,uint64_t id,char **out)
{
    *out=NULL;if (body && strlen(body)>ASB_API_BODY_MAX) return ASB_FILES_LIMIT;
    wchar_t *op=api_json_wide(operation);
    wchar_t *json=op?api_json_wide(body && *body?body:"{}"):NULL;
    uint32_t error=json?asb_file_execute_json(target,op,json,id,out):errno==ENOMEM?ASB_FILES_MEMORY:ASB_FILES_INVALID;
    free(op);free(json);return error;
}
#endif

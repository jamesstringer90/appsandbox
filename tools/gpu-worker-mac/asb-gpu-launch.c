#include "asb-mach-rendezvous.h"
#include "asb-gpu-host-readiness.h"

#include <bsm/libbsm.h>
#include <errno.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <time.h>

static volatile sig_atomic_t stopping;
static char helper[PATH_MAX], qemu[PATH_MAX], worker[PATH_MAX];
static const char helper_suffix[] = "/Contents/Helpers/asb-gpu-launch";
static const char pool_name[] = "/gpupv-primary-surfaces.bin";
static const char ivshmem_name[] = "/ivshmem.bin";
static const char worker_env_arg[] = "--worker-exec";
static char *base_environment[] = {
    "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "LANG=en_US.UTF-8", NULL
};

static void stop(int signum)
{
    stopping = signum;
}

static uint64_t milliseconds(void)
{
    struct timespec value = {0};
    clock_gettime(CLOCK_MONOTONIC, &value);
    return (uint64_t)value.tv_sec * 1000 + (uint64_t)value.tv_nsec / 1000000;
}

static bool bundle_paths(void)
{
    uint32_t length = sizeof(helper);
    char path[PATH_MAX];
    if (_NSGetExecutablePath(path, &length) || !realpath(path, helper))
        return false;
    size_t bytes = strlen(helper), suffix = sizeof(helper_suffix) - 1;
    if (bytes <= suffix || strcmp(helper + bytes - suffix, helper_suffix))
        return false;
    int q = snprintf(qemu, sizeof(qemu), "%.*s/Contents/Resources/qemu/bin/qemu-system-aarch64",
        (int)(bytes - suffix), helper);
    int w = snprintf(worker, sizeof(worker), "%.*s/Contents/Resources/metal-gpu/asb-metal-gpu-worker",
        (int)(bytes - suffix), helper);
    return q > 0 && (size_t)q < sizeof(qemu) && w > 0 && (size_t)w < sizeof(worker);
}

static int spawn(pid_t *child, const char *path, char *const *args, char *const *env,
    int child_input, int child_output, int child_error)
{
    posix_spawnattr_t attributes;
    int status = posix_spawnattr_init(&attributes);
    if (status)
        return status;
    status = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawn_file_actions_t actions;
    if (!status)
        status = posix_spawn_file_actions_init(&actions);
    if (!status) {
        status = posix_spawn_file_actions_adddup2(&actions, child_input, STDIN_FILENO);
        if (!status)
            status = posix_spawn_file_actions_adddup2(&actions, child_output, STDOUT_FILENO);
        if (!status)
            status = posix_spawn_file_actions_adddup2(&actions, child_error, STDERR_FILENO);
        if (!status)
            status = posix_spawn(child, path, &actions, &attributes, args, env);
        posix_spawn_file_actions_destroy(&actions);
    }
    posix_spawnattr_destroy(&attributes);
    return status;
}

static void terminate_children(pid_t qemu_pid, pid_t worker_pid)
{
    pid_t children[] = {qemu_pid, worker_pid};
    for (unsigned i = 0; i < 2; ++i)
        if (children[i] > 0)
            kill(children[i], SIGTERM);
    const uint64_t deadline = milliseconds() + 2000;
    while ((children[0] > 0 || children[1] > 0) && milliseconds() < deadline) {
        for (unsigned i = 0; i < 2; ++i) {
            if (children[i] <= 0)
                continue;
            pid_t result = waitpid(children[i], NULL, WNOHANG);
            if (result > 0 || (result < 0 && errno == ECHILD))
                children[i] = 0;
        }
        if (children[0] > 0 || children[1] > 0)
            poll(NULL, 0, 25);
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (children[i] > 0) {
            kill(children[i], SIGKILL);
            while (waitpid(children[i], NULL, 0) < 0 && errno == EINTR) {}
        }
    }
}

static bool supported(char *path)
{
    int fds[2];
    int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (null_fd < 0)
        return false;
    if (pipe(fds)) {
        close(null_fd);
        return false;
    }
    char *args[] = {path, ASB_GPU_RENDEZVOUS_VERSION_ARG, NULL};
    pid_t child = 0;
    int status = spawn(&child, path, args, base_environment, null_fd, fds[1], null_fd);
    close(null_fd);
    close(fds[1]);
    if (status) {
        close(fds[0]);
        return false;
    }
    char response[sizeof(ASB_GPU_RENDEZVOUS_VERSION_TEXT)];
    size_t used = 0;
    bool eof = false, exited = false;
    uint64_t deadline = milliseconds() + 2000;
    while (!stopping && milliseconds() < deadline) {
        if (eof) {
            pid_t result = waitpid(child, &status, WNOHANG);
            if (result == child) {
                exited = true;
                break;
            }
            if (result < 0 && errno != EINTR)
                break;
            poll(NULL, 0, 10);
            continue;
        }
        struct pollfd fd = { .fd = fds[0], .events = POLLIN };
        int ready = poll(&fd, 1, 50);
        if (ready < 0 && errno == EINTR)
            continue;
        if (ready <= 0) {
            if (!ready)
                continue;
            break;
        }
        ssize_t count = read(fds[0], response + used, sizeof(response) - used);
        if (count < 0 && errno == EINTR)
            continue;
        if (count < 0)
            break;
        if (!count)
            eof = true;
        else if ((used += count) == sizeof(response))
            break;
    }
    close(fds[0]);
    if (!exited)
        terminate_children(child, 0);
    return exited && WIFEXITED(status) && !WEXITSTATUS(status) &&
        used == sizeof(ASB_GPU_RENDEZVOUS_VERSION_TEXT)-1 &&
        !memcmp(response, ASB_GPU_RENDEZVOUS_VERSION_TEXT, used);
}

static bool number(const char *text, uint64_t *result)
{
    if (*text < '0' || *text > '9')
        return false;
    char *end;
    errno = 0;
    *result = strtoull(text, &end, 10);
    return !errno && !*end;
}

static int file_in_pool(char *result, size_t size, const char *pool, const char *name)
{
    size_t length = strlen(pool), ending = sizeof(pool_name) - 1;
    if (pool[0] != '/' || length <= ending || strcmp(pool + length - ending, pool_name))
        return 0;
    int written = snprintf(result, size, "%.*s%s", (int)(length - ending), pool, name);
    return written > 0 && (size_t)written < size;
}

static int worker_exec(const char *uid_string, const char *gid_string, char *ivshmem, char *pool)
{
    uint64_t uid, gid;
    char log_path[PATH_MAX], expected_ivshmem[PATH_MAX];
    if (geteuid() || !number(uid_string, &uid) || !uid || uid > UINT32_MAX ||
        !number(gid_string, &gid) || gid > UINT32_MAX ||
        !file_in_pool(log_path, sizeof(log_path), pool, "/gpu-worker.log") ||
        !file_in_pool(expected_ivshmem, sizeof(expected_ivshmem), pool, ivshmem_name) ||
        strcmp(ivshmem, expected_ivshmem))
        return 2;
    struct passwd *pw = getpwuid((uid_t)uid);
    if (!pw || pw->pw_gid != (gid_t)gid ||
        setenv("HOME", pw->pw_dir, 1) || setenv("USER", pw->pw_name, 1) ||
        setenv("LOGNAME", pw->pw_name, 1) || setenv("SHELL", pw->pw_shell, 1) ||
        initgroups(pw->pw_name, (gid_t)gid) ||
        setgid((gid_t)gid) || setuid((uid_t)uid) ||
        getuid() != uid || geteuid() != uid || getgid() != gid || getegid() != gid ||
        setuid(0) != -1)
        return 2;
    int fd = open(log_path, O_CREAT | O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return 2;
    int failed = dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0;
    close(fd);
    if (failed)
        return 2;
    char *args[] = {worker, ivshmem, pool, NULL};
    execv(worker, args);
    perror("exec Metal GPU worker");
    return 2;
}

static mach_port_t rendezvous_slot(unsigned *slot)
{
    mach_port_t task = mach_task_self(), receive = MACH_PORT_NULL;
    mach_port_array_t inherited = NULL;
    mach_msg_type_number_t count = 0;
    if (mach_ports_lookup(task, &inherited, &count) != KERN_SUCCESS)
        return MACH_PORT_NULL;
    unsigned i = 0;
    for (; i < count && inherited[i] != MACH_PORT_NULL; ++i) {}
    bool registered = false;
    if (i < count && i < 3 && mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &receive) == KERN_SUCCESS &&
        mach_port_insert_right(task, receive, receive, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS) {
        inherited[i] = receive;
        registered = mach_ports_register(task, inherited, count) == KERN_SUCCESS;
    }
    for (unsigned j = 0; j < count; ++j)
        if (MACH_PORT_VALID(inherited[j]))
            mach_port_deallocate(task, inherited[j]);
    if (inherited)
        vm_deallocate(task, (vm_address_t)inherited, count * sizeof(*inherited));
    if (!registered && MACH_PORT_VALID(receive)) {
        mach_port_mod_refs(task, receive, MACH_PORT_RIGHT_RECEIVE, -1);
        receive = MACH_PORT_NULL;
    }
    *slot = i;
    return receive;
}

typedef union RendezvousMessage {
    mach_msg_header_t header;
    AsbGpuMachPortMessage port;
    uint8_t bytes[sizeof(AsbGpuMachPortMessage) + MAX_TRAILER_SIZE];
} RendezvousMessage;

static void receive_offer(mach_port_t receive, mach_port_t *direct, mach_port_t *reply,
    pid_t qemu_pid, pid_t worker_pid, uid_t owner)
{
    RendezvousMessage message = {0};
    if (mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT |
        MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT),
        0, sizeof(message), receive, 50, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
        return;
    size_t trailer_offset = (message.header.msgh_size + 3u) & ~3u;
    if (trailer_offset >= sizeof(mach_msg_header_t) &&
        trailer_offset <= sizeof(message) - sizeof(mach_msg_audit_trailer_t)) {
        mach_msg_audit_trailer_t *audit = (void *)(message.bytes + trailer_offset);
        if (audit->msgh_trailer_type == MACH_MSG_TRAILER_FORMAT_0 &&
            audit->msgh_trailer_size >= sizeof(*audit) && audit_token_to_euid(audit->msgh_audit) == owner) {
            pid_t pid = audit_token_to_pid(audit->msgh_audit);
            if (qemu_pid > 0 && pid == qemu_pid && !MACH_PORT_VALID(*direct) &&
                message.header.msgh_id == ASB_GPU_RENDEZVOUS_QEMU &&
                message.header.msgh_size == sizeof(AsbGpuMachPortMessage) &&
                (message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
                message.port.body.msgh_descriptor_count == 1 &&
                message.port.port.type == MACH_MSG_PORT_DESCRIPTOR &&
                message.port.port.disposition == MACH_MSG_TYPE_PORT_SEND &&
                MACH_PORT_VALID(message.port.port.name)) {
                *direct = message.port.port.name;
                message.port.port.name = MACH_PORT_NULL;
            } else if (worker_pid > 0 && pid == worker_pid && !MACH_PORT_VALID(*reply) &&
                message.header.msgh_id == ASB_GPU_RENDEZVOUS_WORKER &&
                message.header.msgh_size == sizeof(mach_msg_header_t) &&
                !(message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
                MACH_MSGH_BITS_REMOTE(message.header.msgh_bits) == MACH_MSG_TYPE_PORT_SEND_ONCE &&
                MACH_PORT_VALID(message.header.msgh_remote_port)) {
                *reply = message.header.msgh_remote_port;
                message.header.msgh_remote_port = MACH_PORT_NULL;
            }
        }
    }
    mach_msg_destroy(&message.header);
}

static void give_worker_port(mach_port_t reply, mach_port_t direct)
{
    AsbGpuMachPortMessage message = {0};
    message.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX;
    message.header.msgh_size = sizeof(message);
    message.header.msgh_remote_port = reply;
    message.header.msgh_id = ASB_GPU_RENDEZVOUS_REPLY;
    message.body.msgh_descriptor_count = 1;
    message.port.name = direct;
    message.port.disposition = MACH_MSG_TYPE_COPY_SEND;
    message.port.type = MACH_MSG_PORT_DESCRIPTOR;
    if (mach_msg(&message.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
        sizeof(message), 0, MACH_PORT_NULL, 100, MACH_PORT_NULL) != MACH_MSG_SUCCESS)
        mach_port_deallocate(mach_task_self(), reply);
}

static bool watch_exit(int queue, pid_t pid)
{
    struct kevent event;
    EV_SET(&event, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    return kevent(queue, &event, 1, NULL, 0, NULL) == 0;
}

static bool watch_signals(int queue)
{
    const int signals[] = {SIGTERM, SIGINT, SIGHUP};
    struct sigaction action = { .sa_handler = stop };
    sigemptyset(&action.sa_mask);
    struct kevent events[3];
    for (unsigned i = 0; i < 3; ++i) {
        if (sigaction(signals[i], &action, NULL))
            return false;
        EV_SET(&events[i], signals[i], EVFILT_SIGNAL, EV_ADD, 0, 0, NULL);
    }
    return kevent(queue, events, 3, NULL, 0, NULL) == 0;
}

static int supervise(char *uid_string, char *gid_string, const char *epoch_string,
    char *ivshmem, char *pool, char **qemu_args)
{
    uint64_t uid, gid, prior_epoch;
    char socket_path[PATH_MAX], expected_ivshmem[PATH_MAX];
    pid_t parent = getppid();
    if (geteuid() || !number(uid_string, &uid) || !uid || uid > UINT32_MAX ||
        !number(gid_string, &gid) || gid > UINT32_MAX || !number(epoch_string, &prior_epoch) ||
        !file_in_pool(socket_path, sizeof(socket_path), pool, "/gpu-control.sock") ||
        !file_in_pool(expected_ivshmem, sizeof(expected_ivshmem), pool, ivshmem_name) ||
        strcmp(ivshmem, expected_ivshmem) || parent <= 1)
        return 2;
    int queue = kqueue(), null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (queue < 0 || null_fd < 0 || !watch_exit(queue, parent) || !watch_signals(queue))
        return 2;
    unsigned slot;
    mach_port_t receive = rendezvous_slot(&slot);
    char port_env[] = ASB_GPU_RENDEZVOUS_SLOT_ENV "=0";
    if (MACH_PORT_VALID(receive))
        port_env[sizeof(port_env)-2] = '0' + slot;
    char *environment[] = {base_environment[0], base_environment[1],
        MACH_PORT_VALID(receive) ? port_env : NULL, NULL};
    pid_t qemu_pid = 0, worker_pid = 0;
    qemu_args[0] = qemu;
    int spawn_status = spawn(&qemu_pid, qemu, qemu_args, environment,
        STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO);
    if (spawn_status) {
        fprintf(stderr, "AppSandbox GPU launcher could not launch QEMU: %s\n", strerror(spawn_status));
        return 2;
    }
    close(STDIN_FILENO);
    fprintf(stderr, "AppSandbox GPU launcher started QEMU pid %d\n", qemu_pid);
    if (!watch_exit(queue, qemu_pid)) {
        int status;
        if (waitpid(qemu_pid, &status, WNOHANG) == qemu_pid)
            return WIFEXITED(status) ? WEXITSTATUS(status) :
                WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1;
        terminate_children(qemu_pid, 0);
        return 2;
    }
    int qemu_status = 0;
    mach_port_t direct = MACH_PORT_NULL, reply = MACH_PORT_NULL;
    uint64_t deadline = milliseconds() + 30000, worker_deadline = 0;
    bool launch_attempted = false;
    struct kevent event;
    while (!stopping) {
        struct timespec immediate = {0};
        const bool negotiating = !launch_attempted || MACH_PORT_VALID(receive);
        int n = kevent(queue, NULL, 0, &event, 1, negotiating ? &immediate : NULL);
        if (n < 0 && errno != EINTR)
            break;
        if (stopping || getppid() != parent)
            break;
        pid_t exited = waitpid(qemu_pid, &qemu_status, WNOHANG);
        if (exited == qemu_pid) {
            qemu_pid = 0;
            break;
        }
        if (exited < 0 && errno != EINTR) {
            if (errno == ECHILD) {
                qemu_pid = 0;
                qemu_status = 1 << 8;
            }
            break;
        }
        if (worker_pid > 0 && waitpid(worker_pid, NULL, WNOHANG) == worker_pid) {
            fprintf(stderr, "AppSandbox GPU launcher worker exited\n");
            worker_pid = 0;
        }
        if (MACH_PORT_VALID(receive))
            receive_offer(receive, &direct, &reply, qemu_pid, worker_pid, (uid_t)uid);
        else if (!launch_attempted)
            poll(NULL, 0, 50);
        uint64_t now = milliseconds();
        if (!launch_attempted) {
            uint64_t epoch = asb_gpu_pool_epoch(pool);
            if (epoch && epoch != prior_epoch && asb_gpu_control_socket_ready(socket_path, (uid_t)uid) &&
                (MACH_PORT_VALID(direct) || !MACH_PORT_VALID(receive) || now >= deadline)) {
                if (!MACH_PORT_VALID(direct))
                    fprintf(stderr, "AppSandbox GPU launcher: rendezvous unavailable; using ordinary GPU transport\n");
                char *args[] = {helper, (char *)worker_env_arg, uid_string, gid_string, ivshmem, pool, NULL};
                launch_attempted = true;
                spawn_status = spawn(&worker_pid, helper, args, environment, null_fd, STDOUT_FILENO, STDERR_FILENO);
                if (spawn_status)
                    fprintf(stderr, "AppSandbox GPU launcher could not launch worker: %s\n", strerror(spawn_status));
                else {
                    fprintf(stderr, "AppSandbox GPU launcher started worker pid %d\n", worker_pid);
                    if (!watch_exit(queue, worker_pid)) {
                        terminate_children(0, worker_pid);
                        worker_pid = 0;
                    }
                }
                worker_deadline = now + 5000;
            } else if (now >= deadline) {
                launch_attempted = true;
                fprintf(stderr, "AppSandbox GPU launcher: QEMU GPU endpoints did not become ready\n");
            }
        }
        if (MACH_PORT_VALID(receive) && launch_attempted &&
            ((MACH_PORT_VALID(reply) && MACH_PORT_VALID(direct)) || now >= worker_deadline || !worker_pid)) {
            if (MACH_PORT_VALID(reply)) {
                if (MACH_PORT_VALID(direct))
                    give_worker_port(reply, direct);
                else
                    mach_port_deallocate(mach_task_self(), reply);
                reply = MACH_PORT_NULL;
            }
            if (MACH_PORT_VALID(direct)) {
                mach_port_deallocate(mach_task_self(), direct);
                direct = MACH_PORT_NULL;
            }
            mach_port_mod_refs(mach_task_self(), receive, MACH_PORT_RIGHT_RECEIVE, -1);
            receive = MACH_PORT_NULL;
        }
    }
    terminate_children(qemu_pid, worker_pid);
    if (MACH_PORT_VALID(reply))
        mach_port_deallocate(mach_task_self(), reply);
    if (MACH_PORT_VALID(direct))
        mach_port_deallocate(mach_task_self(), direct);
    if (MACH_PORT_VALID(receive))
        mach_port_mod_refs(mach_task_self(), receive, MACH_PORT_RIGHT_RECEIVE, -1);
    close(null_fd);
    close(queue);
    if (qemu_pid)
        return stopping ? 128 + stopping : 1;
    return WIFEXITED(qemu_status) ? WEXITSTATUS(qemu_status) :
        WIFSIGNALED(qemu_status) ? 128 + WTERMSIG(qemu_status) : 1;
}

int main(int argc, char **argv)
{
    if (signal(SIGCHLD, SIG_DFL) == SIG_ERR || !bundle_paths())
        return 2;
    if (argc == 2 && !strcmp(argv[1], "--probe"))
        return supported(qemu) && supported(worker) ? 0 : 1;
    if (argc == 6 && !strcmp(argv[1], worker_env_arg))
        return worker_exec(argv[2], argv[3], argv[4], argv[5]);
    if (argc > 8 && !strcmp(argv[1], "--run") && !strcmp(argv[7], "--"))
        return supervise(argv[2], argv[3], argv[4], argv[5], argv[6], argv+7);
    return 2;
}

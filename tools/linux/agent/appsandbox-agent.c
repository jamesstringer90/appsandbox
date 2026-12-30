/*
 * appsandbox-agent.c — Linux guest agent for App Sandbox.
 *
 * Listens on AF_VSOCK port 1 for the host control channel. Speaks the
 * line-based text protocol from docs/linux-idd-implementation-plan.md
 * section 3 (Port 1 — agent). Compatible with the existing host code in
 * src/backend_win/vm_agent.c.
 *
 * Single-client at a time. On accept: send "hello", start a heartbeat
 * thread emitting "heartbeat" every 5s, run a command dispatch loop on
 * the main thread. On client disconnect, join heartbeat thread and accept
 * the next connection.
 *
 * Build:    gcc -O2 -Wall -Wextra -pthread -D_GNU_SOURCE \
 *               -o appsandbox-agent appsandbox-agent.c
 * Install:  /usr/local/bin/appsandbox-agent
 * Run as:   systemd system service (root).
 */

#include "asb_transport.h"
#include "session-socket.h"
#include "protocol.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/mount.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <linux/vm_sockets.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-device.h>
#include <systemd/sd-login.h>
#include "asb_files.h"
#include "asb_files_posix.h"

/* ---- Constants ---- */

#define ASB_AGENT_VERSION       "0.1.21"
#define AGENT_PORT              1
#define HEARTBEAT_INTERVAL_SEC  5
#define LINE_BUF_MAX            4096
#define REPLY_MAX               256

/* ---- Global state for the currently-active client connection ---- */

static volatile sig_atomic_t g_stop      = 0;
static volatile int          g_client_fd = -1;
static volatile int          g_listener_fd = -1;
static pthread_mutex_t       g_send_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- Logging (timestamped, goes to stderr → systemd journal) ---- */

static void agent_log(const char *fmt, ...)
{
    char    ts[32];
    time_t  t = time(NULL);
    struct tm tm;
    va_list ap;

    localtime_r(&t, &tm);
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(stderr, "[%s] ", ts);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

/* ---- Line I/O ---- */

/* Send a line + '\n'. Thread-safe (heartbeat thread and command-reply
 * code share the write end of the same socket). */
static int send_line(int fd, const char *line)
{
    size_t  len = strlen(line);
    int     ok;
    ssize_t n1, n2;

    if (fd < 0) return -1;

    pthread_mutex_lock(&g_send_lock);
    n1 = write(fd, line, len);
    n2 = (n1 == (ssize_t)len) ? write(fd, "\n", 1) : -1;
    ok = (n1 == (ssize_t)len && n2 == 1);
    pthread_mutex_unlock(&g_send_lock);

    return ok ? 0 : -1;
}

/* Read one line (up to '\n') into buf. Strips '\r'. Null-terminates.
 * Returns: number of chars in buf, 0 on EOF, -1 on error. */
static int recv_line(int fd, char *buf, int max)
{
    int pos = 0;
    while (pos < max - 1) {
        char c;
        ssize_t n = read(fd, &c, 1);
        if (n == 0) { buf[pos] = '\0'; return 0; }       /* EOF */
        if (n < 0) {
            if (errno == EINTR) continue;
            buf[pos] = '\0';
            return -1;
        }
        if (c == '\n') break;
        if (c != '\r') buf[pos++] = c;
    }
    buf[pos] = '\0';
    return pos;
}

/* ---- Subprocess helpers ---- */

/* Run a shell command synchronously, return exit code (-1 on spawn fail). */
static int run_sync(const char *cmd)
{
    pid_t pid = fork();
    int status = 0;

    if (pid < 0) return -1;
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    if (waitpid(pid, &status, 0) < 0) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* Spawn a shell command, double-fork to detach it from us. Returns 0
 * if the intermediate fork succeeded (doesn't wait for the real child). */
static int spawn_detached(const char *cmd)
{
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (setsid() < 0) _exit(127);
        if (fork() == 0) {
            execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    waitpid(pid, NULL, 0);  /* reap intermediate */
    return 0;
}

/* ---- Clipboard helper spawn ----
 *
 * Mirrors the Windows-agent pattern (tools/agent/agent.c
 * clipboard_monitor_thread + spawn_clipboard_in_session): the agent
 * binds the privileged vsock ports as root, then forks+execs a
 * user-context helper with the fds inherited at 3/4 (LISTEN_FDS
 * convention). A background monitor thread polls every 3s for user
 * session presence and helper liveness and respawns as needed —
 * idd_connect alone is a one-shot trigger and doesn't survive helper
 * crashes / window-server restarts. */

static pid_t           g_clipboard_helper_pid = 0;
static pthread_mutex_t g_clipboard_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_clipboard_monitor_thread;
static volatile int    g_clipboard_monitor_running = 0;

static int vsock_bind_listen_privileged(unsigned port)
{
    return asb_posix_listen((int)port);
}

/* Find the active user's Mutter-XWayland auth cookie. Sets *out to a
 * NUL-terminated path on success, leaves it untouched otherwise.
 * Caller must already be in the user's uid context if checking
 * readability matters. */
static void find_mutter_xauth(uid_t uid, char *out, size_t cap)
{
    char xdg_rt[64];
    snprintf(xdg_rt, sizeof(xdg_rt), "/run/user/%u", (unsigned)uid);
    DIR *d = opendir(xdg_rt);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (strncmp(de->d_name, ".mutter-Xwaylandauth.", 21) == 0) {
            snprintf(out, cap, "%s/%s", xdg_rt, de->d_name);
            break;
        }
    }
    closedir(d);
}

/* True if the UID looks like a regular human user we can spawn the
 * clipboard helper as — has a /home/... directory and a real login shell.
 *
 * Without this filter we'd accept system users like gdm (pw_dir=/var/lib/gdm3,
 * pw_shell=/usr/sbin/nologin). The greeter's own mutter creates a
 * /run/user/<gdm-uid>/.mutter-Xwaylandauth.* cookie for the login screen,
 * which would match the xauth probe. Spawning the clipboard helper as gdm
 * crashloops (exit 1) until the user actually logs in. The pw_dir + shell
 * checks below reject gdm regardless of its UID. */
static int uid_is_real_user(uid_t uid)
{
    struct passwd *pw = getpwuid(uid);
    if (!pw || !pw->pw_dir || !pw->pw_shell) return 0;
    if (strncmp(pw->pw_dir, "/home/", 6) != 0) return 0;
    /* Reject nologin/false. Accept anything else as a real shell. */
    const char *shell = pw->pw_shell;
    const char *base = strrchr(shell, '/');
    base = base ? base + 1 : shell;
    if (strcmp(base, "nologin") == 0 || strcmp(base, "false") == 0)
        return 0;
    return 1;
}

static int is_user_session_ready(uid_t uid)
{
    char xauth[512] = {0};
    struct stat st;
    find_mutter_xauth(uid, xauth, sizeof(xauth));
    if (xauth[0]) return stat(xauth, &st) == 0 && S_ISREG(st.st_mode);

    char *session = NULL, *desktop = NULL;
    uid_t active;
    int ready = sd_seat_get_active("seat0", &session, &active) >= 0 && active == uid &&
                sd_session_get_desktop(session, &desktop) >= 0 && !strcasecmp(desktop, "Hyprland") &&
                lstat("/tmp/.X11-unix/X0", &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == uid;
    free(desktop);
    free(session);
    return ready;
}

static uid_t find_graphical_session_uid(void)
{
    DIR *d = opendir("/run/user");
    if (!d) return 0;
    struct dirent *de;
    uid_t found = 0;
    while ((de = readdir(d))) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        char *end = NULL;
        unsigned long v = strtoul(de->d_name, &end, 10);
        if (!end || *end != '\0' || v < 1000 || v >= 65534) continue;
        if (!uid_is_real_user((uid_t)v)) continue;
        if (is_user_session_ready((uid_t)v)) { found = (uid_t)v; break; }
    }
    closedir(d);
    return found;
}

static void kill_clipboard_helper_locked(void)
{
    if (g_clipboard_helper_pid <= 0) return;
    kill(g_clipboard_helper_pid, SIGTERM);
    int status;
    for (int i = 0; i < 10; i++) {
        if (waitpid(g_clipboard_helper_pid, &status, WNOHANG) != 0) break;
        usleep(100 * 1000);
    }
    /* If still alive after 1s, SIGKILL. */
    if (waitpid(g_clipboard_helper_pid, &status, WNOHANG) == 0) {
        kill(g_clipboard_helper_pid, SIGKILL);
        waitpid(g_clipboard_helper_pid, &status, 0);
    }
    g_clipboard_helper_pid = 0;
}

/* Spawn helper if no live one. Caller must hold g_clipboard_lock. */
static void spawn_clipboard_helper_locked(void)
{
    if (g_clipboard_helper_pid > 0) {
        int status;
        pid_t r = waitpid(g_clipboard_helper_pid, &status, WNOHANG);
        if (r == 0) return;                  /* still running */
        g_clipboard_helper_pid = 0;
    }

    uid_t uid = find_graphical_session_uid();
    if (uid == 0) {
        /* No graphical session yet — retry on next monitor tick. */
        return;
    }
    struct passwd *pw = getpwuid(uid);
    if (!pw) {
        agent_log("clipboard: getpwuid(%u) failed: %s",
                  (unsigned)uid, strerror(errno));
        return;
    }

    int writer_fd = vsock_bind_listen_privileged(5);
    int reader_fd = vsock_bind_listen_privileged(6);
    if (writer_fd < 0 || reader_fd < 0) {
        if (writer_fd >= 0) close(writer_fd);
        if (reader_fd >= 0) close(reader_fd);
        return;
    }

    pid_t pid = fork();
    if (pid < 0) {
        agent_log("clipboard: fork failed: %s", strerror(errno));
        close(writer_fd); close(reader_fd);
        return;
    }

    if (pid == 0) {
        /* Child: prepare fds at 3 and 4 (systemd LISTEN_FDS convention). */
        if (dup2(writer_fd, 3) < 0 || dup2(reader_fd, 4) < 0) {
            fprintf(stderr, "clipboard child: dup2 failed: %s\n", strerror(errno));
            _exit(127);
        }
        if (writer_fd != 3) close(writer_fd);
        if (reader_fd != 4) close(reader_fd);

        if (setgid(pw->pw_gid) < 0 ||
            initgroups(pw->pw_name, pw->pw_gid) < 0 ||
            setuid(pw->pw_uid) < 0) {
            fprintf(stderr, "clipboard child: drop privs failed: %s\n",
                    strerror(errno));
            _exit(127);
        }

        setenv("HOME", pw->pw_dir, 1);
        setenv("USER", pw->pw_name, 1);
        setenv("LOGNAME", pw->pw_name, 1);
        setenv("DISPLAY", ":0", 1);

        char xdg_rt[64];
        snprintf(xdg_rt, sizeof(xdg_rt), "/run/user/%u", (unsigned)pw->pw_uid);
        setenv("XDG_RUNTIME_DIR", xdg_rt, 1);
        setenv("WAYLAND_DISPLAY", "wayland-0", 1);

        char xauth[512] = {0};
        find_mutter_xauth(pw->pw_uid, xauth, sizeof(xauth));
        if (xauth[0] == '\0')
            snprintf(xauth, sizeof(xauth), "%s/.Xauthority", pw->pw_dir);
        setenv("XAUTHORITY", xauth, 1);

        char fds_str[16], pid_str[16];
        snprintf(fds_str, sizeof(fds_str), "%d", 2);
        snprintf(pid_str, sizeof(pid_str), "%d", (int)getpid());
        setenv("LISTEN_FDS", fds_str, 1);
        setenv("LISTEN_PID", pid_str, 1);

        execl("/usr/local/bin/appsandbox-clipboard",
              "appsandbox-clipboard", (char *)NULL);
        fprintf(stderr, "clipboard child: execl failed: %s\n", strerror(errno));
        _exit(127);
    }

    close(writer_fd);
    close(reader_fd);
    g_clipboard_helper_pid = pid;
    agent_log("clipboard helper spawned (pid=%d, uid=%u)",
              (int)pid, (unsigned)pw->pw_uid);
}

/* Kill+respawn variant used from the idd_connect handler — guarantees a
 * fresh helper bound to a fresh socket so we don't accidentally serve
 * stale state when the host display reconnects. */
static void respawn_clipboard_helper(void)
{
    pthread_mutex_lock(&g_clipboard_lock);
    kill_clipboard_helper_locked();
    spawn_clipboard_helper_locked();
    pthread_mutex_unlock(&g_clipboard_lock);
}

/* Monitor thread: 3s polling, like tools/agent/agent.c
 * clipboard_monitor_thread. Respawns the helper if it died and spawns
 * one the first time the user session becomes ready. */
static void *clipboard_monitor_proc(void *arg)
{
    (void)arg;
    while (g_clipboard_monitor_running) {
        pthread_mutex_lock(&g_clipboard_lock);
        if (g_clipboard_helper_pid > 0) {
            int status;
            pid_t r = waitpid(g_clipboard_helper_pid, &status, WNOHANG);
            if (r > 0) {
                agent_log("clipboard helper exited (pid=%d, status=%d), "
                          "will respawn", (int)g_clipboard_helper_pid, status);
                g_clipboard_helper_pid = 0;
            }
        }
        if (g_clipboard_helper_pid == 0) {
            spawn_clipboard_helper_locked();
        }
        pthread_mutex_unlock(&g_clipboard_lock);

        for (int i = 0; i < 6 && g_clipboard_monitor_running; i++)
            usleep(500 * 1000);
    }
    return NULL;
}

static void start_clipboard_monitor(void)
{
    g_clipboard_monitor_running = 1;
    if (pthread_create(&g_clipboard_monitor_thread, NULL,
                       clipboard_monitor_proc, NULL) != 0) {
        agent_log("clipboard: failed to start monitor thread: %s",
                  strerror(errno));
        g_clipboard_monitor_running = 0;
    }
}

/* ---- Reply helper: prepends the sequence tag if present ---- */

static void send_reply(int fd, const char *tag, const char *msg)
{
    if (tag && tag[0]) {
        char buf[REPLY_MAX];
        snprintf(buf, sizeof(buf), "%s%s", tag, msg);
        send_line(fd, buf);
    } else {
        send_line(fd, msg);
    }
}

#define MUTTER_DISPLAY "org.gnome.Mutter.DisplayConfig"
#define MUTTER_PATH "/org/gnome/Mutter/DisplayConfig"
#define MUTTER_BT2100 1u

struct display_session {
    pthread_mutex_t lock;
    sd_bus *bus;
    uid_t uid;
    int hdr;
};

struct display_properties {
    int current, hdr_supported;
    uint32_t color_mode, rgb_range, layout;
};

static int read_display_properties(sd_bus_message *m, struct display_properties *props)
{
    if (sd_bus_message_enter_container(m, 'a', "{sv}") <= 0) return -1;
    while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        const char *key;
        if (sd_bus_message_read(m, "s", &key) <= 0) return -1;
        if (!strcmp(key, "supported-color-modes")) {
            const uint32_t *modes;
            size_t bytes;
            if (sd_bus_message_enter_container(m, 'v', "au") <= 0 ||
                sd_bus_message_read_array(m, 'u', (const void **)&modes, &bytes) <= 0 ||
                sd_bus_message_exit_container(m) < 0) return -1;
            for (size_t i = 0; i < bytes / sizeof(*modes); i++)
                if (modes[i] == MUTTER_BT2100) props->hdr_supported = 1;
        } else if (!strcmp(key, "is-current")) {
            if (sd_bus_message_read(m, "v", "b", &props->current) <= 0) return -1;
        } else if (!strcmp(key, "color-mode") || !strcmp(key, "rgb-range") || !strcmp(key, "layout-mode")) {
            uint32_t *value = !strcmp(key, "color-mode") ? &props->color_mode :
                              !strcmp(key, "rgb-range") ? &props->rgb_range : &props->layout;
            if (sd_bus_message_read(m, "v", "u", value) <= 0) return -1;
        } else if (sd_bus_message_skip(m, "v") < 0) return -1;
        if (sd_bus_message_exit_container(m) < 0) return -1;
    }
    return sd_bus_message_exit_container(m);
}

static int display_hdr_state(sd_bus *bus, sd_bus_message *m, int requested)
{
    uint32_t serial, transform;
    const char *connector, *vendor, *product, *logical, *mode = NULL;
    int32_t x, y;
    double scale;
    int primary;
    struct display_properties props = {.color_mode = UINT32_MAX};
    if (sd_bus_message_read(m, "u", &serial) <= 0 ||
        sd_bus_message_enter_container(m, 'a', "((ssss)a(siiddada{sv})a{sv})") <= 0 ||
        sd_bus_message_enter_container(m, 'r', "(ssss)a(siiddada{sv})a{sv}") <= 0 ||
        sd_bus_message_read(m, "(ssss)", &connector, &vendor, &product, NULL) <= 0 ||
        strcmp(vendor, "ASB") || strcmp(product, "AppSandbox") ||
        sd_bus_message_enter_container(m, 'a', "(siiddada{sv})") <= 0) return -1;
    while (sd_bus_message_enter_container(m, 'r', "siiddada{sv}") > 0) {
        const char *name;
        props.current = 0;
        if (sd_bus_message_read(m, "s", &name) <= 0 ||
            sd_bus_message_skip(m, "iiddad") < 0 ||
            read_display_properties(m, &props) < 0 ||
            sd_bus_message_exit_container(m) < 0) return -1;
        if (props.current) mode = name;
    }
    if (!mode || sd_bus_message_exit_container(m) < 0 ||
        read_display_properties(m, &props) < 0 ||
        sd_bus_message_exit_container(m) < 0 || sd_bus_message_exit_container(m) < 0 ||
        !props.hdr_supported || props.color_mode == UINT32_MAX ||
        sd_bus_message_read(m, "a(iiduba(ssss)a{sv})", 1, &x, &y, &scale, &transform, &primary,
                            1, &logical, NULL, NULL, NULL, 0) <= 0 ||
        strcmp(connector, logical) || read_display_properties(m, &props) < 0) return -1;

    int active = props.color_mode == MUTTER_BT2100;
    if (requested < 0 || requested == active) return active;
    if (!props.layout || !props.rgb_range) return -1;
    int rc = sd_bus_call_method(bus, MUTTER_DISPLAY, MUTTER_PATH, MUTTER_DISPLAY,
        "ApplyMonitorsConfig", NULL, NULL, "uua(iiduba(ssa{sv}))a{sv}",
        serial, 1u, 1, x, y, scale, transform, primary, 1, connector, mode,
        2, "color-mode", "u", requested ? MUTTER_BT2100 : 0u,
        "rgb-range", "u", props.rgb_range, 1, "layout-mode", "u", props.layout);
    if (rc < 0) agent_log("HDR change failed: %s", strerror(-rc));
    return rc < 0 ? -1 : active;
}

static int update_display_hdr(struct display_session *session, int fd, uid_t uid, int requested)
{
    pthread_mutex_lock(&session->lock);
    if (session->uid != uid) {
        session->bus = sd_bus_close_unref(session->bus);
        session->uid = uid;
    }
    int state = -1;
    if (uid && !session->bus && access("/dev/dxg", F_OK) == 0) {
        int control = asb_session_connect(uid, "hdr");
        if (control >= 0) {
            int8_t request = requested, reply;
            if (send(control, &request, 1, MSG_NOSIGNAL) == 1 &&
                asb_session_read(control, &reply, 1, 1500) &&
                (reply == 0 || reply == 1)) state = reply;
            close(control);
            goto report;
        }
        char target[32];
        snprintf(target, sizeof(target), "%u@.host", (unsigned)uid);
        if (sd_bus_open_user_machine(&session->bus, target) >= 0)
            sd_bus_set_method_call_timeout(session->bus, 1000000);
    }
    while (session->bus) {
        sd_bus_message *m = NULL;
        if (sd_bus_call_method(session->bus, MUTTER_DISPLAY, MUTTER_PATH, MUTTER_DISPLAY,
                               "GetCurrentState", NULL, &m, "") < 0) {
            session->bus = sd_bus_close_unref(session->bus);
            break;
        }
        state = display_hdr_state(session->bus, m, requested);
        sd_bus_message_unref(m);
        if (requested < 0 || state < 0 || state == requested) break;
        requested = -1;
    }
report:
    if (state != session->hdr) {
        send_line(fd, display_hdr_report(state));
        session->hdr = state;
    }
    pthread_mutex_unlock(&session->lock);
    return state;
}

/* ---- Heartbeat thread ---- */

static void *heartbeat_thread(void *arg)
{
    struct display_session *display = arg;
    int idd_last = 0;   /* last reported display-driver readiness (so we only send on change) */
    while (!g_stop) {
        /* Sleep first so the very first heartbeat is at +5s, after hello. */
        for (int s = 0; s < HEARTBEAT_INTERVAL_SEC && !g_stop; s++)
            sleep(1);
        if (g_stop) break;
        int fd = g_client_fd;
        if (fd < 0) break;          /* client disconnected */
        if (send_line(fd, "heartbeat") < 0) {
            agent_log("heartbeat: send failed, exiting thread");
            break;
        }
        /* Report display readiness to the host (the same idd_status the Windows
         * agent sends). The display is serveable once the user session is up --
         * Mutter is compositing, so asb_drm has an active framebuffer for a host
         * consumer to capture. The host latches this as the display-open gate, so
         * it never has to probe the frame channel to find out. send_line is
         * mutex-locked, so this is safe alongside the command thread's replies. */
        {
            uid_t uid = find_graphical_session_uid();
            int ready = uid != 0;
            if (ready != idd_last) {
                send_line(fd, ready ? "idd_status:ok" : "idd_status:not_found");
                idd_last = ready;
            }
            update_display_hdr(display, fd, ready ? uid : 0, -1);
        }
    }
    return NULL;
}

/* ---- Command handlers ---- */

/* set_ip:<ip>/<prefix>:<gw>
 *   e.g. set_ip:192.168.42.2/24:192.168.42.1
 *
 * Mirrors the Windows agent's `netsh ip set static` clobber semantics:
 *   1. Disable cloud-init's network module so it stops re-writing
 *      /etc/netplan/50-cloud-init.yaml at next boot.
 *   2. Remove every other *.yaml in /etc/netplan so the merge has only
 *      our file to consider — no coexistence games.
 *   3. Write /etc/netplan/99-appsandbox.yaml with the host-assigned
 *      address + gateway + DNS (gateway primary, 8.8.8.8 fallback —
 *      same DNS layout the Windows agent uses).
 *   4. `netplan apply` then `systemctl restart systemd-networkd` so the
 *      kernel actually drops any stale addresses from a prior config.
 *
 * Reply: "ok" on success, "error:..." on failure. */
static void handle_set_ip(int fd, const char *tag, const char *args)
{
    char ip[64], prefix[8], gw[64];
    const char *slash  = strchr(args, '/');
    const char *colon2 = slash ? strchr(slash, ':') : NULL;
    size_t ip_len, pfx_len;
    char cmd[2400];
    int n, rc;

    if (!slash || !colon2) {
        send_reply(fd, tag, "error:bad_format");
        return;
    }
    ip_len  = (size_t)(slash - args);
    pfx_len = (size_t)(colon2 - slash - 1);
    if (ip_len >= sizeof(ip) || pfx_len >= sizeof(prefix)) {
        send_reply(fd, tag, "error:bad_format");
        return;
    }
    memcpy(ip,     args,        ip_len);  ip[ip_len]   = '\0';
    memcpy(prefix, slash + 1,   pfx_len); prefix[pfx_len] = '\0';
    struct in_addr address;
    if (snprintf(gw, sizeof(gw), "%s", colon2 + 1) >= (int)sizeof(gw) ||
        inet_pton(AF_INET, ip, &address) != 1 || inet_pton(AF_INET, gw, &address) != 1 ||
        !pfx_len || strspn(prefix, "0123456789") != pfx_len || atoi(prefix) > 32) {
        send_reply(fd, tag, "error:bad_format");
        return;
    }

    int native_nm = access("/usr/sbin/netplan", X_OK) && access("/usr/bin/netplan", X_OK) &&
                    !access("/usr/bin/nmcli", X_OK);
    if (native_nm) {
        n = snprintf(cmd, sizeof(cmd),
            "set -e; export LC_ALL=C; "
            "dev=$(nmcli -t -f DEVICE,TYPE device status | awk -F: '$2==\"ethernet\" {print $1; exit}'); "
            "test -n \"$dev\"; "
            "profile=appsandbox-nat-$dev; "
            "nmcli connection show id \"$profile\" >/dev/null 2>&1 || "
            "nmcli connection add save no type ethernet ifname \"$dev\" con-name \"$profile\" autoconnect no; "
            "nmcli connection modify --temporary id \"$profile\" ipv4.method manual "
            "ipv4.addresses %s/%s ipv4.gateway %s ipv4.dns %s,8.8.8.8 ipv6.method disabled; "
            "nmcli -w 3 connection up id \"$profile\" ifname \"$dev\"; "
            "ip -4 -o addr show dev \"$dev\" | grep -Fq ' inet %s/%s '",
            ip, prefix, gw, gw, ip, prefix);
    } else {
        n = snprintf(cmd, sizeof(cmd),
        /* Pick the renderer by probing whether the NetworkManager service
         * is active (Ubuntu Desktop); otherwise default to systemd-networkd
         * (Server). Writing a netplan with the wrong renderer makes the
         * active one stop managing the NIC entirely (which is why "no
         * network in Ubuntu Settings" happened). */
        "RENDERER=networkd; "
        "if systemctl is-active --quiet NetworkManager; then "
        "  RENDERER=NetworkManager; "
        "fi; "
        /* Disable cloud-init's network module so it stops re-writing
         * /etc/netplan/50-cloud-init.yaml on every boot. Idempotent. */
        "mkdir -p /etc/cloud/cloud.cfg.d && "
        "printf 'network: {config: disabled}\\n' "
        "  > /etc/cloud/cloud.cfg.d/99-disable-network-config.cfg && "
        /* Remove every other netplan dropfile so merge can't reintroduce
         * a conflicting interface key (e.g. cloud-init's `enp0s5: dhcp4`
         * + our `appsbnic` both binding the same NIC). */
        "find /etc/netplan -maxdepth 1 -type f -name '*.yaml' "
        "  ! -name '99-appsandbox.yaml' -delete; "
        /* Our authoritative config. Heredoc is unquoted so $RENDERER
         * expands; nothing else in the YAML uses '$'. */
        "umask 077 && cat > /etc/netplan/99-appsandbox.yaml <<EOF\n"
        "network:\n"
        "  version: 2\n"
        "  renderer: $RENDERER\n"
        "  ethernets:\n"
        "    appsbnic:\n"
        "      match: { name: \"e*\" }\n"
        "      dhcp4: false\n"
        "      dhcp6: false\n"
        "      addresses: [\"%s/%s\"]\n"
        "      routes:\n"
        "        - to: default\n"
        "          via: %s\n"
        "      nameservers:\n"
        "        addresses: [%s, 8.8.8.8]\n"
        "EOF\n"
        /* Apply, then restart the renderer to drop stale leases / state
         * left behind by cloud-init or a previous run. netplan apply
         * alone is sometimes a no-op against a NIC that already has an
         * address the renderer hasn't released.
         *
         * IMPORTANT: reset umask BEFORE `netplan apply`. netplan's
         * systemd-networkd backend writes the generated
         * /run/systemd/network/10-netplan-*.network file via Python
         * open() with no explicit mode, so the file ends up at
         * (0666 & ~umask). With our 077 umask the generated file is 600
         * (root:systemd-network), and systemd-networkd — running as
         * `systemd-network` user, only in the systemd-network group —
         * gets "Permission denied" trying to read it, falls back to the
         * dracut catch-all `.network`, and eth0 ends up with no IP.
         * 022 → generated .network is 644 → systemd-network can read it. */
        "chmod 600 /etc/netplan/99-appsandbox.yaml && "
        "umask 022 && "
        "netplan apply 2>&1; "
        "if [ \"$RENDERER\" = NetworkManager ]; then "
        "  systemctl restart NetworkManager 2>&1; "
        "else "
        "  systemctl restart systemd-networkd 2>&1; "
        "fi; "
        /* Verify the address actually materialised. netplan apply / NM
         * reload are async — the host might try to SSH before the new
         * IP claims the wire. Poll for up to 5 seconds. */
        "for i in 1 2 3 4 5 6 7 8 9 10; do "
        "  ip -4 addr show | grep -q '%s/' && exit 0; "
        "  sleep 0.5; "
        "done; "
        "echo 'set_ip: address never appeared'; ip -4 addr show; exit 1",
        ip, prefix, gw, gw, ip);
    }
    if (n < 0 || n >= (int)sizeof(cmd)) {
        send_reply(fd, tag, "error:cmd_too_long");
        return;
    }
    rc = run_sync(cmd);
    agent_log("set_ip: %s/%s via %s → rc=%d", ip, prefix, gw, rc);
    send_reply(fd, tag, rc == 0 ? "ok" : native_nm ? "error:networkmanager_failed" : "error:netplan_failed");
}

/* ---- SSH proxy: AF_VSOCK :7 ↔ localhost:22 ----
 *
 * Mirror of tools/agent/agent.c's ssh_proxy_thread + ssh_relay_thread.
 * The host's vm_ssh_proxy.c connects to AF_HYPERV service GUID :0007 —
 * hcs_service_guid(os_type, 7, ...) translates that to AF_VSOCK port 7
 * for Linux VMs — so we listen there and bridge each accepted vsock
 * connection to a fresh TCP socket on 127.0.0.1:22 (sshd).
 *
 * Port 7 is privileged (<1024); the agent runs as root so the bind
 * goes through without extra capability work. Per-connection relays
 * run as detached pthreads so we don't have to track them. */

#define SSH_RELAY_BUF   8192u
#define SSH_VSOCK_PORT  7u
#define SSH_TCP_PORT    22u

static pthread_t        g_ssh_proxy_pthread;
static volatile int     g_ssh_proxy_running = 0;

typedef struct {
    int vsock_fd;
    int tcp_fd;
} ssh_relay_ctx_t;

static int ssh_send_all(int fd, const void *buf, size_t len)
{
    const uint8_t *p = (const uint8_t *)buf;
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p   += n;
        len -= (size_t)n;
    }
    return 0;
}

static void *ssh_relay_proc(void *arg)
{
    ssh_relay_ctx_t *r = (ssh_relay_ctx_t *)arg;
    uint8_t buf[SSH_RELAY_BUF];
    struct pollfd pfd[2];

    pfd[0].fd = r->vsock_fd; pfd[0].events = POLLIN;
    pfd[1].fd = r->tcp_fd;   pfd[1].events = POLLIN;

    for (;;) {
        int n = poll(pfd, 2, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (pfd[0].revents & POLLIN) {
            ssize_t m = recv(r->vsock_fd, buf, sizeof(buf), 0);
            if (m <= 0) break;
            if (ssh_send_all(r->tcp_fd, buf, (size_t)m) < 0) break;
        }
        if (pfd[1].revents & POLLIN) {
            ssize_t m = recv(r->tcp_fd, buf, sizeof(buf), 0);
            if (m <= 0) break;
            if (ssh_send_all(r->vsock_fd, buf, (size_t)m) < 0) break;
        }
        if ((pfd[0].revents | pfd[1].revents) & (POLLHUP | POLLERR | POLLNVAL))
            break;
    }
    close(r->vsock_fd);
    close(r->tcp_fd);
    free(r);
    return NULL;
}

static void *ssh_proxy_proc(void *arg)
{
    (void)arg;

    int s = asb_posix_listen(SSH_VSOCK_PORT);
    if (s < 0) return NULL;

    while (g_ssh_proxy_running) {
        struct pollfd pfd = { .fd = s, .events = POLLIN };
        int r = poll(&pfd, 1, 1000);
        if (r < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (r == 0) continue;

        int c = accept(s, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR) continue;
            agent_log("ssh proxy: accept failed: %s", strerror(errno));
            continue;
        }

        /* Per-connection TCP socket → localhost:22. Done eagerly so we
         * surface refused/timeout immediately rather than after one
         * round of relay polling. */
        int t = socket(AF_INET, SOCK_STREAM, 0);
        if (t < 0) { close(c); continue; }
        struct sockaddr_in ta = {0};
        ta.sin_family      = AF_INET;
        ta.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ta.sin_port        = htons(SSH_TCP_PORT);
        if (connect(t, (struct sockaddr *)&ta, sizeof(ta)) < 0) {
            agent_log("ssh proxy: connect 127.0.0.1:%u failed: %s",
                      SSH_TCP_PORT, strerror(errno));
            close(t); close(c);
            continue;
        }

        ssh_relay_ctx_t *ctx = malloc(sizeof(*ctx));
        if (!ctx) { close(t); close(c); continue; }
        ctx->vsock_fd = c;
        ctx->tcp_fd   = t;

        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_t rt;
        if (pthread_create(&rt, &attr, ssh_relay_proc, ctx) != 0) {
            agent_log("ssh proxy: relay pthread_create failed: %s",
                      strerror(errno));
            close(t); close(c); free(ctx);
        }
        pthread_attr_destroy(&attr);
    }

    close(s);
    agent_log("ssh proxy: stopped");
    return NULL;
}

static void start_ssh_proxy(void)
{
    if (g_ssh_proxy_running) return;
    g_ssh_proxy_running = 1;
    if (pthread_create(&g_ssh_proxy_pthread, NULL, ssh_proxy_proc, NULL) != 0) {
        agent_log("ssh proxy: pthread_create failed: %s", strerror(errno));
        g_ssh_proxy_running = 0;
    }
}

/* Find the primary interactive account (the one firstboot's useradd created):
 * a real /home user with a login shell. The username is user-chosen, so we scan
 * the passwd db rather than hardcode it. Returns 1 on success. */
static int find_primary_user(char *home, size_t hsz, uid_t *uid, gid_t *gid)
{
    struct passwd *pw;
    int found = 0;
    setpwent();
    while ((pw = getpwent())) {
        const char *sh, *b;
        if (pw->pw_uid < 1000 || pw->pw_uid >= 65534) continue;
        if (!pw->pw_dir || strncmp(pw->pw_dir, "/home/", 6) != 0) continue;
        sh = pw->pw_shell ? pw->pw_shell : "";
        b = strrchr(sh, '/'); b = b ? b + 1 : sh;
        if (strcmp(b, "nologin") == 0 || strcmp(b, "false") == 0) continue;
        snprintf(home, hsz, "%s", pw->pw_dir);
        *uid = pw->pw_uid; *gid = pw->pw_gid; found = 1;
        break;
    }
    endpwent();
    return found;
}

/* ssh_deploy_key: write the AppSandbox public key into the primary user's
 * ~/.ssh/authorized_keys (0700 dir, 0600 file, owned by the user). */
static int deploy_ssh_key(const char *pubkey)
{
    char home[256], sshdir[320], authk[400];
    uid_t uid; gid_t gid;
    FILE *f;
    if (!pubkey || !*pubkey) return 0;
    if (!find_primary_user(home, sizeof(home), &uid, &gid)) {
        agent_log("ssh key: no primary /home user found");
        return 0;
    }
    snprintf(sshdir, sizeof(sshdir), "%s/.ssh", home);
    snprintf(authk, sizeof(authk), "%s/authorized_keys", sshdir);
    mkdir(sshdir, 0700);
    f = fopen(authk, "w");
    if (!f) { agent_log("ssh key: cannot write %s: %s", authk, strerror(errno)); return 0; }
    fprintf(f, "%s\n", pubkey);
    fclose(f);
    chmod(sshdir, 0700);
    chmod(authk, 0600);
    if (chown(sshdir, uid, gid) != 0 || chown(authk, uid, gid) != 0)
        agent_log("ssh key: chown warning: %s", strerror(errno));
    agent_log("ssh key: deployed to %s", authk);
    return 1;
}

/* ssh_enable: enable+start openssh-server, then start the vsock:7 →
 * localhost:22 proxy. Reply: ssh_ready/ssh_failed. Idempotent — repeat
 * calls just confirm state. */
static void handle_ssh_enable(int fd, const char *tag)
{
    if (run_sync("systemctl is-active --quiet ssh.service sshd.service") == 0) {
        agent_log("ssh: already running");
        start_ssh_proxy();
        send_reply(fd, tag, "ssh_ready");
        return;
    }
    int rc = run_sync(access("/usr/lib/systemd/system/ssh.service", F_OK) == 0
                      ? "systemctl enable --now ssh.service 2>&1"
                      : "systemctl enable --now sshd.service 2>&1");
    if (rc == 0) {
        agent_log("ssh: enabled and started");
        start_ssh_proxy();
        send_reply(fd, tag, "ssh_ready");
    } else {
        agent_log("ssh: enable failed (rc=%d)", rc);
        send_reply(fd, tag, "ssh_failed");
    }
}

/* gpu_query_response:N — host sent N share descriptors after the header.
 *
 * Wire format per share line: "share_name|guest_path|filter\n" where
 *   share_name = "AppSandbox.HostLxssLib" or "AppSandbox.Drv.N"
 *   guest_path = Windows-format target path (we ignore it except to
 *                lift the leaf folder name for AppSandbox.Drv.N)
 *   filter     = ";"-separated filename whitelist (unused on Linux —
 *                we mount the whole share read-only instead of copying)
 *
 * For each share we open AF_VSOCK to (CID_HOST=2, port=50001), the HCS
 * Plan9 server, and hand the socket fd to the kernel's 9p driver via
 * mount(2) with "trans=fd,rfdno=N,wfdno=N,aname=<share_name>". The
 * kernel 9p client does Tversion + Tattach over the fd; userspace can
 * close its copy after mount() returns (kernel fget()'d the file).
 *
 * After all mounts succeed, write /etc/ld.so.conf.d/wsl.conf with one
 * line per mount path that contains .so files, run ldconfig, and send
 * gpu_copy_done back to the host (best-effort status reply — host
 * doesn't block on it).
 *
 * Mount paths follow the WSL convention:
 *   AppSandbox.HostLxssLib  → /usr/lib/wsl/lib
 *   AppSandbox.Drv.N        → /usr/lib/wsl/drivers/<windows-leaf>
 */

#define VSOCK_PLAN9_PORT  50001u
#define WSL_LIB_DIR       "/usr/lib/wsl/lib"
#define WSL_DRV_BASE      "/usr/lib/wsl/drivers"

/* Recursive mkdir like `mkdir -p`. Best-effort: ignores existing dirs
 * but reports if the final mkdir fails. */
static int mkpath_p(const char *path)
{
    char tmp[1024];
    size_t len = strnlen(path, sizeof(tmp));
    if (len == 0 || len >= sizeof(tmp)) return -1;
    memcpy(tmp, path, len + 1);
    /* Strip trailing slash (except root). */
    if (len > 1 && tmp[len-1] == '/') tmp[len-1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) < 0 && errno != EEXIST) {
                agent_log("mkdir %s: %s", tmp, strerror(errno));
                /* keep going — parent might already exist */
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) < 0 && errno != EEXIST) return -1;
    return 0;
}

/* Translate a share name (and the Windows guest_path we're handed) into
 * the Linux mount target. Returns 0 if the share is one we recognise,
 * -1 otherwise. */
static int derive_mount_target(const char *share_name,
                               const char *wpath,
                               char *out, size_t outsz)
{
    if (strcmp(share_name, "AppSandbox.HostLxssLib") == 0) {
        snprintf(out, outsz, "%s", WSL_LIB_DIR);
        return 0;
    }
    if (strncmp(share_name, "AppSandbox.Drv.", 15) == 0) {
        /* Extract the leaf folder from the Windows guest_path.
         * Tolerate either backslash or forward slash separators. */
        const char *bs = strrchr(wpath, '\\');
        const char *fs = strrchr(wpath, '/');
        const char *leaf = bs && (!fs || bs > fs) ? bs : fs;
        leaf = leaf ? leaf + 1 : wpath;
        if (!*leaf || !strcmp(leaf, ".") || !strcmp(leaf, "..")) return -1;
        int length = snprintf(out, outsz, "%s/%s", WSL_DRV_BASE, leaf);
        return length < 0 || (size_t)length >= outsz ? -1 : 0;
    }
    return -1;
}

/* Mount one Plan9 share. Returns 0 on success, -1 otherwise. Logs the
 * outcome either way. */
static int mount_plan9_share(const char *share_name, const char *target)
{
    int v;
    struct sockaddr_vm sa = {0};
    char opts[512];

    /* mkdir -p target first — mount(2) requires it to exist. */
    if (mkpath_p(target) < 0) {
        agent_log("gpu_mount: mkdir(%s): %s", target, strerror(errno));
        return -1;
    }

    /* If already mounted (re-run on second agent connect), umount first
     * so the new mount replaces stale state. MNT_DETACH lets the kernel
     * drop refs lazily without blocking on outstanding accesses. */
    if (umount2(target, MNT_DETACH) == 0)
        agent_log("gpu_mount: lazy-unmounted stale %s", target);

    if (asb_transport_is_ivshmem()) {
        int listener = asb_posix_listen(ASB_CH_9P);
        if (listener < 0) return -1;
        struct pollfd pending = {.fd = listener, .events = POLLIN};
        v = poll(&pending, 1, 10000) > 0 ? accept4(listener, NULL, NULL, SOCK_CLOEXEC) : -1;
        close(listener);
        if (v < 0) return -1;
    } else {
        v = socket(AF_VSOCK, SOCK_STREAM, 0);
        if (v < 0) {
            agent_log("gpu_mount: socket(AF_VSOCK): %s", strerror(errno));
            return -1;
        }
        sa.svm_family = AF_VSOCK;
        sa.svm_cid    = VMADDR_CID_HOST;
        sa.svm_port   = VSOCK_PLAN9_PORT;
        if (connect(v, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
            agent_log("gpu_mount: vsock connect (2,%u): %s",
                      VSOCK_PLAN9_PORT, strerror(errno));
            close(v);
            return -1;
        }
    }

    snprintf(opts, sizeof(opts),
        "trans=fd,rfdno=%d,wfdno=%d,version=9p2000.L,"
        "aname=%s,access=any,msize=65536,cache=loose",
        v, v, share_name);

    if (mount("none", target, "9p", MS_RDONLY | MS_NODEV | MS_NOSUID,
              opts) < 0) {
        agent_log("gpu_mount: mount %s -> %s: %s",
                  share_name, target, strerror(errno));
        close(v);
        return -1;
    }

    /* Kernel held its own reference via fget; we can drop ours. */
    close(v);
    agent_log("gpu_mount: %s -> %s OK", share_name, target);
    return 0;
}

/* Update /etc/ld.so.conf.d/wsl.conf to list every mount path that holds
 * .so files, then run ldconfig. Idempotent — overwrites each time. */
static void refresh_ldconfig_for_mounts(char (*paths)[1024], int n_paths)
{
    FILE *f = fopen("/etc/ld.so.conf.d/wsl.conf", "w");
    if (!f) {
        agent_log("ldconfig: open wsl.conf: %s", strerror(errno));
        return;
    }
    fprintf(f, "# Auto-generated by appsandbox-agent. Do not edit.\n");
    for (int i = 0; i < n_paths; i++)
        if (strcmp(paths[i], WSL_LIB_DIR) == 0)
            fprintf(f, "%s\n", paths[i]);
    for (int i = 0; i < n_paths; i++)
        if (strcmp(paths[i], WSL_LIB_DIR) != 0)
            fprintf(f, "%s\n", paths[i]);
    fclose(f);

    int rc = run_sync("ldconfig 2>&1");
    agent_log("ldconfig refreshed (%d paths, rc=%d)", n_paths, rc);
}

static void gpu_runtime_ready(void)
{
    if (mkdir("/run/appsandbox", 0755) < 0 && errno != EEXIST) return;
    int ready = open("/run/appsandbox/gpu-ready", O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (ready >= 0) close(ready);
}

static int copy_metal_driver(const char *share, const char *target, char *filter)
{
    if (!filter || !*filter || strcmp(target, WSL_DRV_BASE "/asbmetal.inf_arm64_development"))
        return -1;
    int manifest = 0, libraries = 0;
    for (char *name = filter; name;) {
        char *end = strchr(name, ';');
        if (end) *end = '\0';
        size_t len = strlen(name);
        if (!strcmp(name, "source-version.json")) {
            ++manifest;
        } else if (len > 3 && name[0] != '.' && !strcmp(name + len - 3, ".so") &&
                   strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") == len) {
            ++libraries;
        } else {
            return -1;
        }
        if (end) *end = ' ';
        name = end ? end + 1 : NULL;
    }
    if (manifest != 1 || !libraries) return -1;

    char mount_dir[] = "/run/appsandbox/metal-gpu-XXXXXX";
    if (mkpath_p("/run/appsandbox") < 0 || !mkdtemp(mount_dir)) return -1;
    int rc = -1;
    if (mount_plan9_share(share, mount_dir) == 0) {
        char cmd[LINE_BUF_MAX + 2048];
        int len = snprintf(cmd, sizeof(cmd),
            "set -eu; src=%s; dst=%s; set -- %s; "
            "trusted_dir() { [ -n \"$(find \"$1\" -maxdepth 0 -type d -uid 0 ! -perm /022 -print)\" ]; }; "
            "for dir in /usr /usr/lib /usr/lib/wsl; do trusted_dir \"$dir\"; done; "
            "mkdir -p \"${dst%%/*}\"; trusted_dir \"${dst%%/*}\"; "
            "if [ -e \"$dst\" ] || [ -L \"$dst\" ]; then trusted_dir \"$dst\"; fi; "
            "same=1; for file; do "
            "[ -f \"$src/$file\" ] && [ ! -L \"$src/$file\" ] && [ -s \"$src/$file\" ] || exit 1; "
            "if [ \"$same\" = 1 ]; then "
            "[ -f \"$dst/$file\" ] && [ ! -L \"$dst/$file\" ] && cmp -s \"$src/$file\" \"$dst/$file\" || same=0; fi; done; "
            "if [ \"$same\" = 1 ]; then exit 0; fi; "
            "tmp=$(mktemp -d \"${dst%%/*}/.metal-update-XXXXXX\"); trap 'rm -rf \"$tmp\"' EXIT; "
            "for file; do install -m 755 \"$src/$file\" \"$tmp/\"; done; "
            "chmod 644 \"$tmp/source-version.json\"; chmod 755 \"$tmp\"; "
            "if [ -d \"$dst\" ]; then mv --exchange --no-copy -T \"$tmp\" \"$dst\"; "
            "else mv --no-copy -T \"$tmp\" \"$dst\"; fi; ldconfig", mount_dir, target, filter);
        if (len > 0 && (size_t)len < sizeof(cmd)) rc = run_sync(cmd);
        umount2(mount_dir, MNT_DETACH);
    }
    rmdir(mount_dir);
    agent_log("gpu_copy: Linux Metal driver update %s", rc == 0 ? "complete" : "failed");
    return rc;
}

static void handle_gpu_query_response(int fd, int n_shares)
{
    if (n_shares <= 0 || n_shares > 64) {
        agent_log("gpu_query: bad share count %d", n_shares);
        return;
    }

    char ldpaths[64][1024];
    int  n_ldpaths = 0;
    int  n_mounted = 0;

    for (int i = 0; i < n_shares; i++) {
        char line[LINE_BUF_MAX];
        int n = recv_line(fd, line, sizeof(line));
        if (n <= 0) {
            agent_log("gpu_query: short read on share %d", i);
            return;
        }
        agent_log("gpu_share[%d]: %s", i, line);

        /* Parse "share_name|guest_path|filter". filter may be empty. */
        char *p1 = strchr(line, '|');
        if (!p1) { agent_log("gpu_query: malformed: %s", line); continue; }
        *p1++ = '\0';
        char *p2 = strchr(p1, '|');
        if (p2) *p2++ = '\0';

        const char *share = line;        /* before first '|' */
        const char *wpath = p1;          /* between '|'s */

        char target[1024];
        if (derive_mount_target(share, wpath, target, sizeof(target)) < 0) {
            agent_log("gpu_query: unknown share name '%s', skipping", share);
            continue;
        }

        if (asb_transport_is_ivshmem()) {
            if (!strcmp(share, "AppSandbox.Drv.Metal") &&
                copy_metal_driver(share, target, p2) == 0)
                n_mounted++;
            continue;
        }

        if (mount_plan9_share(share, target) < 0)
            continue;

        if (n_ldpaths < (int)(sizeof(ldpaths) / sizeof(ldpaths[0]))) {
            strncpy(ldpaths[n_ldpaths], target, sizeof(ldpaths[0]) - 1);
            ldpaths[n_ldpaths][sizeof(ldpaths[0]) - 1] = '\0';
            n_ldpaths++;
        }
        n_mounted++;
    }

    if (n_ldpaths > 0)
        refresh_ldconfig_for_mounts(ldpaths, n_ldpaths);
    if (asb_transport_is_ivshmem() && n_mounted != n_shares) {
        send_line(fd, "gpu_copy_error:Linux Metal driver update failed");
        shutdown(fd, SHUT_RDWR);
        return;
    }
    gpu_runtime_ready();

    /* Status reply to host. vm_agent.c just logs it; we send anyway so
     * the host log line "GPU copy complete for ..." fires and the user
     * sees confirmation that the share pipeline finished. */
    char ack[64];
    snprintf(ack, sizeof(ack), "gpu_copy_done:%d", n_mounted);
    send_line(g_client_fd, ack);
    agent_log("gpu_query: mounted %d/%d shares", n_mounted, n_shares);
}

#define UDISKS "org.freedesktop.UDisks2"
#define UDISKS_PATH "/org/freedesktop/UDisks2"

typedef struct {
    sd_bus *bus;
    char *drive, *job, *remove;
    int notify, ejected;
    uint64_t diskseq;
} UsbDisk;

#include "asb_usb_storage.h"

static void usb_disk_close(UsbDisk *disk)
{
    sd_bus_close_unref(disk->bus);
    if (disk->notify) close(disk->notify - 1);
    free(disk->drive);
    free(disk->job);
    free(disk->remove);
    memset(disk, 0, sizeof(*disk));
}

static int usb_job(sd_bus_message *message, void *context, sd_bus_error *error)
{
    UsbDisk *disk = context;
    const char *job, *iface;
    (void)error;
    if (sd_bus_message_is_signal(message, UDISKS ".Job", "Completed")) {
        int success;
        if (disk->job && !strcmp(sd_bus_message_get_path(message), disk->job) &&
            sd_bus_message_read(message, "b", &success) > 0) {
            disk->ejected = success;
            free(disk->job);
            disk->job = NULL;
        }
        return 0;
    }
    if (sd_bus_message_read(message, "o", &job) <= 0 ||
        sd_bus_message_enter_container(message, 'a', "{sa{sv}}") <= 0 ||
        sd_bus_message_enter_container(message, 'e', "sa{sv}") <= 0 ||
        sd_bus_message_read(message, "s", &iface) <= 0 || strcmp(iface, UDISKS ".Job") ||
        sd_bus_message_enter_container(message, 'a', "{sv}") <= 0) return 0;
    int eject = 0, target = 0;
    while (sd_bus_message_enter_container(message, 'e', "sv") > 0) {
        const char *key, *value;
        if (sd_bus_message_read(message, "s", &key) <= 0) return 0;
        if (!strcmp(key, "Operation")) {
            if (sd_bus_message_read(message, "v", "s", &value) <= 0) return 0;
            eject = !strcmp(value, "drive-eject");
        } else if (!strcmp(key, "Objects")) {
            if (sd_bus_message_enter_container(message, 'v', "ao") <= 0 ||
                sd_bus_message_enter_container(message, 'a', "o") <= 0) return 0;
            while (sd_bus_message_read(message, "o", &value) > 0)
                if (!strcmp(value, disk->drive)) target = 1;
            if (sd_bus_message_exit_container(message) < 0 || sd_bus_message_exit_container(message) < 0) return 0;
        } else if (sd_bus_message_skip(message, "v") < 0) return 0;
        if (sd_bus_message_exit_container(message) < 0) return 0;
    }
    if (eject && target) {
        free(disk->job);
        disk->job = strdup(job);
    }
    return 0;
}

static int usb_disk_open(UsbDisk *disk, sd_device *device, sd_device *usb)
{
    const char *name, *path, *drive;
    char *block = NULL;
    sd_bus_message *reply = NULL;
    int system = 1;
    if (sd_device_get_sysname(device, &name) < 0 || sd_device_get_syspath(usb, &path) < 0 ||
        sd_device_get_diskseq(device, &disk->diskseq) < 0 ||
        sd_bus_path_encode(UDISKS_PATH "/block_devices", name, &block) < 0 ||
        sd_bus_open_system(&disk->bus) < 0 ||
        sd_bus_set_method_call_timeout(disk->bus, 8000000) < 0 ||
        sd_bus_get_property_trivial(disk->bus, UDISKS, block, UDISKS ".Block", "HintSystem", NULL, 'b', &system) < 0 ||
        system || sd_bus_get_property(disk->bus, UDISKS, block, UDISKS ".Block", "Drive", NULL, &reply, "o") < 0 ||
        sd_bus_message_read(reply, "o", &drive) <= 0 || !strcmp(drive, "/") ||
        !(disk->drive = strdup(drive)) || asprintf(&disk->remove, "%s/remove", path) < 0 ||
        sd_bus_match_signal(disk->bus, NULL, UDISKS, UDISKS_PATH, "org.freedesktop.DBus.ObjectManager",
                            "InterfacesAdded", usb_job, disk) < 0 ||
        sd_bus_match_signal(disk->bus, NULL, UDISKS, NULL, UDISKS ".Job", "Completed", usb_job, disk) < 0) {
        usb_disk_close(disk);
    } else {
        disk->notify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC) + 1;
        if (!disk->notify || inotify_add_watch(disk->notify - 1, disk->remove, IN_CLOSE_WRITE) < 0)
            usb_disk_close(disk);
    }
    sd_bus_message_unref(reply);
    free(block);
    return disk->bus != NULL;
}

static UsbStorageState usb_disk_call(UsbDisk *disk, const char *path, const char *iface, const char *method)
{
    sd_bus_error error = SD_BUS_ERROR_NULL;
    int rc = sd_bus_call_method(disk->bus, UDISKS, path, iface, method, &error, NULL, "a{sv}",
                                1, "auth.no_user_interaction", "b", 1);
    UsbStorageState state = USB_STORAGE_CONNECTED;
    if (rc < 0) {
        if (sd_bus_error_has_name(&error, UDISKS ".Error.DeviceBusy")) state = USB_STORAGE_BUSY;
        else if (strcmp(method, "Unmount") ||
                 (!sd_bus_error_has_name(&error, UDISKS ".Error.NotMounted") &&
                  !sd_bus_error_has_name(&error, SD_BUS_ERROR_UNKNOWN_METHOD) &&
                  !sd_bus_error_has_name(&error, SD_BUS_ERROR_UNKNOWN_INTERFACE))) state = USB_STORAGE_FAILED;
    }
    sd_bus_error_free(&error);
    return state;
}

static int usb_disk_current(UsbDisk *disk, UsbStorageKey key, sd_device *device)
{
    sd_device *current = NULL;
    const char *path;
    uint64_t seq;
    int valid = usb_storage_current(key) && sd_device_get_syspath(device, &path) >= 0 &&
        sd_device_new_from_syspath(&current, path) >= 0 && sd_device_get_diskseq(current, &seq) >= 0 &&
        seq == disk->diskseq;
    sd_device_unref(current);
    return valid;
}

static UsbStorageState usb_disk_eject(UsbDisk *disk, UsbStorageKey key, sd_device *device,
                                      sd_device_enumerator *blocks, sd_device *usb)
{
    int power = 0;
    if (sd_bus_get_property_trivial(disk->bus, UDISKS, disk->drive, UDISKS ".Drive", "CanPowerOff",
                                    NULL, 'b', &power) < 0) return USB_STORAGE_FAILED;
    for (sd_device *part = sd_device_enumerator_get_device_first(blocks); part;
         part = sd_device_enumerator_get_device_next(blocks)) {
        sd_device *parent;
        const char *name, *path, *root;
        if (sd_device_get_parent_with_subsystem_devtype(part, "usb", "usb_device", &parent) < 0 ||
            sd_device_get_syspath(parent, &path) < 0 || sd_device_get_syspath(usb, &root) < 0 ||
            strcmp(root, path)) continue;
        if (!usb_disk_current(disk, key, device)) return USB_STORAGE_FAILED;
        char *block = NULL;
        if (sd_device_get_sysname(part, &name) < 0 ||
            sd_bus_path_encode(UDISKS_PATH "/block_devices", name, &block) < 0) return USB_STORAGE_FAILED;
        UsbStorageState state = usb_disk_call(disk, block, UDISKS ".Filesystem", "Unmount");
        free(block);
        if (state) return state;
    }
    if (!usb_disk_current(disk, key, device)) return USB_STORAGE_FAILED;
    UsbStorageState state = usb_disk_call(disk, disk->drive, UDISKS ".Drive", power ? "PowerOff" : "Eject");
    return state ? state : USB_STORAGE_EJECTED;
}

static UsbStorageState usb_disk_check(UsbDisk *disk, UsbStorageKey key, int eject)
{
    if (disk->bus) {
        int rc;
        while ((rc = sd_bus_process(disk->bus, NULL)) > 0) {}
        if (disk->ejected) return USB_STORAGE_EJECTED;
        struct inotify_event event;
        while (read(disk->notify - 1, &event, sizeof(event)) == sizeof(event)) {
            if (!(event.mask & IN_CLOSE_WRITE)) continue;
            if (access(disk->remove, F_OK) < 0 && errno == ENOENT) return USB_STORAGE_EJECTED;
        }
        if (rc < 0) usb_disk_close(disk);
        else if (!eject) return USB_STORAGE_CONNECTED;
    }
    sd_device_enumerator *blocks = NULL;
    sd_device *device = NULL, *usb = NULL;
    UsbStorageState state = eject ? USB_STORAGE_FAILED : USB_STORAGE_CONNECTED;
    if (sd_device_enumerator_new(&blocks) < 0 ||
        sd_device_enumerator_add_match_subsystem(blocks, "block", 1) < 0) goto done;
    for (sd_device *part = sd_device_enumerator_get_device_first(blocks); part;
         part = sd_device_enumerator_get_device_next(blocks)) {
        const char *type, *vendor, *product;
        sd_device *parent;
        if (sd_device_get_devtype(part, &type) < 0 || strcmp(type, "disk") ||
            sd_device_get_parent_with_subsystem_devtype(part, "usb", "usb_device", &parent) < 0 ||
            sd_device_get_sysattr_value(parent, "idVendor", &vendor) < 0 ||
            sd_device_get_sysattr_value(parent, "idProduct", &product) < 0 ||
            strtoul(vendor, NULL, 16) != key.vendor || strtoul(product, NULL, 16) != key.product) continue;
        if (device) { state = USB_STORAGE_MANUAL; goto done; }
        device = part;
        usb = parent;
    }
    if (!device || (!disk->bus && !usb_disk_open(disk, device, usb))) goto done;
    if (eject) state = usb_disk_eject(disk, key, device, blocks, usb);
done:
    sd_device_enumerator_unref(blocks);
    return state;
}

/* ---- Per-client command dispatch ---- */

static void handle_client(int fd)
{
    struct display_session display = {.lock = PTHREAD_MUTEX_INITIALIZER, .hdr = -1};
    pthread_t hb;
    int       hb_started = 0;
    char      line[LINE_BUF_MAX];

    g_client_fd = fd;
    agent_log("client connected (fd=%d)", fd);

    if (send_line(fd, "hello") < 0 ||
        send_line(fd, "agent_version:v" ASB_AGENT_VERSION) < 0 ||
        send_line(fd, ASB_FILES_CAPABILITY) < 0 ||
        send_line(fd, USB_EJECT_CAPABILITY) < 0 ||
        send_line(fd, "disk_resize:supported") < 0) {
        agent_log("handshake: send failed");
        goto out;
    }

    if (asb_transport_is_ivshmem() && send_line(fd, "gpu_query") < 0) goto out;

    if (pthread_create(&hb, NULL, heartbeat_thread, &display) != 0) {
        agent_log("heartbeat: pthread_create failed: %s", strerror(errno));
    } else {
        hb_started = 1;
    }

    while (!g_stop) {
        int   n;
        char  tag[32] = "";
        const char *cmd;
        int hdr_requested;
        char *colon;

        char reports[ASB_USB_PORTS][USB_REPORT_SIZE];
        int count;
        if (usb_storage_reports(reports, &count)) {
            for (int i = 0; i < count; ++i)
                if (send_line(fd, reports[i]) < 0) goto out;
            struct pollfd input = { .fd = fd, .events = POLLIN };
            int ready = poll(&input, 1, 200);
            if (!ready || (ready < 0 && errno == EINTR)) continue;
            if (ready < 0) break;
        }
        n = recv_line(fd, line, sizeof(line));
        if (n <= 0) break;

        /* Strip optional "<digits>:" sequence tag */
        cmd   = line;
        colon = strchr(line, ':');
        if (colon && colon > line && (size_t)(colon - line) < sizeof(tag) - 1) {
            int is_seq = 1;
            for (char *p = line; p < colon; p++) {
                if (*p < '0' || *p > '9') { is_seq = 0; break; }
            }
            if (is_seq) {
                size_t t = (size_t)(colon - line + 1);
                memcpy(tag, line, t);
                tag[t] = '\0';
                cmd = colon + 1;
            }
        }

        if (usb_storage_command(cmd)) continue;
        agent_log("cmd: %s", line);

        if (strcmp(cmd, "ping") == 0) {
            send_reply(fd, tag, "ok");
        }
        else if (strcmp(cmd, "shutdown") == 0) {
            send_reply(fd, tag, "ok");
            agent_log("shutdown requested");
            spawn_detached("sleep 1 && systemctl poweroff");
        }
        else if (strcmp(cmd, "restart") == 0) {
            send_reply(fd, tag, "ok");
            agent_log("restart requested");
            spawn_detached("sleep 1 && systemctl reboot");
        }
        else if (strncmp(cmd, "set_ip:", 7) == 0) {
            handle_set_ip(fd, tag, cmd + 7);
        }
        else if (strcmp(cmd, "ssh_enable") == 0) {
            handle_ssh_enable(fd, tag);
        }
        else if (strncmp(cmd, "ssh_deploy_key ", 15) == 0) {
            send_reply(fd, tag, deploy_ssh_key(cmd + 15) ? "ssh_key_deployed" : "ssh_key_failed");
        }
        else if (display_hdr_request(cmd, &hdr_requested)) {
            int state = update_display_hdr(&display, fd, find_graphical_session_uid(), hdr_requested);
            send_reply(fd, tag, state < 0 ? "error:display_hdr:unsupported" : "ok");
        }
        else if (strcmp(cmd, "idd_connect") == 0) {
            /* Mirror Windows handle_idd_connect (tools/agent/agent.c:1485):
             * kill+respawn the helper so a fresh CLDY handshake happens
             * for the new host display session. The monitor thread keeps
             * it alive after that. */
            respawn_clipboard_helper();
            send_reply(fd, tag, "ok");
        }
        else if (strncmp(cmd, "gpu_query_response:", 19) == 0) {
            int n_shares = atoi(cmd + 19);
            handle_gpu_query_response(fd, n_shares);
            /* No reply — host sends this fire-and-forget */
        }
        else if (strcmp(cmd, "gpu_none") == 0) {
            gpu_runtime_ready();
        }
        else if (strcmp(cmd, "gpu_copy") == 0) {
            send_reply(fd, tag, "gpu_query");
        }
        else {
            send_reply(fd, tag, "error:unknown");
        }
    }

out:
    usb_storage_command(USB_WATCH);
    agent_log("client disconnected");
    g_client_fd = -1;
    if (hb_started) {
        /* heartbeat thread checks g_client_fd and exits on its own */
        pthread_join(hb, NULL);
    }
    sd_bus_close_unref(display.bus);
    pthread_mutex_destroy(&display.lock);
}

/* ---- Listener setup ---- */

static int listen_vsock(void)
{
    return asb_posix_listen(AGENT_PORT);
}

/* ---- Signal handling ---- */

static void on_term(int sig)
{
    (void)sig;
    g_stop = 1;
    /* Best-effort: tell host we're stopping before systemd kills us.
     * Use raw write — async-signal-safe. */
    int fd = g_client_fd;
    if (fd >= 0) {
        static const char msg[] = "service_stopping\n";
        ssize_t w = write(fd, msg, sizeof(msg) - 1);
        (void)w;
        shutdown(fd, SHUT_RD);
    }
    if (g_listener_fd >= 0) shutdown(g_listener_fd, SHUT_RDWR);
}

/* ---- Main ---- */

int main(int argc, char **argv)
{
    struct sigaction sa;
    int ls;

    if (argc==2 && !strcmp(argv[1],"--file-transfer-service")) {
        char home[ASB_FILES_PATH_MAX];uid_t uid;gid_t gid;
        if (geteuid()!=0 || !find_primary_user(home,sizeof(home),&uid,&gid)) return 1;
        return asb_files_posix_run(STDERR_FILENO+1,home,uid,gid);
    }

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_term;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT,  &sa, NULL);

    /* Don't die from SIGPIPE if peer goes away mid-write */
    signal(SIGPIPE, SIG_IGN);

    ls = listen_vsock();
    if (ls < 0) return 1;
    g_listener_fd = ls;
    asb_files_posix_start("/proc/self/exe");

    /* Start the clipboard monitor thread BEFORE accepting any control
     * clients. It'll spawn the helper as soon as the user session is
     * ready, independent of host-driven idd_connect. */
    start_clipboard_monitor();
    spawn_detached("set -eu; root=$(findmnt -enro SOURCE /); "
                   "[ -b \"$root\" ] && [ \"$(findmnt -nro FSTYPE /)\" = ext4 ] || exit 0; "
                   "part=$(cat \"/sys/class/block/${root##*/}/partition\"); "
                   "disk=/dev/$(lsblk -dnro PKNAME \"$root\"); "
                   "growpart --fudge 2048 \"$disk\" \"$part\" || [ $? -eq 1 ]; "
                   "resize2fs \"$root\"");

    while (!g_stop) {
        int c = accept(ls, NULL, NULL);
        if (c < 0) {
            if (errno == EINTR) continue;
            agent_log("accept failed: %s", strerror(errno));
            break;
        }
        handle_client(c);
        close(c);
    }

    g_listener_fd = -1;
    close(ls);
    asb_files_posix_stop();
    agent_log("agent stopped");
    return 0;
}

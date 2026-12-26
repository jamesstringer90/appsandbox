#pragma once

static void usb_disk_close(UsbDisk *disk);
static UsbStorageState usb_disk_check(UsbDisk *disk, UsbStorageKey key, int eject);

typedef struct {
    UsbStorageKey key;
    int running, eject;
    UsbStorageState report;
} UsbStorageMonitor;

static UsbStorageMonitor usb_monitors[ASB_USB_PORTS];

#ifdef _WIN32
static SRWLOCK usb_lock = SRWLOCK_INIT;
#define USB_LOCK() AcquireSRWLockExclusive(&usb_lock)
#define USB_UNLOCK() ReleaseSRWLockExclusive(&usb_lock)
#else
static pthread_mutex_t usb_lock = PTHREAD_MUTEX_INITIALIZER;
#define USB_LOCK() pthread_mutex_lock(&usb_lock)
#define USB_UNLOCK() pthread_mutex_unlock(&usb_lock)
#endif

static int usb_storage_current(UsbStorageKey key)
{
    int current = 0;
    USB_LOCK();
    for (unsigned i = 0; i < ASB_USB_PORTS; ++i)
        if (usb_key_equal(usb_monitors[i].key, key)) current = 1;
    USB_UNLOCK();
    return current;
}

#ifdef _WIN32
static DWORD WINAPI usb_monitor(void *argument)
#else
static void *usb_monitor(void *argument)
#endif
{
    UsbStorageMonitor *monitor = argument;
    UsbDisk disk = {0};
    UsbStorageKey active = {0};
    for (;;) {
        USB_LOCK();
        UsbStorageKey key = monitor->key;
        int eject = monitor->eject;
        monitor->eject = 0;
        if (!key.token) monitor->running = 0;
        USB_UNLOCK();
        if (!key.token) break;
        if (!usb_key_equal(active, key)) {
            if (active.token) usb_disk_close(&disk);
            memset(&disk, 0, sizeof(disk));
            active = key;
        }
        UsbStorageState state = usb_disk_check(&disk, key, eject);
        if (state != USB_STORAGE_CONNECTED) {
            USB_LOCK();
            int current = usb_key_equal(monitor->key, key);
            int done = current && (state == USB_STORAGE_EJECTED || state == USB_STORAGE_MANUAL);
            if (current) monitor->report = state;
            if (done) monitor->running = 0;
            USB_UNLOCK();
            if (done) break;
        }
#ifdef _WIN32
        Sleep(300);
#else
        usleep(300000);
#endif
    }
    if (active.token) usb_disk_close(&disk);
    return 0;
}

static int usb_storage_command(const char *cmd)
{
    int eject = !strncmp(cmd, USB_EJECT, sizeof(USB_EJECT) - 1);
    if (!eject && strncmp(cmd, USB_WATCH, sizeof(USB_WATCH) - 1)) return 0;
    UsbStorageKey keys[ASB_USB_PORTS];
    int count = usb_keys_read(cmd + (eject ? sizeof(USB_EJECT) : sizeof(USB_WATCH)) - 1,
                              keys, eject ? 1 : ASB_USB_PORTS);
    if (count < 0) return 1;
    USB_LOCK();
    for (unsigned i = 0; i < ASB_USB_PORTS; ++i) {
        UsbStorageMonitor *monitor = &usb_monitors[i];
        if (!monitor->key.token) continue;
        int j = 0;
        while (j < count && !usb_key_equal(monitor->key, keys[j])) ++j;
        if (j < count) {
            keys[j].token = 0;
            if (eject && monitor->running) monitor->eject = 1;
        } else if (!eject) {
            monitor->key.token = 0;
            monitor->report = USB_STORAGE_CONNECTED;
            monitor->eject = 0;
        }
    }
    for (int j = 0; !eject && j < count; ++j) {
        if (!keys[j].token) continue;
        UsbStorageMonitor *monitor = NULL;
        for (unsigned i = 0; i < ASB_USB_PORTS; ++i) {
            if (usb_monitors[i].key.token) continue;
            monitor = &usb_monitors[i];
            if (!monitor->running) break;
        }
        if (!monitor) break;
        monitor->key = keys[j];
        if (!monitor->running) {
#ifdef _WIN32
            monitor->running = QueueUserWorkItem(usb_monitor, monitor, WT_EXECUTELONGFUNCTION);
#else
            pthread_t thread;
            monitor->running = !pthread_create(&thread, NULL, usb_monitor, monitor);
            if (monitor->running) pthread_detach(thread);
#endif
            if (!monitor->running) monitor->report = USB_STORAGE_MANUAL;
        }
    }
    USB_UNLOCK();
    return 1;
}

static int usb_storage_reports(char reports[][USB_REPORT_SIZE], int *count)
{
    int active = 0;
    *count = 0;
    USB_LOCK();
    for (unsigned i = 0; i < ASB_USB_PORTS; ++i) {
        UsbStorageMonitor *monitor = &usb_monitors[i];
        if (!monitor->key.token) continue;
        active = 1;
        if (!monitor->report) continue;
        char *line = reports[(*count)++];
        memcpy(line, USB_REPORT, sizeof(USB_REPORT) - 1);
        line[sizeof(USB_REPORT) - 1] = (char)monitor->report;
        usb_key_write(line + sizeof(USB_REPORT), monitor->key);
        monitor->report = USB_STORAGE_CONNECTED;
    }
    USB_UNLOCK();
    return active;
}

#undef USB_LOCK
#undef USB_UNLOCK

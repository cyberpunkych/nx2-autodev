#pragma once
#define NX2_HOST_DIRECT
// Host-side substitutes for testing the plugin's command and logging logic.
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <errno.h>
#include <pthread.h>
#include <poll.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int64_t s64;
typedef int32_t s32;
typedef u32 Result;
typedef u32 Handle;
#define INVALID_HANDLE 0
#define R_SUCCEEDED(r) ((r) == 0)
#define R_FAILED(r) ((r) != 0)
#define R_MODULE(r) ((r) & 0x1ff)
#define R_DESCRIPTION(r) (((r) >> 9) & 0x1fff)
#define AppletType_None 0

static inline const char *test_path(const char *p, char *buf, size_t n) {
    if (!strncmp(p, "sdmc:", 5)) {
        snprintf(buf, n, "%s%s", getenv("NX2_TEST_ROOT"), p + 5);
        return buf;
    }
    if (!strncmp(p, "nx2albumn:", 10) || !strncmp(p, "nx2albums:", 10)) {
        snprintf(buf, n, "%s/%s%s", getenv("NX2_TEST_ROOT"),
                 p[8] == 'n' ? "image-nand" : "image-sd", p + 10);
        return buf;
    }
    return p;
}
static FILE *test_upload_file;
static inline FILE *test_fopen(const char *p, const char *m) {
    char b[1024];
    FILE *f = fopen(test_path(p, b, sizeof b), m);
    if (f && strstr(p, ".nx2-upload-"))
        test_upload_file = f;
    return f;
}
static inline size_t test_fwrite(const void *ptr, size_t size, size_t count, FILE *f) {
    if (f == test_upload_file && getenv("NX2_TEST_TRACE_UPLOAD")) {
        FILE *log = test_fopen("sdmc:/upload-writes.txt", "a");
        if (log) {
            fprintf(log, "%zu\n", size * count);
            fclose(log);
        }
        FILE *fail = test_fopen("sdmc:/fail-upload", "r");
        if (fail) {
            fclose(fail);
            errno = ENOSPC;
            return 0;
        }
    }
    return fwrite(ptr, size, count, f);
}
static inline int test_fclose(FILE *f) {
    if (f == test_upload_file)
        test_upload_file = NULL;
    return fclose(f);
}
#define fwrite test_fwrite
#define fclose test_fclose
static inline int test_mkdir(const char *p, mode_t m) {
    char b[1024]; return mkdir(test_path(p, b, sizeof b), m);
}
static inline int test_stat(const char *p, struct stat *s) {
    char b[1024]; return stat(test_path(p, b, sizeof b), s);
}
static inline int test_remove(const char *p) {
    char b[1024]; return remove(test_path(p, b, sizeof b));
}
static inline int test_rename(const char *a, const char *b) {
    char x[1024], y[1024];
    test_path(a, x, sizeof x);
    test_path(b, y, sizeof y);
    struct stat st;
    if (stat(y, &st) == 0) { errno = EEXIST; return -1; }
    return rename(x, y);
}
#define rename test_rename
#define fopen test_fopen
#define mkdir test_mkdir
static inline int test_stat_fn(const char *p, struct stat *s) { return test_stat(p, s); }
#define remove test_remove

static inline u64 armGetSystemTick(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (u64)t.tv_sec * 1000000000ULL + (u64)t.tv_nsec;
}
static inline u64 armTicksToNs(u64 t) { return t; }
static inline void svcSleepThread(s64 ns) {
    // Speed up startup and controller delays in host tests.
    ns /= 20;
    struct timespec t = {ns / 1000000000LL, ns % 1000000000LL};
    nanosleep(&t, NULL);
}
static inline Result svcSignalEvent(Handle h) { (void)h; return 0; }
static inline Result fsInitialize(void) { return 0; }
static inline Result fsdevMountSdmc(void) { return 0; }
static inline Result capsscInitialize(void) { return 0; }
static inline Result hiddbgInitialize(void) { return 0; }

#define CAPSSC_JPEG_BUFFER_SIZE 0x80000
typedef enum { ViLayerStack_Default = 0, ViLayerStack_Screenshot = 2 } ViLayerStack;
typedef enum { ViServiceType_Default = -1 } ViServiceType;
static inline void test_trace(const char *s) {
    FILE *f = fopen("sdmc:/trace.txt", "a");
    if (f) { fprintf(f, "%s\n", s); fclose(f); }
}
static inline bool test_log_contains(const char *s) {
    FILE *f = fopen("sdmc:/switch/nx2-autodev/debug.log", "r");
    if (!f) return false;
    char line[1024];
    bool found = false;
    while (fgets(line, sizeof line, f))
        if (strstr(line, s)) found = true;
    fclose(f);
    return found;
}
static inline Result viInitialize(ViServiceType t) {
    (void)t;
    test_trace("viInitialize");
    _exit(90);
}
static inline Result capsscCaptureJpegScreenShot(u64 *n, void *buf, size_t size, ViLayerStack l, s64 timeout) {
    (void)size; (void)timeout;
    test_trace(test_log_contains("before capsscCaptureJpegScreenShot") ? "capture logged" : "capture unlogged");
    if (getenv("NX2_TEST_CAPTURE_BLOCK")) {
        test_trace("capture blocked");
        for (;;) pause();
    }
    if (getenv("NX2_TEST_CAPTURE_FAIL")) return 0x1234;
    if (l == ViLayerStack_Default && getenv("NX2_TEST_CAPTURE_FALLBACK")) return 0x1234;
    const unsigned char data[] = {0xff, 0xd8, 0xff, 0xd9};
    memcpy(buf, data, sizeof data); *n = sizeof data; return 0;
}

enum {
 HidNpadButton_A=1, HidNpadButton_B=2, HidNpadButton_X=4, HidNpadButton_Y=8,
 HidNpadButton_StickL=16, HidNpadButton_StickR=32, HidNpadButton_L=64,
 HidNpadButton_R=128, HidNpadButton_ZL=256, HidNpadButton_ZR=512,
 HidNpadButton_Plus=1024, HidNpadButton_Minus=2048, HidNpadButton_Left=4096,
 HidNpadButton_Up=8192, HidNpadButton_Right=16384, HidNpadButton_Down=32768,
 HiddbgNpadButton_Home=1<<18, HiddbgNpadButton_Capture=1<<19
};
#define HidDeviceType_FullKey3 3
#define HidNpadInterfaceType_Bluetooth 1
#define RGBA8_MAXALPHA(r,g,b) ((u32)(r) | ((u32)(g)<<8) | ((u32)(b)<<16) | 0xff000000U)
typedef struct { u64 handle; } HiddbgHdlsHandle;
typedef struct { u64 id; } HiddbgHdlsSessionId;
typedef struct { u8 deviceType, npadInterfaceType; u32 singleColorBody, singleColorButtons, colorLeftGrip, colorRightGrip; } HiddbgHdlsDeviceInfo;
typedef struct { u32 battery_level, flags; u64 buttons; } HiddbgHdlsState;

static inline void test_event(const char *s) {
    FILE *f = fopen("sdmc:/events.txt", "a");
    if (f) { fprintf(f, "%s\n", s); fclose(f); }
}
static inline Result hiddbgAttachHdlsWorkBuffer(HiddbgHdlsSessionId *s, void *b, size_t n) {
    (void)b; (void)n; s->id=1; test_event("work"); return 0;
}
static inline Result hiddbgReleaseHdlsWorkBuffer(HiddbgHdlsSessionId s) { (void)s; test_event("release-work"); return 0; }
static inline Result hiddbgAttachHdlsVirtualDevice(HiddbgHdlsHandle *h, const HiddbgHdlsDeviceInfo *i) {
    (void)i; h->handle=1; test_event("attach"); return 0;
}
static inline Result hiddbgDetachHdlsVirtualDevice(HiddbgHdlsHandle h) {
    (void)h;
    FILE *fail = fopen("sdmc:/fail-detach", "r");
    if (fail) { fclose(fail); test_event("detach-failed"); return 0x3333; }
    test_event("detach"); return 0;
 }
static inline Result hiddbgIsHdlsVirtualDeviceAttached(HiddbgHdlsSessionId s, HiddbgHdlsHandle h, bool *out) {
    (void)s; (void)h; *out=true; return 0;
}
#include "album_mock.h"
#define opendir test_opendir

static inline Result hiddbgSetHdlsState(HiddbgHdlsHandle h, const HiddbgHdlsState *s) {
    (void)h;
    FILE *fail = fopen("sdmc:/fail-hid", "r");
    if (fail) {
        char mode[32] = {0};
        if (!fgets(mode, sizeof mode, fail)) mode[0] = 0;
        fclose(fail);
        if ((!strncmp(mode, "release", 7) && s->buttons == 0) ||
            (!strncmp(mode, "all", 3)) ||
            (!strncmp(mode, "combo", 5) && s->buttons == (HidNpadButton_R | HidNpadButton_A))) {
            test_event("hid-failed");
            return 0x2222;
        }
    }
    static u64 capture_started;
    if (s->buttons == HiddbgNpadButton_Capture) {
        capture_started = armGetSystemTick();
    } else if (capture_started) {
        u64 elapsed_ms = (armGetSystemTick() - capture_started) / 1000000ULL;
        capture_started = 0;
        // Host sleeps are 20 times faster than console sleeps.
        album_test_capture(elapsed_ms >= 30);
    }
    char b[64]; snprintf(b, sizeof b, "buttons=%llu", (unsigned long long)s->buttons);
    test_event(b); return 0;
}

typedef pthread_mutex_t Mutex;
typedef struct { pthread_t thread; void (*entry)(void *); void *arg; } Thread;
typedef void (*ThreadFunc)(void *);
#define CUR_THREAD_HANDLE 0xFFFF8000
static inline void mutexInit(Mutex *m) { pthread_mutex_init(m, NULL); }
static inline void mutexLock(Mutex *m) { pthread_mutex_lock(m); }
static inline void mutexUnlock(Mutex *m) { pthread_mutex_unlock(m); }
static inline Result svcGetThreadPriority(s32 *p, Handle h) { (void)h; *p = 0x2c; return 0; }
static inline void *test_thread_entry(void *arg) {
    Thread *t = arg; t->entry(t->arg); return NULL;
}
static inline Result threadCreate(Thread *t, ThreadFunc entry, void *arg, void *stack, size_t size, int prio, int cpu) {
    (void)stack; (void)size; (void)prio; (void)cpu;
    if (getenv("NX2_TEST_THREAD_FAIL")) return 0x4444;
    t->entry = entry; t->arg = arg; return 0;
}
static inline Result threadStart(Thread *t) { return pthread_create(&t->thread, NULL, test_thread_entry, t) ? 1 : 0; }
static inline Result threadClose(Thread *t) { (void)t; return 0; }

typedef struct { int unused; } Event;
typedef struct { u8 bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol; } UsbCommsInterfaceInfo;
typedef enum { UsbState_Detached=0, UsbState_Configured=5 } UsbState;
#define USB_CLASS_VENDOR_SPEC 0xff

static int test_usb_fd = -1;
static Event test_usb_event;
static Event test_usb_write_event;
static void *test_rx_buffer;
static size_t test_rx_size;
static u32 test_rx_transferred;
static bool test_rx_ready;

static inline Result usbCommsInitializeEx(u32 n, const UsbCommsInterfaceInfo *i, uint16_t v, uint16_t p) {
    (void)n; (void)i; (void)v; (void)p;
    test_trace(test_log_contains("before usbCommsInitializeEx") ? "usb logged" : "usb unlogged");
    if (getenv("NX2_TEST_USB_FAIL")) return 0x4321;
    struct sockaddr_un addr = {.sun_family=AF_UNIX};
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s/usb.sock", getenv("NX2_TEST_ROOT"));
    unlink(addr.sun_path);
    test_usb_fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (test_usb_fd < 0 || bind(test_usb_fd, (struct sockaddr *)&addr, sizeof addr) < 0) return 1;
    return 0;
}
static size_t test_rx_pending_size, test_rx_pending_offset;
static inline void usbCommsExit(void) {
    test_rx_pending_size = test_rx_pending_offset = 0;
    if (test_usb_fd >= 0) close(test_usb_fd);
    test_usb_fd = -1;
}
static inline void usbCommsSetErrorHandling(bool b) { (void)b; }
static inline Result usbDsGetState(UsbState *s) { *s=UsbState_Configured; return 0; }
static inline Event *usbCommsGetReadCompletionEvent(u32 i) { (void)i; return &test_usb_event; }
static inline Event *usbCommsGetWriteCompletionEvent(u32 i) { (void)i; return &test_usb_write_event; }
static inline Result usbCommsReadAsync(void *b, size_t n, u32 *urb, u32 i) {
    (void)i; test_rx_buffer=b; test_rx_size=n; test_rx_ready=false; *urb=1; return 0;
}
static unsigned char test_rx_pending[65536];

static inline Result eventWait(Event *e, u64 timeout) {
    if (e == &test_usb_write_event) return 0;
    if (test_rx_ready) return 0;
    if (test_rx_pending_offset == test_rx_pending_size) {
        ssize_t n = recv(test_usb_fd, test_rx_pending, sizeof test_rx_pending, MSG_DONTWAIT);
        if (n < 0 && timeout) {
            struct pollfd pfd = {.fd = test_usb_fd, .events = POLLIN};
            int ms = (int)((timeout + 999999ULL) / 1000000ULL);
            if (poll(&pfd, 1, ms) > 0)
                n = recv(test_usb_fd, test_rx_pending, sizeof test_rx_pending, MSG_DONTWAIT);
        }
        if (n < 0) return 1;
        test_rx_pending_size = (size_t)n;
        test_rx_pending_offset = 0;
    }
    size_t n = test_rx_pending_size - test_rx_pending_offset;
    if (n > test_rx_size) n = test_rx_size;
    memcpy(test_rx_buffer, test_rx_pending + test_rx_pending_offset, n);
    test_rx_pending_offset += n;
    test_rx_transferred=(u32)n;
    test_rx_ready=true;
    return 0;
}
static inline Result usbCommsGetReadResult(u32 urb, u32 *n, u32 i) {
    (void)urb; (void)i; *n=test_rx_transferred; test_rx_ready=false; return 0;
}
static inline Result usbCommsWriteAsync(void *b, size_t n, u32 *urb, u32 i) {
    (void)i;
    struct sockaddr_un addr = {.sun_family=AF_UNIX};
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s/host.sock", getenv("NX2_TEST_ROOT"));
    ssize_t sent=sendto(test_usb_fd,b,n,0,(struct sockaddr *)&addr,sizeof addr);
    if (sent != (ssize_t)n) return 1;
    *urb=(u32)n;
    return 0;
}
static inline Result usbCommsGetWriteResult(u32 urb, u32 *n, u32 i) {
    (void)i; *n=urb; return 0;
}

// Function-like macro redirects calls while preserving the struct stat type.
#define stat(p, s) test_stat_fn(p, s)

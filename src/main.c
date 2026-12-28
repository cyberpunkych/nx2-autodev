// SPDX-License-Identifier: MIT
// nx2-caps-hid-probe — kaiHEN plugin for test screenshots and controller input.

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <sys/stat.h>
#include <unistd.h>
#include <stdint.h>
#include <switch.h>
#include <kaihen/plugin.h>

u32 __nx_applet_type = AppletType_None;
size_t __nx_heap_size = 0x400000;

void __appInit(void) {}
void __appExit(void) {}

#define PLUGIN_NAME "nx2-caps-hid-probe"
#define LOG_DIR     "sdmc:/kaihen/plugins/" PLUGIN_NAME
#define LOG_PATH    LOG_DIR "/probe.log"
#define VISIBLE_DIR "sdmc:/switch/nx2-autodev"
#define LINE_SIZE   256
#define USB_CHUNK   0x1000
#define USB_VID     0x057e
#define USB_PID     0x4e59

static bool sd_mounted, caps_ok, hid_ok;
static bool screenshot_saved;
static Result caps_rc = (Result)-1, hid_rc = (Result)-1;
static unsigned char jpeg[CAPSSC_JPEG_BUFFER_SIZE] __attribute__((aligned(0x1000)));
static unsigned char hdls_mem[0x1000] __attribute__((aligned(0x1000)));
static HiddbgHdlsSessionId hdls_session;
static HiddbgHdlsHandle pad;
static HiddbgHdlsState pad_state;
static bool hdls_attached, pad_attached;
static u64 now_ms(void)
{
    return armTicksToNs(armGetSystemTick()) / 1000000ULL;
}

static void sleep_ms(unsigned ms)
{
    svcSleepThread((s64)ms * 1000000LL);
}

static bool write_file(const char *path, const void *data, size_t size, bool append)
{
    if (!sd_mounted)
        return false;
    FILE *f = fopen(path, append ? "ab" : "wb");
    if (!f)
        return false;
    bool ok = fwrite(data, 1, size, f) == size;
    if (fflush(f) != 0)
        ok = false;
    if (fsync(fileno(f)) != 0)
        ok = false;
    if (fclose(f) != 0)
        ok = false;
    return ok;
}

static bool quiet_frame_logs;

static void log_line(const char *fmt, ...)
{
    if (quiet_frame_logs)
        return;
    char line[512];
    int n = snprintf(line, sizeof line, "[%llu ms] ", (unsigned long long)now_ms());
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    size_t len = strlen(line);
    line[len++] = '\n';
    line[len] = 0;

    static const char *paths[] = {
        VISIBLE_DIR "/debug.log",
        LOG_DIR "/debug.log",
    };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        struct stat st;
        bool append = stat(paths[i], &st) != 0 || st.st_size < 256 * 1024;
        write_file(paths[i], line, len, append);
    }
}

static void log_result(const char *label, Result rc)
{
    log_line("%s: %s rc=0x%08x module=%u desc=%u", label,
             R_SUCCEEDED(rc) ? "PASS" : "FAIL", (unsigned)rc,
             (unsigned)R_MODULE(rc), (unsigned)R_DESCRIPTION(rc));
}

#define TRACE_RESULT(label, expr) ({ \
    log_line("before %s", label); \
    Result traced_rc = (expr); \
    log_line("after %s rc=0x%08x", label, (unsigned)traced_rc); \
    traced_rc; \
})

static int result_line(char *buf, size_t size, const char *label, Result rc)
{
    return snprintf(buf, size, "%s: %s rc=0x%08x module=%u desc=%u\n", label,
                    R_SUCCEEDED(rc) ? "PASS" : "FAIL", (unsigned)rc,
                    (unsigned)R_MODULE(rc), (unsigned)R_DESCRIPTION(rc));
}

// Mirror only diagnostic files written by kaiHEN. Compare contents so that
// unchanged logs do not cause repeated SD writes.
static bool mirror_file(const char *src, const char *dst)
{
    if (!sd_mounted)
        return false;
    FILE *in = fopen(src, "rb");
    if (!in)
        return false;

    FILE *old = fopen(dst, "rb");
    bool same = old != NULL;
    unsigned char a[4096], b[4096];
    size_t total = 0;
    bool error = false;

    for (;;) {
        size_t n = fread(a, 1, sizeof a, in);
        total += n;
        if (total > 4 * 1024 * 1024) {
            error = true;
            break;
        }
        if (same && n && (fread(b, 1, n, old) != n || memcmp(a, b, n) != 0))
            same = false;
        if (n < sizeof a) {
            if (ferror(in))
                error = true;
            break;
        }
    }
    if (same && old && fgetc(old) != EOF)
        same = false;
    if (old)
        fclose(old);

    bool ok = !error;
    if (ok && !same) {
        if (fseek(in, 0, SEEK_SET) != 0) {
            ok = false;
        } else {
            FILE *out = fopen(dst, "wb");
            if (!out) {
                ok = false;
            } else {
                size_t copied = 0, n;
                while ((n = fread(a, 1, sizeof a, in)) > 0) {
                    copied += n;
                    if (copied > 4 * 1024 * 1024 || fwrite(a, 1, n, out) != n) {
                        ok = false;
                        break;
                    }
                }
                if (ferror(in))
                    ok = false;
                if (fflush(out) != 0)
                    ok = false;
                if (fsync(fileno(out)) != 0)
                    ok = false;
                if (fclose(out) != 0)
                    ok = false;
            }
        }
    }
    fclose(in);
    return ok;
}

static unsigned mirror_kaihen_logs(void)
{
    static bool traced;
    bool trace = !traced;
    traced = true;
    unsigned count = 0;
    if (trace) log_line("before mirroring kaihen/plugin-status.txt");
    if (mirror_file("sdmc:/kaihen/plugin-status.txt", VISIBLE_DIR "/kaihen-plugin-status.txt"))
        count++;
    if (trace) log_line("after mirroring kaihen/plugin-status.txt");
    if (trace) log_line("before mirroring kaihen/hen-log.txt");
    if (mirror_file("sdmc:/kaihen/hen-log.txt", VISIBLE_DIR "/kaihen-hen-log.txt"))
        count++;
    if (trace) log_line("after mirroring kaihen/hen-log.txt");
    return count;
}

static bool capture_system(u64 *size, char *reply, size_t reply_size)
{
    *size = 0;
    if (!caps_ok) {
        snprintf(reply, reply_size, "ERR caps:sc unavailable rc=0x%08x", (unsigned)caps_rc);
        return false;
    }
    // caps:sc sends capture requests directly and does not need a VI session.
    static const ViLayerStack layers[] = { ViLayerStack_Default, ViLayerStack_Screenshot };
    Result rc = (Result)-1;
    for (size_t i = 0; i < sizeof layers / sizeof layers[0]; i++) {
        u64 n = 0;
        log_line("before capsscCaptureJpegScreenShot layer=%d", (int)layers[i]);
        rc = capsscCaptureJpegScreenShot(&n, jpeg, sizeof jpeg, layers[i], 2000000000LL);
        log_line("after capsscCaptureJpegScreenShot layer=%d rc=0x%08x bytes=%llu",
                 (int)layers[i], (unsigned)rc, (unsigned long long)n);
        if (R_SUCCEEDED(rc) && n >= 4 && n <= sizeof jpeg && jpeg[0] == 0xff && jpeg[1] == 0xd8) {
            *size = n;
            log_line("before saving screenshot.jpg");
            bool saved = write_file(VISIBLE_DIR "/screenshot.jpg", jpeg, (size_t)n, false);
            log_line("after saving screenshot.jpg saved=%d", saved ? 1 : 0);
            screenshot_saved = saved;
            log_line("screenshot: PASS layer=%d bytes=%llu saved=%d", (int)layers[i],
                     (unsigned long long)n, saved ? 1 : 0);
            snprintf(reply, reply_size, "OK screenshot %llu", (unsigned long long)n);
            return true;
        }
        log_line("screenshot: FAIL layer=%d rc=0x%08x bytes=%llu", (int)layers[i],
                 (unsigned)rc, (unsigned long long)n);
    }
    snprintf(reply, reply_size, "ERR screenshot rc=0x%08x", (unsigned)rc);
    return false;
}

static const struct {
    const char *name;
    u64 mask;
} buttons[] = {
    {"A", HidNpadButton_A}, {"B", HidNpadButton_B},
    {"X", HidNpadButton_X}, {"Y", HidNpadButton_Y},
    {"L", HidNpadButton_L}, {"R", HidNpadButton_R},
    {"ZL", HidNpadButton_ZL}, {"ZR", HidNpadButton_ZR},
    {"PLUS", HidNpadButton_Plus}, {"MINUS", HidNpadButton_Minus},
    {"LEFT", HidNpadButton_Left}, {"UP", HidNpadButton_Up},
    {"RIGHT", HidNpadButton_Right}, {"DOWN", HidNpadButton_Down},
    {"LS", HidNpadButton_StickL}, {"RS", HidNpadButton_StickR},
    {"HOME", HiddbgNpadButton_Home}, {"CAPTURE", HiddbgNpadButton_Capture},
};

static bool find_button(const char *name, u64 *mask)
{
    for (size_t i = 0; i < sizeof buttons / sizeof buttons[0]; i++) {
        if (!strcasecmp(name, buttons[i].name)) {
            *mask = buttons[i].mask;
            return true;
        }
    }
    return false;
}

#include "hold_input.h"

static Result detach_pad_impl(void);

static Result detach_pad(void)
{
    if (!hold_thread_started)
        return detach_pad_impl();

    Result released = hold_release();
    if (hold_is_active()) {
        // The watchdog could not release the controller. Serialize another attempt.
        hold_lock_input();
        Result rc = detach_pad_impl();
        if (!pad_attached) {
            hold_active = false;
            hold_releasing = false;
        }
        hold_unlock_input();
        return R_FAILED(released) ? released : rc;
    }
    Result rc = detach_pad_impl();
    return R_FAILED(released) ? released : rc;
}

static Result detach_pad_impl(void)
{
    Result first = 0;
    if (pad_attached) {
        pad_state.buttons = 0;
        Result rc = TRACE_RESULT("hiddbgSetHdlsState", hiddbgSetHdlsState(pad, &pad_state));
        if (R_FAILED(rc)) {
            log_result("release", rc);
            first = rc;
        }
        rc = TRACE_RESULT("hiddbgDetachHdlsVirtualDevice", hiddbgDetachHdlsVirtualDevice(pad));
        log_result("hiddbgDetachHdlsVirtualDevice", rc);
        if (R_FAILED(rc))
            return rc;
        pad_attached = false;
    }
    if (hdls_attached) {
        Result rc = TRACE_RESULT("hiddbgReleaseHdlsWorkBuffer", hiddbgReleaseHdlsWorkBuffer(hdls_session));
        log_result("hiddbgReleaseHdlsWorkBuffer", rc);
        if (R_FAILED(rc))
            return rc;
        hdls_attached = false;
    }
    return first;
}

static Result attach_pad(void)
{
    if (pad_attached) {
        bool attached = false;
        Result rc = TRACE_RESULT("hiddbgIsHdlsVirtualDeviceAttached", hiddbgIsHdlsVirtualDeviceAttached(hdls_session, pad, &attached));
        if (R_SUCCEEDED(rc) && attached)
            return 0;
        if (R_FAILED(rc))
            return rc;
        pad_attached = false;
    }
    if (!hdls_attached) {
        memset(hdls_mem, 0, sizeof hdls_mem);
        Result rc = TRACE_RESULT("hiddbgAttachHdlsWorkBuffer", hiddbgAttachHdlsWorkBuffer(&hdls_session, hdls_mem, sizeof hdls_mem));
        log_result("hiddbgAttachHdlsWorkBuffer", rc);
        if (R_FAILED(rc))
            return rc;
        hdls_attached = true;
    }

    HiddbgHdlsDeviceInfo info = {0};
    info.deviceType = HidDeviceType_FullKey3;
    info.npadInterfaceType = HidNpadInterfaceType_Bluetooth;
    info.singleColorBody = RGBA8_MAXALPHA(255, 255, 255);
    info.singleColorButtons = RGBA8_MAXALPHA(0, 0, 0);
    info.colorLeftGrip = RGBA8_MAXALPHA(230, 255, 0);
    info.colorRightGrip = RGBA8_MAXALPHA(0, 40, 20);

    Result rc = TRACE_RESULT("hiddbgAttachHdlsVirtualDevice", hiddbgAttachHdlsVirtualDevice(&pad, &info));
    log_result("hiddbgAttachHdlsVirtualDevice", rc);
    if (R_FAILED(rc)) {
        detach_pad();
        return rc;
    }
    pad_attached = true;
    memset(&pad_state, 0, sizeof pad_state);
    pad_state.battery_level = 4;
    pad_state.flags = 1;
    rc = TRACE_RESULT("hiddbgSetHdlsState", hiddbgSetHdlsState(pad, &pad_state));
    if (R_FAILED(rc)) {
        log_result("hiddbgSetHdlsState neutral", rc);
        detach_pad();
        return rc;
    }
    sleep_ms(500);
    return 0;
}

static bool press_button(const char *name, unsigned ms, char *reply, size_t reply_size)
{
    u64 mask;
    if (!find_buttons(name, &mask)) {
        snprintf(reply, reply_size, "ERR unknown button");
        return false;
    }
    bool held = hold_is_active();
    if (hold_blocks_input()) {
        snprintf(reply, reply_size, "ERR button hold ended automatically; send release before pressing buttons");
        return false;
    }
    if (held)
        return hold_press(name, ms, reply, reply_size);
    return hold_timed(name, ms, reply, reply_size);
}

static bool parse_duration(const char *s, unsigned *out)
{
    if (!*s)
        return false;
    unsigned value = 0;
    for (; *s; s++) {
        if (!isdigit((unsigned char)*s))
            return false;
        value = value * 10 + (unsigned)(*s - '0');
        if (value > 5000)
            return false;
    }
    if (value < 20)
        return false;
    *out = value;
    return true;
}

#include "album.h"
#include "direct_capture.h"

static u64 dc_last_frame;

static bool capture_direct(u64 *size, char *reply, size_t reply_size)
{
    screenshot_from_file = false;
    screenshot_saved = false;
    if (!dc_frame(size, reply, reply_size))
        return false;
    dc_last_frame = now_ms();
    if (album_copy_for_mtp)
        screenshot_saved = write_file(VISIBLE_DIR "/screenshot.jpg", jpeg, (size_t)*size, false);
    return true;
}

static bool capture(u64 *size, char *reply, size_t reply_size)
{
    screenshot_from_file = false;
    bool ok = capture_direct(size, reply, reply_size);
    dc_close();
    if (ok)
        return true;

    char primary[256];
    snprintf(primary, sizeof primary, "%s", reply);
    log_line("using Album fallback after %s", primary);
    if (capture_album(size, reply, reply_size))
        return true;
    char fallback[256];
    snprintf(fallback, sizeof fallback, "%s", reply);
    snprintf(reply, reply_size, "ERR album fallback failed: %.180s; %.250s", primary, fallback);
    return false;
}

// Returns the number of JPEG bytes to send after the reply line.
static u64 execute(char *line, char *reply, size_t reply_size)
{
    screenshot_from_file = false;
    char *args[6];
    int argc = 0;
    char *save = NULL;
    for (char *p = strtok_r(line, " \t\r\n", &save); p; p = strtok_r(NULL, " \t\r\n", &save)) {
        if (argc == 6) {
            snprintf(reply, reply_size, "ERR too many arguments");
            return 0;
        }
        args[argc++] = p;
    }
    if (!argc) {
        snprintf(reply, reply_size, "ERR empty command");
        return 0;
    }

    if (dc_active() && strcmp(args[0], "record-frame") && strcmp(args[0], "record-stop"))
        dc_close();

    if (!strcmp(args[0], "status") && argc == 1) {
        hold_lock_input();
        bool attached = pad_attached;
        hold_unlock_input();
        snprintf(reply, reply_size,
                 "OK nx2-autodev 1.5.0 caps:sc=%s hid:dbg=%s controller=%s sd=%s",
                 caps_ok ? "open" : "closed", hid_ok ? "open" : "closed",
                 attached ? "attached" : "detached", sd_mounted ? "mounted" : "unavailable");
    } else if (!strcmp(args[0], "screenshot") && argc == 1) {
        u64 size = 0;
        if (capture(&size, reply, reply_size))
            return size;
    } else if (!strcmp(args[0], "system-screenshot") && argc == 1) {
        u64 size = 0;
        if (capture_system(&size, reply, reply_size))
            return size;
    } else if (!strcmp(args[0], "album-screenshot") && argc == 1) {
        u64 size = 0;
        if (capture_album(&size, reply, reply_size))
            return size;
    } else if ((!strcmp(args[0], "video") || !strcmp(args[0], "album-video")) && argc == 1) {
        u64 size = 0;
        if (capture_album_media(true, &size, reply, reply_size))
            return size;
    } else if (!strcmp(args[0], "direct-screenshot") && argc == 1) {
        u64 size = 0;
        bool ok = capture_direct(&size, reply, reply_size);
        dc_close();
        if (ok)
            return size;
    } else if ((!strcmp(args[0], "record-start") || !strcmp(args[0], "record-frame")) && argc == 1) {
        u64 size = 0;
        if (album_copy_for_mtp) {
            snprintf(reply, reply_size, "ERR direct recording requires direct USB");
            return 0;
        }
        if (!strcmp(args[0], "record-frame") && !dc_active()) {
            snprintf(reply, reply_size, "ERR no direct recording is active");
            return 0;
        }
        if (capture_direct(&size, reply, reply_size))
            return size;
    } else if (!strcmp(args[0], "record-stop") && argc == 1) {
        dc_close();
        snprintf(reply, reply_size, "OK recording stopped");
    } else if (!strcmp(args[0], "press") && (argc == 2 || argc == 3)) {
        unsigned ms = 100;
        if (argc == 3 && !parse_duration(args[2], &ms))
            snprintf(reply, reply_size, "ERR duration must be 20-5000 ms");
        else
            press_button(args[1], ms, reply, reply_size);
    } else if ((!strcmp(args[0], "hold") || !strcmp(args[0], "hold-start")) &&
               (argc == 2 || argc == 3)) {
        bool keep = !strcmp(args[0], "hold-start");
        unsigned ms = keep ? HOLD_DEFAULT_MS : 1000;
        if (argc == 3 && !parse_hold_duration(args[2], &ms))
            snprintf(reply, reply_size, "ERR hold duration must be 20-30000 ms");
        else if (keep)
            hold_begin(args[1], ms, reply, reply_size);
        else if (hold_is_active())
            snprintf(reply, reply_size, "ERR buttons are already held; use press-held or release");
        else
            hold_timed(args[1], ms, reply, reply_size);
    } else if (!strcmp(args[0], "hold-press") && argc >= 3 && argc <= 5) {
        unsigned total = 3000, ms = 100;
        if ((argc >= 4 && !parse_hold_duration(args[3], &total)) ||
            (argc == 5 && !parse_duration(args[4], &ms)))
            snprintf(reply, reply_size, "ERR hold must be 20-30000 ms and press must be 20-5000 ms");
        else
            hold_sequence(args[1], args[2], total, ms, reply, reply_size);
    } else if (!strcmp(args[0], "hold-r") && (argc == 1 || argc == 2)) {
        unsigned ms = HOLD_DEFAULT_MS;
        if (argc == 2 && !parse_hold_duration(args[1], &ms))
            snprintf(reply, reply_size, "ERR hold timeout must be 20-30000 ms");
        else
            hold_begin("R", ms, reply, reply_size);
    } else if (!strcmp(args[0], "press-held") && (argc == 2 || argc == 3)) {
        unsigned ms = 100;
        if (argc == 3 && !parse_duration(args[2], &ms))
            snprintf(reply, reply_size, "ERR duration must be 20-5000 ms");
        else
            hold_press(args[1], ms, reply, reply_size);
    } else if ((!strcmp(args[0], "release") || !strcmp(args[0], "release-r")) && argc == 1) {
        Result rc = hold_release();
        if (!hold_is_active())
            hold_acknowledge();
        if (R_SUCCEEDED(rc))
            snprintf(reply, reply_size, "OK released buttons");
        else
            snprintf(reply, reply_size, "ERR release buttons rc=0x%08x", (unsigned)rc);
    } else if (!strcmp(args[0], "test") && (argc == 1 || argc == 2)) {
        if (hold_is_active()) {
            snprintf(reply, reply_size, "ERR release R before running test");
            return 0;
        }
        const char *button = argc == 2 ? args[1] : "A";
        u64 mask, size = 0;
        if (!find_button(button, &mask)) {
            snprintf(reply, reply_size, "ERR unknown button");
            return 0;
        }
        if (!capture(&size, reply, reply_size))
            return 0;
        log_line("before saving before.jpg");
        u64 copied = 0;
        bool before_saved = screenshot_from_file ?
            album_copy_file(album_transfer_path, VISIBLE_DIR "/before.jpg", &copied) :
            write_file(VISIBLE_DIR "/before.jpg", jpeg, (size_t)size, false);
        log_line("after saving before.jpg saved=%d", before_saved ? 1 : 0);
        if (!before_saved) {
            snprintf(reply, reply_size, "ERR could not save before.jpg; button not pressed");
            return 0;
        }
        if (!press_button(button, 100, reply, reply_size))
            return 0;
        sleep_ms(500);
        if (capture(&size, reply, reply_size))
            return size;
    } else if (!strcmp(args[0], "detach") && argc == 1) {
        Result rc = detach_pad();
        if (R_SUCCEEDED(rc)) {
            hold_acknowledge();
            snprintf(reply, reply_size, "OK detached");
        }
        else
            snprintf(reply, reply_size, "ERR detach rc=0x%08x", (unsigned)rc);
    } else if (!strcmp(args[0], "logs") && argc == 1) {
        unsigned n = mirror_kaihen_logs();
        snprintf(reply, reply_size, "OK mirrored %u kaiHEN log files to %s", n, VISIBLE_DIR);
    } else {
        snprintf(reply, reply_size, "ERR unknown command or arguments");
    }
    return 0;
}

#include "file_transfer.h"

static unsigned char usb_rx[USB_CHUNK] __attribute__((aligned(0x1000)));
static unsigned char usb_tx[USB_CHUNK] __attribute__((aligned(0x1000)));
static bool usb_active, usb_read_pending, usb_paused;
static bool usb_mtp;
static u32 usb_read_urb;
#define USB_LINE_SIZE 1024
static char usb_line[USB_LINE_SIZE];
static size_t usb_used;
static bool usb_discard;
static u64 usb_last_data, usb_retry_at, usb_last_activity;
static bool usb_file_activity, usb_skip_sleep;

static bool usb_transfer_active(void)
{
    if (!usb_active)
        return false;
    if (ft_upload)
        return true;
    u64 now = now_ms();
    return usb_file_activity && now >= usb_last_activity && now - usb_last_activity < 200;
}

static void stop_usb(void)
{
    hold_usb_stopped();
    ft_abort();
    if (usb_active) {
        log_line("before usbCommsExit");
        usbCommsExit();
        log_line("after usbCommsExit");
    }
    usb_active = false;
    usb_read_pending = false;
    usb_used = 0;
    usb_discard = false;
}

static void start_usb(void)
{
    if (usb_active || usb_paused || usb_mtp)
        return;
    UsbCommsInterfaceInfo info = {
        .bInterfaceClass = USB_CLASS_VENDOR_SPEC,
        .bInterfaceSubClass = USB_CLASS_VENDOR_SPEC,
        .bInterfaceProtocol = 0,
    };
    static bool logged_failure;
    Result rc = TRACE_RESULT("usbCommsInitializeEx", usbCommsInitializeEx(1, &info, USB_VID, USB_PID));
    if (R_FAILED(rc)) {
        if (!logged_failure)
            log_result("usbCommsInitializeEx", rc);
        logged_failure = true;
        usb_retry_at = now_ms() + 10000;
        return;
    }
    logged_failure = false;
    log_line("before usbCommsSetErrorHandling");
    usbCommsSetErrorHandling(false);
    log_line("after usbCommsSetErrorHandling");
    usb_active = true;
    usb_read_pending = false;
    usb_used = 0;
    usb_discard = false;
    usb_last_activity = now_ms();
    log_line("USB command channel started: %04x:%04x", USB_VID, USB_PID);
}

static void reset_usb(const char *reason)
{
    log_line("USB reset: %s", reason);
    stop_usb();
    usb_retry_at = now_ms() + 2000;
}

static bool usb_write_all(const void *data, size_t size)
{
    const unsigned char *p = data;
    while (size) {
        size_t chunk = size < USB_CHUNK ? size : USB_CHUNK;
        memcpy(usb_tx, p, chunk);
        u32 urb = 0, transferred = 0;
        Result rc = usbCommsWriteAsync(usb_tx, (u32)chunk, &urb, 0);
        if (R_FAILED(rc))
            return false;
        rc = eventWait(usbCommsGetWriteCompletionEvent(0), 5000000000ULL);
        if (R_FAILED(rc))
            return false;
        rc = usbCommsGetWriteResult(urb, &transferred, 0);
        if (R_FAILED(rc) || transferred == 0 || transferred > chunk)
            return false;
        p += transferred;
        size -= transferred;
    }
    return true;
}

static bool valid_id(const char *id)
{
    size_t n = strlen(id);
    if (!n || n > 64)
        return false;
    for (; *id; id++)
        if (!isalnum((unsigned char)*id) && *id != '-' && *id != '_')
            return false;
    return true;
}

static void mtp_release_direct_usb(void);
static bool mtp_enabled, mtp_launch_pending;
static u64 mtp_launch_deadline;

static bool usb_handle_line(void)
{
    usb_line[usb_used] = 0;
    char id[65] = "invalid";
    char reply[LINE_SIZE * 2];
    char response[sizeof reply + 80];
    u64 size = 0;
    bool release = false;
    bool launch_mtp = false;
    char *space = strchr(usb_line, ' ');

    if (space) {
        *space = 0;
        if (valid_id(usb_line)) {
            strcpy(id, usb_line);
            char *command = space + 1;
            quiet_frame_logs = !strcmp(command, "record-frame") ||
                               !strncmp(command, "fs-read ", 8) ||
                               !strncmp(command, "fs-list ", 8);
            log_line("before USB command id=%s: %s", id, command);
            ft_payload = false;
            usb_file_activity = !strncmp(command, "fs-read ", 8) ||
                                !strncmp(command, "fs-list ", 8) ||
                                !strncmp(command, "fs-upload", 9);
            if (ft_is_command(command)) {
                if (dc_active())
                    dc_close();
                strcpy(ft_upload_id, id);
                size = ft_execute(command, reply, sizeof reply);
                if (ft_upload && ft_total == 0)
                    ft_finish(reply, sizeof reply);
            } else if (!strcmp(command, "hello")) {
                snprintf(reply, sizeof reply, "OK NX2-AUTODEV USB 1");
            } else if (!strcmp(command, "release-usb")) {
                snprintf(reply, sizeof reply, "OK releasing USB for MTP");
                release = true;
            } else if (!strcmp(command, "launch-mtp")) {
                if (!mtp_enabled || !hid_ok) {
                    snprintf(reply, sizeof reply, "ERR automatic MTP launch unavailable");
                } else if (hold_is_active() || hold_blocks_input()) {
                    snprintf(reply, sizeof reply, "ERR release buttons before launching MTP");
                } else {
                    snprintf(reply, sizeof reply, "OK launching MTP app");
                    launch_mtp = true;
                }
            } else {
                size = execute(command, reply, sizeof reply);
            }
            log_line("after USB command id=%s", id);
        } else {
            snprintf(reply, sizeof reply, "ERR invalid request id");
        }
    } else {
        snprintf(reply, sizeof reply, "ERR expected request id and command");
    }
    usb_used = 0;

    if (!usb_active && usb_mtp) {
        quiet_frame_logs = false;
        ft_payload = false;
        return false;
    }

    int n = snprintf(response, sizeof response, "%s %s\n", id, reply);
    log_line("before USB response id=%s image_bytes=%llu", id, (unsigned long long)size);
    bool sent = n >= 0 && (size_t)n < sizeof response &&
                usb_write_all(response, (size_t)n);
    if (sent && size) {
        if (ft_payload) {
            sent = usb_write_all(ft_buffer, (size_t)size);
        } else if (screenshot_from_file) {
            FILE *f = fopen(album_transfer_path, "rb");
            sent = f != NULL;
            u64 remaining = size;
            while (sent && remaining) {
                size_t chunk = remaining < sizeof jpeg ? (size_t)remaining : sizeof jpeg;
                if (chunk > 16384)
                    chunk = 16384;
                sent = fread(jpeg, 1, chunk, f) == chunk && usb_write_all(jpeg, chunk);
                remaining -= chunk;
            }
            if (f)
                fclose(f);
        } else {
            sent = usb_write_all(jpeg, (size_t)size);
        }
    }
    log_line("after USB response id=%s sent=%d", id, sent ? 1 : 0);
    if (quiet_frame_logs && (!sent || !strncmp(reply, "ERR", 3))) {
        quiet_frame_logs = false;
        log_line("recording frame id=%s sent=%d: %s", id, sent ? 1 : 0, reply);
    }
    quiet_frame_logs = false;
    ft_payload = false;
    usb_last_activity = now_ms();
    if (!sent && !release) {
        if (dc_active())
            dc_close();
        reset_usb("write failed");
        return false;
    }
    if (launch_mtp) {
        if (!sent)
            return false;
        sleep_ms(200);
        mtp_release_direct_usb();
        mtp_launch_pending = true;
        mtp_launch_deadline = now_ms() + 15000;
        log_line("USB released before launching MTP application");
        char input_reply[LINE_SIZE * 2];
        bool pressed = press_button("A", 120, input_reply, sizeof input_reply);
        log_line("MTP launch button: %s", pressed ? input_reply : "failed");
        log_result("detach after MTP launch", detach_pad());
        if (!pressed)
            mtp_launch_deadline = now_ms();
        else
            mtp_launch_deadline = now_ms() + 15000;
        return false;
    }
    if (release) {
        if (dc_active())
            dc_close();
        // Allow the host to receive the response before disconnecting.
        sleep_ms(200);
        usb_paused = true;
        stop_usb();
        log_line("USB released for MTP");
        return false;
    }
    return true;
}

static void poll_usb(void)
{
    u64 now = now_ms();
    usb_skip_sleep = false;
    if (dc_active() && now - dc_last_frame >= 5000) {
        log_line("direct recording idle; closing capture session");
        dc_close();
    }
    if (ft_upload && now - usb_last_data >= 10000) {
        ft_abort();
        reset_usb("file upload timed out");
        return;
    }
    if (!usb_active) {
        if (!usb_paused && !usb_mtp && now_ms() >= usb_retry_at)
            start_usb();
        return;
    }

    if ((usb_used || usb_discard) && now_ms() - usb_last_data > 2000) {
        usb_used = 0;
        usb_discard = false;
    }

    // Trace the first polling calls so idle polling does not fill the SD card.
    static bool traced_state, traced_read;
    if (!usb_read_pending) {
        UsbState state = UsbState_Detached;
        if (!traced_state)
            log_line("before usbDsGetState");
        Result state_rc = usbDsGetState(&state);
        if (!traced_state) {
            log_line("after usbDsGetState rc=0x%08x state=%d", (unsigned)state_rc, (int)state);
            traced_state = true;
        }
        if (R_SUCCEEDED(state_rc) && state != UsbState_Configured)
            return;
        bool trace = !traced_read;
        if (trace)
            log_line("before usbCommsReadAsync");
        Result rc = usbCommsReadAsync(usb_rx, sizeof usb_rx, &usb_read_urb, 0);
        if (trace) {
            log_line("after usbCommsReadAsync rc=0x%08x", (unsigned)rc);
            traced_read = true;
        }
        if (R_FAILED(rc)) {
            reset_usb("could not start read");
            return;
        }
        usb_read_pending = true;
    }

    bool transfer = usb_transfer_active();
    if (R_FAILED(eventWait(usbCommsGetReadCompletionEvent(0), transfer ? 5000000ULL : 0))) {
        usb_skip_sleep = transfer;
        return;
    }

    u32 transferred = 0;
    Result rc;
    if (dc_active() || ft_upload)
        rc = usbCommsGetReadResult(usb_read_urb, &transferred, 0);
    else
        rc = TRACE_RESULT("usbCommsGetReadResult", usbCommsGetReadResult(usb_read_urb, &transferred, 0));
    usb_read_pending = false;
    if (R_FAILED(rc) || transferred > sizeof usb_rx) {
        reset_usb("read failed");
        return;
    }
    usb_last_data = now_ms();
    if (ft_upload) {
        usb_last_activity = now_ms();
        if (transferred > ft_chunk_expected - ft_chunk_used) {
            reset_usb("file upload sent too much data");
            return;
        }
        bool written = true;
        if (transferred) {
            if (transferred > sizeof ft_upload_buffer - ft_upload_used)
                written = ft_flush_upload();
            if (written) {
                memcpy(ft_upload_buffer + ft_upload_used, usb_rx, transferred);
                ft_upload_used += transferred;
            }
        }
        if (written && (ft_upload_used == sizeof ft_upload_buffer ||
                        ft_received + transferred == ft_total))
            written = ft_flush_upload();
        if (!written) {
            ft_abort();
            char response[160];
            int n = snprintf(response, sizeof response, "%s ERR could not write uploaded file\n", ft_upload_id);
            if (n > 0)
                usb_write_all(response, (size_t)n);
            // Discard any remaining upload data before accepting commands again.
            reset_usb("file upload write failed");
            return;
        }
        ft_chunk_used += transferred;
        ft_received += transferred;
        usb_skip_sleep = true;
        if (ft_chunk_used == ft_chunk_expected) {
            char reply[128], response[200];
            if (ft_received == ft_total) {
                ft_finish(reply, sizeof reply);
                log_line("file upload %s: %s", ft_destination, reply);
            } else {
                snprintf(reply, sizeof reply, "OK upload-progress %llu", (unsigned long long)ft_received);
                u64 remaining = ft_total - ft_received;
                ft_chunk_used = 0;
                ft_chunk_expected = remaining < ft_upload_window ? (size_t)remaining : ft_upload_window;
            }
            // Prepare the next 4 KiB read before the PC receives its acknowledgement.
            if (ft_upload) {
                if (R_FAILED(usbCommsReadAsync(usb_rx, sizeof usb_rx, &usb_read_urb, 0))) {
                    reset_usb("could not start read");
                    return;
                }
                usb_read_pending = true;
            }
            int n = snprintf(response, sizeof response, "%s %s\n", ft_upload_id, reply);
            if (n <= 0 || (size_t)n >= sizeof response || !usb_write_all(response, (size_t)n))
                reset_usb("write failed");
            usb_last_activity = now_ms();
        } else {
            // Keep receiving without returning through the main loop's sleep.
            if (R_FAILED(usbCommsReadAsync(usb_rx, sizeof usb_rx, &usb_read_urb, 0))) {
                reset_usb("could not start read");
                return;
            }
            usb_read_pending = true;
        }
        return;
    }
    for (u32 i = 0; i < transferred; i++) {
        unsigned char c = usb_rx[i];
        if (c == '\n') {
            if (usb_discard) {
                usb_discard = false;
                usb_used = 0;
                continue;
            }
            if (!usb_handle_line())
                return;
            if (usb_transfer_active())
                usb_skip_sleep = true;
            if (ft_upload && i + 1 < transferred) {
                reset_usb("file upload data arrived before ready response");
                return;
            }
        } else if (!usb_discard) {
            if (c == 0 || usb_used >= sizeof usb_line - 1) {
                usb_discard = true;
                usb_used = 0;
            } else {
                usb_line[usb_used++] = (char)c;
            }
        }
    }
}

#include "mtp_handoff.h"

static void poll_file_command(void)
{
    if (!sd_mounted)
        return;
    FILE *f = fopen(VISIBLE_DIR "/command.txt", "rb");
    if (!f)
        return;
    char buf[LINE_SIZE + 64] = {0};
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    bool error = ferror(f);
    fclose(f);
    if (error)
        return;

    char *newline = memchr(buf, '\n', n);
    if (!newline && n < sizeof buf - 1)
        return; // Wait for the complete line.

    if (remove(VISIBLE_DIR "/command.txt") != 0)
        return; // Never execute a command that could run again.

    char id[65] = "invalid";
    char reply[LINE_SIZE * 2];
    char *space = strchr(buf, ' ');
    bool valid = newline && !memchr(buf, 0, n) && space && space > buf &&
                 space < newline && space - buf <= 64;
    if (valid) {
        for (char *p = buf; p < space; p++) {
            if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_')
                valid = false;
        }
    }
    if (valid) {
        memcpy(id, buf, (size_t)(space - buf));
        id[space - buf] = 0;
        *newline = 0;
        log_line("before file command id=%s: %s", id, space + 1);
        if (!strcmp(space + 1, "resume-usb")) {
            usb_paused = false;
            usb_last_activity = now_ms() + 5000;
            if (usb_mtp)
                snprintf(reply, sizeof reply, "OK direct USB will resume after the MTP app closes");
            else
                snprintf(reply, sizeof reply, "OK direct USB will resume in 5 seconds");
            usb_retry_at = now_ms() + 5000;
        } else if (!strcmp(space + 1, "release-usb")) {
            usb_paused = true;
            stop_usb();
            log_line("USB released for MTP");
            snprintf(reply, sizeof reply, "OK USB released for MTP");
        } else {
            album_copy_for_mtp = true;
            u64 size = execute(space + 1, reply, sizeof reply);
            album_copy_for_mtp = false;
            if (size && !screenshot_saved)
                snprintf(reply, sizeof reply, "ERR could not save screenshot");
        }
        log_line("after file command id=%s", id);
    } else {
        snprintf(reply, sizeof reply, "ERR invalid command file");
    }
    char response[sizeof reply + 80];
    int len = snprintf(response, sizeof response, "%s %s\n", id, reply);
    write_file(VISIBLE_DIR "/response.txt", response, (size_t)len, false);
}

int main(void)
{
    Handle ready = INVALID_HANDLE;
    Result rc = pluginRuntimeInitialize(&ready);
    if (R_FAILED(rc))
        return (int)rc;

    Result fs_rc = fsInitialize();
    Result sd_rc = 0;
    if (R_SUCCEEDED(fs_rc)) {
        sd_rc = fsdevMountSdmc();
        sd_mounted = R_SUCCEEDED(sd_rc);
    }

    if (sd_mounted) {
        mkdir(LOG_DIR, 0777);
        mkdir("sdmc:/switch", 0777);
        mkdir(VISIBLE_DIR, 0777);
        write_file(VISIBLE_DIR "/debug.log", "", 0, false);
        write_file(LOG_DIR "/debug.log", "", 0, false);
        log_line("nx2-caps-hid-probe 1.5.0 started");
        log_result("fsInitialize", fs_rc);
        log_result("fsdevMountSdmc", sd_rc);
        log_line("before removing stale command.txt");
        remove(VISIBLE_DIR "/command.txt");
        log_line("after removing stale command.txt");
    }

    caps_rc = TRACE_RESULT("capsscInitialize", capsscInitialize());
    caps_ok = R_SUCCEEDED(caps_rc);
    hid_rc = TRACE_RESULT("hiddbgInitialize", hiddbgInitialize());
    hid_ok = R_SUCCEEDED(hid_rc);

    if (sd_mounted) {
        char probe[1024];
        size_t off = (size_t)snprintf(probe, sizeof probe,
            "nx2-caps-hid-probe 1.5.0\n"
            "This plugin provides screenshots and controller input for testing.\n");
        off += (size_t)result_line(probe + off, sizeof probe - off, "fsInitialize", fs_rc);
        off += (size_t)result_line(probe + off, sizeof probe - off, "fsdevMountSdmc", sd_rc);
        off += (size_t)result_line(probe + off, sizeof probe - off, "caps:sc", caps_rc);
        off += (size_t)result_line(probe + off, sizeof probe - off, "hid:dbg", hid_rc);
        off += (size_t)snprintf(probe + off, sizeof probe - off, "overall: %s\n",
                                caps_ok && hid_ok ? "PASS" : "FAIL");
        write_file(VISIBLE_DIR "/probe.log", probe, off, false);
        write_file(LOG_PATH, probe, off, false);
    }

    log_result("caps:sc", caps_rc);
    log_result("hid:dbg", hid_rc);

    // Let kaiHEN continue booting before taking control of the USB port.
    if (ready != INVALID_HANDLE)
        log_result("svcSignalEvent ready", TRACE_RESULT("svcSignalEvent", svcSignalEvent(ready)));

    // Start direct USB only after signalling that the plugin is ready.
    // Keep control, capture and file transfers available on the same connection.
    usb_paused = false;
    usb_last_activity = now_ms();
    if (sd_mounted) {
        struct stat st;
        usb_paused = stat(VISIBLE_DIR "/mtp-only.flag", &st) == 0;
    }
    if (usb_paused)
        log_line("USB port left free for MTP; file commands enabled");
    else
        start_usb();
    // Discover MTP applications only after kaiHEN startup has completed.
    mtp_start();
    log_line("USB commands ready; screenshots only on command");

    u64 started = now_ms();
    u64 last_file = 0, last_mirror = started;
    bool initial_mirror = false;
    for (;;) {
        hold_log_timeout();
        mtp_poll();
        poll_usb();
        u64 activity = now_ms();
        bool recent = usb_active && activity >= usb_last_activity &&
                      activity - usb_last_activity < 1000;
        if (!(usb_active && usb_skip_sleep))
            sleep_ms(recent ? 1 : 20);
        u64 now = now_ms();
        if (now - last_file >= 200) {
            poll_file_command();
            last_file = now_ms();
        }
        // Give HEN time to finish starting plugins and writing its status file.
        if ((!initial_mirror && now - started >= 3000) ||
            (initial_mirror && now - last_mirror >= 5000)) {
            mirror_kaihen_logs();
            initial_mirror = true;
            last_mirror = now_ms();
        }
    }
}

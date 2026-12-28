// SPDX-License-Identifier: MIT
// Detect loaded MTP homebrew through kaiHEN without changing the application.
#pragma once
#include <dirent.h>

#ifdef NX2_HOST_DIRECT
#include "mtp_mock.h"
#else
#include <kaihen.h>
#endif

#define MTP_MAX_APPS 16
#define MTP_MAX_REGIONS 4096

typedef enum {
    MTP_ABSENT,
    MTP_PRESENT,
    MTP_UNKNOWN,
} MtpDetect;

typedef struct {
    unsigned char header[0x80];
    char name[128];
} MtpApp;

typedef struct {
    unsigned count;
    MtpApp app[MTP_MAX_APPS];
} MtpApps;

static MtpApps mtp_shared_apps, mtp_scan_apps, mtp_discovery;
static Mutex mtp_lock;
static Thread mtp_thread;
static bool mtp_thread_started;
static MtpDetect mtp_shared_state = MTP_ABSENT;
static char mtp_shared_name[128];
static bool mtp_refresh_requested;
static Result mtp_shared_error;
static u64 mtp_last_discovery;
static u64 mtp_absent_since;

// The following state belongs to the monitoring thread, or to the main thread
// if the monitoring thread could not be started.
static Service mtp_ro;
static bool mtp_pm;
static u64 mtp_service_retry;
static u64 mtp_pid, mtp_begin, mtp_end, mtp_cursor;
static u64 mtp_known[32];
static unsigned mtp_known_count;
static unsigned mtp_known_next;
static bool mtp_scan_incomplete;
static bool mtp_last_present;
static u64 mtp_ro_missing_since;

static u32 mtp_u32(const unsigned char *p)
{
    u32 v;
    memcpy(&v, p, sizeof v);
    return v;
}

static u64 mtp_u64(const unsigned char *p)
{
    u64 v;
    memcpy(&v, p, sizeof v);
    return v;
}

static bool mtp_name(const char *name)
{
    char normalized[256];
    size_t n = 0;
    for (; *name && n < sizeof normalized - 1; name++) {
        unsigned char c = (unsigned char)*name;
        if (isalnum(c))
            normalized[n++] = (char)tolower(c);
    }
    normalized[n] = 0;
    return strstr(normalized, "usbdirect") ||
           strstr(normalized, "ouncemtp") ||
           strstr(normalized, "kaimtp") ||
           strstr(normalized, "ns2mtp") ||
           strstr(normalized, "nx2mtp");
}

static bool mtp_valid_header(const unsigned char *h)
{
    return !memcmp(h + 0x10, "NRO0", 4) && mtp_u32(h + 0x18) >= 0x1000 &&
           mtp_u32(h + 0x20) == 0 && mtp_u32(h + 0x24) >= 0x80;
}

static bool mtp_same_header(const unsigned char *a, const unsigned char *b)
{
    return !memcmp(a + 0x10, b + 0x10, 0x50);
}

static void mtp_discover_file(const char *path, const char *name)
{
    if (mtp_discovery.count >= MTP_MAX_APPS || name[0] == '.')
        return;
    size_t len = strlen(name);
    if (len < 4 || strcasecmp(name + len - 4, ".nro"))
        return;
    if (ft_contains(name, "Flipendo-HP2-Switch2.nro") || ft_contains(name, "witcher"))
        return;

    FILE *f = fopen(path, "rb");
    if (!f)
        return;
    unsigned char h[0x80];
    bool match = false;
    if (fread(h, 1, sizeof h, f) == sizeof h && mtp_valid_header(h)) {
        match = mtp_name(name);
        if (!match) {
            unsigned char assets[56];
            u32 image_size = mtp_u32(h + 0x18);
            if (fseeko(f, image_size, SEEK_SET) == 0 &&
                fread(assets, 1, sizeof assets, f) == sizeof assets &&
                !memcmp(assets, "ASET", 4)) {
                u64 offset = mtp_u64(assets + 24);
                u64 size = mtp_u64(assets + 32);
                if (offset && offset < 0x10000000 && size >= 0x200) {
                    // Check localized titles so renamed MTP applications are recognized.
                    unsigned languages = size >= 0x3000 ? 16 : 1;
                    for (unsigned i = 0; i < languages && !match; i++) {
                        char title[0x201] = {0};
                        if (fseeko(f, (off_t)((u64)image_size + offset + i * 0x300), SEEK_SET) != 0 ||
                            fread(title, 1, 0x200, f) != 0x200)
                            break;
                        if (title[0]) {
                            match = mtp_name(title);
                            break;
                        }
                    }
                }
            }
        }
    }
    fclose(f);
    if (!match)
        return;
    for (unsigned i = 0; i < mtp_discovery.count; i++)
        if (mtp_same_header(mtp_discovery.app[i].header, h))
            return;
    MtpApp *app = &mtp_discovery.app[mtp_discovery.count++];
    memcpy(app->header, h, sizeof h);
    snprintf(app->name, sizeof app->name, "%s", name);
}

static void mtp_discover_dir(const char *path, bool subdirs)
{
    DIR *d = opendir(path);
    if (!d)
        return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && mtp_discovery.count < MTP_MAX_APPS) {
        if (e->d_name[0] == '.')
            continue;
        char child[1024];
        int n = snprintf(child, sizeof child, "%s/%s", path, e->d_name);
        if (n < 0 || (size_t)n >= sizeof child)
            continue;
        size_t len = strlen(e->d_name);
        bool nro = len >= 4 && !strcasecmp(e->d_name + len - 4, ".nro");
        if (nro) {
            mtp_discover_file(child, e->d_name);
        } else if (subdirs && (e->d_type == DT_DIR || e->d_type == DT_UNKNOWN)) {
            if (ft_contains(e->d_name, "witcher"))
                continue;
            if (e->d_type == DT_DIR) {
                mtp_discover_dir(child, false);
            } else {
                struct stat st;
                if (stat(child, &st) == 0 && S_ISDIR(st.st_mode))
                    mtp_discover_dir(child, false);
            }
        }
    }
    closedir(d);
}

static void mtp_discover(void)
{
    if (!sd_mounted)
        return;
    mtp_discovery.count = 0;
    // Prefer the standard locations before scanning other homebrew.
    mtp_discover_file("sdmc:/switch/NS2xUSBDirect.nro", "NS2xUSBDirect.nro");
    mtp_discover_file("sdmc:/switch/NS2xUSBDirect/NS2xUSBDirect.nro", "NS2xUSBDirect.nro");
    mtp_discover_dir("sdmc:/switch", true);
    mtp_discover_dir("sdmc:", false);

    mutexLock(&mtp_lock);
    bool changed = mtp_shared_apps.count != mtp_discovery.count;
    for (unsigned i = 0; !changed && i < mtp_discovery.count; i++)
        changed = !mtp_same_header(mtp_shared_apps.app[i].header, mtp_discovery.app[i].header);
    mtp_shared_apps = mtp_discovery;
    mtp_refresh_requested = false;
    mutexUnlock(&mtp_lock);
    mtp_last_discovery = now_ms();
    if (changed)
        log_line("MTP detection: found %u installed MTP application(s)", mtp_discovery.count);
}

static int mtp_match(const unsigned char *h)
{
    if (!mtp_valid_header(h))
        return -1;
    for (unsigned i = 0; i < mtp_scan_apps.count; i++)
        if (mtp_same_header(h, mtp_scan_apps.app[i].header))
            return (int)i;
    return -1;
}

static void mtp_remember(u64 address)
{
    for (unsigned i = 0; i < mtp_known_count; i++)
        if (mtp_known[i] == address)
            return;
    if (mtp_known_count < sizeof mtp_known / sizeof mtp_known[0]) {
        mtp_known[mtp_known_count++] = address;
    } else {
        mtp_known[mtp_known_next] = address;
        mtp_known_next = (mtp_known_next + 1) % (sizeof mtp_known / sizeof mtp_known[0]);
    }
}

static void mtp_set_error(Result rc)
{
    mutexLock(&mtp_lock);
    mtp_shared_error = rc;
    mutexUnlock(&mtp_lock);
}

static bool mtp_candidate(const MemoryInfo *info)
{
    u32 type = info->type & 0xff;
    if (type != MemType_ModuleCodeStatic && type != MemType_ModuleCodeMutable &&
        type != MemType_CodeReadOnly)
        return false;
    if (!(info->perm & Perm_R) || info->size < 0x80)
        return false;
    // A separate read-only header page is also used by some NROs.
    if (info->size == 0x1000)
        return true;
    for (unsigned i = 0; i < mtp_scan_apps.count; i++) {
        const unsigned char *h = mtp_scan_apps.app[i].header;
        u64 image = mtp_u32(h + 0x18);
        if (info->size == mtp_u32(h + 0x24) || info->size == image ||
            info->size == image + mtp_u32(h + 0x38))
            return true;
    }
    return false;
}

static MtpDetect mtp_scan_process(Handle process, char *name, size_t name_size)
{
    unsigned char h[0x80] __attribute__((aligned(16)));

    // Homebrew loaders commonly reuse the same address for successive NROs.
    for (unsigned i = 0; i < mtp_known_count; i++) {
        if (R_SUCCEEDED(kaihenReadApplicationMemory(&mtp_ro, process, mtp_known[i], h, sizeof h))) {
            int match = mtp_match(h);
            if (match >= 0) {
                snprintf(name, name_size, "%s", mtp_scan_apps.app[match].name);
                return MTP_PRESENT;
            }
        }
    }

    if (mtp_cursor < mtp_begin || mtp_cursor >= mtp_end)
        mtp_cursor = mtp_begin;
    u64 started = now_ms();
    if (mtp_cursor == mtp_begin)
        mtp_scan_incomplete = false;
    for (unsigned regions = 0; mtp_cursor < mtp_end; regions++) {
        MemoryInfo info = {0};
        Result rc = kaihenQueryApplicationMemory(&mtp_ro, process, mtp_cursor, &info);
        if (R_FAILED(rc)) {
            mtp_cursor = mtp_begin;
            return MTP_UNKNOWN;
        }
        if (!info.size || info.addr > mtp_cursor || info.addr > UINT64_MAX - info.size ||
            info.addr + info.size <= mtp_cursor) {
            mtp_cursor = mtp_begin;
            return MTP_UNKNOWN;
        }
        mtp_cursor = info.addr + info.size;
        if (mtp_candidate(&info)) {
            if (R_SUCCEEDED(kaihenReadApplicationMemory(&mtp_ro, process, info.addr, h, sizeof h))) {
                int match = mtp_match(h);
                if (match >= 0) {
                    mtp_remember(info.addr);
                    mtp_cursor = mtp_begin;
                    snprintf(name, name_size, "%s", mtp_scan_apps.app[match].name);
                    return MTP_PRESENT;
                }
                if (mtp_valid_header(h))
                    mtp_remember(info.addr);
            } else {
                // Continue looking for MTP, but do not reconnect after an
                // incomplete scan.
                mtp_scan_incomplete = true;
            }
        } else {
            u32 type = info.type & 0xff;
            if ((type == MemType_ModuleCodeStatic || type == MemType_ModuleCodeMutable) &&
                (info.perm & Perm_X) && info.size >= 0x1000) {
                // Remember other NRO locations for the quick check on later scans.
                // Limit this to regions that have not already been recorded.
                bool known = false;
                for (unsigned i = 0; i < mtp_known_count; i++)
                    if (mtp_known[i] == info.addr)
                        known = true;
                if (!known && R_SUCCEEDED(kaihenReadApplicationMemory(&mtp_ro, process, info.addr, h, sizeof h)) &&
                    mtp_valid_header(h)) {
                    mtp_remember(info.addr);
                    mutexLock(&mtp_lock);
                    mtp_refresh_requested = true;
                    mutexUnlock(&mtp_lock);
                }
            }
        }
        if (regions + 1 >= MTP_MAX_REGIONS || now_ms() - started >= 20)
            break;
    }
    if (mtp_cursor < mtp_end)
        return MTP_UNKNOWN;
    mtp_cursor = mtp_begin;
    return mtp_scan_incomplete ? MTP_UNKNOWN : MTP_ABSENT;
}

static MtpDetect mtp_detect(char *name, size_t name_size)
{
    mutexLock(&mtp_lock);
    mtp_scan_apps = mtp_shared_apps;
    mutexUnlock(&mtp_lock);
    if (!mtp_scan_apps.count)
        return MTP_ABSENT;

    u64 now = now_ms();
    if (!mtp_pm || !serviceIsActive(&mtp_ro)) {
        if (now < mtp_service_retry)
            return MTP_UNKNOWN;
        Result rc = 0;
        if (!mtp_pm) {
            rc = pmdmntInitialize();
            mtp_pm = R_SUCCEEDED(rc);
        }
        if (R_SUCCEEDED(rc) && !serviceIsActive(&mtp_ro))
            rc = kaihenOpenProcessMemoryService(&mtp_ro);
        mtp_set_error(rc);
        if (R_FAILED(rc)) {
            mtp_service_retry = now_ms() + 5000;
            return MTP_UNKNOWN;
        }
    }

    u64 pid = 0;
    Result rc = pmdmntGetApplicationProcessId(&pid);
    if (R_FAILED(rc)) {
        if (rc == MAKERESULT(15, 1)) {
            mtp_pid = 0;
            mtp_known_count = 0;
            mtp_known_next = 0;
            return MTP_ABSENT;
        }
        return MTP_UNKNOWN;
    }
    if (!pid)
        return MTP_ABSENT;

    Handle process = INVALID_HANDLE;
    rc = kaihenGetApplicationProcess(&mtp_ro, pid, &process);
    if (R_FAILED(rc) || process == INVALID_HANDLE) {
        if (process != INVALID_HANDLE)
            svcCloseHandle(process);
        // A normal game may not have an RO session. If MTP was running in this
        // process, retain the previous state until the process exits or can be read.
        if (mtp_last_present && pid == mtp_pid) {
            // Allow a short transition, but do not keep USB released forever
            // if the process closes its RO session while remaining alive.
            if (!mtp_ro_missing_since)
                mtp_ro_missing_since = now_ms();
            if (now_ms() - mtp_ro_missing_since < 2000)
                return MTP_UNKNOWN;
        }
        mtp_last_present = false;
        mtp_ro_missing_since = 0;
        return MTP_ABSENT;
    }

    MtpDetect result = MTP_UNKNOWN;
    if (pid != mtp_pid) {
        u64 begin = 0, size = 0;
        if (R_SUCCEEDED(svcGetInfo(&begin, InfoType_AslrRegionAddress, process, 0)) &&
            R_SUCCEEDED(svcGetInfo(&size, InfoType_AslrRegionSize, process, 0)) &&
            size && begin <= UINT64_MAX - size) {
            mtp_pid = pid;
            mtp_begin = begin;
            mtp_end = begin + size;
            mtp_cursor = begin;
            mtp_known_count = 0;
            mtp_known_next = 0;
            mutexLock(&mtp_lock);
            mtp_refresh_requested = true;
            mutexUnlock(&mtp_lock);
        }
    }
    if (pid == mtp_pid)
        result = mtp_scan_process(process, name, name_size);
    mtp_ro_missing_since = 0;
    if (result != MTP_UNKNOWN)
        mtp_last_present = result == MTP_PRESENT;
    // Never retain the application's process handle between scans.
    svcCloseHandle(process);
    return result;
}

static void mtp_monitor_once(void)
{
    char name[128] = {0};
    MtpDetect state = mtp_detect(name, sizeof name);
    mutexLock(&mtp_lock);
    if (state != MTP_UNKNOWN) {
        mtp_shared_state = state;
        if (state == MTP_PRESENT)
            snprintf(mtp_shared_name, sizeof mtp_shared_name, "%s", name);
    } else if (mtp_shared_state == MTP_PRESENT) {
        // Require a fresh complete observation before reconnecting.
        mtp_shared_state = MTP_UNKNOWN;
    }
    mutexUnlock(&mtp_lock);
}

static void mtp_monitor_thread(void *arg)
{
    (void)arg;
    for (;;) {
        mtp_monitor_once();
        sleep_ms(mtp_pid ? 40 : 200);
    }
}

static void mtp_release_direct_usb(void)
{
    usb_mtp = true;
    mtp_absent_since = 0;
    // Close the USB device before writing diagnostic logs to the SD card.
    if (usb_active) {
        usbCommsExit();
        usb_active = false;
    }
    stop_usb();
    if (dc_active())
        dc_close();
}

static void mtp_apply(void)
{
    if (!mtp_enabled)
        return;
    char name[128];
    mutexLock(&mtp_lock);
    MtpDetect state = mtp_shared_state;
    snprintf(name, sizeof name, "%s", mtp_shared_name);
    Result error = mtp_shared_error;
    mutexUnlock(&mtp_lock);

    static Result logged_error;
    if (error != logged_error) {
        log_result("MTP detection services", error);
        logged_error = error;
    }

    u64 now = now_ms();
    if (state == MTP_PRESENT) {
        mtp_absent_since = 0;
        mtp_launch_pending = false;
        if (!usb_mtp) {
            mtp_release_direct_usb();
            log_line("USB automatically released for MTP: %s", name);
        }
        return;
    }
    if (!usb_mtp)
        return;
    if (state == MTP_UNKNOWN) {
        mtp_absent_since = 0;
        return;
    }
    if (mtp_launch_pending) {
        if (now < mtp_launch_deadline)
            return;
        mtp_launch_pending = false;
        log_line("MTP application did not start before the launch timeout");
    }
    if (!mtp_absent_since) {
        mtp_absent_since = now;
        return;
    }
    if (now - mtp_absent_since < 500)
        return;

    usb_mtp = false;
    mtp_absent_since = 0;
    if (usb_paused) {
        log_line("MTP application closed; USB remains manually released");
    } else {
        // Preserve a pending manual resume delay.
        if (usb_retry_at > now + 5000)
            usb_retry_at = now;
        log_line("MTP application closed; restoring direct USB");
    }
}

static void mtp_start(void)
{
    mutexInit(&mtp_lock);
    mtp_discover();
    mtp_enabled = true;
    mtp_monitor_once();
    mtp_apply();

    s32 priority = 0x2c;
    svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
    Result rc = threadCreate(&mtp_thread, mtp_monitor_thread, NULL, NULL, 0x10000, priority, -2);
    if (R_SUCCEEDED(rc)) {
        rc = threadStart(&mtp_thread);
        if (R_FAILED(rc))
            threadClose(&mtp_thread);
        else
            mtp_thread_started = true;
    }
    log_result("MTP monitor thread", rc);
}

static void mtp_poll(void)
{
    if (!mtp_enabled)
        return;
    static u64 last;
    u64 now = now_ms();
    if (!mtp_thread_started && now - last >= 40) {
        mtp_monitor_once();
        last = now;
    }
    mtp_apply();

    if (usb_mtp || usb_transfer_active())
        return;
    mutexLock(&mtp_lock);
    bool refresh = mtp_refresh_requested;
    mutexUnlock(&mtp_lock);
    now = now_ms();
    if ((refresh && now - mtp_last_discovery >= 5000) ||
        now - mtp_last_discovery >= 30000)
        mtp_discover();
}

// Button commands block the main loop while the button is pressed.
static void mtp_input_wait(unsigned ms)
{
    if (!mtp_enabled) {
        sleep_ms(ms);
        return;
    }
    while (ms) {
        unsigned step = ms > 20 ? 20 : ms;
        sleep_ms(step);
        ms -= step;
        if (!mtp_thread_started) {
            static u64 last;
            if (now_ms() - last >= 40) {
                mtp_monitor_once();
                last = now_ms();
            }
        }
        mtp_apply();
    }
}

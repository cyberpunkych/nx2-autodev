// SPDX-License-Identifier: MIT
// Hold buttons across commands. An independent watchdog releases all buttons.

#define HOLD_DEFAULT_MS 15000
#define HOLD_MAX_MS 30000

static Mutex hold_lock;
static Thread hold_thread;
static bool hold_thread_started;
static bool hold_active;
static bool hold_releasing;
static bool hold_timeout_logged = true;
static u64 hold_deadline;
static u64 hold_id;
static bool hold_interrupted;
static bool hold_sync;
static u64 hold_mask;

static void mtp_input_wait(unsigned ms);
static Result detach_pad(void);
static Result attach_pad(void);

static void hold_lock_input(void)
{
    if (hold_thread_started)
        mutexLock(&hold_lock);
}

static void hold_unlock_input(void)
{
    if (hold_thread_started)
        mutexUnlock(&hold_lock);
}

// Called with hold_lock held. Keep retrying if neither release nor detach works.
static Result hold_clear_locked(void)
{
    if (!hold_active)
        return 0;
    hold_releasing = true;
    pad_state.buttons = 0;
    Result rc = hiddbgSetHdlsState(pad, &pad_state);
    if (R_SUCCEEDED(rc)) {
        hold_active = false;
        hold_releasing = false;
        return 0;
    }
    hold_interrupted = true;
    Result detached = hiddbgDetachHdlsVirtualDevice(pad);
    if (R_SUCCEEDED(detached)) {
        pad_attached = false;
        hold_active = false;
        hold_releasing = false;
    }
    return rc;
}

static void hold_expire_locked(void)
{
    if (hold_active && (hold_releasing || now_ms() >= hold_deadline)) {
        if (!hold_releasing && !hold_sync) {
            hold_timeout_logged = false;
            hold_interrupted = true;
        }
        hold_clear_locked();
    }
}

static void hold_watchdog(void *arg)
{
    (void)arg;
    for (;;) {
        mutexLock(&hold_lock);
        hold_expire_locked();
        mutexUnlock(&hold_lock);
        sleep_ms(20);
    }
}

static void hold_log_timeout(void)
{
    if (!hold_thread_started)
        return;
    mutexLock(&hold_lock);
    bool report = !hold_timeout_logged;
    bool active = hold_active;
    hold_timeout_logged = true;
    mutexUnlock(&hold_lock);
    if (report)
        log_line("Button hold timed out; release %s", active ? "pending" : "complete");
}

static Result hold_start_watchdog(void)
{
    if (hold_thread_started)
        return 0;
    mutexInit(&hold_lock);
    s32 priority = 0x2c;
    svcGetThreadPriority(&priority, CUR_THREAD_HANDLE);
    Result rc = threadCreate(&hold_thread, hold_watchdog, NULL, NULL, 0x10000, priority, -2);
    if (R_FAILED(rc))
        return rc;
    rc = threadStart(&hold_thread);
    if (R_FAILED(rc)) {
        threadClose(&hold_thread);
        return rc;
    }
    hold_thread_started = true;
    return 0;
}

static bool hold_is_active(void)
{
    if (!hold_thread_started)
        return false;
    mutexLock(&hold_lock);
    hold_expire_locked();
    bool active = hold_active;
    mutexUnlock(&hold_lock);
    return active;
}

static Result hold_release(void)
{
    if (!hold_thread_started)
        return 0;
    mutexLock(&hold_lock);
    Result rc = hold_clear_locked();
    mutexUnlock(&hold_lock);
    return rc;
}

static bool hold_blocks_input(void)
{
    if (!hold_thread_started)
        return false;
    mutexLock(&hold_lock);
    hold_expire_locked();
    bool blocked = hold_interrupted;
    mutexUnlock(&hold_lock);
    return blocked;
}

static void hold_acknowledge(void)
{
    if (!hold_thread_started)
        return;
    mutexLock(&hold_lock);
    hold_interrupted = false;
    mutexUnlock(&hold_lock);
}

static void hold_usb_stopped(void)
{
    if (!hold_thread_started)
        return;
    mutexLock(&hold_lock);
    if (hold_active)
        hold_interrupted = true;
    Result rc = hold_clear_locked();
    mutexUnlock(&hold_lock);
    if (R_FAILED(rc))
        log_result("release buttons on USB stop", rc);
}

static bool parse_hold_duration(const char *s, unsigned *out)
{
    if (!*s)
        return false;
    unsigned value = 0;
    for (; *s; s++) {
        if (!isdigit((unsigned char)*s))
            return false;
        value = value * 10 + (unsigned)(*s - '0');
        if (value > HOLD_MAX_MS)
            return false;
    }
    if (value < 20)
        return false;
    *out = value;
    return true;
}

static bool find_buttons(const char *name, u64 *mask)
{
    u64 result = 0;
    const char *p = name;
    for (;;) {
        const char *end = strchr(p, '+');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        char part[16];
        u64 bit;
        if (!n || n >= sizeof part)
            return false;
        memcpy(part, p, n);
        part[n] = 0;
        if (!find_button(part, &bit) || (result & bit))
            return false;
        result |= bit;
        if (!end)
            break;
        p = end + 1;
    }
    *mask = result;
    return true;
}

static bool hold_start(const char *name, unsigned ms, bool sync, char *reply, size_t reply_size)
{
    u64 mask;
    if (!find_buttons(name, &mask)) {
        snprintf(reply, reply_size, "ERR unknown button");
        return false;
    }
    if (!hid_ok) {
        snprintf(reply, reply_size, "ERR hid:dbg unavailable rc=0x%08x", (unsigned)hid_rc);
        return false;
    }
    if (hold_is_active()) {
        snprintf(reply, reply_size, "ERR buttons are already held; timeout unchanged");
        return false;
    }
    if (sync && hold_blocks_input()) {
        snprintf(reply, reply_size, "ERR button hold ended automatically; send release before pressing buttons");
        return false;
    }
    Result rc = hold_start_watchdog();
    if (R_FAILED(rc)) {
        snprintf(reply, reply_size, "ERR input watchdog rc=0x%08x", (unsigned)rc);
        return false;
    }
    rc = attach_pad();
    if (R_FAILED(rc)) {
        snprintf(reply, reply_size, "ERR attach controller rc=0x%08x", (unsigned)rc);
        return false;
    }

    log_line("before hiddbgSetHdlsState: hold %.100s for %u ms", name, ms);
    mutexLock(&hold_lock);
    hold_active = true;
    hold_releasing = false;
    hold_interrupted = false;
    hold_sync = sync;
    hold_mask = mask;
    hold_id++;
    hold_deadline = now_ms() + ms;
    pad_state.buttons = mask;
    rc = hiddbgSetHdlsState(pad, &pad_state);
    if (R_FAILED(rc))
        hold_clear_locked();
    mutexUnlock(&hold_lock);
    log_line("after hiddbgSetHdlsState rc=0x%08x", (unsigned)rc);
    if (R_FAILED(rc)) {
        snprintf(reply, reply_size, "ERR press rc=0x%08x", (unsigned)rc);
        return false;
    }
    snprintf(reply, reply_size, "OK holding %.100s %u", name, ms);
    return true;
}

static void hold_begin(const char *name, unsigned ms, char *reply, size_t reply_size)
{
    hold_start(name, ms, false, reply, reply_size);
}

static bool hold_press(const char *name, unsigned ms, char *reply, size_t reply_size)
{
    u64 mask;
    if (!find_buttons(name, &mask)) {
        snprintf(reply, reply_size, "ERR unknown button");
        return false;
    }
    if (!hold_thread_started) {
        snprintf(reply, reply_size, "ERR no buttons are held; button not pressed");
        return false;
    }

    log_line("before pressing %.100s while holding buttons", name);
    mutexLock(&hold_lock);
    hold_expire_locked();
    if (!hold_active || hold_releasing) {
        mutexUnlock(&hold_lock);
        snprintf(reply, reply_size, "ERR no buttons are held; button not pressed");
        return false;
    }
    bool attached = false;
    Result rc = hiddbgIsHdlsVirtualDeviceAttached(hdls_session, pad, &attached);
    if (R_FAILED(rc) || !attached) {
        hold_interrupted = true;
        hold_clear_locked();
        mutexUnlock(&hold_lock);
        snprintf(reply, reply_size, "ERR controller unavailable; button not pressed");
        return false;
    }
    hold_expire_locked();
    if (!hold_active || hold_releasing) {
        mutexUnlock(&hold_lock);
        snprintf(reply, reply_size, "ERR button hold timed out; button not pressed");
        return false;
    }

    u64 id = hold_id;
    pad_state.buttons = hold_mask | mask;
    rc = hiddbgSetHdlsState(pad, &pad_state);
    Result release = 0;
    if (R_FAILED(rc)) {
        hold_interrupted = true;
        release = hold_clear_locked();
    }
    mutexUnlock(&hold_lock);

    if (R_SUCCEEDED(rc))
        mtp_input_wait(ms);

    mutexLock(&hold_lock);
    hold_expire_locked();
    bool expired = !hold_active || hold_releasing || hold_id != id;
    if (!expired) {
        pad_state.buttons = hold_mask;
        release = hiddbgSetHdlsState(pad, &pad_state);
        if (R_FAILED(release)) {
            hold_interrupted = true;
            hold_clear_locked();
        }
    }
    mutexUnlock(&hold_lock);

    log_line("after pressing %.100s while holding buttons: press=0x%08x release=0x%08x ended=%d",
             name, (unsigned)rc, (unsigned)release, expired ? 1 : 0);
    if (R_FAILED(rc) || R_FAILED(release)) {
        snprintf(reply, reply_size, "ERR press rc=0x%08x release=0x%08x",
                 (unsigned)rc, (unsigned)release);
        return false;
    }
    if (expired) {
        snprintf(reply, reply_size, "ERR button hold ended during button press");
        return false;
    }
    mtp_input_wait(50);
    if (!hold_is_active()) {
        snprintf(reply, reply_size, "ERR button hold ended during button press");
        return false;
    }
    snprintf(reply, reply_size, "OK pressed %.100s %u while holding buttons", name, ms);
    return true;
}

static bool hold_finish(const char *name, unsigned ms, bool ok, char *reply, size_t reply_size)
{
    mutexLock(&hold_lock);
    Result release = hold_clear_locked();
    bool interrupted = hold_interrupted;
    mutexUnlock(&hold_lock);
    log_line("hiddbgSetHdlsState release buttons rc=0x%08x", (unsigned)release);
    log_line("press %.100s %u ms: release=0x%08x", name, ms, (unsigned)release);
    if (R_FAILED(release)) {
        snprintf(reply, reply_size, "ERR release buttons rc=0x%08x", (unsigned)release);
        return false;
    }
    if (!ok)
        return false;
    if (interrupted) {
        snprintf(reply, reply_size, "ERR button hold was interrupted");
        return false;
    }
    mtp_input_wait(50);
    snprintf(reply, reply_size, "OK pressed %.100s %u", name, ms);
    return true;
}

static bool hold_timed(const char *name, unsigned ms, char *reply, size_t reply_size)
{
    if (!hold_start(name, ms, true, reply, reply_size))
        return false;
    mtp_input_wait(ms);
    return hold_finish(name, ms, true, reply, reply_size);
}

#define HOLD_LEAD_MS 200

static bool hold_sequence(const char *held, const char *pressed, unsigned total,
                          unsigned press_ms, char *reply, size_t reply_size)
{
    u64 a, b;
    if (!find_buttons(held, &a) || !find_buttons(pressed, &b)) {
        snprintf(reply, reply_size, "ERR unknown button");
        return false;
    }
    if (total < HOLD_LEAD_MS + press_ms + 50) {
        snprintf(reply, reply_size, "ERR total hold must be at least press duration + 250 ms");
        return false;
    }
    if (!hold_start(held, total, true, reply, reply_size))
        return false;
    mtp_input_wait(HOLD_LEAD_MS);
    bool ok = hold_press(pressed, press_ms, reply, reply_size);
    if (ok) {
        unsigned remaining = total - HOLD_LEAD_MS - press_ms - 50;
        if (remaining)
            mtp_input_wait(remaining);
    }
    return hold_finish(held, total, ok, reply, reply_size);
}

// SPDX-License-Identifier: MIT
// On-demand capture of the composed Switch 2 display through gsv:t and VI2.
// Protocol and JPEG encoder adapted from OunceDVR (MIT), commit 5b9dfc5.
#pragma once

#ifdef NX2_HOST_DIRECT
#include "direct_mock.h"
#else

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "third_party/poc_tipc.h"
#include "third_party/nv12_jpeg.h"
#pragma GCC diagnostic pop

#define DIRECT_SLOTS 3

typedef struct {
    Handle root, user, quick, done, vi, release, user_mem;
    Handle surface_mem[DIRECT_SLOTS];
    u8 *user_buf, *surface_buf[DIRECT_SLOTS], *release_buf;
    u32 pools[DIRECT_SLOTS], surfaces[DIRECT_SLOTS];
    size_t surface_size, uv_offset, capture_bytes;
    u32 width, height, stride;
    bool active, opened, target, stream;
    unsigned next;
    const char *error;
    u32 error_code;
} DirectCapture;

static DirectCapture dc;
static bool dc_leaked;

// Capture buffers use memory appended to the normal heap only during capture.
// The normal allocator keeps its original 4 MiB boundary.
#define DC_BASE_HEAP   0x400000u
#define DC_HEAP_STEP   0x200000u
#define DC_MAX_EXTRA   0xC00000u
static size_t dc_arena_size, dc_arena_used;
static Result dc_alloc_rc;

static u8 *dc_alloc(size_t align, size_t size)
{
    dc_alloc_rc = 0;
    if (envHasHeapOverride()) {
        dc_alloc_rc = (Result)-1;
        return NULL;
    }
    extern char *fake_heap_start, *fake_heap_end;
    if (!fake_heap_start || fake_heap_end - fake_heap_start != DC_BASE_HEAP) {
        dc_alloc_rc = (Result)-1;
        return NULL;
    }
    u8 *arena = (u8 *)fake_heap_end;
    uintptr_t start = ((uintptr_t)arena + dc_arena_used + align - 1) & ~(uintptr_t)(align - 1);
    size_t end = (size_t)(start - (uintptr_t)arena) + size;
    if (end > DC_MAX_EXTRA)
        return NULL;
    if (end > dc_arena_size) {
        size_t wanted = (end + DC_HEAP_STEP - 1) & ~(size_t)(DC_HEAP_STEP - 1);
        // Reserve the usual capture size at once to reduce heap changes.
        if (wanted < 6 * 1024 * 1024)
            wanted = 6 * 1024 * 1024;
        size_t extra = wanted - dc_arena_size;
        u64 total = 0, used = 0;
        if (R_SUCCEEDED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)) &&
            R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0))) {
            log_line("direct capture memory: total=%llu KiB used=%llu KiB requested=%zu KiB",
                     (unsigned long long)(total / 1024), (unsigned long long)(used / 1024),
                     extra / 1024);
            // Leave memory available for other processes.
            const u64 reserve = 16 * 1024 * 1024;
            if (used > total || total - used < extra + reserve) {
                dc_alloc_rc = (Result)-1;
                return NULL;
            }
        }
        void *out = NULL;
        Result rc = svcSetHeapSize(&out, DC_BASE_HEAP + wanted);
        if (R_FAILED(rc)) {
            dc_alloc_rc = rc;
            return NULL;
        }
        if (out != (void *)fake_heap_start) {
            dc_arena_size = wanted;
            dc_leaked = true;
            dc_alloc_rc = (Result)-1;
            return NULL;
        }
        dc_arena_size = wanted;
    }
    dc_arena_used = end;
    return (u8 *)start;
}

static void dc_release_memory(void)
{
    if (!dc_arena_size)
        return;
    if (dc_leaked) {
        log_line("direct capture: retaining extra memory because it is still borrowed");
        return;
    }
    void *out = NULL;
    Result rc = svcSetHeapSize(&out, DC_BASE_HEAP);
    log_result("release direct capture memory", rc);
    dc_arena_used = 0;
    if (R_SUCCEEDED(rc)) {
        dc_arena_size = 0;
    }
}

static bool dc_fail(const char *what, u32 code)
{
    if (!dc.error) {
        dc.error = what;
        dc.error_code = code;
    }
    log_line("direct capture: %s failed rc=0x%08x", what, (unsigned)code);
    return false;
}

static bool dc_send(Handle h, const char *what)
{
    Result rc = svcSendSyncRequest(h);
    if (R_FAILED(rc))
        return dc_fail(what, rc);
    u32 result = poc_parse_result(armGetTls());
    // Handle replies have a different layout; callers parse those separately.
    if (result != 0)
        return dc_fail(what, result);
    return true;
}

static bool dc_send_handle(Handle h, const char *what, Handle *out)
{
    Result rc = svcSendSyncRequest(h);
    if (R_FAILED(rc))
        return dc_fail(what, rc);
    u32 result = poc_parse_handle_reply(armGetTls(), out);
    return result ? dc_fail(what, result) : true;
}

static void dc_close_handle(Handle *h, bool session)
{
    if (*h != INVALID_HANDLE) {
        if (session) {
            poc_tls_put_u64(armGetTls(), 0, POC_TIPC_TYPE_CLOSE);
            svcSendSyncRequest(*h);
        }
        svcCloseHandle(*h);
        *h = INVALID_HANDLE;
    }
}

static void dc_free(u8 **p)
{
    if (!*p)
        return;
    for (int i = 0; i < 100; i++) {
        MemoryInfo mi = {0};
        u32 page = 0;
        Result rc = svcQueryMemory(&mi, &page, (u64)(uintptr_t)*p);
        if (R_SUCCEEDED(rc) && mi.type == MemType_Heap &&
            (mi.perm & Perm_Rw) == Perm_Rw && !(mi.attr & MemAttr_IsBorrowed)) {
            *p = NULL;
            return;
        }
        svcSleepThread(5000000LL);
    }
    log_line("direct capture: memory still borrowed; further direct captures disabled");
    dc_leaked = true;
    *p = NULL;
}

static bool dc_wait(const PocSyncFence *fence)
{
    if (!fence->syncpt_id_inv)
        return true;
    void *tls = armGetTls();
    u64 value = 0;
    poc_pack_quick_read_syncpt(tls, fence->syncpt_id_inv);
    if (!dc_send(dc.quick, "read capture fence"))
        return false;
    poc_parse_quick_read_syncpt(tls, &value);
    if ((s32)((u32)value - (u32)fence->threshold) >= 0)
        return true;

    svcResetSignal(dc.done);
    poc_pack_quick_wait_fence(tls, 0, fence);
    if (!dc_send(dc.quick, "arm capture fence"))
        return false;
    poc_pack_quick_read_syncpt(tls, fence->syncpt_id_inv);
    if (!dc_send(dc.quick, "recheck capture fence"))
        return false;
    poc_parse_quick_read_syncpt(tls, &value);
    if ((s32)((u32)value - (u32)fence->threshold) >= 0) {
        svcResetSignal(dc.done);
        return true;
    }
    Result rc = svcWaitSynchronizationSingle(dc.done, 1000000000ULL);
    svcResetSignal(dc.done);
    if (R_FAILED(rc)) {
        // The completion may have happened between the last check and the wait.
        poc_pack_quick_read_syncpt(tls, fence->syncpt_id_inv);
        if (dc_send(dc.quick, "read capture fence after timeout")) {
            poc_parse_quick_read_syncpt(tls, &value);
            if ((s32)((u32)value - (u32)fence->threshold) >= 0)
                return true;
        }
        return dc_fail("wait for capture", rc);
    }
    return true;
}

static void dc_close(void)
{
    void *tls = armGetTls();
    if (dc.vi && dc.stream) {
        poc_pack_cmd_u64(tls, 0x80, POC_VI2_FOURCC_TRA1);
        if (R_SUCCEEDED(svcSendSyncRequest(dc.vi))) {
            PocSyncFence fence = {0};
            if (!poc_parse_fence_reply(tls, &fence) && dc.quick && dc.done)
                dc_wait(&fence);
        }
        poc_pack_cmd_u64(tls, 0x76, POC_VI2_FOURCC_TRA1);
        svcSendSyncRequest(dc.vi);
    }
    if (dc.vi && dc.target) {
        poc_pack_cmd_u64(tls, 0x8a, 1);
        svcSendSyncRequest(dc.vi);
    }
    dc_close_handle(&dc.release, false);
    dc_close_handle(&dc.vi, true);
    if (dc.user) {
        for (int i = DIRECT_SLOTS - 1; i >= 0; i--) {
            if (dc.surfaces[i]) {
                poc_pack_cmd_u32(tls, 0x33c, dc.surfaces[i]);
                svcSendSyncRequest(dc.user);
            }
        }
        if (dc.opened) {
            poc_pack_cmd0(tls, 0x333);
            svcSendSyncRequest(dc.user);
        }
        for (int i = DIRECT_SLOTS - 1; i >= 0; i--) {
            if (dc.pools[i]) {
                poc_pack_cmd_u32(tls, 0x80, dc.pools[i]);
                svcSendSyncRequest(dc.user);
            }
        }
    }
    dc_close_handle(&dc.done, false);
    dc_close_handle(&dc.quick, true);
    dc_close_handle(&dc.user, true);
    dc_close_handle(&dc.root, true);
    for (int i = DIRECT_SLOTS - 1; i >= 0; i--)
        dc_close_handle(&dc.surface_mem[i], false);
    dc_close_handle(&dc.user_mem, false);
    dc.release_buf = NULL;
    for (int i = DIRECT_SLOTS - 1; i >= 0; i--)
        dc_free(&dc.surface_buf[i]);
    dc_free(&dc.user_buf);
    dc_release_memory();
    memset(&dc, 0, sizeof dc);
}

static bool dc_open(void)
{
    if (dc.active)
        return true;
    if (dc_leaked)
        return dc_fail("previous capture memory was not released", 0);

    void *tls = armGetTls();
    Result rc;
    log_line("before direct capture open gsv:t");
    rc = smGetServiceOriginal(&dc.root, smEncodeName(POC_GSV_T_SERVICE));
    if (R_FAILED(rc) || !dc.root)
        return dc_fail("open gsv:t", rc);

    u64 cookie = 0;
    poc_pack_gsv_t_open(tls, POC_GSV3_POOL_SELECTOR, POC_GSV_T_PARAM5_FULL);
    rc = svcSendSyncRequest(dc.root);
    if (R_FAILED(rc))
        return dc_fail("open graphics session", rc);
    u32 result = poc_parse_gsv_t_open(tls, &dc.user, &cookie);
    if (result)
        return dc_fail("open graphics session", result);

    dc.user_buf = dc_alloc(0x1000, POC_USER_TMEM_SIZE);
    if (!dc.user_buf)
        return dc_fail("allocate graphics memory", dc_alloc_rc);
    memset(dc.user_buf, 0, POC_USER_TMEM_SIZE);
    rc = svcCreateTransferMemory(&dc.user_mem, dc.user_buf, POC_USER_TMEM_SIZE, Perm_None);
    if (R_FAILED(rc))
        return dc_fail("create graphics transfer memory", rc);

    poc_pack_user_init(tls, POC_CUR_PROCESS_HANDLE, dc.user_mem, cookie, POC_USER_TMEM_SIZE);
    if (!dc_send(dc.user, "initialize graphics session"))
        return false;
    poc_pack_user_bind_proc(tls, POC_CUR_PROCESS_HANDLE);
    if (!dc_send(dc.user, "bind graphics process"))
        return false;
    poc_pack_cmd0(tls, 0xda);
    if (!dc_send_handle(dc.user, "open synchronization session", &dc.quick))
        return false;

    u32 count = 0;
    poc_pack_cmd0(tls, 0x11);
    if (!dc_send(dc.quick, "query synchronization slots"))
        return false;
    poc_parse_u32_reply(tls, &count);
    if (!count)
        return dc_fail("no synchronization slots", 0);
    poc_pack_cmd_u32(tls, 0x25, 1);
    if (!dc_send(dc.quick, "configure synchronization"))
        return false;
    poc_pack_cmd_u32(tls, 0x26, 0);
    if (!dc_send_handle(dc.quick, "get capture event", &dc.done))
        return false;

    log_line("before direct capture open vi2");
    poc_pack_cmd_u32(tls, 0x332, POC_VI2_ROLE_TRA1);
    if (!dc_send_handle(dc.user, "open vi2 capture", &dc.vi))
        return false;
    dc.opened = true;

    dc.width = 1280;
    dc.height = 720;
    PocSurfaceDesc desc;
    poc_surface_desc_init_nv12(&desc, (uint16_t)dc.width, (uint16_t)dc.height);
    poc_pack_0083_query_nv12_size(tls, &desc, 1);
    if (!dc_send(dc.user, "query capture surface"))
        return false;
    u64 q_size = 0, q_align = 0;
    poc_parse_query_surface_size(tls, &q_size, &q_align);
    dc.stride = (dc.width + 0xffu) & ~0xffu;
    size_t y_size = (size_t)dc.stride * dc.height;
    dc.uv_offset = (y_size + 0x3ffu) & ~(size_t)0x3ffu;
    dc.capture_bytes = dc.uv_offset + (size_t)dc.stride * (dc.height / 2);
    size_t align = q_align > 0x1000 ? (size_t)q_align : 0x1000;
    if (q_size < dc.capture_bytes || q_size > 4 * 1024 * 1024 ||
        align > 2 * 1024 * 1024 || (align & (align - 1)))
        return dc_fail("unexpected capture surface size", 0);
    dc.surface_size = (size_t)((q_size + align - 1) & ~(u64)(align - 1));

    for (unsigned i = 0; i < DIRECT_SLOTS; i++) {
        dc.surface_buf[i] = dc_alloc(align, dc.surface_size);
        if (!dc.surface_buf[i])
            return dc_fail("allocate capture surface", dc_alloc_rc);
        memset(dc.surface_buf[i], 0, dc.surface_size);
        rc = svcCreateTransferMemory(&dc.surface_mem[i], dc.surface_buf[i],
                                     dc.surface_size, Perm_Rw);
        if (R_FAILED(rc))
            return dc_fail("create surface transfer memory", rc);
        poc_pack_alloc_mempool(tls, 3, dc.surface_size);
        if (!dc_send(dc.user, "allocate capture memory pool"))
            return false;
        poc_parse_u32_reply(tls, &dc.pools[i]);
        if (!dc.pools[i])
            return dc_fail("missing capture memory pool", 0);
        poc_pack_map_mempool_tmem(tls, dc.surface_mem[i], dc.pools[i], dc.surface_size, 0);
        if (!dc_send(dc.user, "map capture memory pool"))
            return false;
        poc_pack_0083_alloc_nv12_surface(tls, &desc, 1, dc.pools[i]);
        if (!dc_send(dc.user, "allocate capture image"))
            return false;
        poc_parse_u32_reply(tls, &dc.surfaces[i]);
        if (!dc.surfaces[i])
            return dc_fail("missing capture image", 0);
    }

    poc_pack_cmd0(tls, 0x11);
    if (!dc_send(dc.vi, "query vi2 slots"))
        return false;
    poc_parse_u32_reply(tls, &count);
    if (count < DIRECT_SLOTS)
        return dc_fail("not enough vi2 slots", 0);
    poc_pack_cmd_u32(tls, 0x1b, count);
    if (!dc_send_handle(dc.vi, "get release event", &dc.release))
        return false;
    poc_pack_vi2_reg_target(tls, 1, DIRECT_SLOTS, 1);
    if (!dc_send(dc.vi, "register capture target"))
        return false;
    dc.target = true;
    poc_pack_vi2_reg_stream(tls, POC_VI2_FOURCC_TRA1, 1);
    if (!dc_send(dc.vi, "register capture stream"))
        return false;
    dc.stream = true;
    dc.release_buf = dc_alloc(0x1000, 0x1000);
    if (!dc.release_buf)
        return dc_fail("allocate release buffer", dc_alloc_rc);
    dc.active = true;
    log_line("after direct capture open: %ux%u", dc.width, dc.height);
    return true;
}

static bool dc_frame(u64 *size, char *reply, size_t reply_size)
{
    *size = 0;
    bool ok = dc_open();
    unsigned slot = dc.next;
    void *tls = armGetTls();
    if (ok) {
        PocVi2CaptureRequest req = {0};
        req.surface_id = dc.surfaces[slot];
        req.target_buf_slot = (u8)slot;
        req.target_id = 1;
        PocSyncFence fence = {0};
        poc_pack_vi2_queue_capture(tls, POC_VI2_FOURCC_TRA1, &req);
        ok = dc_send(dc.vi, "request display frame");
        if (ok) {
            u32 result = poc_parse_fence_reply(tls, &fence);
            ok = result ? dc_fail("request display frame", result) : dc_wait(&fence);
        }
    }
    if (ok) {
        PocVi2CaptureFrameInfo info = {0};
        poc_pack_vi2_get_frame_info(tls, 1, (u8)slot);
        ok = dc_send(dc.vi, "read display frame");
        if (ok) {
            poc_parse_vi2_frame_info(tls, &info);
            if (info.capture_result)
                ok = dc_fail("display frame", info.capture_result);
        }
    }
    if (ok) {
        if (R_SUCCEEDED(svcWaitSynchronizationSingle(dc.release, 0))) {
            svcResetSignal(dc.release);
            poc_pack_vi2_drain_release(tls, dc.release_buf, 0x80);
            svcSendSyncRequest(dc.vi);
        }
        u8 *pixels = dc.surface_buf[slot];
        armDCacheFlush(pixels, dc.capture_bytes);
        static Nv12JpegCtx encoder;
        static const int qualities[] = {80, 55, 30};
        ok = false;
        for (size_t q = 0; q < sizeof qualities / sizeof qualities[0]; q++) {
            nv12_jpeg_init(&encoder, qualities[q]);
            size_t header = nv12_jpeg_write_header(&encoder, dc.width, dc.height, 0,
                                                   jpeg, sizeof jpeg);
            if (!header)
                break;
            size_t body = nv12_jpeg_encode_band(&encoder, pixels, dc.stride,
                                                pixels + dc.uv_offset, dc.stride,
                                                dc.width, dc.height, 0,
                                                (dc.height + 15) / 16, -1,
                                                jpeg + header, sizeof jpeg - header);
            if (body) {
                *size = header + body;
                ok = true;
                break;
            }
        }
        if (!ok)
            dc_fail("encode JPEG", 0);
        dc.next = (slot + 1) % DIRECT_SLOTS;
    }
    if (!ok) {
        snprintf(reply, reply_size, "ERR direct capture: %.120s rc=0x%08x",
                 dc.error ? dc.error : "unknown error", (unsigned)dc.error_code);
        dc_close();
        return false;
    }
    snprintf(reply, reply_size, "OK screenshot %llu", (unsigned long long)*size);
    return true;
}

static bool dc_active(void)
{
    return dc.active;
}
#endif

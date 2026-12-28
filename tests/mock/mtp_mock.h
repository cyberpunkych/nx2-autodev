#pragma once

typedef struct { Handle session; } Service;
typedef struct {
    u64 addr, size;
    u32 type, attr, perm;
} MemoryInfo;

enum {
    MemType_Unmapped = 0,
    MemType_ModuleCodeStatic = 8,
    MemType_ModuleCodeMutable = 9,
    MemType_CodeReadOnly = 0x14,
    Perm_R = 1,
    Perm_X = 4,
    InfoType_AslrRegionAddress = 12,
    InfoType_AslrRegionSize = 13,
};
#define MAKERESULT(module, description) ((module) | ((description) << 9))

static inline bool serviceIsActive(Service *s) { return s->session != INVALID_HANDLE; }
static inline Result pmdmntInitialize(void) {
    return getenv("NX2_TEST_MTP_UNAVAILABLE") ? 0x5555 : 0;
}
static inline Result kaihenOpenProcessMemoryService(Service *s) {
    s->session = 2;
    return 0;
}

// The test publishes two consecutive 4 KiB regions: another homebrew app and
// the MTP app. Each region is stored in a separate file.
static inline bool mtp_test_file(const char *name, unsigned char *out) {
    FILE *f = fopen(name, "rb");
    if (!f) return false;
    bool ok = fread(out, 1, 0x80, f) == 0x80;
    fclose(f);
    return ok;
}

static inline Result pmdmntGetApplicationProcessId(u64 *pid) {
    if (!getenv("NX2_TEST_MTP")) return MAKERESULT(15, 1);
    unsigned char h[0x80];
    if (mtp_test_file("sdmc:/mock-no-process", h)) return MAKERESULT(15, 1);
    *pid = 42;
    return 0;
}
static inline Result kaihenGetApplicationProcess(Service *s, u64 pid, Handle *out) {
    (void)s;
    if (pid != 42) return 1;
    *out = 3;
    return 0;
}
static inline Result svcCloseHandle(Handle h) { (void)h; return 0; }
static inline Result svcGetInfo(u64 *out, u32 id, Handle h, u64 sub) {
    (void)h; (void)sub;
    if (id == InfoType_AslrRegionAddress) *out = 0x10000;
    else if (id == InfoType_AslrRegionSize) *out = 0x3000;
    else return 1;
    return 0;
}
static inline Result kaihenQueryApplicationMemory(Service *s, Handle p, u64 address, MemoryInfo *out) {
    (void)s; (void)p;
    unsigned char h[0x80];
    out->addr = address & ~0xfffULL;
    out->size = 0x1000;
    const char *file = out->addr == 0x10000 ? "sdmc:/mock-other" :
                       out->addr == 0x11000 ? "sdmc:/mock-mtp" : NULL;
    if (file && mtp_test_file(file, h)) {
        out->type = MemType_ModuleCodeStatic;
        out->perm = Perm_R | Perm_X;
    }
    return 0;
}
static inline Result kaihenReadApplicationMemory(Service *s, Handle p, u64 address, void *out, u64 size) {
    (void)s; (void)p;
    if (size != 0x80) return 1;
    const char *file = address == 0x10000 ? "sdmc:/mock-other" :
                       address == 0x11000 ? "sdmc:/mock-mtp" : NULL;
    return file && mtp_test_file(file, out) ? 0 : 1;
}

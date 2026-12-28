#pragma once
static bool test_dc_active;
static bool dc_active(void) { return test_dc_active; }
static void dc_close(void) {
    if (test_dc_active) test_trace("direct closed");
    test_dc_active = false;
}
static bool dc_frame(u64 *size, char *reply, size_t reply_size) {
    test_trace("direct capture");
    *size = 0;
    if (!getenv("NX2_TEST_DIRECT")) {
        dc_close();
        snprintf(reply, reply_size, "ERR direct capture: unavailable");
        return false;
    }
    FILE *f = fopen("sdmc:/direct-fixture.bin", "rb");
    if (!f) return false;
    size_t n = fread(jpeg, 1, sizeof jpeg, f);
    fclose(f);
    *size = n;
    test_dc_active = true;
    snprintf(reply, reply_size, "OK screenshot %llu", (unsigned long long)n);
    return true;
}

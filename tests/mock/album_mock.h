#pragma once
#include <dirent.h>

static inline DIR *test_opendir(const char *p) {
    char b[1024]; return opendir(test_path(p, b, sizeof b));
}

static inline void album_test_capture(bool video) {
    if (!getenv("NX2_TEST_ALBUM") || getenv("NX2_TEST_ALBUM_NO_NEW")) return;
    static unsigned serial = 1;
    serial++;
    char p[1024];
    mkdir("sdmc:/Nintendo", 0777);
    mkdir("sdmc:/Nintendo/Album", 0777);
    mkdir("sdmc:/Nintendo/Album/2026", 0777);
    mkdir("sdmc:/Nintendo/Album/2026/12", 0777);
    mkdir("sdmc:/Nintendo/Album/2026/12/28", 0777);
    snprintf(p, sizeof p, "sdmc:/Nintendo/Album/2026/12/28/%u.%s",
             serial, video ? "mp4" : "jpg");
    FILE *src = fopen(video ? "sdmc:/video-fixture.bin" : "sdmc:/album-fixture.bin", "rb");
    FILE *dst = fopen(p, "wb");
    if (src && dst) {
        char buf[16384];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, src)) > 0)
            fwrite(buf, 1, n, dst);
    }
    if (src) fclose(src);
    if (dst) fclose(dst);
    test_trace(video ? "capture video" : "capture screenshot");
}

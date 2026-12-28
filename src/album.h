// SPDX-License-Identifier: MIT
// On-demand screenshots and videos from the SD card Album.
#include <dirent.h>
#include <errno.h>

#define ALBUM_ROOT "sdmc:/Nintendo/Album"
#define ALBUM_MAX_VIDEO (512ULL * 1024 * 1024)
#define ALBUM_MAX_IMAGE (16ULL * 1024 * 1024)
#define ALBUM_PATH_SIZE 512
#define ALBUM_MAX_ENTRIES 20000
#ifndef ALBUM_WAIT_MS
#define ALBUM_WAIT_MS 8000
#endif

typedef struct {
    u64 a, b;
} AlbumKey;

typedef struct {
    AlbumKey *keys;
    size_t count, capacity;
    bool baseline, error, found;
    bool video;
    char path[ALBUM_PATH_SIZE];
    char order[128];
    u64 size;
} AlbumScan;

static bool screenshot_from_file;
static bool album_copy_for_mtp;
static char album_transfer_path[ALBUM_PATH_SIZE];

static AlbumKey album_hash(const void *data, size_t n)
{
    const unsigned char *p = data;
    AlbumKey k = {1469598103934665603ULL, 1099511628211ULL ^ 0x9e3779b97f4a7c15ULL};
    for (size_t i = 0; i < n; i++) {
        k.a = (k.a ^ p[i]) * 1099511628211ULL;
        k.b = (k.b ^ p[i]) * 0x100000001b3ULL;
        k.b ^= k.b >> 29;
    }
    return k;
}

static int album_key_compare(const void *x, const void *y)
{
    const AlbumKey *a = x, *b = y;
    if (a->a != b->a) return a->a < b->a ? -1 : 1;
    if (a->b != b->b) return a->b < b->b ? -1 : 1;
    return 0;
}

static void album_consider(AlbumScan *s, AlbumKey key, const char *path,
                           const char *order, u64 size)
{
    if (s->error)
        return;
    if (s->baseline) {
        if (s->count == s->capacity) {
            size_t cap = s->capacity ? s->capacity * 2 : 64;
            if (cap > ALBUM_MAX_ENTRIES) {
                s->error = true;
                return;
            }
            AlbumKey *keys = realloc(s->keys, cap * sizeof *keys);
            if (!keys) {
                s->error = true;
                return;
            }
            s->keys = keys;
            s->capacity = cap;
        }
        s->keys[s->count++] = key;
        return;
    }
    if (s->keys && bsearch(&key, s->keys, s->count, sizeof key, album_key_compare))
        return;
    if (size == 0)
        return;
    if (!s->found || strcmp(order, s->order) > 0) {
        s->found = true;
        s->size = size;
        snprintf(s->order, sizeof s->order, "%s", order);
        snprintf(s->path, sizeof s->path, "%s", path ? path : "");
    }
}

static bool album_media_name(const char *name, bool video)
{
    size_t n = strlen(name);
    if (video)
        return n > 4 && !strcasecmp(name + n - 4, ".mp4");
    return (n > 4 && !strcasecmp(name + n - 4, ".jpg")) ||
           (n > 5 && !strcasecmp(name + n - 5, ".jpeg"));
}

static void album_scan_dir(AlbumScan *s, const char *path, unsigned depth)
{
    if (s->error || depth > 5)
        return;
    DIR *dir = opendir(path);
    if (!dir) {
        if (s->baseline && !(depth == 0 && errno == ENOENT))
            s->error = true;
        return;
    }
    char *child = malloc(ALBUM_PATH_SIZE);
    if (!child) {
        closedir(dir);
        s->error = true;
        return;
    }
    for (;;) {
        errno = 0;
        struct dirent *d = readdir(dir);
        if (!d) {
            if (errno && s->baseline)
                s->error = true;
            break;
        }
        if (d->d_name[0] == '.')
            continue;
        size_t len = strlen(path);
        int n = snprintf(child, ALBUM_PATH_SIZE, "%s%s%s", path,
                         len && path[len - 1] == '/' ? "" : "/", d->d_name);
        if (n < 0 || n >= ALBUM_PATH_SIZE) {
            s->error = true;
            break;
        }
        struct stat st;
        if (stat(child, &st) != 0) {
            if (s->baseline)
                s->error = true;
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            album_scan_dir(s, child, depth + 1);
        } else if (S_ISREG(st.st_mode) && album_media_name(d->d_name, s->video)) {
            album_consider(s, album_hash(child, strlen(child)), child, d->d_name,
                           (u64)st.st_size);
        }
        if (s->error)
            break;
    }
    free(child);
    closedir(dir);
}

static bool album_copy_file(const char *src, const char *dst, u64 *size)
{
    *size = 0;
    FILE *in = fopen(src, "rb");
    if (!in)
        return false;
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return false;
    }
    unsigned char *buf = malloc(16384);
    bool ok = buf != NULL;
    u64 total = 0;
    while (ok) {
        size_t n = fread(buf, 1, 16384, in);
        if (n) {
            total += n;
            if (total > ALBUM_MAX_VIDEO || fwrite(buf, 1, n, out) != n)
                ok = false;
        }
        if (n < 16384) {
            if (ferror(in))
                ok = false;
            break;
        }
    }
    free(buf);
    fclose(in);
    if (fflush(out) != 0)
        ok = false;
    if (fsync(fileno(out)) != 0)
        ok = false;
    if (fclose(out) != 0)
        ok = false;
    if (ok)
        *size = total;
    return ok;
}

static u64 album_be(const unsigned char *p, unsigned n)
{
    u64 v = 0;
    for (unsigned i = 0; i < n; i++)
        v = (v << 8) | p[i];
    return v;
}

static bool album_valid_file(const char *path, bool video, u64 *size)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 4)
        return false;
    u64 total = (u64)st.st_size;
    if (total > (video ? ALBUM_MAX_VIDEO : ALBUM_MAX_IMAGE))
        return false;
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    bool ok = false;
    if (video) {
        bool ftyp = false, moov = false, mdat = false;
        u64 off = 0;
        while (off + 8 <= total) {
            unsigned char h[16];
            if (fseeko(f, (off_t)off, SEEK_SET) != 0 || fread(h, 1, 8, f) != 8)
                break;
            u64 len = album_be(h, 4);
            u64 header = 8;
            if (len == 1) {
                if (fread(h + 8, 1, 8, f) != 8)
                    break;
                len = album_be(h + 8, 8);
                header = 16;
            } else if (len == 0) {
                break; // Nintendo Album videos can append metadata after the MP4.
            }
            if (len < header || len > total - off)
                break;
            if (!memcmp(h + 4, "ftyp", 4) && off == 0)
                ftyp = true;
            else if (!memcmp(h + 4, "moov", 4))
                moov = true;
            else if (!memcmp(h + 4, "mdat", 4))
                mdat = true;
            off += len;
            if (ftyp && moov && mdat) {
                ok = true;
                break;
            }
        }
    } else {
        unsigned char *buf = malloc(16384);
        if (buf) {
            bool first = true, end = false;
            unsigned char previous = 0;
            size_t n;
            ok = true;
            while ((n = fread(buf, 1, 16384, f)) > 0) {
                if (first) {
                    if (n < 2 || buf[0] != 0xff || buf[1] != 0xd8) {
                        ok = false;
                        break;
                    }
                    first = false;
                }
                for (size_t i = 0; i < n; i++) {
                    if (previous == 0xff && buf[i] == 0xd9)
                        end = true;
                    previous = buf[i];
                }
            }
            ok = ok && end && !ferror(f);
            free(buf);
        }
    }
    fclose(f);
    if (ok)
        *size = total;
    return ok;
}

static bool capture_album_media(bool video, u64 *size, char *reply, size_t reply_size)
{
    const char *kind = video ? "video" : "screenshot";
    if (hold_is_active()) {
        *size = 0;
        snprintf(reply, reply_size, "ERR release R before using Album capture");
        return false;
    }
    *size = 0;
    screenshot_saved = false;
    screenshot_from_file = false;
    if (!sd_mounted || !hid_ok) {
        snprintf(reply, reply_size, "ERR album %s requires SD card and hid:dbg", kind);
        return false;
    }

    AlbumScan s = {0};
    s.video = video;
    s.baseline = true;
    log_line("before reading Album baseline from %s", ALBUM_ROOT);
    album_scan_dir(&s, ALBUM_ROOT, 0);
    log_line("after reading Album baseline entries=%u error=%d",
             (unsigned)s.count, s.error ? 1 : 0);
    if (s.error) {
        free(s.keys);
        snprintf(reply, reply_size, "ERR album unavailable; Capture not pressed");
        return false;
    }
    if (s.count)
        qsort(s.keys, s.count, sizeof *s.keys, album_key_compare);
    s.baseline = false;

    char input_reply[256];
    // A short press saves a screenshot; holding Capture saves the previous 30 seconds.
    bool pressed = press_button("CAPTURE", video ? 1500 : 100, input_reply, sizeof input_reply);
    Result detached = detach_pad();
    bool saved = false;
    if (pressed && R_SUCCEEDED(detached)) {
        u64 start = now_ms();
        u64 wait = video ? ALBUM_WAIT_MS * 3 : ALBUM_WAIT_MS;
        log_line("before waiting for new Album %s", kind);
        char *previous = calloc(1, ALBUM_PATH_SIZE);
        u64 previous_size = 0;
        unsigned stable = 0;
        while (previous) {
            s.found = false;
            s.error = false;
            album_scan_dir(&s, ALBUM_ROOT, 0);
            if (!s.error && s.found) {
                if (!strcmp(previous, s.path) && previous_size == s.size)
                    stable++;
                else
                    stable = 0;
                snprintf(previous, ALBUM_PATH_SIZE, "%s", s.path);
                previous_size = s.size;
                if (stable >= (video ? 3U : 1U)) {
                    u64 found_size = 0;
                    if (album_valid_file(s.path, video, &found_size) && found_size == s.size) {
                        if (album_copy_for_mtp) {
                            const char *dst = video ? VISIBLE_DIR "/video.mp4" :
                                                      VISIBLE_DIR "/screenshot.jpg";
                            log_line("before copying new Album %s bytes=%llu", kind,
                                     (unsigned long long)found_size);
                            saved = album_copy_file(s.path, dst, size) && *size == found_size;
                            log_line("after copying new Album %s saved=%d", kind, saved ? 1 : 0);
                            snprintf(album_transfer_path, sizeof album_transfer_path, "%s", dst);
                        } else {
                            *size = found_size;
                            saved = true;
                            snprintf(album_transfer_path, sizeof album_transfer_path, "%s", s.path);
                        }
                        if (saved)
                            break;
                    }
                }
            }
            if (now_ms() - start >= wait)
                break;
            sleep_ms(250);
        }
        free(previous);
        log_line("after waiting for new Album %s saved=%d", kind, saved ? 1 : 0);
    }

    free(s.keys);
    if (!pressed) {
        snprintf(reply, reply_size, "ERR album Capture: %.200s", input_reply);
        *size = 0;
        return false;
    }
    if (R_FAILED(detached)) {
        snprintf(reply, reply_size, "ERR album %s detach rc=0x%08x", kind, (unsigned)detached);
        *size = 0;
        return false;
    }
    if (!saved) {
        *size = 0;
        snprintf(reply, reply_size, "ERR album %s: no new readable %s in %s",
                 kind, video ? "MP4" : "JPEG", ALBUM_ROOT);
        return false;
    }
    screenshot_saved = true;
    screenshot_from_file = true;
    snprintf(reply, reply_size, "OK %s %llu", kind, (unsigned long long)*size);
    return true;
}

static bool capture_album(u64 *size, char *reply, size_t reply_size)
{
    return capture_album_media(false, size, reply, reply_size);
}

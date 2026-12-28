// SPDX-License-Identifier: MIT
// SD card file transfers over the plugin's direct USB connection.
#pragma once
#include <dirent.h>
#include <errno.h>

#define FT_PATH_SIZE 512
#define FT_CHUNK 65536
#define FT_UPLOAD_WINDOW (256 * 1024)

static unsigned char ft_buffer[FT_CHUNK];
static bool ft_payload;
static FILE *ft_upload;
static u64 ft_total, ft_received;
static size_t ft_chunk_used, ft_chunk_expected;
static bool ft_overwrite;
static unsigned char ft_upload_buffer[FT_UPLOAD_WINDOW] __attribute__((aligned(0x1000)));
static size_t ft_upload_used;
static size_t ft_upload_window = 4096;
static char ft_destination[FT_PATH_SIZE + 8];
static char ft_temporary[FT_PATH_SIZE + 32];
static char ft_upload_id[65];

static int ft_b64_value(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '-') return 62;
    if (c == '_') return 63;
    return -1;
}

static bool ft_decode(const char *encoded, char *relative, size_t capacity)
{
    if (!strcmp(encoded, "=")) {
        relative[0] = 0;
        return true;
    }
    size_t len = strlen(encoded), out = 0;
    unsigned bits = 0, value = 0;
    for (size_t i = 0; i < len; i++) {
        int v = ft_b64_value((unsigned char)encoded[i]);
        if (v < 0) return false;
        value = (value << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            unsigned char c = (unsigned char)(value >> bits);
            if (!c || out + 1 >= capacity) return false;
            relative[out++] = (char)c;
        }
    }
    if (bits >= 6 || (bits && (value & ((1u << bits) - 1)))) return false;
    relative[out] = 0;
    return true;
}

static bool ft_path(const char *encoded, char *relative, char *full)
{
    if (!ft_decode(encoded, relative, FT_PATH_SIZE)) return false;
    if (relative[0] == '/') return false;
    size_t len = strlen(relative);
    if (len && relative[len - 1] == '/') return false;

    const char *p = relative;
    while (*p) {
        const char *end = strchr(p, '/');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (!n || n > 255) return false;
        if ((n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.'))
            return false;
        if (p[n - 1] == '.' || p[n - 1] == ' ') return false;
        for (size_t i = 0; i < n; i++) {
            unsigned char c = (unsigned char)p[i];
            if (c < 32 || c == 127 || strchr("\\:*?\"<>|", c)) return false;
        }
        if (!end) break;
        p = end + 1;
    }
    snprintf(full, FT_PATH_SIZE + 8, "sdmc:/%s", relative);
    return true;
}

static bool ft_contains(const char *text, const char *needle)
{
    size_t n = strlen(needle);
    for (; *text; text++)
        if (!strncasecmp(text, needle, n)) return true;
    return false;
}

static bool ft_prefix(const char *path, const char *prefix)
{
    size_t n = strlen(prefix);
    return !strncasecmp(path, prefix, n) && (path[n] == 0 || path[n] == '/');
}

static bool ft_protected(const char *relative)
{
    return !relative[0] ||
           ft_prefix(relative, "kaihen") ||
           ft_prefix(relative, "Nintendo") ||
           ft_prefix(relative, "switch/nx2-autodev/command.txt") ||
           ft_prefix(relative, "switch/nx2-autodev/response.txt") ||
           ft_contains(relative, "Flipendo-HP2-Switch2.nro") ||
           ft_contains(relative, "witcher") ||
           ft_contains(relative, ".nx2-upload-");
}

static bool ft_number(const char *s, u64 *out)
{
    if (!*s) return false;
    u64 n = 0;
    for (; *s; s++) {
        if (*s < '0' || *s > '9') return false;
        unsigned d = (unsigned)(*s - '0');
        if (n > (UINT64_MAX - d) / 10) return false;
        n = n * 10 + d;
    }
    *out = n;
    return true;
}

static bool ft_flush_upload(void)
{
    if (!ft_upload_used)
        return true;
    size_t n = ft_upload_used;
    ft_upload_used = 0;
    return fwrite(ft_upload_buffer, 1, n, ft_upload) == n;
}

static void ft_abort(void)
{
    ft_upload_used = 0;
    if (ft_upload) {
        fclose(ft_upload);
        ft_upload = NULL;
        remove(ft_temporary);
        log_line("file upload aborted; temporary file removed");
    }
    ft_chunk_used = 0;
    ft_chunk_expected = 0;
}

static bool ft_commit(void)
{
    struct stat st;
    bool exists = stat(ft_destination, &st) == 0;
    if (!exists)
        return rename(ft_temporary, ft_destination) == 0;
    if (!ft_overwrite || !S_ISREG(st.st_mode))
        return false;

    // Horizon does not replace an existing file when renaming.
    char backup[sizeof ft_temporary];
    snprintf(backup, sizeof backup, "%s", ft_temporary);
    size_t n = strlen(backup);
    backup[n - 1] = 'b';
    if (stat(backup, &st) == 0) return false;
    if (rename(ft_destination, backup) != 0) return false;
    if (rename(ft_temporary, ft_destination) != 0) {
        if (rename(backup, ft_destination) != 0)
            log_line("file upload: original file retained at %s", backup);
        return false;
    }
    remove(backup);
    return true;
}

static bool ft_is_command(const char *command)
{
    return !strncmp(command, "fs-", 3);
}

static u64 ft_execute(char *line, char *reply, size_t reply_size)
{
    char *args[5];
    int argc = 0;
    char *save = NULL;
    for (char *p = strtok_r(line, " \t\r\n", &save); p; p = strtok_r(NULL, " \t\r\n", &save)) {
        if (argc == 5) {
            snprintf(reply, reply_size, "ERR too many arguments");
            return 0;
        }
        args[argc++] = p;
    }
    if (!argc) return 0;
    if (!sd_mounted) {
        snprintf(reply, reply_size, "ERR SD card unavailable");
        return 0;
    }

    char relative[FT_PATH_SIZE], full[FT_PATH_SIZE + 8];
    if (!ft_path(args[argc - 1], relative, full)) {
        snprintf(reply, reply_size, "ERR invalid SD card path");
        return 0;
    }

    struct stat st;
    if (!strcmp(args[0], "fs-list") && argc == 3) {
        u64 start = 0;
        if (!ft_number(args[1], &start)) {
            snprintf(reply, reply_size, "ERR invalid directory offset");
            return 0;
        }
        DIR *d = opendir(full);
        if (!d) {
            snprintf(reply, reply_size, "ERR could not open directory");
            return 0;
        }
        size_t used = 0;
        u64 index = 0;
        bool more = false;
        struct dirent *e;
        errno = 0;
        while ((e = readdir(d)) != NULL) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            if (index < start) {
                index++;
                continue;
            }
            char child[FT_PATH_SIZE + 8 + 256];
            int cn = snprintf(child, sizeof child, "%s%s%s", full,
                              relative[0] ? "/" : "", e->d_name);
            struct stat cs;
            bool known = cn > 0 && (size_t)cn < sizeof child && stat(child, &cs) == 0;
            char entry[400];
            int n = snprintf(entry, sizeof entry, "%c\t%llu\t%s\n",
                             known && S_ISDIR(cs.st_mode) ? 'd' : 'f',
                             (unsigned long long)(known && S_ISREG(cs.st_mode) ? cs.st_size : 0),
                             e->d_name);
            if (n < 0 || (size_t)n >= sizeof entry) {
                closedir(d);
                snprintf(reply, reply_size, "ERR directory entry is too long");
                return 0;
            }
            if (used + (size_t)n > sizeof ft_buffer) {
                more = true;
                break;
            }
            memcpy(ft_buffer + used, entry, (size_t)n);
            used += (size_t)n;
            index++;
            errno = 0;
        }
        int error = more ? 0 : errno;
        closedir(d);
        if (error) {
            snprintf(reply, reply_size, "ERR could not read directory");
            return 0;
        }
        ft_payload = used > 0;
        snprintf(reply, reply_size, "OK data %zu %llu %d", used,
                 (unsigned long long)index, more ? 1 : 0);
        return used;
    }

    if (!strcmp(args[0], "fs-read") && argc == 4) {
        u64 offset = 0, length = 0;
        if (!ft_number(args[1], &offset) || !ft_number(args[2], &length) ||
            !length || length > FT_CHUNK) {
            snprintf(reply, reply_size, "ERR invalid read range");
            return 0;
        }
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
            snprintf(reply, reply_size, "ERR file not found");
            return 0;
        }
        u64 total = (u64)st.st_size;
        if (offset > total) {
            snprintf(reply, reply_size, "ERR read offset exceeds file size");
            return 0;
        }
        size_t n = total - offset < length ? (size_t)(total - offset) : (size_t)length;
        if (n) {
            FILE *f = fopen(full, "rb");
            if (!f) {
                snprintf(reply, reply_size, "ERR could not open file");
                return 0;
            }
            bool ok = fseeko(f, (off_t)offset, SEEK_SET) == 0 &&
                      fread(ft_buffer, 1, n, f) == n;
            fclose(f);
            if (!ok) {
                snprintf(reply, reply_size, "ERR could not read file");
                return 0;
            }
        }
        ft_payload = n > 0;
        snprintf(reply, reply_size, "OK data %zu %llu", n, (unsigned long long)total);
        return n;
    }

    if (!strcmp(args[0], "fs-mkdir") && argc == 2) {
        if (ft_protected(relative))
            snprintf(reply, reply_size, "ERR protected SD card path");
        else if (mkdir(full, 0777) != 0)
            snprintf(reply, reply_size, "ERR could not create directory");
        else
            snprintf(reply, reply_size, "OK directory created");
        return 0;
    }

    bool fast_upload = !strcmp(args[0], "fs-upload-fast");
    if ((!strcmp(args[0], "fs-upload") || fast_upload) && argc == 4) {
        u64 total = 0;
        if (!ft_number(args[1], &total) ||
            (strcmp(args[2], "0") && strcmp(args[2], "1"))) {
            snprintf(reply, reply_size, "ERR invalid upload arguments");
            return 0;
        }
        if (ft_protected(relative)) {
            snprintf(reply, reply_size, "ERR protected SD card path");
            return 0;
        }
        ft_overwrite = !strcmp(args[2], "1");
        if (stat(full, &st) == 0) {
            if (!S_ISREG(st.st_mode)) {
                snprintf(reply, reply_size, "ERR destination is not a regular file");
                return 0;
            }
            if (!ft_overwrite) {
                snprintf(reply, reply_size, "ERR destination exists; use --overwrite to replace it");
                return 0;
            }
        }
        const char *slash = strrchr(full, '/');
        size_t parent = (size_t)(slash - full) + 1;
        memcpy(ft_temporary, full, parent);
        snprintf(ft_temporary + parent, sizeof ft_temporary - parent,
                 ".nx2-upload-%llu.t", (unsigned long long)armGetSystemTick());
        ft_upload = fopen(ft_temporary, "wbx");
        if (!ft_upload) {
            snprintf(reply, reply_size, "ERR could not create upload file");
            return 0;
        }
        // Write complete buffers directly to the filesystem.
        setvbuf(ft_upload, NULL, _IONBF, 0);
        snprintf(ft_destination, sizeof ft_destination, "%s", full);
        ft_total = total;
        ft_received = 0;
        ft_chunk_used = 0;
        ft_upload_used = 0;
        ft_upload_window = fast_upload ? FT_UPLOAD_WINDOW : 4096;
        ft_chunk_expected = total < ft_upload_window ? (size_t)total : ft_upload_window;
        if (fast_upload)
            snprintf(reply, reply_size, "OK upload-ready %u", (unsigned)FT_UPLOAD_WINDOW);
        else
            snprintf(reply, reply_size, "OK upload-ready");
        return 0;
    }

    snprintf(reply, reply_size, "ERR unknown file command or arguments");
    return 0;
}

// Finish an upload after all bytes have been received.
static bool ft_finish(char *reply, size_t reply_size)
{
    bool ok = ft_flush_upload();
    if (ok && fflush(ft_upload) != 0) ok = false;
    if (ok && fsync(fileno(ft_upload)) != 0) ok = false;
    if (fclose(ft_upload) != 0) ok = false;
    ft_upload = NULL;
    if (ok) ok = ft_commit();
    if (!ok) {
        remove(ft_temporary);
        snprintf(reply, reply_size, "ERR could not save uploaded file");
        return false;
    }
    snprintf(reply, reply_size, "OK uploaded %llu", (unsigned long long)ft_total);
    return true;
}

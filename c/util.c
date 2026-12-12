#define _GNU_SOURCE
#include "shader_rewarm.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef FS_IOC_GETFLAGS
#define FS_IOC_GETFLAGS _IOR('f', 1, long)
#endif
#ifndef FS_IOC_SETFLAGS
#define FS_IOC_SETFLAGS _IOW('f', 2, long)
#endif
#ifndef FS_NOCOW_FL
#define FS_NOCOW_FL 0x00800000
#endif

bool sr_read_file(const char *path, char *buf, size_t cap) {
    if (!path || !buf || cap == 0)
        return false;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return false;
    size_t off = 0;
    while (off + 1 < cap) {
        ssize_t n = read(fd, buf + off, cap - 1 - off);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            return false;
        }
        if (n == 0)
            break;
        off += (size_t)n;
    }
    close(fd);
    buf[off] = '\0';
    return true;
}

bool sr_write_file_atomic(const char *path, const char *data, size_t len) {
    if (!path || !data)
        return false;
    char tmp[SR_MAX_PATH];
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%d", path, (int)getpid());
    if (n < 0 || (size_t)n >= sizeof(tmp))
        return false;

    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0)
        return false;

    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, data + off, len - off);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            close(fd);
            unlink(tmp);
            return false;
        }
        off += (size_t)w;
    }
    if (close(fd) != 0) {
        unlink(tmp);
        return false;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return false;
    }
    return true;
}

void sr_trim(char *s) {
    if (!s)
        return;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1]))
        s[--len] = '\0';
    char *p = s;
    while (*p && isspace((unsigned char)*p))
        p++;
    if (p != s)
        memmove(s, p, strlen(p) + 1);
}

void sr_expand_home(const char *in, char *out, size_t cap) {
    if (!in || !out || cap == 0)
        return;
    if (in[0] == '~' && (in[1] == '/' || in[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home && home[0]) {
            snprintf(out, cap, "%s%s", home, in + 1);
            return;
        }
    }
    snprintf(out, cap, "%s", in);
}

bool sr_read_u64(const char *path, uint64_t *out) {
    char buf[64];
    if (!sr_read_file(path, buf, sizeof(buf)))
        return false;
    sr_trim(buf);
    if (!buf[0] || !isdigit((unsigned char)buf[0]))
        return false;
    char *end = NULL;
    errno = 0;
    unsigned long long v = strtoull(buf, &end, 10);
    if (errno != 0 || end == buf)
        return false;
    *out = (uint64_t)v;
    return true;
}

bool sr_read_hex_u32(const char *path, uint32_t *out) {
    char buf[64];
    if (!sr_read_file(path, buf, sizeof(buf)))
        return false;
    sr_trim(buf);
    if (!buf[0])
        return false;
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(buf, &end, 0);
    if (errno != 0 || end == buf)
        return false;
    *out = (uint32_t)v;
    return true;
}

bool sr_mkdir_p(const char *path) {
    if (!path || !path[0])
        return false;
    char tmp[SR_MAX_PATH];
    size_t len = strlen(path);
    if (len >= sizeof(tmp))
        return false;
    memcpy(tmp, path, len + 1);

    while (len > 1 && tmp[len - 1] == '/')
        tmp[--len] = '\0';

    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
                return false;
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST)
        return false;
    return true;
}

void sr_set_nocow(const char *path) {
    if (!path || !path[0])
        return;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return;
    long flags = 0;
    if (ioctl(fd, FS_IOC_GETFLAGS, &flags) == 0) {
        if (!(flags & FS_NOCOW_FL)) {
            flags |= FS_NOCOW_FL;
            (void)ioctl(fd, FS_IOC_SETFLAGS, &flags);
        }
    }
    close(fd);
}

bool sr_validate_id(const char *id) {
    if (!id || !id[0])
        return false;
    size_t len = strlen(id);
    if (len >= SR_MAX_ID - 8)
        return false;
    if (id[0] == '.' || id[0] == '-')
        return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)id[i];
        if (!isalnum(c) && c != '_' && c != '-' && c != '.')
            return false;
        if (c == '.' && id[i + 1] == '.')
            return false;
    }
    return true;
}

void sr_sanitize_app_name(const char *id, char *out, size_t cap) {
    if (!id || !out || cap < 4)
        return;
    size_t pos = 0;
    out[pos++] = 's';
    out[pos++] = 'r';
    out[pos++] = '_';
    for (size_t i = 0; id[i] && pos + 1 < cap; i++) {
        unsigned char c = (unsigned char)id[i];
        out[pos++] = (isalnum(c) || c == '_' || c == '-') ? (char)c : '_';
    }
    out[pos] = '\0';
}

void sr_json_str(FILE *f, const char *s) {
    fputc('"', f);
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
                case '"':  fputs("\\\"", f); break;
                case '\\': fputs("\\\\", f); break;
                case '\b': fputs("\\b", f); break;
                case '\f': fputs("\\f", f); break;
                case '\n': fputs("\\n", f); break;
                case '\r': fputs("\\r", f); break;
                case '\t': fputs("\\t", f); break;
                default:
                    if (*p < 0x20)
                        fprintf(f, "\\u%04x", *p);
                    else
                        fputc(*p, f);
            }
        }
    }
    fputc('"', f);
}

static const char *find_json_key_value(const char *json, const char *key) {
    if (!json || !key || !key[0])
        return NULL;
    char pat[160];
    int n = snprintf(pat, sizeof(pat), "\"%s\"", key);
    if (n <= 0 || (size_t)n >= sizeof(pat))
        return NULL;

    const char *p = json;
    while ((p = strstr(p, pat)) != NULL) {
        const char *q = p + n;
        while (*q && isspace((unsigned char)*q))
            q++;
        if (*q == ':') {
            q++;
            while (*q && isspace((unsigned char)*q))
                q++;
            return q;
        }
        p += n;
    }
    return NULL;
}

bool sr_json_get_str(const char *json, const char *key, char *out, size_t cap) {
    if (!out || cap == 0)
        return false;
    out[0] = '\0';
    const char *v = find_json_key_value(json, key);
    if (!v || *v != '"')
        return false;
    v++;
    size_t pos = 0;
    while (*v && *v != '"') {
        if (*v == '\\' && v[1]) {
            v++;
            char c = *v;
            switch (*v) {
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                case '"': c = '"';  break;
                case '\\': c = '\\'; break;
                case '/': c = '/';  break;
                default: break;
            }
            if (pos + 1 < cap)
                out[pos++] = c;
            v++;
        } else {
            if (pos + 1 < cap)
                out[pos++] = *v;
            v++;
        }
    }
    out[pos] = '\0';
    return (*v == '"');
}

bool sr_json_get_u64(const char *json, const char *key, uint64_t *out) {
    if (!out)
        return false;
    const char *v = find_json_key_value(json, key);
    if (!v || !isdigit((unsigned char)*v))
        return false;
    char *end = NULL;
    errno = 0;
    unsigned long long num = strtoull(v, &end, 10);
    if (errno != 0 || end == v)
        return false;
    *out = (uint64_t)num;
    return true;
}

bool sr_data_root(char *out, size_t cap) {
    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && xdg[0] == '/') {
        int n = snprintf(out, cap, "%s/shader-rewarm", xdg);
        return n > 0 && (size_t)n < cap;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0])
        return false;
    int n = snprintf(out, cap, "%s/.local/share/shader-rewarm", home);
    return n > 0 && (size_t)n < cap;
}

bool sr_cache_root(char *out, size_t cap) {
    const char *xdg = getenv("XDG_CACHE_HOME");
    if (xdg && xdg[0] == '/') {
        int n = snprintf(out, cap, "%s/shader-rewarm", xdg);
        return n > 0 && (size_t)n < cap;
    }
    const char *home = getenv("HOME");
    if (!home || !home[0])
        return false;
    int n = snprintf(out, cap, "%s/.cache/shader-rewarm", home);
    return n > 0 && (size_t)n < cap;
}

static uint64_t dir_size_rec(const char *dir, int depth) {
    if (!dir || depth > 8)
        return 0;
    DIR *d = opendir(dir);
    if (!d)
        return 0;
    uint64_t total = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        char sub[SR_MAX_PATH];
        int n = snprintf(sub, sizeof(sub), "%s/%s", dir, de->d_name);
        if (n < 0 || (size_t)n >= sizeof(sub))
            continue;
        struct stat st;
        if (lstat(sub, &st) != 0)
            continue;
        if (S_ISREG(st.st_mode))
            total += (uint64_t)st.st_size;
        else if (S_ISDIR(st.st_mode))
            total += dir_size_rec(sub, depth + 1);
    }
    closedir(d);
    return total;
}

uint64_t sr_dir_size_bytes(const char *dir) {
    return dir_size_rec(dir, 0);
}

static uint64_t dir_newest_mtime_rec(const char *dir, int depth) {
    if (!dir || depth > 8)
        return 0;
    struct stat dst;
    uint64_t best = 0;
    if (lstat(dir, &dst) == 0 && dst.st_mtime > 0)
        best = (uint64_t)dst.st_mtime;

    DIR *d = opendir(dir);
    if (!d)
        return best;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        char sub[SR_MAX_PATH];
        int n = snprintf(sub, sizeof(sub), "%s/%s", dir, de->d_name);
        if (n < 0 || (size_t)n >= sizeof(sub))
            continue;
        struct stat st;
        if (lstat(sub, &st) != 0)
            continue;
        uint64_t mt = st.st_mtime > 0 ? (uint64_t)st.st_mtime : 0;
        if (S_ISDIR(st.st_mode)) {
            uint64_t sub_mt = dir_newest_mtime_rec(sub, depth + 1);
            if (sub_mt > mt)
                mt = sub_mt;
        }
        if (mt > best)
            best = mt;
    }
    closedir(d);
    return best;
}

uint64_t sr_dir_newest_mtime(const char *dir) {
    return dir_newest_mtime_rec(dir, 0);
}

static bool rm_rf_rec(const char *path, int depth) {
    if (!path || !path[0] || strcmp(path, "/") == 0 || depth > 12)
        return false;
    struct stat st;
    if (lstat(path, &st) != 0)
        return errno == ENOENT;
    if (!S_ISDIR(st.st_mode))
        return unlink(path) == 0;

    DIR *d = opendir(path);
    if (!d)
        return false;
    bool ok = true;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        char sub[SR_MAX_PATH];
        int n = snprintf(sub, sizeof(sub), "%s/%s", path, de->d_name);
        if (n < 0 || (size_t)n >= sizeof(sub)) {
            ok = false;
            continue;
        }
        if (!rm_rf_rec(sub, depth + 1))
            ok = false;
    }
    closedir(d);
    if (rmdir(path) != 0)
        ok = false;
    return ok;
}

bool sr_rm_rf(const char *path) {
    return rm_rf_rec(path, 0);
}

uint64_t sr_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

int sr_nproc(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1)
        return 4;
    if (n > 64)
        return 64;
    return (int)n;
}

bool sr_is_hex32(const char *s) {
    if (!s)
        return false;
    size_t len = strlen(s);
    if (len != 32)
        return false;
    for (size_t i = 0; i < 32; i++) {
        if (!isxdigit((unsigned char)s[i]))
            return false;
    }
    return true;
}

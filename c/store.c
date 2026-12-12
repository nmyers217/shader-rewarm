#define _GNU_SOURCE
#include "shader_rewarm.h"

#include <ctype.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool sr_game_data_dir(const char *id, char *out, size_t cap) {
    if (!sr_validate_id(id))
        return false;
    char root[SR_MAX_PATH];
    if (!sr_data_root(root, sizeof(root)))
        return false;
    int n = snprintf(out, cap, "%s/%s", root, id);
    return n > 0 && (size_t)n < cap;
}

bool sr_game_foz_dir(const char *id, char *out, size_t cap) {
    char dir[SR_MAX_PATH];
    if (!sr_game_data_dir(id, dir, sizeof(dir)))
        return false;
    int n = snprintf(out, cap, "%s/foz", dir);
    return n > 0 && (size_t)n < cap;
}

bool sr_game_default_cache_dir(const char *id, char *out, size_t cap) {
    if (!sr_validate_id(id))
        return false;
    char root[SR_MAX_PATH];
    if (!sr_cache_root(root, sizeof(root)))
        return false;
    int n = snprintf(out, cap, "%s/%s", root, id);
    return n > 0 && (size_t)n < cap;
}

bool sr_load_state(const char *id, sr_game_state_t *st) {
    memset(st, 0, sizeof(*st));
    snprintf(st->id, sizeof(st->id), "%s", id);

    char dir[SR_MAX_PATH], path[SR_MAX_PATH];
    if (!sr_game_data_dir(id, dir, sizeof(dir)))
        return false;
    snprintf(path, sizeof(path), "%s/state.json", dir);

    char buf[8192];
    if (!sr_read_file(path, buf, sizeof(buf))) {
        sr_game_default_cache_dir(id, st->cache_dir, sizeof(st->cache_dir));
        return false;
    }

    sr_json_get_str(buf, "name", st->name, sizeof(st->name));
    sr_json_get_str(buf, "cache_dir", st->cache_dir, sizeof(st->cache_dir));
    sr_json_get_str(buf, "driver_version", st->driver_version, sizeof(st->driver_version));
    sr_json_get_str(buf, "active_cache_hash", st->active_cache_hash, sizeof(st->active_cache_hash));
    sr_json_get_u64(buf, "last_rewarm_ts", &st->last_rewarm_ts);
    sr_json_get_u64(buf, "last_run_ts", &st->last_run_ts);
    sr_json_get_u64(buf, "pipelines_graphics", &st->pipelines_graphics);
    sr_json_get_u64(buf, "pipelines_compute", &st->pipelines_compute);
    sr_json_get_u64(buf, "pipelines_raytracing", &st->pipelines_raytracing);
    sr_json_get_u64(buf, "rewarm_ms", &st->rewarm_ms);

    if (!st->cache_dir[0])
        sr_game_default_cache_dir(id, st->cache_dir, sizeof(st->cache_dir));
    return true;
}

bool sr_save_state(const sr_game_state_t *st) {
    if (!st || !sr_validate_id(st->id))
        return false;
    char dir[SR_MAX_PATH], path[SR_MAX_PATH];
    if (!sr_game_data_dir(st->id, dir, sizeof(dir)))
        return false;
    if (!sr_mkdir_p(dir))
        return false;
    snprintf(path, sizeof(path), "%s/state.json", dir);

    char *buf = NULL;
    size_t sz = 0;
    FILE *mem = open_memstream(&buf, &sz);
    if (!mem)
        return false;

    fputs("{\n", mem);
    fputs("  \"id\": ", mem); sr_json_str(mem, st->id); fputs(",\n", mem);
    fputs("  \"name\": ", mem); sr_json_str(mem, st->name); fputs(",\n", mem);
    fputs("  \"cache_dir\": ", mem); sr_json_str(mem, st->cache_dir); fputs(",\n", mem);
    fputs("  \"driver_version\": ", mem); sr_json_str(mem, st->driver_version); fputs(",\n", mem);
    fputs("  \"active_cache_hash\": ", mem); sr_json_str(mem, st->active_cache_hash); fputs(",\n", mem);
    fprintf(mem, "  \"last_rewarm_ts\": %llu,\n", (unsigned long long)st->last_rewarm_ts);
    fprintf(mem, "  \"last_run_ts\": %llu,\n", (unsigned long long)st->last_run_ts);
    fprintf(mem, "  \"pipelines_graphics\": %llu,\n", (unsigned long long)st->pipelines_graphics);
    fprintf(mem, "  \"pipelines_compute\": %llu,\n", (unsigned long long)st->pipelines_compute);
    fprintf(mem, "  \"pipelines_raytracing\": %llu,\n", (unsigned long long)st->pipelines_raytracing);
    fprintf(mem, "  \"rewarm_ms\": %llu\n", (unsigned long long)st->rewarm_ms);
    fputs("}\n", mem);
    fclose(mem);

    bool ok = buf && sr_write_file_atomic(path, buf, sz);
    free(buf);
    return ok;
}

static int cmp_id_asc(const void *a, const void *b) {
    return strcmp((const char *)a, (const char *)b);
}

size_t sr_list_game_ids(char ids[][SR_MAX_ID], size_t max_ids) {
    char root[SR_MAX_PATH];
    if (!sr_data_root(root, sizeof(root)))
        return 0;
    DIR *d = opendir(root);
    if (!d)
        return 0;

    size_t count = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && count < max_ids) {
        if (!sr_validate_id(de->d_name))
            continue;
        char sub[SR_MAX_PATH];
        snprintf(sub, sizeof(sub), "%s/%s", root, de->d_name);
        struct stat st;
        if (stat(sub, &st) != 0 || !S_ISDIR(st.st_mode))
            continue;
        snprintf(ids[count++], SR_MAX_ID, "%s", de->d_name);
    }
    closedir(d);

    if (count > 1)
        qsort(ids, count, SR_MAX_ID, cmp_id_asc);
    return count;
}

static void collect_foz_rec(const char *dir, int depth,
                            char paths[][SR_MAX_PATH], size_t max_paths, size_t *count,
                            uint64_t *total_bytes, uint64_t *newest_mtime) {
    if (!dir || depth > 4)
        return;
    DIR *d = opendir(dir);
    if (!d)
        return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        if (strcmp(de->d_name, "blacklist.foz") == 0)
            continue;
        if (strncmp(de->d_name, ".blacklist", 10) == 0)
            continue;

        char sub[SR_MAX_PATH];
        int n = snprintf(sub, sizeof(sub), "%s/%s", dir, de->d_name);
        if (n < 0 || (size_t)n >= sizeof(sub))
            continue;

        struct stat st;
        if (lstat(sub, &st) != 0)
            continue;

        if (S_ISDIR(st.st_mode)) {
            collect_foz_rec(sub, depth + 1, paths, max_paths, count, total_bytes, newest_mtime);
        } else if (S_ISREG(st.st_mode)) {
            size_t len = strlen(de->d_name);
            if (len > 4 && strcmp(de->d_name + len - 4, ".foz") == 0 && st.st_size > 16) {
                if (paths && *count < max_paths)
                    snprintf(paths[*count], SR_MAX_PATH, "%s", sub);
                (*count)++;
                if (total_bytes)
                    *total_bytes += (uint64_t)st.st_size;
                if (newest_mtime && st.st_mtime > 0 && (uint64_t)st.st_mtime > *newest_mtime)
                    *newest_mtime = (uint64_t)st.st_mtime;
            }
        }
    }
    closedir(d);
}

static int cmp_path_asc(const void *a, const void *b) {
    return strcmp((const char *)a, (const char *)b);
}

size_t sr_collect_foz_files(const char *game_dir, char paths[][SR_MAX_PATH], size_t max_paths,
                            uint64_t *total_bytes, uint64_t *newest_mtime) {
    size_t count = 0;
    if (total_bytes)
        *total_bytes = 0;
    if (newest_mtime)
        *newest_mtime = 0;
    if (!game_dir || !game_dir[0])
        return 0;

    collect_foz_rec(game_dir, 0, paths, max_paths, &count, total_bytes, newest_mtime);
    size_t stored = count < max_paths ? count : max_paths;
    if (paths && stored > 1)
        qsort(paths, stored, SR_MAX_PATH, cmp_path_asc);
    return count;
}

/* Extract the 16-hex Fossilize device/feature hash from a basename like
 * "pipelines.e2f8b5e0c75d0b81.1.foz" or "pipelines.e2f8b5e0c75d0b81.foz". */
static bool extract_foz_hash(const char *path, char hash_out[17]) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t len = strlen(base);
    if (len < 22 || strcmp(base + len - 4, ".foz") != 0)
        return false;

    const char *p = base;
    while ((p = strchr(p, '.')) != NULL) {
        p++;
        const char *dot = strchr(p, '.');
        if (!dot)
            break;
        if ((size_t)(dot - p) == 16) {
            bool hex = true;
            for (size_t i = 0; i < 16; i++) {
                if (!isxdigit((unsigned char)p[i])) {
                    hex = false;
                    break;
                }
            }
            if (hex) {
                /* Remainder must be ".foz" or ".<digits>.foz" */
                const char *after = dot + 1;
                bool ok = (strcmp(after, "foz") == 0);
                if (!ok) {
                    const char *q = after;
                    while (*q && isdigit((unsigned char)*q))
                        q++;
                    if (q > after && strcmp(q, ".foz") == 0)
                        ok = true;
                }
                if (ok) {
                    for (size_t i = 0; i < 16; i++)
                        hash_out[i] = (char)tolower((unsigned char)p[i]);
                    hash_out[16] = '\0';
                    return true;
                }
            }
        }
    }
    return false;
}

typedef struct {
    char     hash[17];
    size_t   files;
    uint64_t bytes;
    uint64_t newest_mtime;
} foz_group_t;

static void analyze_foz_groups(const char *game_dir,
                               size_t *groups_out, size_t *stale_files_out,
                               uint64_t *stale_bytes_out, char active_hash_out[24]) {
    if (groups_out)      *groups_out = 0;
    if (stale_files_out) *stale_files_out = 0;
    if (stale_bytes_out) *stale_bytes_out = 0;
    if (active_hash_out) active_hash_out[0] = '\0';

    char paths[SR_MAX_FOZ][SR_MAX_PATH];
    size_t count = sr_collect_foz_files(game_dir, paths, SR_MAX_FOZ, NULL, NULL);
    if (count > SR_MAX_FOZ)
        count = SR_MAX_FOZ;

    foz_group_t groups[32];
    size_t ngroups = 0;

    for (size_t i = 0; i < count; i++) {
        char h[17];
        if (!extract_foz_hash(paths[i], h))
            continue;
        struct stat st;
        if (lstat(paths[i], &st) != 0 || !S_ISREG(st.st_mode))
            continue;

        size_t idx = ngroups;
        for (size_t j = 0; j < ngroups; j++) {
            if (strcmp(groups[j].hash, h) == 0) {
                idx = j;
                break;
            }
        }
        if (idx == ngroups) {
            if (ngroups >= 32)
                continue;
            memset(&groups[idx], 0, sizeof(groups[idx]));
            memcpy(groups[idx].hash, h, 17);
            ngroups++;
        }
        groups[idx].files++;
        if (st.st_size > 0)
            groups[idx].bytes += (uint64_t)st.st_size;
        if (st.st_mtime > 0 && (uint64_t)st.st_mtime > groups[idx].newest_mtime)
            groups[idx].newest_mtime = (uint64_t)st.st_mtime;
    }

    if (ngroups == 0)
        return;

    size_t best = 0;
    for (size_t i = 1; i < ngroups; i++) {
        if (groups[i].newest_mtime > groups[best].newest_mtime ||
            (groups[i].newest_mtime == groups[best].newest_mtime &&
             groups[i].bytes > groups[best].bytes)) {
            best = i;
        }
    }

    if (groups_out)
        *groups_out = ngroups;
    if (active_hash_out)
        snprintf(active_hash_out, 24, "%s", groups[best].hash);

    size_t sf = 0;
    uint64_t sb = 0;
    for (size_t i = 0; i < ngroups; i++) {
        if (i == best)
            continue;
        sf += groups[i].files;
        sb += groups[i].bytes;
    }
    if (stale_files_out) *stale_files_out = sf;
    if (stale_bytes_out) *stale_bytes_out = sb;
}

typedef struct {
    char     hash[64];
    char     full_path[SR_MAX_PATH];
    uint64_t bytes;
    uint64_t newest_mtime;
} glcache_hash_t;

static size_t scan_glcache_hashes(const char *cache_dir, glcache_hash_t out[], size_t max_out) {
    if (!cache_dir || !cache_dir[0])
        return 0;
    char gl_dir[SR_MAX_PATH];
    snprintf(gl_dir, sizeof(gl_dir), "%s/GLCache", cache_dir);

    DIR *d = opendir(gl_dir);
    if (!d)
        return 0;

    size_t n = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && n < max_out) {
        if (!sr_is_hex32(de->d_name))
            continue;
        char sub[SR_MAX_PATH];
        snprintf(sub, sizeof(sub), "%s/%s", gl_dir, de->d_name);
        struct stat st;
        if (lstat(sub, &st) != 0 || !S_ISDIR(st.st_mode))
            continue;
        snprintf(out[n].hash, sizeof(out[n].hash), "%s", de->d_name);
        snprintf(out[n].full_path, sizeof(out[n].full_path), "%s", sub);
        out[n].bytes = sr_dir_size_bytes(sub);
        out[n].newest_mtime = sr_dir_newest_mtime(sub);
        n++;
    }
    closedir(d);
    return n;
}

static int pick_active_hash_idx(const glcache_hash_t hashes[], size_t count,
                                const sr_game_state_t *state, const sr_gpu_t *gpu) {
    if (count == 0)
        return -1;

    /* 1. Exact confirmed match from state.json on current live driver */
    if (state && state->active_cache_hash[0] &&
        gpu && gpu->driver_version[0] &&
        strcmp(state->driver_version, gpu->driver_version) == 0) {
        for (size_t i = 0; i < count; i++) {
            if (strcmp(hashes[i].hash, state->active_cache_hash) == 0)
                return (int)i;
        }
    }

    /* 2. Otherwise pick the newest-touched driver hash dir */
    int best = 0;
    for (size_t i = 1; i < count; i++) {
        if (hashes[i].newest_mtime > hashes[best].newest_mtime)
            best = (int)i;
    }
    return best;
}

static bool check_prewarm_in_hash_dir(const char *hash_dir, const char *app_name, uint64_t *bytes_out) {
    if (bytes_out)
        *bytes_out = 0;
    DIR *d = opendir(hash_dir);
    if (!d)
        return false;

    bool found = false;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.')
            continue;
        char gpu_dir[SR_MAX_PATH];
        snprintf(gpu_dir, sizeof(gpu_dir), "%s/%s", hash_dir, de->d_name);
        struct stat gst;
        if (lstat(gpu_dir, &gst) != 0 || !S_ISDIR(gst.st_mode))
            continue;

        char bin_p[SR_MAX_PATH], toc_p[SR_MAX_PATH];
        snprintf(bin_p, sizeof(bin_p), "%s/%s.bin", gpu_dir, app_name);
        snprintf(toc_p, sizeof(toc_p), "%s/%s.toc", gpu_dir, app_name);
        struct stat bst, tst;
        if (stat(bin_p, &bst) == 0 && stat(toc_p, &tst) == 0 &&
            S_ISREG(bst.st_mode) && S_ISREG(tst.st_mode) && bst.st_size > 32) {
            found = true;
            if (bytes_out)
                *bytes_out = (uint64_t)bst.st_size + (uint64_t)tst.st_size;
            break;
        }
    }
    closedir(d);
    return found;
}

void sr_inspect_nvidia_cache(const char *cache_dir, const char *id,
                             const sr_game_state_t *state, const sr_gpu_t *gpu,
                             sr_game_status_t *out) {
    glcache_hash_t hashes[SR_MAX_HASH_DIRS];
    size_t count = scan_glcache_hashes(cache_dir, hashes, SR_MAX_HASH_DIRS);
    if (count == 0)
        return;

    int active = pick_active_hash_idx(hashes, count, state, gpu);
    if (active < 0)
        return;

    snprintf(out->active_driver_hash, sizeof(out->active_driver_hash), "%s", hashes[active].hash);
    out->active_cache_bytes = hashes[active].bytes;

    char app_name[SR_MAX_ID];
    sr_sanitize_app_name(id, app_name, sizeof(app_name));
    out->prewarm_present = check_prewarm_in_hash_dir(hashes[active].full_path, app_name, &out->prewarm_bytes);

    for (size_t i = 0; i < count; i++) {
        if ((int)i == active)
            continue;
        out->dead_cache_dirs++;
        out->dead_cache_bytes += hashes[i].bytes;
    }
}

void sr_compute_status(const char *id, const sr_gpu_t *gpu, sr_game_status_t *out) {
    memset(out, 0, sizeof(*out));
    sr_load_state(id, &out->state);

    char game_dir[SR_MAX_PATH];
    if (sr_game_data_dir(id, game_dir, sizeof(game_dir))) {
        out->foz_count = sr_collect_foz_files(game_dir, NULL, 0, &out->foz_bytes, &out->foz_newest_mtime);
        analyze_foz_groups(game_dir, &out->foz_hash_groups, &out->foz_stale_files,
                           &out->foz_stale_bytes, out->foz_active_hash);
    }

    if (gpu->is_nvidia) {
        sr_inspect_nvidia_cache(out->state.cache_dir, id, &out->state, gpu, out);
    } else {
        out->active_cache_bytes = sr_dir_size_bytes(out->state.cache_dir);
        out->prewarm_present = (out->active_cache_bytes > 0 && out->state.last_rewarm_ts > 0);
        out->prewarm_bytes = out->active_cache_bytes;
    }

    if (out->state.last_rewarm_ts > 0 && out->foz_newest_mtime > out->state.last_rewarm_ts)
        out->foz_newer_than_rewarm = true;

    if (out->foz_count == 0) {
        snprintf(out->status, sizeof(out->status), "no_foz");
    } else if (!out->state.driver_version[0] || out->state.last_rewarm_ts == 0) {
        snprintf(out->status, sizeof(out->status), "unwarmed");
    } else if (strcmp(out->state.driver_version, gpu->driver_version) != 0) {
        snprintf(out->status, sizeof(out->status), "stale");
    } else if (gpu->is_nvidia && !out->prewarm_present) {
        snprintf(out->status, sizeof(out->status), "unwarmed");
    } else {
        snprintf(out->status, sizeof(out->status), "warm");
    }
}

bool sr_prune_game_cache(const char *id, const sr_gpu_t *gpu, bool dry_run, sr_prune_result_t *res) {
    memset(res, 0, sizeof(*res));
    res->dry_run = dry_run;

    sr_game_state_t st;
    sr_load_state(id, &st);
    if (!gpu->is_nvidia)
        return true;

    glcache_hash_t hashes[SR_MAX_HASH_DIRS];
    size_t count = scan_glcache_hashes(st.cache_dir, hashes, SR_MAX_HASH_DIRS);
    if (count <= 1) {
        if (count == 1)
            snprintf(res->kept_hash, sizeof(res->kept_hash), "%s", hashes[0].hash);
        return true;
    }

    int active = pick_active_hash_idx(hashes, count, &st, gpu);
    if (active < 0)
        return false;
    snprintf(res->kept_hash, sizeof(res->kept_hash), "%s", hashes[active].hash);

    bool ok = true;
    for (size_t i = 0; i < count; i++) {
        if ((int)i == active)
            continue;
        /* Extra safety guard: path must contain "/GLCache/" and leaf must be 32-char hex */
        if (!strstr(hashes[i].full_path, "/GLCache/") || !sr_is_hex32(hashes[i].hash))
            continue;
        if (!dry_run) {
            if (!sr_rm_rf(hashes[i].full_path)) {
                ok = false;
                continue;
            }
        }
        res->removed_dirs++;
        res->reclaimed_bytes += hashes[i].bytes;
    }
    return ok;
}

bool sr_prune_stale_foz(const char *id, bool dry_run, sr_prune_result_t *res) {
    if (!res)
        return false;
    res->removed_foz_files = 0;
    res->reclaimed_foz_bytes = 0;
    res->kept_foz_hash[0] = '\0';

    char game_dir[SR_MAX_PATH];
    if (!sr_game_data_dir(id, game_dir, sizeof(game_dir)))
        return false;

    size_t groups = 0, stale_files = 0;
    uint64_t stale_bytes = 0;
    char active_hash[24] = "";
    analyze_foz_groups(game_dir, &groups, &stale_files, &stale_bytes, active_hash);
    snprintf(res->kept_foz_hash, sizeof(res->kept_foz_hash), "%s", active_hash);
    if (groups <= 1 || !active_hash[0])
        return true;

    char paths[SR_MAX_FOZ][SR_MAX_PATH];
    size_t count = sr_collect_foz_files(game_dir, paths, SR_MAX_FOZ, NULL, NULL);
    if (count > SR_MAX_FOZ)
        count = SR_MAX_FOZ;

    size_t gd_len = strlen(game_dir);
    bool ok = true;
    for (size_t i = 0; i < count; i++) {
        if (strncmp(paths[i], game_dir, gd_len) != 0 || paths[i][gd_len] != '/')
            continue;
        char h[17];
        if (!extract_foz_hash(paths[i], h))
            continue;
        if (strcmp(h, active_hash) == 0)
            continue;

        struct stat st;
        if (lstat(paths[i], &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        if (!dry_run) {
            if (unlink(paths[i]) != 0) {
                ok = false;
                continue;
            }
        }
        res->removed_foz_files++;
        if (st.st_size > 0)
            res->reclaimed_foz_bytes += (uint64_t)st.st_size;
    }
    return ok;
}

#define _GNU_SOURCE
#include "shader_rewarm.h"
#include "vk_filter_blob.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SR_DEFAULT_NVIDIA_DENY_EXTS "VK_NV_push_constant_bank"

/* Materialize the embedded zero-dependency Vulkan extension filter layer
 * (used ONLY during offline fossilize_replay on NVIDIA) into
 * ${XDG_CACHE_HOME:-~/.cache}/shader-rewarm/.vk-layer-<version>/. */
static bool ensure_nvidia_filter_layer(char *layer_dir, size_t cap) {
    layer_dir[0] = '\0';
    const char *override = getenv("SHADER_REWARM_DENY_EXTS");
    if (override && (strcmp(override, "none") == 0 || strcmp(override, "0") == 0))
        return false;

    char cache_root[SR_MAX_PATH];
    if (!sr_cache_root(cache_root, sizeof(cache_root)))
        return false;

    int n = snprintf(layer_dir, cap, "%s/.vk-layer-%s", cache_root, SR_VERSION);
    if (n <= 0 || (size_t)n >= cap) {
        layer_dir[0] = '\0';
        return false;
    }
    if (!sr_mkdir_p(layer_dir)) {
        layer_dir[0] = '\0';
        return false;
    }

    char so_path[SR_MAX_PATH], json_path[SR_MAX_PATH];
    int sn = snprintf(so_path, sizeof(so_path), "%s/libVkLayer_sr_filter.so", layer_dir);
    int jn = snprintf(json_path, sizeof(json_path), "%s/sr_filter.json", layer_dir);
    if (sn <= 0 || (size_t)sn >= sizeof(so_path) || jn <= 0 || (size_t)jn >= sizeof(json_path)) {
        layer_dir[0] = '\0';
        return false;
    }

    struct stat st;
    if (lstat(so_path, &st) != 0 || !S_ISREG(st.st_mode) ||
        (size_t)st.st_size != sr_vk_filter_so_len) {
        if (!sr_write_file_atomic(so_path, (const char *)sr_vk_filter_so, sr_vk_filter_so_len)) {
            layer_dir[0] = '\0';
            return false;
        }
        (void)chmod(so_path, 0755);
    }

    char *jbuf = NULL;
    size_t jsz = 0;
    FILE *mem = open_memstream(&jbuf, &jsz);
    if (!mem) {
        layer_dir[0] = '\0';
        return false;
    }
    fputs("{\n"
          "  \"file_format_version\": \"1.0.0\",\n"
          "  \"layer\": {\n"
          "    \"name\": \"VK_LAYER_SR_filter\",\n"
          "    \"type\": \"GLOBAL\",\n"
          "    \"library_path\": ", mem);
    sr_json_str(mem, so_path);
    fputs(",\n"
          "    \"api_version\": \"1.4.0\",\n"
          "    \"implementation_version\": \"1\",\n"
          "    \"description\": \"Hide NVIDIA extensions that poison offline fossilize_replay GLCache\",\n"
          "    \"functions\": {\n"
          "      \"vkGetInstanceProcAddr\": \"vkGetInstanceProcAddr\"\n"
          "    }\n"
          "  }\n"
          "}\n", mem);
    fclose(mem);

    bool jok = false;
    if (jbuf && jsz > 0) {
        char existing[4096];
        if (sr_read_file(json_path, existing, sizeof(existing)) &&
            strlen(existing) == jsz && memcmp(existing, jbuf, jsz) == 0) {
            jok = true;
        } else {
            jok = sr_write_file_atomic(json_path, jbuf, jsz);
        }
    }
    free(jbuf);

    if (!jok) {
        layer_dir[0] = '\0';
        return false;
    }
    return true;
}

static void append_colon_env(const char *key, const char *val) {
    const char *cur = getenv(key);
    if (!cur || !cur[0]) {
        setenv(key, val, 1);
        return;
    }
    if (strstr(cur, val) != NULL)
        return;
    size_t clen = strlen(cur), vlen = strlen(val);
    char *joined = malloc(clen + vlen + 2);
    if (!joined)
        return;
    memcpy(joined, cur, clen);
    joined[clen] = ':';
    memcpy(joined + clen + 1, val, vlen + 1);
    setenv(key, joined, 1);
    free(joined);
}

typedef struct {
    int      exit_code;
    bool     signaled;
    uint64_t graphics;
    uint64_t compute;
    uint64_t raytracing;
} run_pass_res_t;

static void parse_replay_line(const char *line, run_pass_res_t *pr) {
    unsigned long long v = 0;
    const char *p = NULL;
    if ((p = strstr(line, "graphics pipelines:")) != NULL) {
        if (sscanf(p + 19, " %llu", &v) == 1)
            pr->graphics += (uint64_t)v;
    } else if ((p = strstr(line, "compute pipelines:")) != NULL) {
        if (sscanf(p + 18, " %llu", &v) == 1)
            pr->compute += (uint64_t)v;
    } else if ((p = strstr(line, "raytracing pipelines:")) != NULL) {
        if (sscanf(p + 21, " %llu", &v) == 1)
            pr->raytracing += (uint64_t)v;
    }
}

static bool run_fossilize_pass(const char *replay_bin,
                               const sr_gpu_t *gpu,
                               const char *cache_dir,
                               const char *app_name,
                               const char *blacklist_path,
                               const char *vk_layer_dir,
                               bool master_blacklist_pass,
                               const sr_replay_opts_t *opts,
                               char foz_paths[][SR_MAX_PATH],
                               size_t foz_count,
                               run_pass_res_t *pr) {
    memset(pr, 0, sizeof(*pr));
    pr->exit_code = -1;

    char threads_str[16], dev_str[16], r_start[16], r_end[16];
    int threads = opts->threads > 0 ? opts->threads : sr_nproc();
    if (threads < 1) threads = 1;
    if (threads > 64) threads = 64;
    snprintf(threads_str, sizeof(threads_str), "%d", threads);

    const char *argv[SR_MAX_FOZ + 32];
    size_t argc = 0;
    argv[argc++] = replay_bin;
    argv[argc++] = "--num-threads";
    argv[argc++] = threads_str;

    if (opts->device_index >= 0) {
        snprintf(dev_str, sizeof(dev_str), "%d", opts->device_index);
        argv[argc++] = "--device-index";
        argv[argc++] = dev_str;
    }

    if (master_blacklist_pass) {
        argv[argc++] = "--master-process";
        argv[argc++] = "--timeout-seconds";
        argv[argc++] = "10";
        argv[argc++] = "--quiet-slave";
        if (blacklist_path && blacklist_path[0]) {
            argv[argc++] = "--on-disk-validation-blacklist";
            argv[argc++] = blacklist_path;
        }
    } else if (blacklist_path && blacklist_path[0]) {
        struct stat bst;
        if (stat(blacklist_path, &bst) == 0 && bst.st_size > 0) {
            argv[argc++] = "--on-disk-validation-blacklist";
            argv[argc++] = blacklist_path;
        }
    }

    if (opts->has_graphics_range) {
        snprintf(r_start, sizeof(r_start), "%d", opts->graphics_start);
        snprintf(r_end, sizeof(r_end), "%d", opts->graphics_end);
        argv[argc++] = "--graphics-pipeline-range";
        argv[argc++] = r_start;
        argv[argc++] = r_end;
    }

    for (size_t i = 0; i < foz_count && argc + 1 < (sizeof(argv) / sizeof(argv[0])); i++)
        argv[argc++] = foz_paths[i];
    argv[argc] = NULL;

    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) != 0)
        return false;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return false;
    }

    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]);
        close(pfd[1]);

        unsetenv("ENABLE_VK_LAYER_VALVE_steam_fossilize_1");
        setenv("DISABLE_VK_LAYER_VALVE_steam_fossilize_1", "1", 1);

        if (opts->device_index < 0 && gpu->vk_icd[0] &&
            !getenv("VK_DRIVER_FILES") && !getenv("VK_ICD_FILENAMES")) {
            setenv("VK_DRIVER_FILES", gpu->vk_icd, 1);
        }

        if (gpu->is_nvidia) {
            if (vk_layer_dir && vk_layer_dir[0]) {
                const char *deny = getenv("SHADER_REWARM_DENY_EXTS");
                append_colon_env("VK_ADD_LAYER_PATH", vk_layer_dir);
                append_colon_env("VK_INSTANCE_LAYERS", "VK_LAYER_SR_filter");
                setenv("SR_DENY_EXTS",
                       (deny && deny[0]) ? deny : SR_DEFAULT_NVIDIA_DENY_EXTS, 1);
            }
            unsetenv("__GL_SHADER_DISK_CACHE_READ_ONLY_APP_NAME");
            if (master_blacklist_pass) {
                setenv("__GL_SHADER_DISK_CACHE", "0", 1);
                unsetenv("__GL_SHADER_DISK_CACHE_APP_NAME");
            } else {
                setenv("__GL_SHADER_DISK_CACHE", "1", 1);
                setenv("__GL_SHADER_DISK_CACHE_PATH", cache_dir, 1);
                setenv("__GL_SHADER_DISK_CACHE_SIZE", "10737418240", 1);
                setenv("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP", "1", 1);
                setenv("__GL_SHADER_DISK_CACHE_APP_NAME", app_name, 1);
            }
        } else {
            if (master_blacklist_pass) {
                setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
            } else {
                setenv("MESA_SHADER_CACHE_DISABLE", "false", 1);
                setenv("MESA_SHADER_CACHE_DIR", cache_dir, 1);
                setenv("MESA_SHADER_CACHE_MAX_SIZE", "10G", 1);
            }
        }

        execv(replay_bin, (char *const *)argv);
        _exit(127);
    }

    close(pfd[1]);

    FILE *rf = fdopen(pfd[0], "r");
    if (rf) {
        char line[1024];
        while (fgets(line, sizeof(line), rf) != NULL) {
            parse_replay_line(line, pr);
            if (!opts->quiet) {
                if (strstr(line, "Chose GPU:") ||
                    strstr(line, "name:") ||
                    strstr(line, "Replayed ") ||
                    strstr(line, "pipelines:") ||
                    strstr(line, "Fossilize ERROR:") ||
                    strstr(line, "Watchdog timeout")) {
                    fputs(line, stderr);
                }
            }
        }
        fclose(rf);
    } else {
        close(pfd[0]);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            return false;
    }

    if (WIFEXITED(status)) {
        pr->exit_code = WEXITSTATUS(status);
        pr->signaled = false;
        return pr->exit_code == 0;
    }
    if (WIFSIGNALED(status)) {
        pr->exit_code = 128 + WTERMSIG(status);
        pr->signaled = true;
    }
    return false;
}

static void clean_temp_shard0(const char *cache_dir, const char *app_name) {
    char gl_dir[SR_MAX_PATH];
    snprintf(gl_dir, sizeof(gl_dir), "%s/GLCache", cache_dir);
    DIR *d = opendir(gl_dir);
    if (!d)
        return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!sr_is_hex32(de->d_name))
            continue;
        char hash_dir[SR_MAX_PATH];
        snprintf(hash_dir, sizeof(hash_dir), "%s/%s", gl_dir, de->d_name);
        struct stat hst;
        if (lstat(hash_dir, &hst) != 0 || !S_ISDIR(hst.st_mode))
            continue;
        DIR *gd = opendir(hash_dir);
        if (!gd)
            continue;
        struct dirent *gde;
        while ((gde = readdir(gd)) != NULL) {
            if (gde->d_name[0] == '.')
                continue;
            char gpu_dir[SR_MAX_PATH];
            snprintf(gpu_dir, sizeof(gpu_dir), "%s/%s", hash_dir, gde->d_name);
            struct stat gst;
            if (lstat(gpu_dir, &gst) != 0 || !S_ISDIR(gst.st_mode))
                continue;
            char p[SR_MAX_PATH];
            snprintf(p, sizeof(p), "%s/%s0.bin", gpu_dir, app_name);
            unlink(p);
            snprintf(p, sizeof(p), "%s/%s0.toc", gpu_dir, app_name);
            unlink(p);
        }
        closedir(gd);
    }
    closedir(d);
}

/* Remove <app_name>_live<digits*>.{bin,toc} inside gpu_dir after rotating
 * <app_name>.{bin,toc}. NVIDIA live shards compress shaders using the zstd
 * _NVDICT_ borrowed from the read-only <app_name>.bin without embedding their
 * own dictionary; once rewarm replaces <app_name>.bin with a fresh _NVDICT_,
 * pre-existing live shards are orphaned and unreadable. */
static void clean_nvidia_live_shards(const char *gpu_dir, const char *app_name,
                                     size_t *removed_out, uint64_t *bytes_out) {
    if (removed_out) *removed_out = 0;
    if (bytes_out)   *bytes_out = 0;

    char prefix[SR_MAX_ID + 16];
    int pn = snprintf(prefix, sizeof(prefix), "%s_live", app_name);
    if (pn <= 0 || (size_t)pn >= sizeof(prefix))
        return;
    size_t plen = (size_t)pn;

    DIR *d = opendir(gpu_dir);
    if (!d)
        return;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        const char *name = de->d_name;
        if (strncmp(name, prefix, plen) != 0)
            continue;
        const char *rest = name + plen;
        while (*rest && isdigit((unsigned char)*rest))
            rest++;
        if (strcmp(rest, ".bin") != 0 && strcmp(rest, ".toc") != 0)
            continue;

        char full[SR_MAX_PATH];
        int fn = snprintf(full, sizeof(full), "%s/%s", gpu_dir, name);
        if (fn <= 0 || (size_t)fn >= sizeof(full))
            continue;

        struct stat st;
        if (lstat(full, &st) != 0 || !S_ISREG(st.st_mode))
            continue;

        if (unlink(full) == 0) {
            if (removed_out) (*removed_out)++;
            if (bytes_out && st.st_size > 0) *bytes_out += (uint64_t)st.st_size;
        }
    }
    closedir(d);
}

/* Locate NVIDIA's newly written <app_name>0.{bin,toc} inside
 * <cache_dir>/GLCache/<driver_hash>/<gpu_hash>/ and atomically rename() it
 * to <app_name>.{bin,toc} so __GL_SHADER_DISK_CACHE_READ_ONLY_APP_NAME=<app_name>
 * achieves a 100% cache hit. */
static bool finalize_nvidia_prewarm(const char *cache_dir, const char *app_name,
                                    time_t start_time, sr_replay_result_t *res) {
    char gl_dir[SR_MAX_PATH];
    snprintf(gl_dir, sizeof(gl_dir), "%s/GLCache", cache_dir);
    DIR *d = opendir(gl_dir);
    if (!d)
        return false;

    char best_src_bin[SR_MAX_PATH] = "";
    char best_src_toc[SR_MAX_PATH] = "";
    char best_dst_bin[SR_MAX_PATH] = "";
    char best_dst_toc[SR_MAX_PATH] = "";
    char best_gpu_dir[SR_MAX_PATH] = "";
    char best_drv[64] = "";
    char best_gpu[64] = "";
    time_t best_mtime = 0;
    uint64_t best_bytes = 0;
    bool best_needs_rename = false;

    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!sr_is_hex32(de->d_name))
            continue;
        char hash_dir[SR_MAX_PATH];
        snprintf(hash_dir, sizeof(hash_dir), "%s/%s", gl_dir, de->d_name);
        struct stat hst;
        if (lstat(hash_dir, &hst) != 0 || !S_ISDIR(hst.st_mode))
            continue;
        DIR *gd = opendir(hash_dir);
        if (!gd)
            continue;

        struct dirent *gde;
        while ((gde = readdir(gd)) != NULL) {
            if (gde->d_name[0] == '.')
                continue;
            char gpu_dir[SR_MAX_PATH];
            snprintf(gpu_dir, sizeof(gpu_dir), "%s/%s", hash_dir, gde->d_name);
            struct stat gst;
            if (lstat(gpu_dir, &gst) != 0 || !S_ISDIR(gst.st_mode))
                continue;

            /* Primary: <app_name>0.{bin,toc} written by single-process NVIDIA Vulkan */
            char s_bin[SR_MAX_PATH], s_toc[SR_MAX_PATH];
            char d_bin[SR_MAX_PATH], d_toc[SR_MAX_PATH];
            snprintf(s_bin, sizeof(s_bin), "%s/%s0.bin", gpu_dir, app_name);
            snprintf(s_toc, sizeof(s_toc), "%s/%s0.toc", gpu_dir, app_name);
            snprintf(d_bin, sizeof(d_bin), "%s/%s.bin", gpu_dir, app_name);
            snprintf(d_toc, sizeof(d_toc), "%s/%s.toc", gpu_dir, app_name);

            struct stat bst, tst;
            if (stat(s_bin, &bst) == 0 && stat(s_toc, &tst) == 0 &&
                S_ISREG(bst.st_mode) && S_ISREG(tst.st_mode)) {
                if (bst.st_mtime >= start_time - 2 && bst.st_mtime >= best_mtime) {
                    best_mtime = bst.st_mtime;
                    best_bytes = (uint64_t)bst.st_size + (uint64_t)tst.st_size;
                    snprintf(best_src_bin, sizeof(best_src_bin), "%s", s_bin);
                    snprintf(best_src_toc, sizeof(best_src_toc), "%s", s_toc);
                    snprintf(best_dst_bin, sizeof(best_dst_bin), "%s", d_bin);
                    snprintf(best_dst_toc, sizeof(best_dst_toc), "%s", d_toc);
                    snprintf(best_gpu_dir, sizeof(best_gpu_dir), "%s", gpu_dir);
                    snprintf(best_drv, sizeof(best_drv), "%s", de->d_name);
                    snprintf(best_gpu, sizeof(best_gpu), "%s", gde->d_name);
                    best_needs_rename = true;
                }
            } else if (!best_needs_rename &&
                       stat(d_bin, &bst) == 0 && stat(d_toc, &tst) == 0 &&
                       S_ISREG(bst.st_mode) && S_ISREG(tst.st_mode)) {
                /* Fallback if future NVIDIA driver writes <app_name>.{bin,toc} directly */
                if (bst.st_mtime >= start_time - 2 && bst.st_mtime >= best_mtime) {
                    best_mtime = bst.st_mtime;
                    best_bytes = (uint64_t)bst.st_size + (uint64_t)tst.st_size;
                    snprintf(best_dst_bin, sizeof(best_dst_bin), "%s", d_bin);
                    snprintf(best_dst_toc, sizeof(best_dst_toc), "%s", d_toc);
                    snprintf(best_gpu_dir, sizeof(best_gpu_dir), "%s", gpu_dir);
                    snprintf(best_drv, sizeof(best_drv), "%s", de->d_name);
                    snprintf(best_gpu, sizeof(best_gpu), "%s", gde->d_name);
                    best_needs_rename = false;
                }
            }
        }
        closedir(gd);
    }
    closedir(d);

    if (!best_drv[0])
        return false;

    if (best_needs_rename) {
        if (rename(best_src_bin, best_dst_bin) != 0)
            return false;
        if (rename(best_src_toc, best_dst_toc) != 0)
            return false;
    }

    clean_nvidia_live_shards(best_gpu_dir, app_name,
                             &res->cleaned_live_files, &res->cleaned_live_bytes);

    snprintf(res->driver_hash, sizeof(res->driver_hash), "%s", best_drv);
    snprintf(res->gpu_hash, sizeof(res->gpu_hash), "%s", best_gpu);
    res->prewarm_bytes = best_bytes;
    return true;
}

bool sr_rewarm_game(const char *id, const sr_gpu_t *gpu, const char *replay_bin,
                    const sr_replay_opts_t *opts, sr_replay_result_t *res) {
    memset(res, 0, sizeof(*res));

    char game_dir[SR_MAX_PATH];
    if (!sr_game_data_dir(id, game_dir, sizeof(game_dir))) {
        snprintf(res->error, sizeof(res->error), "invalid game id");
        return false;
    }

    sr_game_state_t st;
    sr_load_state(id, &st);

    char foz_paths[SR_MAX_FOZ][SR_MAX_PATH];
    uint64_t foz_bytes = 0, foz_mtime = 0;
    size_t foz_count = sr_collect_foz_files(game_dir, foz_paths, SR_MAX_FOZ, &foz_bytes, &foz_mtime);
    if (foz_count == 0) {
        snprintf(res->error, sizeof(res->error), "no .foz pipeline archives found in %s", game_dir);
        return false;
    }
    if (foz_count > SR_MAX_FOZ)
        foz_count = SR_MAX_FOZ;

    if (!sr_mkdir_p(st.cache_dir)) {
        snprintf(res->error, sizeof(res->error), "failed to create cache dir %s", st.cache_dir);
        return false;
    }
    sr_set_nocow(st.cache_dir);

    char app_name[SR_MAX_ID];
    sr_sanitize_app_name(id, app_name, sizeof(app_name));

    char blacklist_path[SR_MAX_PATH];
    snprintf(blacklist_path, sizeof(blacklist_path), "%s/blacklist.foz", game_dir);

    uint64_t t0 = sr_monotonic_ms();
    time_t wall_start = time(NULL);

    char vk_layer_dir[SR_MAX_PATH] = "";
    if (gpu->is_nvidia) {
        (void)ensure_nvidia_filter_layer(vk_layer_dir, sizeof(vk_layer_dir));
        clean_temp_shard0(st.cache_dir, app_name);
    }

    run_pass_res_t pass;
    bool ok = run_fossilize_pass(replay_bin, gpu, st.cache_dir, app_name, blacklist_path,
                                 vk_layer_dir, false, opts, foz_paths, foz_count, &pass);

    if (!ok) {
        /* Automatic faulty SPIR-V isolation via --master-process, then clean single-process rewarm */
        if (!opts->quiet) {
            fprintf(stderr, "shader-rewarm: single-process replay failed (exit %d); isolating faulty modules with --master-process...\n",
                    pass.exit_code);
        }
        if (gpu->is_nvidia)
            clean_temp_shard0(st.cache_dir, app_name);

        run_pass_res_t bl_pass;
        (void)run_fossilize_pass(replay_bin, gpu, st.cache_dir, app_name, blacklist_path,
                                 vk_layer_dir, true, opts, foz_paths, foz_count, &bl_pass);

        wall_start = time(NULL);
        ok = run_fossilize_pass(replay_bin, gpu, st.cache_dir, app_name, blacklist_path,
                                vk_layer_dir, false, opts, foz_paths, foz_count, &pass);
        res->used_blacklist_fallback = true;
    }

    uint64_t elapsed = sr_monotonic_ms() - t0;
    res->duration_ms = elapsed;
    res->exit_code = pass.exit_code;
    res->graphics_pipelines = pass.graphics;
    res->compute_pipelines = pass.compute;
    res->raytracing_pipelines = pass.raytracing;

    if (!ok) {
        if (gpu->is_nvidia)
            clean_temp_shard0(st.cache_dir, app_name);
        snprintf(res->error, sizeof(res->error), "fossilize_replay failed with exit code %d", pass.exit_code);
        return false;
    }

    if (gpu->is_nvidia) {
        if (!finalize_nvidia_prewarm(st.cache_dir, app_name, wall_start, res)) {
            snprintf(res->error, sizeof(res->error),
                     "replay succeeded but could not locate %s0.{bin,toc} under %s/GLCache",
                     app_name, st.cache_dir);
            return false;
        }
        snprintf(st.active_cache_hash, sizeof(st.active_cache_hash), "%s", res->driver_hash);
    } else {
        res->prewarm_bytes = sr_dir_size_bytes(st.cache_dir);
    }

    snprintf(st.driver_version, sizeof(st.driver_version), "%s", gpu->driver_version);
    st.last_rewarm_ts = (uint64_t)time(NULL);
    st.pipelines_graphics = res->graphics_pipelines;
    st.pipelines_compute = res->compute_pipelines;
    st.pipelines_raytracing = res->raytracing_pipelines;
    st.rewarm_ms = elapsed;
    sr_save_state(&st);

    if (opts->prune_old && gpu->is_nvidia) {
        sr_prune_result_t pr;
        if (sr_prune_game_cache(id, gpu, false, &pr)) {
            res->pruned_dirs = pr.removed_dirs;
            res->pruned_bytes = pr.reclaimed_bytes;
        }
    }

    res->ok = true;
    return true;
}

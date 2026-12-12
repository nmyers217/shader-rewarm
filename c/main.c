#define _GNU_SOURCE
#include "shader_rewarm.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void print_usage(void) {
    fputs(
        "shader-rewarm " SR_VERSION " - Distro-agnostic Fossilize shader recording & offline rewarming\n"
        "\n"
        "Usage:\n"
        "  shader-rewarm run <id> [--name <name>] [--cache <dir>] -- <cmd...>\n"
        "      Record Vulkan pipelines to .foz and attach prewarmed shader cache, then exec <cmd>.\n"
        "\n"
        "  shader-rewarm rewarm [<id> | --all] [--threads N] [--device-index N]\n"
        "                       [--prune-old] [--force] [--graphics-range S E] [--json]\n"
        "      Compile recorded .foz archives offline into the active GPU driver cache.\n"
        "\n"
        "  shader-rewarm status [<id>] [--json]\n"
        "      Show live GPU driver, per-game shader warmth (warm/stale/unwarmed/no_foz),\n"
        "      archive sizes, and reclaimable old-driver cache.\n"
        "\n"
        "  shader-rewarm prune [<id> | --all] [--stale-foz] [--dry-run] [--json]\n"
        "      Remove dead old-driver NVIDIA GLCache directories (and with --stale-foz,\n"
        "      older Fossilize .foz hash groups from changed renderer/VKD3D settings).\n"
        "\n"
        "  shader-rewarm list [--json]\n"
        "      List all tracked games.\n"
        "\n"
        "  shader-rewarm --version | --help\n",
        stderr);
}

static void fmt_bytes(uint64_t bytes, char *out, size_t cap) {
    if (bytes >= 1024ULL * 1024ULL * 1024ULL)
        snprintf(out, cap, "%.2f GiB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024ULL * 1024ULL)
        snprintf(out, cap, "%.1f MiB", (double)bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024ULL)
        snprintf(out, cap, "%.1f KiB", (double)bytes / 1024.0);
    else
        snprintf(out, cap, "%llu B", (unsigned long long)bytes);
}

static void print_game_status_json(FILE *f, const sr_game_status_t *gs) {
    fputs("    {\n", f);
    fputs("      \"id\": ", f); sr_json_str(f, gs->state.id); fputs(",\n", f);
    fputs("      \"name\": ", f); sr_json_str(f, gs->state.name); fputs(",\n", f);
    fputs("      \"status\": ", f); sr_json_str(f, gs->status); fputs(",\n", f);
    fputs("      \"cache_dir\": ", f); sr_json_str(f, gs->state.cache_dir); fputs(",\n", f);
    fputs("      \"driver_version\": ", f); sr_json_str(f, gs->state.driver_version); fputs(",\n", f);
    fputs("      \"active_driver_hash\": ", f); sr_json_str(f, gs->active_driver_hash); fputs(",\n", f);
    fprintf(f, "      \"foz_count\": %zu,\n", gs->foz_count);
    fprintf(f, "      \"foz_bytes\": %llu,\n", (unsigned long long)gs->foz_bytes);
    fprintf(f, "      \"foz_newest_mtime\": %llu,\n", (unsigned long long)gs->foz_newest_mtime);
    fprintf(f, "      \"foz_newer_than_rewarm\": %s,\n", gs->foz_newer_than_rewarm ? "true" : "false");
    fprintf(f, "      \"foz_hash_groups\": %zu,\n", gs->foz_hash_groups);
    fprintf(f, "      \"foz_stale_files\": %zu,\n", gs->foz_stale_files);
    fprintf(f, "      \"foz_stale_bytes\": %llu,\n", (unsigned long long)gs->foz_stale_bytes);
    fputs("      \"foz_active_hash\": ", f); sr_json_str(f, gs->foz_active_hash); fputs(",\n", f);
    fprintf(f, "      \"prewarm_present\": %s,\n", gs->prewarm_present ? "true" : "false");
    fprintf(f, "      \"prewarm_bytes\": %llu,\n", (unsigned long long)gs->prewarm_bytes);
    fprintf(f, "      \"active_cache_bytes\": %llu,\n", (unsigned long long)gs->active_cache_bytes);
    fprintf(f, "      \"dead_cache_dirs\": %zu,\n", gs->dead_cache_dirs);
    fprintf(f, "      \"dead_cache_bytes\": %llu,\n", (unsigned long long)gs->dead_cache_bytes);
    fprintf(f, "      \"last_rewarm_ts\": %llu,\n", (unsigned long long)gs->state.last_rewarm_ts);
    fprintf(f, "      \"last_run_ts\": %llu,\n", (unsigned long long)gs->state.last_run_ts);
    fprintf(f, "      \"pipelines_graphics\": %llu,\n", (unsigned long long)gs->state.pipelines_graphics);
    fprintf(f, "      \"pipelines_compute\": %llu,\n", (unsigned long long)gs->state.pipelines_compute);
    fprintf(f, "      \"pipelines_raytracing\": %llu,\n", (unsigned long long)gs->state.pipelines_raytracing);
    fprintf(f, "      \"rewarm_ms\": %llu\n", (unsigned long long)gs->state.rewarm_ms);
    fputs("    }", f);
}

static int cmd_run(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "shader-rewarm run: missing <id> and -- <cmd...>\n");
        return 2;
    }

    const char *id = NULL;
    const char *name = NULL;
    const char *cache_arg = NULL;
    int cmd_idx = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) {
            cmd_idx = i + 1;
            break;
        } else if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            name = argv[++i];
        } else if (strcmp(argv[i], "--cache") == 0 && i + 1 < argc) {
            cache_arg = argv[++i];
        } else if (argv[i][0] != '-' && !id) {
            id = argv[i];
        } else {
            fprintf(stderr, "shader-rewarm run: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    if (!id || !sr_validate_id(id)) {
        fprintf(stderr, "shader-rewarm run: invalid game id '%s'\n", id ? id : "");
        return 2;
    }
    if (cmd_idx < 0 || cmd_idx >= argc) {
        fprintf(stderr, "shader-rewarm run: missing command after '--'\n");
        return 2;
    }

    char game_dir[SR_MAX_PATH], foz_dir[SR_MAX_PATH];
    if (!sr_game_data_dir(id, game_dir, sizeof(game_dir)) ||
        !sr_game_foz_dir(id, foz_dir, sizeof(foz_dir))) {
        fprintf(stderr, "shader-rewarm run: cannot resolve data dir (HOME unset?)\n");
        return 1;
    }

    sr_game_state_t st;
    bool existed = sr_load_state(id, &st);
    if (name && name[0])
        snprintf(st.name, sizeof(st.name), "%s", name);
    else if (!st.name[0])
        snprintf(st.name, sizeof(st.name), "%s", id);

    if (cache_arg && cache_arg[0]) {
        sr_expand_home(cache_arg, st.cache_dir, sizeof(st.cache_dir));
    } else if (!existed) {
        const char *env_nv = getenv("__GL_SHADER_DISK_CACHE_PATH");
        const char *env_mesa = getenv("MESA_SHADER_CACHE_DIR");
        if (env_nv && env_nv[0])
            snprintf(st.cache_dir, sizeof(st.cache_dir), "%s", env_nv);
        else if (env_mesa && env_mesa[0])
            snprintf(st.cache_dir, sizeof(st.cache_dir), "%s", env_mesa);
        else
            sr_game_default_cache_dir(id, st.cache_dir, sizeof(st.cache_dir));
    }

    if (sr_mkdir_p(foz_dir))
        sr_set_nocow(foz_dir);
    if (sr_mkdir_p(st.cache_dir))
        sr_set_nocow(st.cache_dir);

    st.last_run_ts = (uint64_t)time(NULL);
    sr_save_state(&st);

    /* Collect existing .foz archives so Fossilize skips re-recording known pipelines */
    char existing_foz[SR_MAX_FOZ][SR_MAX_PATH];
    size_t existing_n = sr_collect_foz_files(game_dir, existing_foz, SR_MAX_FOZ, NULL, NULL);
    if (existing_n > 0) {
        size_t cap = 16384;
        char *ro = malloc(cap);
        if (ro) {
            size_t pos = 0;
            ro[0] = '\0';
            size_t limit = existing_n < SR_MAX_FOZ ? existing_n : SR_MAX_FOZ;
            for (size_t i = 0; i < limit; i++) {
                size_t len = strlen(existing_foz[i]);
                if (pos + len + 2 >= cap)
                    break;
                if (pos > 0)
                    ro[pos++] = ':';
                memcpy(ro + pos, existing_foz[i], len);
                pos += len;
                ro[pos] = '\0';
            }
            if (pos > 0)
                setenv("STEAM_FOSSILIZE_DUMP_PATH_READ_ONLY", ro, 1);
            free(ro);
        }
    }

    char dump_path[SR_MAX_PATH];
    snprintf(dump_path, sizeof(dump_path), "%s/pipelines", foz_dir);

    unsetenv("DISABLE_VK_LAYER_VALVE_steam_fossilize_1");
    setenv("ENABLE_VK_LAYER_VALVE_steam_fossilize_1", "1", 1);
    setenv("STEAM_FOSSILIZE_DUMP_PATH", dump_path, 1);

    sr_gpu_t gpu;
    sr_detect_gpu(&gpu);

    if (gpu.is_nvidia) {
        char app_name[SR_MAX_ID], live_name[SR_MAX_ID + 8];
        sr_sanitize_app_name(id, app_name, sizeof(app_name));
        snprintf(live_name, sizeof(live_name), "%s_live", app_name);
        setenv("__GL_SHADER_DISK_CACHE", "1", 1);
        setenv("__GL_SHADER_DISK_CACHE_PATH", st.cache_dir, 1);
        setenv("__GL_SHADER_DISK_CACHE_SIZE", "10737418240", 1);
        setenv("__GL_SHADER_DISK_CACHE_SKIP_CLEANUP", "1", 1);

        /* Only switch APP_NAME / READ_ONLY_APP_NAME when a prewarmed cache for
         * the live driver actually exists, so wrapping an already-warm game
         * before its first rewarm preserves its existing NVIDIA GLCache. */
        sr_game_status_t gs;
        memset(&gs, 0, sizeof(gs));
        sr_inspect_nvidia_cache(st.cache_dir, id, &st, &gpu, &gs);
        if (gs.prewarm_present &&
            st.driver_version[0] &&
            strcmp(st.driver_version, gpu.driver_version) == 0) {
            /* NVIDIA ignores __GL_SHADER_DISK_CACHE_READ_ONLY_APP_NAME unless
             * __GL_SHADER_DISK_CACHE_APP_NAME is also explicitly set. */
            const char *cur_app = getenv("__GL_SHADER_DISK_CACHE_APP_NAME");
            if (!cur_app || !cur_app[0] || strcmp(cur_app, app_name) == 0)
                setenv("__GL_SHADER_DISK_CACHE_APP_NAME", live_name, 1);
            setenv("__GL_SHADER_DISK_CACHE_READ_ONLY_APP_NAME", app_name, 1);
        }
    } else {
        setenv("MESA_SHADER_CACHE_DISABLE", "false", 1);
        setenv("MESA_SHADER_CACHE_DIR", st.cache_dir, 1);
        setenv("MESA_SHADER_CACHE_MAX_SIZE", "10G", 1);
    }

    execvp(argv[cmd_idx], &argv[cmd_idx]);
    fprintf(stderr, "shader-rewarm run: execvp('%s') failed: %s\n", argv[cmd_idx], strerror(errno));
    return 127;
}

static int cmd_status(int argc, char **argv) {
    const char *filter_id = NULL;
    bool json = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0)
            json = true;
        else if (argv[i][0] != '-' && !filter_id)
            filter_id = argv[i];
        else {
            fprintf(stderr, "shader-rewarm status: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    if (filter_id && !sr_validate_id(filter_id)) {
        fprintf(stderr, "shader-rewarm status: invalid id '%s'\n", filter_id);
        return 2;
    }

    sr_gpu_t gpu;
    sr_detect_gpu(&gpu);
    char replay_bin[SR_MAX_PATH] = "";
    char layer_json[SR_MAX_PATH] = "";
    bool has_replay = sr_find_fossilize_replay(replay_bin, sizeof(replay_bin));
    bool has_layer  = sr_find_fossilize_layer(layer_json, sizeof(layer_json));

    char ids[SR_MAX_GAMES][SR_MAX_ID];
    size_t count = 0;
    if (filter_id) {
        snprintf(ids[0], SR_MAX_ID, "%s", filter_id);
        count = 1;
    } else {
        count = sr_list_game_ids(ids, SR_MAX_GAMES);
    }

    sr_game_status_t statuses[SR_MAX_GAMES];
    size_t warm_n = 0, stale_n = 0, unwarmed_n = 0, no_foz_n = 0;
    uint64_t total_dead = 0;
    for (size_t i = 0; i < count; i++) {
        sr_compute_status(ids[i], &gpu, &statuses[i]);
        if (strcmp(statuses[i].status, "warm") == 0) warm_n++;
        else if (strcmp(statuses[i].status, "stale") == 0) stale_n++;
        else if (strcmp(statuses[i].status, "unwarmed") == 0) unwarmed_n++;
        else no_foz_n++;
        total_dead += statuses[i].dead_cache_bytes;
    }

    if (json) {
        fputs("{\n", stdout);
        fputs("  \"version\": ", stdout); sr_json_str(stdout, SR_VERSION); fputs(",\n", stdout);
        fputs("  \"gpu\": {\n", stdout);
        fputs("    \"vendor\": ", stdout); sr_json_str(stdout, gpu.vendor); fputs(",\n", stdout);
        fputs("    \"pci_bdf\": ", stdout); sr_json_str(stdout, gpu.pci_bdf); fputs(",\n", stdout);
        fputs("    \"driver_version\": ", stdout); sr_json_str(stdout, gpu.driver_version); fputs(",\n", stdout);
        fputs("    \"vk_icd\": ", stdout); sr_json_str(stdout, gpu.vk_icd); fputs("\n", stdout);
        fputs("  },\n", stdout);
        fprintf(stdout, "  \"replay_available\": %s,\n", has_replay ? "true" : "false");
        fputs("  \"replay_bin\": ", stdout); sr_json_str(stdout, replay_bin); fputs(",\n", stdout);
        fprintf(stdout, "  \"layer_available\": %s,\n", has_layer ? "true" : "false");
        fputs("  \"layer_json\": ", stdout); sr_json_str(stdout, layer_json); fputs(",\n", stdout);
        fputs("  \"summary\": {\n", stdout);
        fprintf(stdout, "    \"total\": %zu,\n", count);
        fprintf(stdout, "    \"warm\": %zu,\n", warm_n);
        fprintf(stdout, "    \"stale\": %zu,\n", stale_n);
        fprintf(stdout, "    \"unwarmed\": %zu,\n", unwarmed_n);
        fprintf(stdout, "    \"no_foz\": %zu,\n", no_foz_n);
        fprintf(stdout, "    \"dead_cache_bytes\": %llu\n", (unsigned long long)total_dead);
        fputs("  },\n", stdout);
        fputs("  \"games\": [\n", stdout);
        for (size_t i = 0; i < count; i++) {
            print_game_status_json(stdout, &statuses[i]);
            fputs(i + 1 < count ? ",\n" : "\n", stdout);
        }
        fputs("  ]\n", stdout);
        fputs("}\n", stdout);
        return 0;
    }

    printf("GPU: %s (%s)  Driver: %s\n", gpu.vendor, gpu.pci_bdf[0] ? gpu.pci_bdf : "n/a", gpu.driver_version);
    printf("Replayer: %s\n", has_replay ? replay_bin : "MISSING (install Steam or set SHADER_REWARM_REPLAY)");
    printf("Layer:    %s\n", has_layer ? layer_json : "MISSING");
    if (count == 0) {
        printf("\nNo tracked games yet. Wrap a launch command with:\n");
        printf("  shader-rewarm run <id> [--name <name>] [--cache <dir>] -- <cmd...>\n");
        return 0;
    }

    printf("\n%-14s %-10s %-12s %10s %10s %10s  %s\n",
           "ID", "STATUS", "DRIVER", "FOZ", "CACHE", "RECLAIM", "NAME");
    for (size_t i = 0; i < count; i++) {
        char foz_s[24], cache_s[24], dead_s[24];
        fmt_bytes(statuses[i].foz_bytes, foz_s, sizeof(foz_s));
        fmt_bytes(statuses[i].active_cache_bytes, cache_s, sizeof(cache_s));
        fmt_bytes(statuses[i].dead_cache_bytes, dead_s, sizeof(dead_s));
        printf("%-14s %-10s %-12s %10s %10s %10s  %s\n",
               statuses[i].state.id,
               statuses[i].status,
               statuses[i].state.driver_version[0] ? statuses[i].state.driver_version : "-",
               foz_s, cache_s, dead_s,
               statuses[i].state.name[0] ? statuses[i].state.name : statuses[i].state.id);
    }
    for (size_t i = 0; i < count; i++) {
        if (statuses[i].foz_hash_groups > 1 && statuses[i].foz_stale_files > 0) {
            char stale_s[24];
            fmt_bytes(statuses[i].foz_stale_bytes, stale_s, sizeof(stale_s));
            printf("\nNote: %s has %zu Fossilize archive hash groups (%zu file(s) / %s in older group(s); active %s).\n"
                   "      Preview cleanup with: shader-rewarm prune %s --stale-foz --dry-run\n",
                   statuses[i].state.id, statuses[i].foz_hash_groups,
                   statuses[i].foz_stale_files, stale_s, statuses[i].foz_active_hash,
                   statuses[i].state.id);
        }
    }
    return 0;
}

static int cmd_list(int argc, char **argv) {
    bool json = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--json") == 0)
            json = true;
        else {
            fprintf(stderr, "shader-rewarm list: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    sr_gpu_t gpu;
    sr_detect_gpu(&gpu);
    char ids[SR_MAX_GAMES][SR_MAX_ID];
    size_t count = sr_list_game_ids(ids, SR_MAX_GAMES);

    if (json) {
        fputs("[\n", stdout);
        for (size_t i = 0; i < count; i++) {
            sr_game_status_t gs;
            sr_compute_status(ids[i], &gpu, &gs);
            print_game_status_json(stdout, &gs);
            fputs(i + 1 < count ? ",\n" : "\n", stdout);
        }
        fputs("]\n", stdout);
        return 0;
    }

    for (size_t i = 0; i < count; i++) {
        sr_game_status_t gs;
        sr_compute_status(ids[i], &gpu, &gs);
        char foz_s[24];
        fmt_bytes(gs.foz_bytes, foz_s, sizeof(foz_s));
        printf("%s\t%s\t%s\t%s\n",
               gs.state.id, gs.status, foz_s,
               gs.state.name[0] ? gs.state.name : gs.state.id);
    }
    return 0;
}

static int cmd_prune(int argc, char **argv) {
    const char *target_id = NULL;
    bool all = false;
    bool dry_run = false;
    bool stale_foz = false;
    bool json = false;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--all") == 0)
            all = true;
        else if (strcmp(argv[i], "--dry-run") == 0)
            dry_run = true;
        else if (strcmp(argv[i], "--stale-foz") == 0)
            stale_foz = true;
        else if (strcmp(argv[i], "--json") == 0)
            json = true;
        else if (argv[i][0] != '-' && !target_id)
            target_id = argv[i];
        else {
            fprintf(stderr, "shader-rewarm prune: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    if (!all && !target_id) {
        fprintf(stderr, "shader-rewarm prune: specify <id> or --all\n");
        return 2;
    }
    if (target_id && !sr_validate_id(target_id)) {
        fprintf(stderr, "shader-rewarm prune: invalid id '%s'\n", target_id);
        return 2;
    }

    sr_gpu_t gpu;
    sr_detect_gpu(&gpu);

    char ids[SR_MAX_GAMES][SR_MAX_ID];
    size_t count = 0;
    if (all) {
        count = sr_list_game_ids(ids, SR_MAX_GAMES);
    } else {
        snprintf(ids[0], SR_MAX_ID, "%s", target_id);
        count = 1;
    }

    sr_prune_result_t results[SR_MAX_GAMES];
    uint64_t total_bytes = 0;
    size_t total_dirs = 0;
    uint64_t total_foz_bytes = 0;
    size_t total_foz_files = 0;
    bool all_ok = true;

    for (size_t i = 0; i < count; i++) {
        if (!sr_prune_game_cache(ids[i], &gpu, dry_run, &results[i]))
            all_ok = false;
        if (stale_foz) {
            if (!sr_prune_stale_foz(ids[i], dry_run, &results[i]))
                all_ok = false;
        }
        total_bytes += results[i].reclaimed_bytes;
        total_dirs += results[i].removed_dirs;
        total_foz_bytes += results[i].reclaimed_foz_bytes;
        total_foz_files += results[i].removed_foz_files;
    }

    if (json) {
        fputs("{\n", stdout);
        fprintf(stdout, "  \"dry_run\": %s,\n", dry_run ? "true" : "false");
        fprintf(stdout, "  \"stale_foz\": %s,\n", stale_foz ? "true" : "false");
        fprintf(stdout, "  \"removed_dirs\": %zu,\n", total_dirs);
        fprintf(stdout, "  \"reclaimed_bytes\": %llu,\n", (unsigned long long)total_bytes);
        fprintf(stdout, "  \"removed_foz_files\": %zu,\n", total_foz_files);
        fprintf(stdout, "  \"reclaimed_foz_bytes\": %llu,\n", (unsigned long long)total_foz_bytes);
        fputs("  \"games\": [\n", stdout);
        for (size_t i = 0; i < count; i++) {
            fputs("    { \"id\": ", stdout); sr_json_str(stdout, ids[i]);
            fprintf(stdout, ", \"removed_dirs\": %zu, \"reclaimed_bytes\": %llu, \"kept_hash\": ",
                    results[i].removed_dirs, (unsigned long long)results[i].reclaimed_bytes);
            sr_json_str(stdout, results[i].kept_hash);
            fprintf(stdout, ", \"removed_foz_files\": %zu, \"reclaimed_foz_bytes\": %llu, \"kept_foz_hash\": ",
                    results[i].removed_foz_files, (unsigned long long)results[i].reclaimed_foz_bytes);
            sr_json_str(stdout, results[i].kept_foz_hash);
            fputs(i + 1 < count ? " },\n" : " }\n", stdout);
        }
        fputs("  ]\n", stdout);
        fputs("}\n", stdout);
        return all_ok ? 0 : 1;
    }

    for (size_t i = 0; i < count; i++) {
        char sz[24];
        fmt_bytes(results[i].reclaimed_bytes, sz, sizeof(sz));
        printf("%s: %s %zu old-driver dir(s) (%s), kept %s",
               ids[i],
               dry_run ? "would prune" : "pruned",
               results[i].removed_dirs, sz,
               results[i].kept_hash[0] ? results[i].kept_hash : "-");
        if (stale_foz) {
            char fsz[24];
            fmt_bytes(results[i].reclaimed_foz_bytes, fsz, sizeof(fsz));
            printf("; %s %zu stale .foz file(s) (%s), kept %s",
                   dry_run ? "would prune" : "pruned",
                   results[i].removed_foz_files, fsz,
                   results[i].kept_foz_hash[0] ? results[i].kept_foz_hash : "-");
        }
        putchar('\n');
    }
    return all_ok ? 0 : 1;
}

static int cmd_rewarm(int argc, char **argv) {
    const char *target_id = NULL;
    bool all = false;
    bool json = false;
    sr_replay_opts_t opts;
    memset(&opts, 0, sizeof(opts));
    opts.device_index = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--all") == 0) {
            all = true;
        } else if (strcmp(argv[i], "--json") == 0) {
            json = true;
            opts.quiet = true;
        } else if (strcmp(argv[i], "--prune-old") == 0) {
            opts.prune_old = true;
        } else if (strcmp(argv[i], "--force") == 0) {
            opts.force = true;
        } else if (strcmp(argv[i], "--threads") == 0 && i + 1 < argc) {
            opts.threads = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--device-index") == 0 && i + 1 < argc) {
            opts.device_index = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--graphics-range") == 0 && i + 2 < argc) {
            opts.has_graphics_range = true;
            opts.graphics_start = atoi(argv[++i]);
            opts.graphics_end = atoi(argv[++i]);
        } else if (argv[i][0] != '-' && !target_id) {
            target_id = argv[i];
        } else {
            fprintf(stderr, "shader-rewarm rewarm: unknown option '%s'\n", argv[i]);
            return 2;
        }
    }

    if (!all && !target_id) {
        fprintf(stderr, "shader-rewarm rewarm: specify <id> or --all\n");
        return 2;
    }
    if (target_id && !sr_validate_id(target_id)) {
        fprintf(stderr, "shader-rewarm rewarm: invalid id '%s'\n", target_id);
        return 2;
    }

    char replay_bin[SR_MAX_PATH];
    if (!sr_find_fossilize_replay(replay_bin, sizeof(replay_bin))) {
        if (json) {
            fputs("{\"ok\":false,\"error\":\"fossilize_replay not found\"}\n", stdout);
        } else {
            fprintf(stderr, "shader-rewarm rewarm: fossilize_replay not found (install Steam or set SHADER_REWARM_REPLAY)\n");
        }
        return 1;
    }

    sr_gpu_t gpu;
    sr_detect_gpu(&gpu);

    char ids[SR_MAX_GAMES][SR_MAX_ID];
    size_t count = 0;
    if (all) {
        count = sr_list_game_ids(ids, SR_MAX_GAMES);
    } else {
        snprintf(ids[0], SR_MAX_ID, "%s", target_id);
        count = 1;
    }

    sr_replay_result_t results[SR_MAX_GAMES];
    bool overall_ok = true;

    for (size_t i = 0; i < count; i++) {
        memset(&results[i], 0, sizeof(results[i]));
        sr_game_status_t st;
        sr_compute_status(ids[i], &gpu, &st);

        if (all && strcmp(st.status, "no_foz") == 0) {
            results[i].ok = true;
            results[i].skipped_warm = true;
            continue;
        }
        if (all && !opts.force && strcmp(st.status, "warm") == 0 && !st.foz_newer_than_rewarm) {
            results[i].ok = true;
            results[i].skipped_warm = true;
            continue;
        }

        if (!opts.quiet) {
            if (st.foz_hash_groups > 1 && st.foz_stale_files > 0) {
                char stale_s[24];
                fmt_bytes(st.foz_stale_bytes, stale_s, sizeof(stale_s));
                fprintf(stderr,
                        "shader-rewarm: note: %s has %zu .foz hash groups (%zu file(s) / %s in older group(s); "
                        "run 'shader-rewarm prune %s --stale-foz --dry-run' if you changed renderer/VKD3D settings)\n",
                        ids[i], st.foz_hash_groups, st.foz_stale_files, stale_s, ids[i]);
            }
            fprintf(stderr, "shader-rewarm: rewarming %s (%s) on %s %s...\n",
                    ids[i], st.state.name[0] ? st.state.name : ids[i],
                    gpu.vendor, gpu.driver_version);
        }

        if (!sr_rewarm_game(ids[i], &gpu, replay_bin, &opts, &results[i]))
            overall_ok = false;
    }

    if (json) {
        fputs("{\n", stdout);
        fprintf(stdout, "  \"ok\": %s,\n", overall_ok ? "true" : "false");
        fputs("  \"driver_version\": ", stdout); sr_json_str(stdout, gpu.driver_version); fputs(",\n", stdout);
        fputs("  \"replay_bin\": ", stdout); sr_json_str(stdout, replay_bin); fputs(",\n", stdout);
        fputs("  \"results\": [\n", stdout);
        for (size_t i = 0; i < count; i++) {
            const sr_replay_result_t *r = &results[i];
            fputs("    {\n", stdout);
            fputs("      \"id\": ", stdout); sr_json_str(stdout, ids[i]); fputs(",\n", stdout);
            fprintf(stdout, "      \"ok\": %s,\n", r->ok ? "true" : "false");
            fprintf(stdout, "      \"skipped\": %s,\n", r->skipped_warm ? "true" : "false");
            fprintf(stdout, "      \"used_blacklist_fallback\": %s,\n", r->used_blacklist_fallback ? "true" : "false");
            fprintf(stdout, "      \"exit_code\": %d,\n", r->exit_code);
            fprintf(stdout, "      \"duration_ms\": %llu,\n", (unsigned long long)r->duration_ms);
            fprintf(stdout, "      \"graphics_pipelines\": %llu,\n", (unsigned long long)r->graphics_pipelines);
            fprintf(stdout, "      \"compute_pipelines\": %llu,\n", (unsigned long long)r->compute_pipelines);
            fprintf(stdout, "      \"raytracing_pipelines\": %llu,\n", (unsigned long long)r->raytracing_pipelines);
            fprintf(stdout, "      \"prewarm_bytes\": %llu,\n", (unsigned long long)r->prewarm_bytes);
            fprintf(stdout, "      \"cleaned_live_files\": %zu,\n", r->cleaned_live_files);
            fprintf(stdout, "      \"cleaned_live_bytes\": %llu,\n", (unsigned long long)r->cleaned_live_bytes);
            fputs("      \"driver_hash\": ", stdout); sr_json_str(stdout, r->driver_hash); fputs(",\n", stdout);
            fputs("      \"gpu_hash\": ", stdout); sr_json_str(stdout, r->gpu_hash); fputs(",\n", stdout);
            fprintf(stdout, "      \"pruned_dirs\": %zu,\n", r->pruned_dirs);
            fprintf(stdout, "      \"pruned_bytes\": %llu,\n", (unsigned long long)r->pruned_bytes);
            fputs("      \"error\": ", stdout); sr_json_str(stdout, r->error); fputs("\n", stdout);
            fputs(i + 1 < count ? "    },\n" : "    }\n", stdout);
        }
        fputs("  ]\n", stdout);
        fputs("}\n", stdout);
        return overall_ok ? 0 : 1;
    }

    for (size_t i = 0; i < count; i++) {
        const sr_replay_result_t *r = &results[i];
        if (r->skipped_warm) {
            printf("%s: already warm (skipped)\n", ids[i]);
        } else if (r->ok) {
            char pw_s[24], pr_s[24];
            fmt_bytes(r->prewarm_bytes, pw_s, sizeof(pw_s));
            fmt_bytes(r->pruned_bytes, pr_s, sizeof(pr_s));
            printf("%s: warmed %llu gfx / %llu comp / %llu rt pipelines in %.2fs (%s)%s",
                   ids[i],
                   (unsigned long long)r->graphics_pipelines,
                   (unsigned long long)r->compute_pipelines,
                   (unsigned long long)r->raytracing_pipelines,
                   (double)r->duration_ms / 1000.0,
                   pw_s,
                   r->used_blacklist_fallback ? " [blacklist fallback]" : "");
            if (r->cleaned_live_files > 0) {
                char cl_s[24];
                fmt_bytes(r->cleaned_live_bytes, cl_s, sizeof(cl_s));
                printf(" [cleaned %zu orphaned live shard(s), %s]", r->cleaned_live_files, cl_s);
            }
            if (r->pruned_dirs > 0)
                printf(" [pruned %zu old dir(s), %s]", r->pruned_dirs, pr_s);
            putchar('\n');
        } else {
            fprintf(stderr, "%s: FAILED: %s\n", ids[i], r->error);
        }
    }
    return overall_ok ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage();
        return 2;
    }
    const char *cmd = argv[1];
    if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "-V") == 0) {
        printf("shader-rewarm %s\n", SR_VERSION);
        return 0;
    }
    if (strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0 || strcmp(cmd, "help") == 0) {
        print_usage();
        return 0;
    }
    if (strcmp(cmd, "run") == 0)
        return cmd_run(argc - 1, argv + 1);
    if (strcmp(cmd, "rewarm") == 0)
        return cmd_rewarm(argc - 1, argv + 1);
    if (strcmp(cmd, "status") == 0)
        return cmd_status(argc - 1, argv + 1);
    if (strcmp(cmd, "prune") == 0)
        return cmd_prune(argc - 1, argv + 1);
    if (strcmp(cmd, "list") == 0)
        return cmd_list(argc - 1, argv + 1);

    fprintf(stderr, "shader-rewarm: unknown command '%s'\n", cmd);
    print_usage();
    return 2;
}

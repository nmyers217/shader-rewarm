#define _GNU_SOURCE
#include "shader_rewarm.h"

#include <ctype.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *vendor_from_id(uint32_t vid) {
    switch (vid) {
        case 0x10de: return "nvidia";
        case 0x1002: return "amd";
        case 0x8086: return "intel";
        default:     return "other";
    }
}

static bool dmem_key_matches_bdf(const char *key, const char *bdf) {
    if (!key || !bdf || !bdf[0])
        return false;
    const char *colon = strchr(bdf, ':');
    const char *needle = colon ? (colon + 1) : bdf;
    const char *hit = strstr(key, needle);
    if (!hit || hit == key || *(hit - 1) != ':')
        return false;
    char after = hit[strlen(needle)];
    return after == '/' || after == '\0';
}

static uint64_t lookup_dmem_capacity(const char *bdf) {
    char buf[4096];
    if (!sr_read_file("/sys/fs/cgroup/dmem.capacity", buf, sizeof(buf)))
        return 0;
    uint64_t best = 0;
    char *save = NULL;
    for (char *line = strtok_r(buf, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char key[128];
        unsigned long long val = 0;
        if (sscanf(line, "%127s %llu", key, &val) == 2 && dmem_key_matches_bdf(key, bdf)) {
            if ((uint64_t)val > best)
                best = (uint64_t)val;
        }
    }
    return best;
}

static bool find_vk_icd_for_vendor(uint32_t vendor_id, char *out, size_t cap) {
    out[0] = '\0';
    const char *needle = NULL;
    if (vendor_id == 0x10de)
        needle = "nvidia";
    else if (vendor_id == 0x1002)
        needle = "radeon";
    else if (vendor_id == 0x8086)
        needle = "intel";
    else
        return false;

    const char *dirs[] = { "/etc/vulkan/icd.d", "/usr/share/vulkan/icd.d", "/usr/local/share/vulkan/icd.d" };
    for (size_t i = 0; i < 3; i++) {
        DIR *d = opendir(dirs[i]);
        if (!d)
            continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            size_t len = strlen(de->d_name);
            if (len < 6 || strcmp(de->d_name + len - 5, ".json") != 0)
                continue;
            if (!strstr(de->d_name, needle))
                continue;
            /* Prefer 64-bit ICD when both i686 and x86_64 exist */
            if (strstr(de->d_name, "i686") || strstr(de->d_name, "i386") || strstr(de->d_name, "32"))
                continue;
            int n = snprintf(out, cap, "%s/%s", dirs[i], de->d_name);
            if (n > 0 && (size_t)n < cap) {
                closedir(d);
                return true;
            }
        }
        closedir(d);
    }
    return false;
}

static void detect_nvidia_driver_version(char *out, size_t cap) {
    out[0] = '\0';
    char buf[512];
    if (sr_read_file("/sys/module/nvidia/version", buf, sizeof(buf))) {
        sr_trim(buf);
        if (buf[0]) {
            snprintf(out, cap, "%s", buf);
            return;
        }
    }
    if (sr_read_file("/proc/driver/nvidia/version", buf, sizeof(buf))) {
        const char *p = strstr(buf, "Kernel Module");
        if (p) {
            p += 13;
            while (*p && isspace((unsigned char)*p))
                p++;
            size_t i = 0;
            while (*p && !isspace((unsigned char)*p) && i + 1 < cap)
                out[i++] = *p++;
            out[i] = '\0';
        }
    }
}

static void detect_mesa_driver_version(const char *vk_icd, char *out, size_t cap) {
    out[0] = '\0';
    char json[2048];
    char api_ver[64] = "";
    char lib_path[SR_MAX_PATH] = "";

    if (vk_icd && vk_icd[0] && sr_read_file(vk_icd, json, sizeof(json))) {
        sr_json_get_str(json, "api_version", api_ver, sizeof(api_ver));
        sr_json_get_str(json, "library_path", lib_path, sizeof(lib_path));
    }

    struct stat st;
    bool have_stat = false;
    if (lib_path[0]) {
        if (lib_path[0] == '/') {
            have_stat = (stat(lib_path, &st) == 0);
        } else {
            const char *lib_dirs[] = {
                "/usr/lib",
                "/usr/lib64",
                "/usr/lib/x86_64-linux-gnu",
                "/lib64",
                "/lib/x86_64-linux-gnu"
            };
            for (size_t i = 0; i < 5; i++) {
                char full[SR_MAX_PATH];
                snprintf(full, sizeof(full), "%s/%s", lib_dirs[i], lib_path);
                if (stat(full, &st) == 0) {
                    have_stat = true;
                    break;
                }
            }
        }
    }

    if (have_stat) {
        snprintf(out, cap, "mesa-%s-%llu-%llu",
                 api_ver[0] ? api_ver : "vk",
                 (unsigned long long)st.st_mtime,
                 (unsigned long long)st.st_size);
    } else if (api_ver[0]) {
        snprintf(out, cap, "mesa-%s", api_ver);
    } else {
        snprintf(out, cap, "mesa-unknown");
    }
}

void sr_detect_gpu(sr_gpu_t *gpu) {
    memset(gpu, 0, sizeof(*gpu));
    snprintf(gpu->vendor, sizeof(gpu->vendor), "unknown");

    DIR *d = opendir("/sys/class/drm");
    if (d) {
        uint64_t best_score = 0;
        bool have_best = false;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "card", 4) != 0)
                continue;
            if (strchr(de->d_name, '-') != NULL || !isdigit((unsigned char)de->d_name[4]))
                continue;

            char dev_link[SR_MAX_PATH], target[SR_MAX_PATH], p[SR_MAX_PATH];
            snprintf(dev_link, sizeof(dev_link), "/sys/class/drm/%s/device", de->d_name);
            ssize_t n = readlink(dev_link, target, sizeof(target) - 1);
            if (n <= 0)
                continue;
            target[n] = '\0';
            const char *bdf = strrchr(target, '/');
            bdf = bdf ? (bdf + 1) : target;

            uint32_t vid = 0, did = 0;
            snprintf(p, sizeof(p), "%s/vendor", dev_link);
            if (!sr_read_hex_u32(p, &vid))
                continue;
            snprintf(p, sizeof(p), "%s/device", dev_link);
            sr_read_hex_u32(p, &did);

            uint64_t vram = 0;
            snprintf(p, sizeof(p), "%s/mem_info_vram_total", dev_link);
            sr_read_u64(p, &vram);
            uint64_t dmem_cap = lookup_dmem_capacity(bdf);
            if (dmem_cap > vram)
                vram = dmem_cap;

            uint64_t score = vram;
            if (vid == 0x10de && score == 0)
                score = 1ULL << 32;
            uint64_t boot_vga = 1;
            snprintf(p, sizeof(p), "%s/boot_vga", dev_link);
            sr_read_u64(p, &boot_vga);
            if (boot_vga == 0 && score == 0)
                score = 1ULL << 30; /* discrete non-boot GPU preference */

            if (!have_best || score > best_score) {
                have_best = true;
                best_score = score;
                gpu->vendor_id = vid;
                gpu->device_id = did;
                snprintf(gpu->vendor, sizeof(gpu->vendor), "%s", vendor_from_id(vid));
                snprintf(gpu->pci_bdf, sizeof(gpu->pci_bdf), "%s", bdf);
            }
        }
        closedir(d);
    }

    gpu->is_nvidia = (gpu->vendor_id == 0x10de);
    gpu->is_mesa   = (gpu->vendor_id == 0x1002 || gpu->vendor_id == 0x8086);
    find_vk_icd_for_vendor(gpu->vendor_id, gpu->vk_icd, sizeof(gpu->vk_icd));

    if (gpu->is_nvidia) {
        detect_nvidia_driver_version(gpu->driver_version, sizeof(gpu->driver_version));
    } else if (gpu->is_mesa) {
        detect_mesa_driver_version(gpu->vk_icd, gpu->driver_version, sizeof(gpu->driver_version));
    }
    if (!gpu->driver_version[0])
        snprintf(gpu->driver_version, sizeof(gpu->driver_version), "unknown");
}

static bool is_exec_file(const char *path) {
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISREG(st.st_mode) && access(path, X_OK) == 0;
}

static bool find_in_path(const char *name, char *out, size_t cap) {
    const char *path_env = getenv("PATH");
    if (!path_env || !path_env[0])
        return false;
    char *copy = strdup(path_env);
    if (!copy)
        return false;
    char *save = NULL;
    for (char *dir = strtok_r(copy, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
        if (!dir[0])
            continue;
        char cand[SR_MAX_PATH];
        int n = snprintf(cand, sizeof(cand), "%s/%s", dir, name);
        if (n > 0 && (size_t)n < sizeof(cand) && is_exec_file(cand)) {
            if ((size_t)n < cap) {
                memcpy(out, cand, (size_t)n + 1);
                free(copy);
                return true;
            }
        }
    }
    free(copy);
    return false;
}

bool sr_find_fossilize_replay(char *out, size_t cap) {
    out[0] = '\0';

    const char *override = getenv("SHADER_REWARM_REPLAY");
    if (override && override[0]) {
        char exp[SR_MAX_PATH];
        sr_expand_home(override, exp, sizeof(exp));
        if (is_exec_file(exp)) {
            snprintf(out, cap, "%s", exp);
            return true;
        }
    }

    if (find_in_path("fossilize_replay", out, cap) || find_in_path("fossilize-replay", out, cap))
        return true;

    const char *home = getenv("HOME");
    if (home && home[0]) {
        const char *steam_rel[] = {
            ".local/share/Steam/ubuntu12_64/fossilize_replay",
            ".steam/steam/ubuntu12_64/fossilize_replay",
            ".steam/debian-installation/ubuntu12_64/fossilize_replay",
            ".var/app/com.valvesoftware.Steam/.local/share/Steam/ubuntu12_64/fossilize_replay"
        };
        for (size_t i = 0; i < 4; i++) {
            char cand[SR_MAX_PATH];
            int n = snprintf(cand, sizeof(cand), "%s/%s", home, steam_rel[i]);
            if (n > 0 && (size_t)n < sizeof(cand) && is_exec_file(cand)) {
                snprintf(out, cap, "%s", cand);
                return true;
            }
        }
    }

    const char *sys_cands[] = { "/usr/bin/fossilize_replay", "/usr/bin/fossilize-replay" };
    for (size_t i = 0; i < 2; i++) {
        if (is_exec_file(sys_cands[i])) {
            snprintf(out, cap, "%s", sys_cands[i]);
            return true;
        }
    }
    return false;
}

bool sr_find_fossilize_layer(char *out, size_t cap) {
    out[0] = '\0';
    struct stat st;

    const char *xdg = getenv("XDG_DATA_HOME");
    if (xdg && xdg[0] == '/') {
        char cand[SR_MAX_PATH];
        snprintf(cand, sizeof(cand), "%s/vulkan/implicit_layer.d/steamfossilize_x86_64.json", xdg);
        if (stat(cand, &st) == 0 && S_ISREG(st.st_mode)) {
            snprintf(out, cap, "%s", cand);
            return true;
        }
    }

    const char *home = getenv("HOME");
    if (home && home[0]) {
        const char *rel[] = {
            ".local/share/vulkan/implicit_layer.d/steamfossilize_x86_64.json",
            ".var/app/com.valvesoftware.Steam/.local/share/vulkan/implicit_layer.d/steamfossilize_x86_64.json"
        };
        for (size_t i = 0; i < 2; i++) {
            char cand[SR_MAX_PATH];
            snprintf(cand, sizeof(cand), "%s/%s", home, rel[i]);
            if (stat(cand, &st) == 0 && S_ISREG(st.st_mode)) {
                snprintf(out, cap, "%s", cand);
                return true;
            }
        }
    }

    const char *sys[] = {
        "/usr/share/vulkan/implicit_layer.d/steamfossilize_x86_64.json",
        "/etc/vulkan/implicit_layer.d/steamfossilize_x86_64.json"
    };
    for (size_t i = 0; i < 2; i++) {
        if (stat(sys[i], &st) == 0 && S_ISREG(st.st_mode)) {
            snprintf(out, cap, "%s", sys[i]);
            return true;
        }
    }
    return false;
}

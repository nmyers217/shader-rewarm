#ifndef SHADER_REWARM_H
#define SHADER_REWARM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define SR_VERSION       "0.1.3"
#define SR_MAX_PATH      1024
#define SR_MAX_ID        128
#define SR_MAX_NAME      256
#define SR_MAX_GAMES     128
#define SR_MAX_FOZ       256
#define SR_MAX_HASH_DIRS 64

typedef struct {
    char     vendor[16];          /* "nvidia", "amd", "intel", "other" */
    uint32_t vendor_id;
    uint32_t device_id;
    char     pci_bdf[32];
    char     driver_version[128]; /* e.g. "620.85.02" or "mesa-1.4.363-..." */
    char     vk_icd[SR_MAX_PATH]; /* dGPU Vulkan ICD json path, if discovered */
    bool     is_nvidia;
    bool     is_mesa;
} sr_gpu_t;

typedef struct {
    char     id[SR_MAX_ID];
    char     name[SR_MAX_NAME];
    char     cache_dir[SR_MAX_PATH];
    char     driver_version[128];
    char     active_cache_hash[64];
    uint64_t last_rewarm_ts;
    uint64_t last_run_ts;
    uint64_t pipelines_graphics;
    uint64_t pipelines_compute;
    uint64_t pipelines_raytracing;
    uint64_t rewarm_ms;
} sr_game_state_t;

typedef struct {
    sr_game_state_t state;
    char            status[16]; /* "warm", "stale", "unwarmed", "no_foz" */
    size_t          foz_count;
    uint64_t        foz_bytes;
    uint64_t        foz_newest_mtime;
    uint64_t        active_cache_bytes;
    uint64_t        dead_cache_bytes;
    size_t          dead_cache_dirs;
    char            active_driver_hash[64];
    bool            prewarm_present;
    uint64_t        prewarm_bytes;
    bool            foz_newer_than_rewarm;
    size_t          foz_hash_groups;
    size_t          foz_stale_files;
    uint64_t        foz_stale_bytes;
    char            foz_active_hash[24];
} sr_game_status_t;

typedef struct {
    int  threads;
    int  device_index;
    bool prune_old;
    bool force;
    bool quiet;
    bool has_graphics_range;
    int  graphics_start;
    int  graphics_end;
} sr_replay_opts_t;

typedef struct {
    bool     ok;
    bool     skipped_warm;
    bool     used_blacklist_fallback;
    int      exit_code;
    uint64_t duration_ms;
    uint64_t graphics_pipelines;
    uint64_t compute_pipelines;
    uint64_t raytracing_pipelines;
    uint64_t prewarm_bytes;
    size_t   cleaned_live_files;
    uint64_t cleaned_live_bytes;
    uint64_t pruned_bytes;
    size_t   pruned_dirs;
    char     driver_hash[64];
    char     gpu_hash[64];
    char     error[256];
} sr_replay_result_t;

typedef struct {
    size_t   removed_dirs;
    uint64_t reclaimed_bytes;
    size_t   removed_foz_files;
    uint64_t reclaimed_foz_bytes;
    bool     dry_run;
    char     kept_hash[64];
    char     kept_foz_hash[24];
} sr_prune_result_t;

/* util.c */
bool     sr_read_file(const char *path, char *buf, size_t cap);
bool     sr_write_file_atomic(const char *path, const char *data, size_t len);
void     sr_trim(char *s);
void     sr_expand_home(const char *in, char *out, size_t cap);
bool     sr_read_u64(const char *path, uint64_t *out);
bool     sr_read_hex_u32(const char *path, uint32_t *out);
bool     sr_mkdir_p(const char *path);
void     sr_set_nocow(const char *path);
bool     sr_validate_id(const char *id);
void     sr_sanitize_app_name(const char *id, char *out, size_t cap);
void     sr_json_str(FILE *f, const char *s);
bool     sr_json_get_str(const char *json, const char *key, char *out, size_t cap);
bool     sr_json_get_u64(const char *json, const char *key, uint64_t *out);
bool     sr_data_root(char *out, size_t cap);
bool     sr_cache_root(char *out, size_t cap);
uint64_t sr_dir_size_bytes(const char *dir);
uint64_t sr_dir_newest_mtime(const char *dir);
bool     sr_rm_rf(const char *path);
uint64_t sr_monotonic_ms(void);
int      sr_nproc(void);
bool     sr_is_hex32(const char *s);

/* gpu.c */
void sr_detect_gpu(sr_gpu_t *gpu);
bool sr_find_fossilize_replay(char *out, size_t cap);
bool sr_find_fossilize_layer(char *out, size_t cap);

/* store.c */
bool   sr_game_data_dir(const char *id, char *out, size_t cap);
bool   sr_game_foz_dir(const char *id, char *out, size_t cap);
bool   sr_game_default_cache_dir(const char *id, char *out, size_t cap);
bool   sr_load_state(const char *id, sr_game_state_t *st);
bool   sr_save_state(const sr_game_state_t *st);
size_t sr_list_game_ids(char ids[][SR_MAX_ID], size_t max_ids);
size_t sr_collect_foz_files(const char *game_dir, char paths[][SR_MAX_PATH], size_t max_paths,
                            uint64_t *total_bytes, uint64_t *newest_mtime);
void   sr_inspect_nvidia_cache(const char *cache_dir, const char *id,
                               const sr_game_state_t *state, const sr_gpu_t *gpu,
                               sr_game_status_t *out);
void   sr_compute_status(const char *id, const sr_gpu_t *gpu, sr_game_status_t *out);
bool   sr_prune_game_cache(const char *id, const sr_gpu_t *gpu, bool dry_run, sr_prune_result_t *res);
bool   sr_prune_stale_foz(const char *id, bool dry_run, sr_prune_result_t *res);

/* replay.c */
bool sr_rewarm_game(const char *id, const sr_gpu_t *gpu, const char *replay_bin,
                    const sr_replay_opts_t *opts, sr_replay_result_t *res);

#endif /* SHADER_REWARM_H */

#include "tex_replace.h"
#include "recomp_log.h"
#include "recomp_overlay.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define DK2_MKDIR(p) _mkdir(p)
#else
#define DK2_MKDIR(p) mkdir((p), 0755)
#endif

typedef struct TexEntry {
    bool      used;
    uint64_t  hash;
    char     *path;
    bool      load_attempted;
    uint32_t  w;
    uint32_t  h;
    uint32_t *rgba;
    /* Optional companion Normal+Roughness map (<hash>_nrm.png) */
    char     *nrm_path;
    bool      nrm_load_attempted;
    uint32_t  nrm_w;
    uint32_t  nrm_h;
    uint32_t *nrm_rgba;
} TexEntry;

typedef struct HashSet {
    uint64_t *keys;
    uint8_t  *used;
    size_t    cap;
    size_t    count;
} HashSet;

static bool      g_initialized     = false;
static char      g_base_dir[1024]  = "textures";
static char      g_replace_dir[1100];
static char      g_dump_dir[1100];

static TexEntry *g_table           = NULL;
static size_t    g_table_cap       = 0;
static size_t    g_table_count     = 0;

static HashSet   g_dumped          = {0};
static bool      g_dump_dir_ready  = false;

static uint32_t  g_stat_indexed_nrm = 0;
static uint32_t  g_stat_loaded      = 0;
static uint32_t  g_stat_loaded_nrm  = 0;
static uint32_t  g_stat_replaced    = 0;
static uint32_t  g_stat_dumped      = 0;

static uint64_t tex_hash_rgba(uint32_t w, uint32_t h, const uint32_t *rgba) {
    uint64_t hval = 14695981039346656037ULL; /* FNV-1a 64-bit offset basis */
    hval ^= (uint64_t)w;
    hval *= 1099511628211ULL;
    hval ^= (uint64_t)h;
    hval *= 1099511628211ULL;
    const uint8_t *bytes = (const uint8_t *)rgba;
    size_t n = (size_t)w * (size_t)h * 4u;
    /* Process 8 bytes at a time for speed */
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t chunk;
        memcpy(&chunk, bytes + i, 8);
        hval ^= chunk;
        hval *= 1099511628211ULL;
    }
    for (; i < n; i++) {
        hval ^= bytes[i];
        hval *= 1099511628211ULL;
    }
    return hval;
}

static bool mkdir_p(const char *dir) {
    char tmp[1100];
    size_t len = strlen(dir);
    if (len == 0 || len >= sizeof(tmp)) return false;
    memcpy(tmp, dir, len + 1);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            DK2_MKDIR(tmp);
            *p = saved;
        }
    }
    if (DK2_MKDIR(tmp) == 0 || errno == EEXIST) return true;
    struct stat st;
    return (stat(tmp, &st) == 0 && S_ISDIR(st.st_mode));
}

static bool hashset_contains_or_insert(HashSet *hs, uint64_t key) {
    if (hs->cap == 0 || (hs->count + 1) * 10 >= hs->cap * 7) {
        size_t new_cap = hs->cap ? hs->cap * 2 : 1024;
        uint64_t *nk = (uint64_t *)calloc(new_cap, sizeof(uint64_t));
        uint8_t  *nu = (uint8_t *)calloc(new_cap, sizeof(uint8_t));
        if (!nk || !nu) {
            free(nk);
            free(nu);
            return false;
        }
        size_t mask = new_cap - 1;
        for (size_t i = 0; i < hs->cap; i++) {
            if (hs->used[i]) {
                size_t slot = (size_t)(hs->keys[i] ^ (hs->keys[i] >> 32)) & mask;
                while (nu[slot]) slot = (slot + 1) & mask;
                nu[slot] = 1;
                nk[slot] = hs->keys[i];
            }
        }
        free(hs->keys);
        free(hs->used);
        hs->keys = nk;
        hs->used = nu;
        hs->cap  = new_cap;
    }
    size_t mask = hs->cap - 1;
    size_t slot = (size_t)(key ^ (key >> 32)) & mask;
    while (hs->used[slot]) {
        if (hs->keys[slot] == key) return true; /* already present */
        slot = (slot + 1) & mask;
    }
    hs->used[slot] = 1;
    hs->keys[slot] = key;
    hs->count++;
    return false; /* newly inserted */
}

static void table_grow(void) {
    size_t new_cap = g_table_cap ? g_table_cap * 2 : 256;
    TexEntry *nt = (TexEntry *)calloc(new_cap, sizeof(TexEntry));
    if (!nt) return;
    size_t mask = new_cap - 1;
    for (size_t i = 0; i < g_table_cap; i++) {
        if (g_table[i].used) {
            size_t slot = (size_t)(g_table[i].hash ^ (g_table[i].hash >> 32)) & mask;
            while (nt[slot].used) slot = (slot + 1) & mask;
            nt[slot] = g_table[i];
        }
    }
    free(g_table);
    g_table = nt;
    g_table_cap = new_cap;
}

static void table_insert(uint64_t hash, const char *path, bool is_normal) {
    if (g_table_cap == 0 || (g_table_count + 1) * 10 >= g_table_cap * 7) {
        table_grow();
    }
    if (!g_table) return;
    size_t mask = g_table_cap - 1;
    size_t slot = (size_t)(hash ^ (hash >> 32)) & mask;
    while (g_table[slot].used) {
        if (g_table[slot].hash == hash) {
            if (is_normal) {
                if (!g_table[slot].nrm_path) g_stat_indexed_nrm++;
                free(g_table[slot].nrm_path);
                g_table[slot].nrm_path = strdup(path);
            } else {
                free(g_table[slot].path);
                g_table[slot].path = strdup(path);
            }
            return;
        }
        slot = (slot + 1) & mask;
    }
    g_table[slot].used = true;
    g_table[slot].hash = hash;
    if (is_normal) {
        g_table[slot].nrm_path = strdup(path);
        g_stat_indexed_nrm++;
    } else {
        g_table[slot].path = strdup(path);
    }
    g_table_count++;
}

static TexEntry *table_find(uint64_t hash) {
    if (!g_table || g_table_cap == 0) return NULL;
    size_t mask = g_table_cap - 1;
    size_t slot = (size_t)(hash ^ (hash >> 32)) & mask;
    while (g_table[slot].used) {
        if (g_table[slot].hash == hash) return &g_table[slot];
        slot = (slot + 1) & mask;
    }
    return NULL;
}

static void table_clear(void) {
    if (g_table) {
        for (size_t i = 0; i < g_table_cap; i++) {
            if (g_table[i].used) {
                free(g_table[i].path);
                free(g_table[i].rgba);
                free(g_table[i].nrm_path);
                free(g_table[i].nrm_rgba);
            }
        }
        free(g_table);
        g_table = NULL;
    }
    g_table_cap        = 0;
    g_table_count      = 0;
    g_stat_indexed_nrm = 0;
    g_stat_loaded      = 0;
    g_stat_loaded_nrm  = 0;
}

static bool parse_hash_filename(const char *name, uint64_t *out_hash, bool *out_is_normal) {
    size_t len = strlen(name);
    if (len < 20) return false; /* at least 16 hex digits + ".png" */
    if (strcasecmp(name + len - 4, ".png") != 0) return false;
    uint64_t h = 0;
    for (int i = 0; i < 16; i++) {
        char ch = name[i];
        uint64_t d;
        if (ch >= '0' && ch <= '9')      d = (uint64_t)(ch - '0');
        else if (ch >= 'a' && ch <= 'f') d = (uint64_t)(ch - 'a' + 10);
        else if (ch >= 'A' && ch <= 'F') d = (uint64_t)(ch - 'A' + 10);
        else return false;
        h = (h << 4) | d;
    }
    /* Next char after 16 hex digits must be '.', '_', or '-' */
    char sep = name[16];
    if (sep != '.' && sep != '_' && sep != '-') return false;
    *out_hash = h;
    *out_is_normal = (len >= 24 && strcasecmp(name + len - 8, "_nrm.png") == 0);
    return true;
}

static void scan_dir_recursive(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char full[1400];
        snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            scan_dir_recursive(full);
        } else if (S_ISREG(st.st_mode)) {
            uint64_t h = 0;
            bool is_nrm = false;
            if (parse_hash_filename(ent->d_name, &h, &is_nrm)) {
                table_insert(h, full, is_nrm);
            }
        }
    }
    closedir(d);
}

static uint32_t *load_png_rgba(const char *path, uint32_t *out_w, uint32_t *out_h) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;

    png_byte sig[8];
    if (fread(sig, 1, 8, fp) != 8 || png_sig_cmp(sig, 0, 8) != 0) {
        fclose(fp);
        return NULL;
    }

    png_structp png_ptr = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png_ptr) {
        fclose(fp);
        return NULL;
    }
    png_infop info_ptr = png_create_info_struct(png_ptr);
    if (!info_ptr) {
        png_destroy_read_struct(&png_ptr, NULL, NULL);
        fclose(fp);
        return NULL;
    }

    uint32_t *pixels = NULL;
    png_bytep *rows = NULL;
    if (setjmp(png_jmpbuf(png_ptr))) {
        free(rows);
        free(pixels);
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        fclose(fp);
        return NULL;
    }

    png_init_io(png_ptr, fp);
    png_set_sig_bytes(png_ptr, 8);
    png_read_info(png_ptr, info_ptr);

    png_uint_32 w = png_get_image_width(png_ptr, info_ptr);
    png_uint_32 h = png_get_image_height(png_ptr, info_ptr);
    int color_type = png_get_color_type(png_ptr, info_ptr);
    int bit_depth  = png_get_bit_depth(png_ptr, info_ptr);

    if (w == 0 || h == 0 || w > 4096 || h > 4096) {
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        fclose(fp);
        return NULL;
    }

    if (bit_depth == 16) png_set_strip_16(png_ptr);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png_ptr);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png_ptr);
    if (png_get_valid(png_ptr, info_ptr, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png_ptr);
    if (color_type == PNG_COLOR_TYPE_RGB ||
        color_type == PNG_COLOR_TYPE_GRAY ||
        color_type == PNG_COLOR_TYPE_PALETTE) {
        png_set_filler(png_ptr, 0xFF, PNG_FILLER_AFTER);
    }
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png_ptr);
    }
    png_read_update_info(png_ptr, info_ptr);

    pixels = (uint32_t *)malloc((size_t)w * (size_t)h * 4u);
    rows   = (png_bytep *)malloc((size_t)h * sizeof(png_bytep));
    if (!pixels || !rows) {
        free(rows);
        free(pixels);
        png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
        fclose(fp);
        return NULL;
    }
    for (png_uint_32 y = 0; y < h; y++) {
        rows[y] = (png_bytep)(pixels + (size_t)y * (size_t)w);
    }
    png_read_image(png_ptr, rows);
    png_read_end(png_ptr, NULL);

    free(rows);
    png_destroy_read_struct(&png_ptr, &info_ptr, NULL);
    fclose(fp);

    *out_w = (uint32_t)w;
    *out_h = (uint32_t)h;
    return pixels;
}

static bool save_png_rgba(const char *path, uint32_t w, uint32_t h, const uint32_t *rgba) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;

    png_structp png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png_ptr) {
        fclose(fp);
        return false;
    }
    png_infop info_ptr = png_create_info_struct(png_ptr);
    if (!info_ptr) {
        png_destroy_write_struct(&png_ptr, NULL);
        fclose(fp);
        return false;
    }

    png_bytep *rows = NULL;
    if (setjmp(png_jmpbuf(png_ptr))) {
        free(rows);
        png_destroy_write_struct(&png_ptr, &info_ptr);
        fclose(fp);
        return false;
    }

    png_init_io(png_ptr, fp);
    png_set_IHDR(png_ptr, info_ptr, w, h, 8, PNG_COLOR_TYPE_RGBA,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png_ptr, info_ptr);

    rows = (png_bytep *)malloc((size_t)h * sizeof(png_bytep));
    if (!rows) {
        png_destroy_write_struct(&png_ptr, &info_ptr);
        fclose(fp);
        return false;
    }
    for (uint32_t y = 0; y < h; y++) {
        rows[y] = (png_bytep)(rgba + (size_t)y * (size_t)w);
    }
    png_write_image(png_ptr, rows);
    png_write_end(png_ptr, NULL);

    free(rows);
    png_destroy_write_struct(&png_ptr, &info_ptr);
    fclose(fp);
    return true;
}

void tex_replace_init(void) {
    if (g_initialized) return;
    g_initialized = true;

    const char *env_dir = getenv("DK2_TEX_DIR");
    if (env_dir && *env_dir) {
        snprintf(g_base_dir, sizeof(g_base_dir), "%s", env_dir);
    } else {
        snprintf(g_base_dir, sizeof(g_base_dir), "textures");
    }
    snprintf(g_replace_dir, sizeof(g_replace_dir), "%s/replace", g_base_dir);
    snprintf(g_dump_dir, sizeof(g_dump_dir), "%s/dump", g_base_dir);

    scan_dir_recursive(g_replace_dir);
    if (g_table_count > 0) {
        LOG_INFO("tex-replace", "Indexed %zu replacement texture(s) from '%s'",
                 g_table_count, g_replace_dir);
    }
}

void tex_replace_reload(void) {
    if (!g_initialized) {
        tex_replace_init();
        return;
    }
    table_clear();
    scan_dir_recursive(g_replace_dir);
    LOG_INFO("tex-replace", "Rescanned '%s': %zu replacement texture(s)",
             g_replace_dir, g_table_count);
}

void tex_replace_shutdown(void) {
    table_clear();
    free(g_dumped.keys);
    free(g_dumped.used);
    memset(&g_dumped, 0, sizeof(g_dumped));
    g_initialized = false;
}

bool tex_replace_process_ex(uint32_t w, uint32_t h, const uint32_t *rgba,
                            uint32_t *out_w, uint32_t *out_h, const uint32_t **out_rgba,
                            uint32_t *out_nrm_w, uint32_t *out_nrm_h, const uint32_t **out_nrm_rgba) {
    *out_w    = w;
    *out_h    = h;
    *out_rgba = rgba;
    if (out_nrm_w)    *out_nrm_w    = 0;
    if (out_nrm_h)    *out_nrm_h    = 0;
    if (out_nrm_rgba) *out_nrm_rgba = NULL;

    if (!rgba || w == 0 || h == 0) return false;
    if (!g_initialized) tex_replace_init();

    bool do_dump    = g_recomp_cfg.dump_textures;
    bool do_replace = g_recomp_cfg.enhancements_enabled && g_recomp_cfg.replace_textures && (g_table_count > 0);
    if (!do_dump && !do_replace) return false;

    uint64_t hash = tex_hash_rgba(w, h, rgba);

    if (do_dump && !hashset_contains_or_insert(&g_dumped, hash)) {
        if (!g_dump_dir_ready) {
            g_dump_dir_ready = mkdir_p(g_dump_dir);
        }
        if (g_dump_dir_ready) {
            char dump_path[1280];
            snprintf(dump_path, sizeof(dump_path), "%s/%016llx_%ux%u.png",
                     g_dump_dir, (unsigned long long)hash, w, h);
            if (save_png_rgba(dump_path, w, h, rgba)) {
                g_stat_dumped++;
            }
        }
    }

    bool replaced = false;
    if (do_replace) {
        TexEntry *e = table_find(hash);
        if (e) {
            if (e->path && !e->load_attempted) {
                e->load_attempted = true;
                e->rgba = load_png_rgba(e->path, &e->w, &e->h);
                if (e->rgba) {
                    g_stat_loaded++;
                    LOG_DEBUG("tex-replace", "Loaded %016llx (%ux%u -> %ux%u) from '%s'",
                              (unsigned long long)hash, w, h, e->w, e->h, e->path);
                } else {
                    LOG_WARN("tex-replace", "Failed to load PNG '%s'", e->path);
                }
            }
            if (e->rgba) {
                *out_w    = e->w;
                *out_h    = e->h;
                *out_rgba = e->rgba;
                g_stat_replaced++;
                replaced = true;
            }
            if (out_nrm_rgba && e->nrm_path) {
                if (!e->nrm_load_attempted) {
                    e->nrm_load_attempted = true;
                    e->nrm_rgba = load_png_rgba(e->nrm_path, &e->nrm_w, &e->nrm_h);
                    if (e->nrm_rgba) {
                        g_stat_loaded_nrm++;
                    } else {
                        LOG_WARN("tex-replace", "Failed to load normal PNG '%s'", e->nrm_path);
                    }
                }
                if (e->nrm_rgba) {
                    if (out_nrm_w) *out_nrm_w = e->nrm_w;
                    if (out_nrm_h) *out_nrm_h = e->nrm_h;
                    *out_nrm_rgba = e->nrm_rgba;
                }
            }
        }
    }

    return replaced;
}

bool tex_replace_process(uint32_t w, uint32_t h, const uint32_t *rgba,
                         uint32_t *out_w, uint32_t *out_h, const uint32_t **out_rgba) {
    return tex_replace_process_ex(w, h, rgba, out_w, out_h, out_rgba, NULL, NULL, NULL);
}

const char *tex_replace_get_dir(void) {
    if (!g_initialized) tex_replace_init();
    return g_base_dir;
}

void tex_replace_get_stats(TexReplaceStats *out) {
    if (!out) return;
    out->indexed_files    = (uint32_t)g_table_count;
    out->indexed_normals  = g_stat_indexed_nrm;
    out->loaded_cache     = g_stat_loaded;
    out->loaded_normals   = g_stat_loaded_nrm;
    out->replaced_uploads = g_stat_replaced;
    out->dumped_textures  = g_stat_dumped;
}

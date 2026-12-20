/*
 * model-dumper — Standalone Dungeon Keeper 2 3D Model Exporter (.kmf -> .glb)
 *
 * Reads Data/Meshes.WAD (DWFB + EA RefPack) and DK2TextureCache/EngineTextures.{dir,dat}
 * (plus loose PNGs in Data/EngineTextures/) directly from a DK2 installation and exports
 * clean glTF 2.0 Binary (.glb) files with embedded PNG textures and animations.
 *
 * Zero dependency on DKII.EXE, lifted code, SDL2, OpenGL, Vulkan, or FFmpeg.
 */

#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "bf_tex.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <png.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#define MD_MKDIR(p) _mkdir(p)
#define strcasecmp _stricmp
#define strncasecmp _strnicmp
#else
#include <dirent.h>
#include <strings.h>
#include <unistd.h>
#define MD_MKDIR(p) mkdir((p), 0755)
#endif

/* =========================================================================
 * CLI Options
 * ========================================================================= */

typedef enum {
    ANIM_MODE_MORPH  = 0, /* glTF 2.0 morph targets (LINEAR weight interpolation) */
    ANIM_MODE_FRAMES = 1, /* Per-frame child nodes (STEP scale visibility) */
    ANIM_MODE_NONE   = 2  /* Static pose (frame 0 only) */
} AnimMode;

typedef struct {
    const char *game_dir;
    const char *out_dir;
    const char *filter;
    AnimMode    anim_mode;
    uint32_t    max_frames;
    float       fps;
    bool        group_entities; /* true = combine creature/door/trap/object animations into 1 GLB */
    bool        only_grouped;   /* export only grouped KWD entities */
    bool        only_creatures; /* export only grouped creatures */
    bool        list_only;
    bool        only_anim;
    bool        only_static;
    bool        split_dirs;
    bool        quiet;
    const char **exact_names;
    int         exact_count;
} DumpConfig;

/* =========================================================================
 * Utilities: Growable Byte Buffer, Endianness, Paths, Hashing
 * ========================================================================= */

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    bool     oom;
} ByteBuf;

static void bb_init(ByteBuf *b, size_t initial_cap) {
    b->data = initial_cap ? (uint8_t *)malloc(initial_cap) : NULL;
    b->len  = 0;
    b->cap  = b->data ? initial_cap : 0;
    b->oom  = (initial_cap && !b->data);
}

static void bb_free(ByteBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len  = 0;
    b->cap  = 0;
    b->oom  = false;
}

static bool bb_reserve(ByteBuf *b, size_t extra) {
    if (b->oom) return false;
    if (b->len + extra <= b->cap) return true;
    size_t ncap = b->cap ? b->cap * 2 : 1024;
    while (ncap < b->len + extra) ncap *= 2;
    uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
    if (!nd) {
        b->oom = true;
        return false;
    }
    b->data = nd;
    b->cap  = ncap;
    return true;
}

static void bb_append(ByteBuf *b, const void *src, size_t n) {
    if (n == 0 || !bb_reserve(b, n)) return;
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void bb_append_u8(ByteBuf *b, uint8_t v) { bb_append(b, &v, 1); }

static void bb_append_u16(ByteBuf *b, uint16_t v) {
    uint8_t buf[2] = { (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8) & 0xFFu) };
    bb_append(b, buf, 2);
}

static void bb_append_u32(ByteBuf *b, uint32_t v) {
    uint8_t buf[4] = {
        (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8) & 0xFFu),
        (uint8_t)((v >> 16) & 0xFFu), (uint8_t)((v >> 24) & 0xFFu)
    };
    bb_append(b, buf, 4);
}

static void bb_append_f32(ByteBuf *b, float v) {
    uint32_t u = 0;
    memcpy(&u, &v, 4);
    bb_append_u32(b, u);
}

static void bb_align4(ByteBuf *b, uint8_t pad) {
    while ((b->len & 3u) != 0) bb_append_u8(b, pad);
}

static void bb_printf(ByteBuf *b, const char *fmt, ...) {
    if (b->oom) return;
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (n <= 0) {
        va_end(ap2);
        return;
    }
    if (!bb_reserve(b, (size_t)n + 1)) {
        va_end(ap2);
        return;
    }
    vsnprintf((char *)(b->data + b->len), (size_t)n + 1, fmt, ap2);
    va_end(ap2);
    b->len += (size_t)n;
}

static void bb_json_str(ByteBuf *b, const char *s) {
    bb_append_u8(b, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') {
            bb_append_u8(b, '\\');
            bb_append_u8(b, *p);
        } else if (*p < 0x20) {
            bb_printf(b, "\\u%04x", (unsigned)*p);
        } else {
            bb_append_u8(b, *p);
        }
    }
    bb_append_u8(b, '"');
}

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t rd_u16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static float rd_f32(const uint8_t *p) {
    uint32_t u = rd_u32(p);
    float f;
    memcpy(&f, &u, 4);
    return f;
}

static uint64_t hash_str_lower(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        h ^= (uint64_t)(unsigned char)tolower(*p);
        h *= 1099511628211ULL;
    }
    return h;
}

static bool str_contains_ci(const char *haystack, const char *needle) {
    if (!needle || !*needle) return true;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return true;
    }
    return false;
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
            MD_MKDIR(tmp);
            *p = saved;
        }
    }
    if (MD_MKDIR(tmp) == 0 || errno == EEXIST) return true;
    struct stat st;
    return (stat(tmp, &st) == 0 && S_ISDIR(st.st_mode));
}

/* Case-insensitive relative path resolution under base_dir */
static bool resolve_path_ci(const char *base_dir, const char *rel_path,
                            char *out, size_t out_cap) {
    if (!base_dir || !rel_path || out_cap < 4) return false;
#ifdef _WIN32
    snprintf(out, out_cap, "%s\\%s", base_dir, rel_path);
    struct stat st;
    return stat(out, &st) == 0;
#else
    /* Fast path: exact match */
    snprintf(out, out_cap, "%s/%s", base_dir, rel_path);
    struct stat st;
    if (stat(out, &st) == 0) return true;

    char cur[1024];
    snprintf(cur, sizeof(cur), "%s", base_dir);
    const char *p = rel_path;
    while (*p) {
        while (*p == '/' || *p == '\\') p++;
        if (!*p) break;
        const char *seg_start = p;
        while (*p && *p != '/' && *p != '\\') p++;
        size_t seg_len = (size_t)(p - seg_start);
        char seg[256];
        if (seg_len >= sizeof(seg)) return false;
        memcpy(seg, seg_start, seg_len);
        seg[seg_len] = '\0';

        DIR *d = opendir(cur);
        if (!d) return false;
        bool matched = false;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (strcasecmp(de->d_name, seg) == 0) {
                size_t clen = strlen(cur);
                snprintf(cur + clen, sizeof(cur) - clen, "/%s", de->d_name);
                matched = true;
                break;
            }
        }
        closedir(d);
        if (!matched) return false;
    }
    snprintf(out, out_cap, "%s", cur);
    return stat(out, &st) == 0;
#endif
}

/* =========================================================================
 * EA RefPack (0x10 0xFB) Decompressor
 * ========================================================================= */

static uint8_t *refpack_decompress(const uint8_t *src, size_t src_len,
                                   uint32_t expected_size, size_t *out_len) {
    if (src_len < 5 || src[1] != 0xFBu || (src[0] & 0x3Eu) != 0x10u) {
        uint8_t *cp = (uint8_t *)malloc(src_len ? src_len : 1);
        if (!cp) return NULL;
        if (src_len) memcpy(cp, src, src_len);
        *out_len = src_len;
        return cp;
    }
    size_t pos = 2;
    uint32_t uncomp_sz = 0;
    if (src[0] & 0x80u) {
        if (pos + 4 > src_len) return NULL;
        uncomp_sz = ((uint32_t)src[pos] << 24) | ((uint32_t)src[pos + 1] << 16) |
                    ((uint32_t)src[pos + 2] << 8) | (uint32_t)src[pos + 3];
        pos += 4;
    } else {
        if (pos + 3 > src_len) return NULL;
        uncomp_sz = ((uint32_t)src[pos] << 16) | ((uint32_t)src[pos + 1] << 8) |
                    (uint32_t)src[pos + 2];
        pos += 3;
    }
    size_t cap = (uncomp_sz > expected_size) ? uncomp_sz : expected_size;
    if (cap == 0 || cap > 64u * 1024u * 1024u) return NULL;

    uint8_t *out = (uint8_t *)malloc(cap);
    if (!out) return NULL;
    size_t olen = 0;

    while (pos < src_len) {
        uint8_t b0 = src[pos++];
        size_t plain = 0, copy_len = 0, copy_off = 0;
        bool stop = false;
        if (b0 < 0x80u) {
            if (pos >= src_len) break;
            uint8_t b1 = src[pos++];
            plain    = b0 & 3u;
            copy_len = ((b0 & 0x1Cu) >> 2) + 3u;
            copy_off = (((size_t)(b0 & 0x60u)) << 3) + b1 + 1u;
        } else if (b0 < 0xC0u) {
            if (pos + 2 > src_len) break;
            uint8_t b1 = src[pos++];
            uint8_t b2 = src[pos++];
            plain    = (b1 >> 6) & 3u;
            copy_len = (b0 & 0x3Fu) + 4u;
            copy_off = (((size_t)(b1 & 0x3Fu)) << 8) + b2 + 1u;
        } else if (b0 < 0xE0u) {
            if (pos + 3 > src_len) break;
            uint8_t b1 = src[pos++];
            uint8_t b2 = src[pos++];
            uint8_t b3 = src[pos++];
            plain    = b0 & 3u;
            copy_len = (((size_t)(b0 & 0x0Cu)) << 6) + b3 + 5u;
            copy_off = (((size_t)(b0 & 0x10u)) << 12) + ((size_t)b1 << 8) + b2 + 1u;
        } else if (b0 < 0xFCu) {
            plain = ((size_t)(b0 & 0x1Fu) + 1u) * 4u;
        } else {
            plain = b0 & 3u;
            stop = true;
        }

        if (plain > 0) {
            if (pos + plain > src_len || olen + plain > cap) {
                free(out);
                return NULL;
            }
            memcpy(out + olen, src + pos, plain);
            pos  += plain;
            olen += plain;
        }
        if (copy_len > 0) {
            if (copy_off == 0 || copy_off > olen || olen + copy_len > cap) {
                free(out);
                return NULL;
            }
            size_t sp = olen - copy_off;
            for (size_t k = 0; k < copy_len; k++) {
                out[olen++] = out[sp++];
            }
        }
        if (stop) break;
    }

    *out_len = olen;
    return out;
}

/* =========================================================================
 * PNG Encoder (RGBA8888 -> In-Memory PNG via libpng)
 * ========================================================================= */

static void png_write_bb_cb(png_structp png_ptr, png_bytep data, png_size_t length) {
    ByteBuf *bb = (ByteBuf *)png_get_io_ptr(png_ptr);
    bb_append(bb, data, (size_t)length);
}

static void png_flush_noop_cb(png_structp png_ptr) { (void)png_ptr; }

static bool encode_png_rgba_mem(uint32_t w, uint32_t h, const uint32_t *rgba, ByteBuf *out) {
    png_structp png_ptr = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png_ptr) return false;
    png_infop info_ptr = png_create_info_struct(png_ptr);
    if (!info_ptr) {
        png_destroy_write_struct(&png_ptr, NULL);
        return false;
    }
    if (setjmp(png_jmpbuf(png_ptr))) {
        png_destroy_write_struct(&png_ptr, &info_ptr);
        return false;
    }
    png_set_write_fn(png_ptr, out, png_write_bb_cb, png_flush_noop_cb);
    png_set_compression_level(png_ptr, 6);
    png_set_IHDR(png_ptr, info_ptr, w, h, 8, PNG_COLOR_TYPE_RGBA,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png_ptr, info_ptr);

    png_bytep *rows = (png_bytep *)malloc((size_t)h * sizeof(png_bytep));
    if (!rows) {
        png_destroy_write_struct(&png_ptr, &info_ptr);
        return false;
    }
    for (uint32_t y = 0; y < h; y++) {
        rows[y] = (png_bytep)(rgba + (size_t)y * w);
    }
    png_write_image(png_ptr, rows);
    png_write_end(png_ptr, NULL);
    free(rows);
    png_destroy_write_struct(&png_ptr, &info_ptr);
    return !out->oom && out->len > 8;
}

/* =========================================================================
 * Meshes.WAD & EngineTextures Context
 * ========================================================================= */

typedef struct {
    char    *name;
    uint32_t data_off;
    uint32_t comp_sz;
    uint32_t flags;
    uint32_t uncomp_sz;
} WadEntry;

typedef struct {
    char    *key;
    uint32_t idx;
} NameSlot;

typedef struct {
    char    *name;
    uint32_t dat_offset;
} TexDirEntry;

typedef struct {
    char    *key;
    uint8_t *png_data;
    size_t   png_len;
    bool     has_alpha;
    bool     has_semi_alpha;
    bool     attempted;
} TexPngSlot;

typedef struct {
    const char  *game_dir;
    FILE        *meshes_fp;
    WadEntry    *wad_entries;
    uint32_t     wad_count;
    NameSlot    *wad_name_ht;
    size_t       wad_name_cap;

    FILE        *tex_dat_fp;
    TexDirEntry *tex_dir_ht;
    size_t       tex_dir_cap;

    TexPngSlot  *tex_png_ht;
    size_t       tex_png_cap;
    size_t       tex_png_count;
    uint32_t     tex_decoded_count;
} AssetStore;

static void wad_name_ht_insert(AssetStore *st, const char *key, uint32_t idx) {
    if (!st->wad_name_ht || st->wad_name_cap == 0) return;
    size_t mask = st->wad_name_cap - 1;
    size_t slot = (size_t)hash_str_lower(key) & mask;
    while (st->wad_name_ht[slot].key) {
        if (strcasecmp(st->wad_name_ht[slot].key, key) == 0) return;
        slot = (slot + 1) & mask;
    }
    st->wad_name_ht[slot].key = strdup(key);
    st->wad_name_ht[slot].idx = idx;
}

static int32_t wad_find_by_name(const AssetStore *st, const char *name) {
    if (!st->wad_name_ht || st->wad_name_cap == 0 || !name || !*name) return -1;
    const char *base = name;
    for (const char *p = name; *p; p++) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    size_t mask = st->wad_name_cap - 1;
    size_t slot = (size_t)hash_str_lower(base) & mask;
    while (st->wad_name_ht[slot].key) {
        if (strcasecmp(st->wad_name_ht[slot].key, base) == 0) {
            return (int32_t)st->wad_name_ht[slot].idx;
        }
        slot = (slot + 1) & mask;
    }
    return -1;
}

static void tex_dir_ht_insert(AssetStore *st, const char *name, uint32_t dat_off) {
    if (!st->tex_dir_ht || st->tex_dir_cap == 0) return;
    size_t mask = st->tex_dir_cap - 1;
    size_t slot = (size_t)hash_str_lower(name) & mask;
    while (st->tex_dir_ht[slot].name) {
        if (strcasecmp(st->tex_dir_ht[slot].name, name) == 0) return;
        slot = (slot + 1) & mask;
    }
    st->tex_dir_ht[slot].name       = strdup(name);
    st->tex_dir_ht[slot].dat_offset = dat_off;
}

static bool tex_dir_find(const AssetStore *st, const char *name, uint32_t *out_off) {
    if (!st->tex_dir_ht || st->tex_dir_cap == 0) return false;
    size_t mask = st->tex_dir_cap - 1;
    size_t slot = (size_t)hash_str_lower(name) & mask;
    while (st->tex_dir_ht[slot].name) {
        if (strcasecmp(st->tex_dir_ht[slot].name, name) == 0) {
            *out_off = st->tex_dir_ht[slot].dat_offset;
            return true;
        }
        slot = (slot + 1) & mask;
    }
    return false;
}

static TexPngSlot *tex_png_ht_get_or_insert(AssetStore *st, const char *tex_name) {
    if (st->tex_png_cap == 0 || (st->tex_png_count + 1) * 2 >= st->tex_png_cap) {
        size_t ncap = st->tex_png_cap ? st->tex_png_cap * 2 : 1024;
        TexPngSlot *nt = (TexPngSlot *)calloc(ncap, sizeof(TexPngSlot));
        if (!nt) return NULL;
        for (size_t i = 0; i < st->tex_png_cap; i++) {
            if (!st->tex_png_ht[i].key) continue;
            size_t slot = (size_t)hash_str_lower(st->tex_png_ht[i].key) & (ncap - 1);
            while (nt[slot].key) slot = (slot + 1) & (ncap - 1);
            nt[slot] = st->tex_png_ht[i];
        }
        free(st->tex_png_ht);
        st->tex_png_ht  = nt;
        st->tex_png_cap = ncap;
    }
    size_t mask = st->tex_png_cap - 1;
    size_t slot = (size_t)hash_str_lower(tex_name) & mask;
    while (st->tex_png_ht[slot].key) {
        if (strcasecmp(st->tex_png_ht[slot].key, tex_name) == 0) {
            return &st->tex_png_ht[slot];
        }
        slot = (slot + 1) & mask;
    }
    st->tex_png_ht[slot].key = strdup(tex_name);
    st->tex_png_count++;
    return &st->tex_png_ht[slot];
}

static bool store_load_meshes_wad(AssetStore *st) {
    char host_path[1024];
    if (!resolve_path_ci(st->game_dir, "Data/Meshes.WAD", host_path, sizeof(host_path))) {
        fprintf(stderr, "error: could not find Data/Meshes.WAD under '%s'\n", st->game_dir);
        return false;
    }
    FILE *fp = fopen(host_path, "rb");
    if (!fp) {
        fprintf(stderr, "error: cannot open '%s': %s\n", host_path, strerror(errno));
        return false;
    }
    uint8_t hdr[0x58];
    if (fread(hdr, 1, sizeof(hdr), fp) != sizeof(hdr) || memcmp(hdr, "DWFB", 4) != 0) {
        fprintf(stderr, "error: '%s' is not a valid DWFB Meshes.WAD\n", host_path);
        fclose(fp);
        return false;
    }
    uint32_t count   = rd_u32(hdr + 0x48);
    uint32_t str_off = rd_u32(hdr + 0x4C);
    uint32_t str_sz  = rd_u32(hdr + 0x50);
    if (count == 0 || count > 100000u || str_sz == 0 || str_sz > 32u * 1024u * 1024u) {
        fprintf(stderr, "error: invalid Meshes.WAD header (count=%u, str_sz=%u)\n", count, str_sz);
        fclose(fp);
        return false;
    }

    uint8_t *raw_entries = (uint8_t *)malloc((size_t)count * 40u);
    char    *str_tbl     = (char *)malloc((size_t)str_sz + 1u);
    if (!raw_entries || !str_tbl) {
        free(raw_entries);
        free(str_tbl);
        fclose(fp);
        return false;
    }
    bool ok = (fread(raw_entries, 1, (size_t)count * 40u, fp) == (size_t)count * 40u) &&
              (fseek(fp, (long)str_off, SEEK_SET) == 0) &&
              (fread(str_tbl, 1, str_sz, fp) == str_sz);
    str_tbl[str_sz] = '\0';
    if (!ok) {
        free(raw_entries);
        free(str_tbl);
        fclose(fp);
        return false;
    }

    st->wad_entries = (WadEntry *)calloc(count, sizeof(WadEntry));
    size_t hcap = 1024;
    while (hcap < (size_t)count * 3u) hcap *= 2;
    st->wad_name_ht  = (NameSlot *)calloc(hcap, sizeof(NameSlot));
    st->wad_name_cap = hcap;
    if (!st->wad_entries || !st->wad_name_ht) {
        free(raw_entries);
        free(str_tbl);
        fclose(fp);
        return false;
    }

    for (uint32_t i = 0; i < count; i++) {
        const uint8_t *e = raw_entries + (size_t)i * 40u;
        uint32_t abs_name_off = rd_u32(e + 4);
        uint32_t name_len     = rd_u32(e + 8);
        uint32_t data_off     = rd_u32(e + 12);
        uint32_t comp_sz      = rd_u32(e + 16);
        uint32_t flags        = rd_u32(e + 20);
        uint32_t uncomp_sz    = rd_u32(e + 24);

        char name_buf[256];
        if (abs_name_off >= str_off && (abs_name_off - str_off) < str_sz) {
            size_t rel = abs_name_off - str_off;
            size_t avail = str_sz - rel;
            size_t n = (name_len > 0 && name_len < avail) ? name_len : avail;
            if (n >= sizeof(name_buf)) n = sizeof(name_buf) - 1;
            memcpy(name_buf, str_tbl + rel, n);
            name_buf[n] = '\0';
            while (n > 0 && name_buf[n - 1] == '\0') n--;
        } else {
            snprintf(name_buf, sizeof(name_buf), "mesh_%04u.kmf", i);
        }

        st->wad_entries[i].name      = strdup(name_buf);
        st->wad_entries[i].data_off  = data_off;
        st->wad_entries[i].comp_sz   = comp_sz;
        st->wad_entries[i].flags     = flags;
        st->wad_entries[i].uncomp_sz = uncomp_sz;

        wad_name_ht_insert(st, name_buf, i);
        char *dot = strrchr(name_buf, '.');
        if (dot && strcasecmp(dot, ".kmf") == 0) {
            *dot = '\0';
            wad_name_ht_insert(st, name_buf, i);
        }
    }

    free(raw_entries);
    free(str_tbl);
    st->wad_count = count;
    st->meshes_fp = fp;
    return true;
}

static void store_load_engine_textures(AssetStore *st) {
    char dir_path[1024], dat_path[1024];
    if (!resolve_path_ci(st->game_dir, "DK2TextureCache/EngineTextures.dir", dir_path, sizeof(dir_path)) ||
        !resolve_path_ci(st->game_dir, "DK2TextureCache/EngineTextures.dat", dat_path, sizeof(dat_path))) {
        fprintf(stderr, "warning: DK2TextureCache/EngineTextures.{dir,dat} not found; models will be untextured\n");
        return;
    }

    FILE *fp = fopen(dir_path, "rb");
    if (!fp) return;
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz < 16 || fsz > 16 * 1024 * 1024) {
        fclose(fp);
        return;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf || fread(buf, 1, (size_t)fsz, fp) != (size_t)fsz) {
        free(buf);
        fclose(fp);
        return;
    }
    fclose(fp);

    if (memcmp(buf, "TCHC", 4) != 0) {
        free(buf);
        return;
    }
    uint32_t count = rd_u32(buf + 12);
    if (count == 0 || count > 200000u) {
        free(buf);
        return;
    }

    size_t hcap = 1024;
    while (hcap < (size_t)count * 3u) hcap *= 2;
    st->tex_dir_ht  = (TexDirEntry *)calloc(hcap, sizeof(TexDirEntry));
    st->tex_dir_cap = hcap;
    if (!st->tex_dir_ht) {
        free(buf);
        return;
    }

    size_t pos = 16;
    for (uint32_t i = 0; i < count && pos < (size_t)fsz; i++) {
        size_t name_start = pos;
        while (pos < (size_t)fsz && buf[pos] != 0) pos++;
        if (pos + 5 > (size_t)fsz) break;
        const char *full_name = (const char *)(buf + name_start);
        pos++;
        uint32_t dat_off = rd_u32(buf + pos);
        pos += 4;
        tex_dir_ht_insert(st, full_name, dat_off);
    }
    free(buf);
    st->tex_dat_fp = fopen(dat_path, "rb");
}

static void store_free(AssetStore *st) {
    if (st->meshes_fp) fclose(st->meshes_fp);
    if (st->tex_dat_fp) fclose(st->tex_dat_fp);
    if (st->wad_entries) {
        for (uint32_t i = 0; i < st->wad_count; i++) free(st->wad_entries[i].name);
        free(st->wad_entries);
    }
    if (st->wad_name_ht) {
        for (size_t i = 0; i < st->wad_name_cap; i++) free(st->wad_name_ht[i].key);
        free(st->wad_name_ht);
    }
    if (st->tex_dir_ht) {
        for (size_t i = 0; i < st->tex_dir_cap; i++) free(st->tex_dir_ht[i].name);
        free(st->tex_dir_ht);
    }
    if (st->tex_png_ht) {
        for (size_t i = 0; i < st->tex_png_cap; i++) {
            free(st->tex_png_ht[i].key);
            free(st->tex_png_ht[i].png_data);
        }
        free(st->tex_png_ht);
    }
    memset(st, 0, sizeof(*st));
}

static TexPngSlot *store_resolve_texture_png(AssetStore *st, const char *tex_name) {
    if (!tex_name || !*tex_name || strcasecmp(tex_name, "NoTextureName") == 0) return NULL;
    TexPngSlot *slot = tex_png_ht_get_or_insert(st, tex_name);
    if (!slot) return NULL;
    if (slot->attempted) return slot->png_data ? slot : NULL;
    slot->attempted = true;

    /* 1. Try EngineTextures.dir/.dat (highest mip MM0 -> MM1 -> MM2 -> MM3 -> exact) */
    uint32_t dat_off = 0;
    bool found_dat = false;
    if (st->tex_dat_fp) {
        char q[320];
        static const char *const kSuffixes[] = { "MM0", "MM1", "MM2", "MM3", "" };
        for (size_t i = 0; i < sizeof(kSuffixes) / sizeof(kSuffixes[0]); i++) {
            snprintf(q, sizeof(q), "%s%s", tex_name, kSuffixes[i]);
            if (tex_dir_find(st, q, &dat_off)) {
                found_dat = true;
                break;
            }
        }
    }

    if (found_dat) {
        uint8_t hdr[12];
        if (fseek(st->tex_dat_fp, (long)dat_off, SEEK_SET) == 0 &&
            fread(hdr, 1, 12, st->tex_dat_fp) == 12) {
            uint32_t w  = rd_u32(hdr + 0);
            uint32_t h  = rd_u32(hdr + 4);
            uint32_t sz = rd_u32(hdr + 8);
            if (w >= 4 && h >= 4 && w <= 512 && h <= 512 && sz >= 8 && sz <= 256u * 1024u) {
                uint8_t  *src  = (uint8_t *)malloc(sz);
                uint32_t *rgba = (uint32_t *)calloc((size_t)w * h, sizeof(uint32_t));
                if (src && rgba && fread(src, 1, sz, st->tex_dat_fp) == sz) {
                    bool codec_alpha = false;
                    if (bf_tex_decode_rgba(src, sz, w, h, rgba, &codec_alpha)) {
                        bool has_alpha = false;
                        bool has_semi  = false;
                        uint32_t npix = w * h;
                        if (codec_alpha) {
                            for (uint32_t i = 0; i < npix; i++) {
                                uint32_t a = (rgba[i] >> 24) & 0xFFu;
                                if (a < 250u) has_alpha = true;
                                if (a > 5u && a < 250u) has_semi = true;
                            }
                        }
                        ByteBuf png_bb;
                        bb_init(&png_bb, (size_t)w * h);
                        if (encode_png_rgba_mem(w, h, rgba, &png_bb)) {
                            slot->png_data       = png_bb.data;
                            slot->png_len        = png_bb.len;
                            slot->has_alpha      = has_alpha;
                            slot->has_semi_alpha = has_semi;
                            st->tex_decoded_count++;
                            free(src);
                            free(rgba);
                            return slot;
                        }
                        bb_free(&png_bb);
                    }
                }
                free(src);
                free(rgba);
            }
        }
    }

    /* 2. Fallback: loose PNG in Data/EngineTextures/<name>.png */
    {
        char rel[512], host_path[1024];
        snprintf(rel, sizeof(rel), "Data/EngineTextures/%s.png", tex_name);
        if (resolve_path_ci(st->game_dir, rel, host_path, sizeof(host_path))) {
            FILE *fp = fopen(host_path, "rb");
            if (fp) {
                fseek(fp, 0, SEEK_END);
                long fsz = ftell(fp);
                fseek(fp, 0, SEEK_SET);
                if (fsz > 8 && fsz < 16 * 1024 * 1024) {
                    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
                    if (buf && fread(buf, 1, (size_t)fsz, fp) == (size_t)fsz) {
                        slot->png_data = buf;
                        slot->png_len  = (size_t)fsz;
                        st->tex_decoded_count++;
                        fclose(fp);
                        return slot;
                    }
                    free(buf);
                }
                fclose(fp);
            }
        }
    }

    return NULL;
}

static uint8_t *store_load_kmf_bytes(const AssetStore *st, uint32_t entry_idx, size_t *out_len) {
    if (!st->meshes_fp || entry_idx >= st->wad_count) return NULL;
    const WadEntry *we = &st->wad_entries[entry_idx];
    if (we->comp_sz == 0 || we->comp_sz > 32u * 1024u * 1024u) return NULL;

    uint8_t *raw = (uint8_t *)malloc(we->comp_sz);
    if (!raw) return NULL;
    if (fseek(st->meshes_fp, (long)we->data_off, SEEK_SET) != 0 ||
        fread(raw, 1, we->comp_sz, st->meshes_fp) != we->comp_sz) {
        free(raw);
        return NULL;
    }

    if ((we->flags & 4u) != 0) {
        uint8_t *dec = refpack_decompress(raw, we->comp_sz, we->uncomp_sz, out_len);
        free(raw);
        return dec;
    }
    *out_len = we->comp_sz;
    return raw;
}

/* =========================================================================
 * KMF (KMSH v17) Parser
 * ========================================================================= */

typedef struct {
    char     name[128];
    char     tex_name[128];
    uint32_t flags;
} KmfMaterial;

typedef struct {
    uint16_t pos_idx;
    float    u, v;
    float    nx, ny, nz;
} KmfSpVert;

typedef struct {
    uint32_t   mat_idx;
    uint32_t   tri_count;
    uint8_t   *tris;
    uint32_t   vert_count;
    KmfSpVert *verts;
} KmfSubmesh;

typedef struct {
    char  child_name[128];
    float offset[3];
} KmfGroupElem;

typedef struct {
    uint32_t      fmt;            /* 1 = MESH, 2 = ANIM, 3 = GROP */
    char          mesh_name[128];
    uint32_t      mat_count;
    KmfMaterial  *mats;
    uint32_t      submesh_count;
    KmfSubmesh   *submeshes;
    uint32_t      vert_count;
    uint32_t      frame_count;
    float        *positions;      /* sampled_count * vert_count * 3 floats */
    uint32_t      sampled_count;
    uint32_t     *sampled_frames;
    bool          has_motion;     /* true if any sampled frame differs from frame 0 */
    uint32_t      elem_count;
    KmfGroupElem *elems;
} KmfModel;

static void kmf_free(KmfModel *m) {
    if (!m) return;
    free(m->mats);
    if (m->submeshes) {
        for (uint32_t i = 0; i < m->submesh_count; i++) {
            free(m->submeshes[i].tris);
            free(m->submeshes[i].verts);
        }
        free(m->submeshes);
    }
    free(m->positions);
    free(m->sampled_frames);
    free(m->elems);
    memset(m, 0, sizeof(*m));
}

static bool read_cstr_bounded(const uint8_t *buf, size_t end, size_t *pos,
                              char *out, size_t out_cap) {
    size_t p = *pos;
    size_t start = p;
    while (p < end && buf[p] != 0) p++;
    if (p >= end) return false;
    if (out && out_cap > 0) {
        size_t n = p - start;
        if (n >= out_cap) n = out_cap - 1;
        memcpy(out, buf + start, n);
        out[n] = '\0';
    }
    *pos = p + 1;
    return true;
}

static void unpack_anim_vertex(uint32_t packed, float scale, float out_xyz[3]) {
    const double s0 = (double)scale / (511.0 * 1048576.0);
    const double s1 = (double)scale / (511.0 * 1024.0);
    const double s2 = (double)scale / 511.0;
    int32_t bx = (int32_t)((packed & 0x3FF00000u) - 0x20000000u);
    int32_t by = (int32_t)((packed & 0x000FFC00u) - 0x00080000u);
    int32_t bz = (int32_t)((packed & 0x000003FFu) - 0x00000200u);
    out_xyz[0] = (float)((double)bx * s0);
    out_xyz[1] = (float)((double)by * s1);
    out_xyz[2] = (float)((double)bz * s2);
}

static bool kmf_parse(const uint8_t *buf, size_t len, uint32_t max_frames, KmfModel *out) {
    memset(out, 0, sizeof(*out));
    if (len < 28 || memcmp(buf, "KMSH", 4) != 0) return false;
    uint32_t ver = rd_u32(buf + 8);
    if (ver != 17u) return false;

    size_t pos = 12;
    if (pos + 16 > len || memcmp(buf + pos, "HEAD", 4) != 0) return false;
    uint32_t hsz = rd_u32(buf + pos + 4);
    if (hsz < 16 || pos + hsz > len) return false;
    uint32_t fmt = rd_u32(buf + pos + 8);
    out->fmt = fmt;
    pos += hsz;

    /* Format 3: GROP (composite group of child KMF meshes) */
    if (fmt == 3u) {
        if (pos + 8 > len || memcmp(buf + pos, "GROP", 4) != 0) return false;
        uint32_t gsz = rd_u32(buf + pos + 4);
        size_t gend = pos + gsz;
        if (gsz < 20 || gend > len) return false;
        pos += 8;
        if (pos + 12 > gend || memcmp(buf + pos, "HEAD", 4) != 0) return false;
        uint32_t ghsz = rd_u32(buf + pos + 4);
        uint32_t nelem = rd_u32(buf + pos + 8);
        pos += ghsz;
        if (nelem == 0 || nelem > 1024) return false;
        out->elems = (KmfGroupElem *)calloc(nelem, sizeof(KmfGroupElem));
        if (!out->elems) return false;
        for (uint32_t i = 0; i < nelem; i++) {
            if (pos + 8 > gend || memcmp(buf + pos, "ELEM", 4) != 0) {
                kmf_free(out);
                return false;
            }
            uint32_t esz = rd_u32(buf + pos + 4);
            if (esz < 20 || pos + esz > gend) { kmf_free(out); return false; }
            size_t p = pos + 8;
            if (!read_cstr_bounded(buf, pos + esz, &p, out->elems[i].child_name,
                                   sizeof(out->elems[i].child_name)) ||
                p + 12 > pos + esz) {
                kmf_free(out);
                return false;
            }
            out->elems[i].offset[0] = rd_f32(buf + p + 0);
            out->elems[i].offset[1] = rd_f32(buf + p + 4);
            out->elems[i].offset[2] = rd_f32(buf + p + 8);
            pos += esz;
        }
        out->elem_count = nelem;
        return true;
    }

    if (fmt != 1u && fmt != 2u) return false;

    /* MATL chunk */
    if (pos + 12 > len || memcmp(buf + pos, "MATL", 4) != 0) return false;
    uint32_t matl_sz = rd_u32(buf + pos + 4);
    if (matl_sz < 12 || pos + matl_sz > len) return false;
    uint32_t nmat = rd_u32(buf + pos + 8);
    if (nmat > 512) return false;
    if (nmat > 0) {
        out->mats = (KmfMaterial *)calloc(nmat, sizeof(KmfMaterial));
        if (!out->mats) return false;
    }
    size_t mp = pos + 12;
    size_t mend = pos + matl_sz;
    for (uint32_t i = 0; i < nmat; i++) {
        if (mp + 8 > mend || memcmp(buf + mp, "MAT2", 4) != 0) {
            kmf_free(out);
            return false;
        }
        uint32_t msz = rd_u32(buf + mp + 4);
        size_t me = mp + msz;
        if (msz < 12 || me > mend) { kmf_free(out); return false; }
        size_t p = mp + 8;
        if (!read_cstr_bounded(buf, me, &p, out->mats[i].name, sizeof(out->mats[i].name)) ||
            p + 4 > me) {
            kmf_free(out);
            return false;
        }
        uint32_t ntex = rd_u32(buf + p);
        p += 4;
        for (uint32_t t = 0; t < ntex; t++) {
            char tmp[128];
            if (!read_cstr_bounded(buf, me, &p, tmp, sizeof(tmp))) {
                kmf_free(out);
                return false;
            }
            if (t == 0) {
                snprintf(out->mats[i].tex_name, sizeof(out->mats[i].tex_name), "%s", tmp);
            }
        }
        if (p + 4 <= me) {
            out->mats[i].flags = rd_u32(buf + p);
        }
        mp = me;
    }
    out->mat_count = nmat;
    pos += matl_sz;

    /* Format 1: MESH (static) */
    if (fmt == 1u) {
        if (pos + 8 > len || memcmp(buf + pos, "MESH", 4) != 0) { kmf_free(out); return false; }
        uint32_t mesh_sz = rd_u32(buf + pos + 4);
        size_t mesh_end = pos + mesh_sz;
        if (mesh_sz < 16 || mesh_end > len) { kmf_free(out); return false; }
        pos += 8;

        if (pos + 8 > mesh_end || memcmp(buf + pos, "HEAD", 4) != 0) { kmf_free(out); return false; }
        uint32_t mhsz = rd_u32(buf + pos + 4);
        if (mhsz < 36 || pos + mhsz > mesh_end) { kmf_free(out); return false; }
        size_t p = pos + 8;
        if (!read_cstr_bounded(buf, pos + mhsz, &p, out->mesh_name, sizeof(out->mesh_name)) ||
            p + 28 > pos + mhsz) {
            kmf_free(out);
            return false;
        }
        uint32_t num_sp    = rd_u32(buf + p + 0);
        uint32_t num_verts = rd_u32(buf + p + 4);
        uint32_t num_lods  = rd_u32(buf + p + 24);
        pos += mhsz;

        if (pos + 8 <= mesh_end && memcmp(buf + pos, "CTRL", 4) == 0) {
            uint32_t csz = rd_u32(buf + pos + 4);
            if (csz < 8 || pos + csz > mesh_end) { kmf_free(out); return false; }
            pos += csz;
        }

        if (pos + 8 > mesh_end || memcmp(buf + pos, "SPRS", 4) != 0) { kmf_free(out); return false; }
        uint32_t sprs_sz = rd_u32(buf + pos + 4);
        size_t sprs_end = pos + sprs_sz;
        if (sprs_sz < 8 || sprs_end > mesh_end ||
            num_sp == 0 || num_sp > 256 || num_verts == 0 || num_verts > 65535 ||
            num_lods == 0 || num_lods > 64) {
            kmf_free(out);
            return false;
        }

        out->submeshes = (KmfSubmesh *)calloc(num_sp, sizeof(KmfSubmesh));
        uint32_t *total_tris_arr = (uint32_t *)calloc(num_sp, sizeof(uint32_t));
        uint32_t *lod0_tris_arr  = (uint32_t *)calloc(num_sp, sizeof(uint32_t));
        uint32_t *lod0_off_arr   = (uint32_t *)calloc(num_sp, sizeof(uint32_t));
        uint32_t *nspv_arr       = (uint32_t *)calloc(num_sp, sizeof(uint32_t));
        if (!out->submeshes || !total_tris_arr || !lod0_tris_arr || !lod0_off_arr || !nspv_arr) {
            free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
            kmf_free(out);
            return false;
        }
        out->submesh_count = num_sp;

        size_t sp = pos + 8;
        for (uint32_t si = 0; si < num_sp; si++) {
            if (sp + 8 > sprs_end || memcmp(buf + sp, "SPHD", 4) != 0) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            uint32_t ssz = rd_u32(buf + sp + 4);
            if (ssz < 8 + num_lods * 4 + 8 || sp + ssz > sprs_end) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            uint32_t sum_tris = 0;
            for (uint32_t l = 0; l < num_lods; l++) {
                sum_tris += rd_u32(buf + sp + 8 + l * 4);
            }
            /* Strictly select LOD 0 (highest detail). Submeshes with lods[0] == 0
             * are decimated lower-LOD replacements and must not be stacked on LOD 0. */
            lod0_off_arr[si]  = 0;
            lod0_tris_arr[si] = rd_u32(buf + sp + 8);
            total_tris_arr[si] = sum_tris;
            nspv_arr[si] = rd_u32(buf + sp + 8 + num_lods * 4);
            sp += ssz;
        }

        for (uint32_t si = 0; si < num_sp; si++) {
            if (sp + 8 > sprs_end || memcmp(buf + sp, "SPRS", 4) != 0) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            uint32_t ssz = rd_u32(buf + sp + 4);
            if (ssz < 12 || sp + ssz > sprs_end) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            size_t vp = sp + 8;
            KmfSubmesh *sm = &out->submeshes[si];
            sm->mat_idx = rd_u32(buf + vp);
            vp += 4;
            size_t tbytes = (size_t)total_tris_arr[si] * 3u;
            size_t vbytes = (size_t)nspv_arr[si] * 18u;
            if (vp + tbytes + vbytes > sp + ssz) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            sm->tri_count = lod0_tris_arr[si];
            if (sm->tri_count > 0) {
                sm->tris = (uint8_t *)malloc((size_t)sm->tri_count * 3u);
                if (!sm->tris) {
                    free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                    kmf_free(out);
                    return false;
                }
                memcpy(sm->tris, buf + vp + (size_t)lod0_off_arr[si] * 3u, (size_t)sm->tri_count * 3u);
            }
            vp += tbytes;
            sm->vert_count = nspv_arr[si];
            if (sm->vert_count > 0) {
                sm->verts = (KmfSpVert *)malloc((size_t)sm->vert_count * sizeof(KmfSpVert));
                if (!sm->verts) {
                    free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                    kmf_free(out);
                    return false;
                }
                for (uint32_t vi = 0; vi < sm->vert_count; vi++) {
                    const uint8_t *q = buf + vp + (size_t)vi * 18u;
                    sm->verts[vi].pos_idx = rd_u16(q + 0);
                    sm->verts[vi].u       = (float)rd_u16(q + 2) / 32768.0f;
                    sm->verts[vi].v       = (float)rd_u16(q + 4) / 32768.0f;
                    sm->verts[vi].nx      = rd_f32(q + 6);
                    sm->verts[vi].ny      = rd_f32(q + 10);
                    sm->verts[vi].nz      = rd_f32(q + 14);
                }
            }
            sp += ssz;
        }
        free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);

        pos = sprs_end;
        if (pos + 8 > mesh_end || memcmp(buf + pos, "GEOM", 4) != 0) { kmf_free(out); return false; }
        uint32_t gsz = rd_u32(buf + pos + 4);
        if (gsz < 8 + num_verts * 12u || pos + gsz > mesh_end) { kmf_free(out); return false; }

        out->vert_count     = num_verts;
        out->frame_count    = 1;
        out->sampled_count  = 1;
        out->sampled_frames = (uint32_t *)calloc(1, sizeof(uint32_t));
        out->positions      = (float *)malloc((size_t)num_verts * 3u * sizeof(float));
        if (!out->positions || !out->sampled_frames) { kmf_free(out); return false; }
        const uint8_t *gp = buf + pos + 8;
        for (uint32_t i = 0; i < num_verts; i++) {
            out->positions[i * 3 + 0] = rd_f32(gp + (size_t)i * 12u + 0);
            out->positions[i * 3 + 1] = rd_f32(gp + (size_t)i * 12u + 4);
            out->positions[i * 3 + 2] = rd_f32(gp + (size_t)i * 12u + 8);
        }
        return true;
    }

    /* Format 2: ANIM (vertex-animated mesh) */
    {
        if (pos + 8 > len || memcmp(buf + pos, "ANIM", 4) != 0) { kmf_free(out); return false; }
        uint32_t anim_sz = rd_u32(buf + pos + 4);
        size_t anim_end = pos + anim_sz;
        if (anim_sz < 16 || anim_end > len) { kmf_free(out); return false; }
        pos += 8;

        if (pos + 8 > anim_end || memcmp(buf + pos, "HEAD", 4) != 0) { kmf_free(out); return false; }
        uint32_t ahsz = rd_u32(buf + pos + 4);
        if (ahsz < 52 || pos + ahsz > anim_end) { kmf_free(out); return false; }
        size_t p = pos + 8;
        if (!read_cstr_bounded(buf, pos + ahsz, &p, out->mesh_name, sizeof(out->mesh_name)) ||
            p + 44 > pos + ahsz) {
            kmf_free(out);
            return false;
        }
        uint32_t num_sp     = rd_u32(buf + p + 0);
        uint32_t num_frames = rd_u32(buf + p + 4);
        uint32_t num_verts  = rd_u32(buf + p + 8);
        uint32_t num_geom   = rd_u32(buf + p + 12);
        float    quant_scale = rd_f32(buf + p + 36);
        uint32_t num_lods    = rd_u32(buf + p + 40);
        if (quant_scale <= 0.0f || !isfinite(quant_scale)) quant_scale = 1.0f;
        pos += ahsz;

        if (pos + 8 <= anim_end && memcmp(buf + pos, "CTRL", 4) == 0) {
            uint32_t csz = rd_u32(buf + pos + 4);
            if (csz < 8 || pos + csz > anim_end) { kmf_free(out); return false; }
            pos += csz;
        }

        if (pos + 8 > anim_end || memcmp(buf + pos, "SPRS", 4) != 0) { kmf_free(out); return false; }
        uint32_t sprs_sz = rd_u32(buf + pos + 4);
        size_t sprs_end = pos + sprs_sz;
        if (sprs_sz < 8 || sprs_end > anim_end ||
            num_sp == 0 || num_sp > 256 || num_frames == 0 || num_frames > 4096 ||
            num_verts == 0 || num_verts > 65535 || num_geom == 0 ||
            num_lods == 0 || num_lods > 64) {
            kmf_free(out);
            return false;
        }

        out->submeshes = (KmfSubmesh *)calloc(num_sp, sizeof(KmfSubmesh));
        uint32_t *total_tris_arr = (uint32_t *)calloc(num_sp, sizeof(uint32_t));
        uint32_t *lod0_tris_arr  = (uint32_t *)calloc(num_sp, sizeof(uint32_t));
        uint32_t *lod0_off_arr   = (uint32_t *)calloc(num_sp, sizeof(uint32_t));
        uint32_t *nspv_arr       = (uint32_t *)calloc(num_sp, sizeof(uint32_t));
        if (!out->submeshes || !total_tris_arr || !lod0_tris_arr || !lod0_off_arr || !nspv_arr) {
            free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
            kmf_free(out);
            return false;
        }
        out->submesh_count = num_sp;

        size_t sp = pos + 8;
        for (uint32_t si = 0; si < num_sp; si++) {
            if (sp + 8 > sprs_end || memcmp(buf + sp, "SPHD", 4) != 0) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            uint32_t ssz = rd_u32(buf + sp + 4);
            if (ssz < 8 + num_lods * 4 + 8 || sp + ssz > sprs_end) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            uint32_t sum_tris = 0;
            for (uint32_t l = 0; l < num_lods; l++) {
                sum_tris += rd_u32(buf + sp + 8 + l * 4);
            }
            /* Strictly select LOD 0 (highest detail). Submeshes with lods[0] == 0
             * are decimated lower-LOD replacements and must not be stacked on LOD 0. */
            lod0_off_arr[si]  = 0;
            lod0_tris_arr[si] = rd_u32(buf + sp + 8);
            total_tris_arr[si] = sum_tris;
            nspv_arr[si] = rd_u32(buf + sp + 8 + num_lods * 4);
            sp += ssz;
        }

        for (uint32_t si = 0; si < num_sp; si++) {
            if (sp + 8 > sprs_end || memcmp(buf + sp, "SPRS", 4) != 0) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            uint32_t ssz = rd_u32(buf + sp + 4);
            if (ssz < 20 || sp + ssz > sprs_end) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            size_t vp = sp + 8;
            KmfSubmesh *sm = &out->submeshes[si];
            sm->mat_idx = rd_u32(buf + vp);
            vp += 4;
            if (vp + 8 > sp + ssz || memcmp(buf + vp, "POLY", 4) != 0) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            uint32_t psz = rd_u32(buf + vp + 4);
            if (psz < 8 + total_tris_arr[si] * 3u || vp + psz > sp + ssz) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            sm->tri_count = lod0_tris_arr[si];
            if (sm->tri_count > 0) {
                sm->tris = (uint8_t *)malloc((size_t)sm->tri_count * 3u);
                if (!sm->tris) {
                    free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                    kmf_free(out);
                    return false;
                }
                memcpy(sm->tris, buf + vp + 8 + (size_t)lod0_off_arr[si] * 3u, (size_t)sm->tri_count * 3u);
            }
            vp += psz;

            if (vp + 8 > sp + ssz || memcmp(buf + vp, "VERT", 4) != 0) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            uint32_t vsz = rd_u32(buf + vp + 4);
            if (vsz < 8 + nspv_arr[si] * 18u || vp + vsz > sp + ssz) {
                free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                kmf_free(out);
                return false;
            }
            sm->vert_count = nspv_arr[si];
            if (sm->vert_count > 0) {
                sm->verts = (KmfSpVert *)malloc((size_t)sm->vert_count * sizeof(KmfSpVert));
                if (!sm->verts) {
                    free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);
                    kmf_free(out);
                    return false;
                }
                for (uint32_t vi = 0; vi < sm->vert_count; vi++) {
                    const uint8_t *q = buf + vp + 8 + (size_t)vi * 18u;
                    sm->verts[vi].u       = (float)rd_u16(q + 0) / 32768.0f;
                    sm->verts[vi].v       = (float)rd_u16(q + 2) / 32768.0f;
                    sm->verts[vi].nx      = rd_f32(q + 4);
                    sm->verts[vi].ny      = rd_f32(q + 8);
                    sm->verts[vi].nz      = rd_f32(q + 12);
                    sm->verts[vi].pos_idx = rd_u16(q + 16);
                }
            }
            sp += ssz;
        }
        free(total_tris_arr); free(lod0_tris_arr); free(lod0_off_arr); free(nspv_arr);

        if (sp + 8 > sprs_end || memcmp(buf + sp, "ITAB", 4) != 0) { kmf_free(out); return false; }
        uint32_t isz = rd_u32(buf + sp + 4);
        if (isz < 8 + num_verts * 4u || sp + isz > sprs_end) { kmf_free(out); return false; }
        uint32_t nblocks = (isz - 8u) / (num_verts * 4u);
        const uint8_t *itab_raw = buf + sp + 8;
        sp += isz;

        if (sp + 8 > sprs_end || memcmp(buf + sp, "GEOM", 4) != 0) { kmf_free(out); return false; }
        uint32_t gsz = rd_u32(buf + sp + 4);
        if (gsz < 8 + num_geom * 5u || sp + gsz > sprs_end) { kmf_free(out); return false; }
        const uint8_t *geom_raw = buf + sp + 8;
        sp += gsz;

        if (sp + 8 > sprs_end || memcmp(buf + sp, "VGEO", 4) != 0) { kmf_free(out); return false; }
        uint32_t vgsz = rd_u32(buf + sp + 4);
        if (vgsz < 8 + (size_t)num_verts * num_frames || sp + vgsz > sprs_end) {
            kmf_free(out);
            return false;
        }
        const uint8_t *vgeo_raw = buf + sp + 8;

        uint32_t sc = 1;
        if (max_frames > 1 && num_frames > 1) {
            sc = (num_frames <= max_frames) ? num_frames : max_frames;
        }
        out->vert_count     = num_verts;
        out->frame_count    = num_frames;
        out->sampled_count  = sc;
        out->sampled_frames = (uint32_t *)malloc((size_t)sc * sizeof(uint32_t));
        out->positions      = (float *)malloc((size_t)sc * (size_t)num_verts * 3u * sizeof(float));
        if (!out->sampled_frames || !out->positions) { kmf_free(out); return false; }

        bool any_motion = false;
        for (uint32_t si = 0; si < sc; si++) {
            uint32_t f = (sc == 1) ? 0u : (uint32_t)(((uint64_t)si * (num_frames - 1u) + (sc - 1u) / 2u) / (sc - 1u));
            out->sampled_frames[si] = f;
            uint32_t block = f >> 7;
            if (block >= nblocks) block = nblocks - 1u;
            float *dst_frame = out->positions + (size_t)si * (size_t)num_verts * 3u;

            for (uint32_t vi = 0; vi < num_verts; vi++) {
                uint32_t base_idx = rd_u32(itab_raw + ((size_t)block * num_verts + vi) * 4u);
                uint32_t delta    = vgeo_raw[(size_t)vi * num_frames + f];
                uint32_t gidx     = base_idx + delta;
                if (gidx >= num_geom) gidx = num_geom - 1u;

                uint32_t pk0 = rd_u32(geom_raw + (size_t)gidx * 5u);
                uint32_t fr0 = (block << 7) + (uint32_t)geom_raw[(size_t)gidx * 5u + 4u];
                float p0[3];
                unpack_anim_vertex(pk0, quant_scale, p0);

                if (f > fr0 && gidx + 1u < num_geom) {
                    uint32_t pk1 = rd_u32(geom_raw + (size_t)(gidx + 1u) * 5u);
                    uint32_t fr1 = (block << 7) + (uint32_t)geom_raw[(size_t)(gidx + 1u) * 5u + 4u];
                    if (fr1 > fr0) {
                        float alpha = (float)(f - fr0) / (float)(fr1 - fr0);
                        if (alpha < 0.0f) alpha = 0.0f;
                        if (alpha > 1.0f) alpha = 1.0f;
                        float p1[3];
                        unpack_anim_vertex(pk1, quant_scale, p1);
                        p0[0] += (p1[0] - p0[0]) * alpha;
                        p0[1] += (p1[1] - p0[1]) * alpha;
                        p0[2] += (p1[2] - p0[2]) * alpha;
                    }
                }
                dst_frame[vi * 3u + 0u] = p0[0];
                dst_frame[vi * 3u + 1u] = p0[1];
                dst_frame[vi * 3u + 2u] = p0[2];
                if (si > 0 && !any_motion) {
                    const float *f0 = out->positions + (size_t)vi * 3u;
                    if (fabsf(p0[0] - f0[0]) > 1e-5f ||
                        fabsf(p0[1] - f0[1]) > 1e-5f ||
                        fabsf(p0[2] - f0[2]) > 1e-5f) {
                        any_motion = true;
                    }
                }
            }
        }
        out->has_motion = any_motion;
        return true;
    }
}

/* =========================================================================
 * glTF 2.0 Binary (.glb) Builder
 *
 * Supports:
 * - ANIM_MODE_MORPH  : single mesh + morph target deltas + LINEAR weights channel
 * - ANIM_MODE_FRAMES : parent node + N child frame meshes sharing NORMAL/UV/INDICES
 *                      with STEP scale [1,1,1]/[0,0,0] channels (universal viewer compat)
 * - ANIM_MODE_NONE   : static pose (frame 0)
 * ========================================================================= */

typedef struct {
    size_t   byte_offset;
    size_t   byte_length;
    uint32_t target; /* 0, 34962 (ARRAY_BUFFER), 34963 (ELEMENT_ARRAY_BUFFER) */
} GltfBufView;

typedef struct {
    uint32_t    buffer_view;
    uint32_t    component_type; /* 5123=USHORT, 5126=FLOAT */
    uint32_t    count;
    const char *type;           /* "SCALAR", "VEC2", "VEC3" */
    bool        has_minmax;
    float       min_v[3];
    float       max_v[3];
} GltfAccessor;

typedef struct {
    char     name[128];
    int32_t  tex_idx;
    uint32_t flags;
    bool     tex_has_alpha;
    bool     tex_has_semi_alpha;
} GltfMaterial;

typedef struct {
    uint32_t bv_idx;
    char     name[128];
} GltfImage;

typedef struct {
    int32_t   mat_idx;
    uint32_t  acc_pos;
    uint32_t  acc_nrm;
    uint32_t  acc_uv;
    uint32_t  acc_idx;
    uint32_t  morph_count;
    uint32_t *acc_morph_pos;
} GltfPrimitive;

typedef struct {
    char           name[128];
    uint32_t       prim_count;
    GltfPrimitive *prims;
    uint32_t       morph_count;
} GltfMesh;

typedef struct {
    char      name[128];
    int32_t   mesh_idx; /* -1 if group/parent node */
    bool      has_translation;
    float     translation[3];
    bool      has_scale;
    float     scale[3];
    uint32_t *children;
    uint32_t  child_count;
    bool      is_root;
} GltfNode;

typedef struct {
    uint32_t    node_idx;
    const char *path;          /* "weights" or "scale" */
    const char *interpolation; /* "LINEAR" or "STEP" */
    uint32_t    acc_input;
    uint32_t    acc_output;
} GltfAnimChannel;

typedef struct {
    char             name[128];
    GltfAnimChannel *chans;
    uint32_t         chan_count, chan_cap;
} GltfAnimation;

typedef struct {
    ByteBuf          bin;
    GltfBufView     *bvs;
    uint32_t         bv_count, bv_cap;
    GltfAccessor    *accs;
    uint32_t         acc_count, acc_cap;
    GltfImage       *imgs;
    uint32_t         img_count, img_cap;
    GltfMaterial    *mats;
    uint32_t         mat_count, mat_cap;
    GltfMesh        *meshes;
    uint32_t         mesh_count, mesh_cap;
    GltfNode        *nodes;
    uint32_t         node_count, node_cap;
    GltfAnimation   *anims;
    uint32_t         anim_count, anim_cap;
} GltfBuilder;

static void gb_init(GltfBuilder *gb) {
    memset(gb, 0, sizeof(*gb));
    bb_init(&gb->bin, 65536);
}

static void gb_free(GltfBuilder *gb) {
    bb_free(&gb->bin);
    free(gb->bvs);
    free(gb->accs);
    free(gb->imgs);
    free(gb->mats);
    if (gb->meshes) {
        for (uint32_t i = 0; i < gb->mesh_count; i++) {
            for (uint32_t p = 0; p < gb->meshes[i].prim_count; p++) {
                free(gb->meshes[i].prims[p].acc_morph_pos);
            }
            free(gb->meshes[i].prims);
        }
        free(gb->meshes);
    }
    if (gb->nodes) {
        for (uint32_t i = 0; i < gb->node_count; i++) {
            free(gb->nodes[i].children);
        }
        free(gb->nodes);
    }
    if (gb->anims) {
        for (uint32_t i = 0; i < gb->anim_count; i++) {
            free(gb->anims[i].chans);
        }
        free(gb->anims);
    }
    memset(gb, 0, sizeof(*gb));
}

static uint32_t gb_add_bv(GltfBuilder *gb, size_t off, size_t len, uint32_t target) {
    if (gb->bv_count >= gb->bv_cap) {
        gb->bv_cap = gb->bv_cap ? gb->bv_cap * 2 : 64;
        gb->bvs = (GltfBufView *)realloc(gb->bvs, gb->bv_cap * sizeof(GltfBufView));
    }
    uint32_t idx = gb->bv_count++;
    gb->bvs[idx].byte_offset = off;
    gb->bvs[idx].byte_length = len;
    gb->bvs[idx].target      = target;
    return idx;
}

static uint32_t gb_add_acc(GltfBuilder *gb, const GltfAccessor *a) {
    if (gb->acc_count >= gb->acc_cap) {
        gb->acc_cap = gb->acc_cap ? gb->acc_cap * 2 : 64;
        gb->accs = (GltfAccessor *)realloc(gb->accs, gb->acc_cap * sizeof(GltfAccessor));
    }
    uint32_t idx = gb->acc_count++;
    gb->accs[idx] = *a;
    return idx;
}

static uint32_t gb_add_mesh(GltfBuilder *gb, const char *name, GltfPrimitive *prims,
                            uint32_t prim_count, uint32_t morph_count) {
    if (gb->mesh_count >= gb->mesh_cap) {
        gb->mesh_cap = gb->mesh_cap ? gb->mesh_cap * 2 : 16;
        gb->meshes = (GltfMesh *)realloc(gb->meshes, gb->mesh_cap * sizeof(GltfMesh));
    }
    uint32_t idx = gb->mesh_count++;
    GltfMesh *m = &gb->meshes[idx];
    memset(m, 0, sizeof(*m));
    snprintf(m->name, sizeof(m->name), "%s", name ? name : "mesh");
    m->prims       = prims;
    m->prim_count  = prim_count;
    m->morph_count = morph_count;
    return idx;
}

static uint32_t gb_add_node(GltfBuilder *gb, const char *name, int32_t mesh_idx, bool is_root) {
    if (gb->node_count >= gb->node_cap) {
        gb->node_cap = gb->node_cap ? gb->node_cap * 2 : 16;
        gb->nodes = (GltfNode *)realloc(gb->nodes, gb->node_cap * sizeof(GltfNode));
    }
    uint32_t idx = gb->node_count++;
    GltfNode *n = &gb->nodes[idx];
    memset(n, 0, sizeof(*n));
    snprintf(n->name, sizeof(n->name), "%s", name ? name : "node");
    n->mesh_idx = mesh_idx;
    n->is_root  = is_root;
    return idx;
}

static uint32_t gb_add_anim(GltfBuilder *gb, const char *name) {
    if (gb->anim_count >= gb->anim_cap) {
        gb->anim_cap = gb->anim_cap ? gb->anim_cap * 2 : 8;
        gb->anims = (GltfAnimation *)realloc(gb->anims, gb->anim_cap * sizeof(GltfAnimation));
    }
    uint32_t idx = gb->anim_count++;
    GltfAnimation *a = &gb->anims[idx];
    memset(a, 0, sizeof(*a));
    snprintf(a->name, sizeof(a->name), "%s", (name && *name) ? name : "Anim");
    return idx;
}

static void gb_anim_add_chan(GltfBuilder *gb, uint32_t anim_idx, uint32_t node_idx,
                             const char *path, const char *interp,
                             uint32_t acc_in, uint32_t acc_out) {
    GltfAnimation *a = &gb->anims[anim_idx];
    if (a->chan_count >= a->chan_cap) {
        a->chan_cap = a->chan_cap ? a->chan_cap * 2 : 16;
        a->chans = (GltfAnimChannel *)realloc(a->chans, a->chan_cap * sizeof(GltfAnimChannel));
    }
    GltfAnimChannel *ch = &a->chans[a->chan_count++];
    ch->node_idx      = node_idx;
    ch->path          = path;
    ch->interpolation = interp;
    ch->acc_input     = acc_in;
    ch->acc_output    = acc_out;
}

static int32_t gb_add_or_find_image(GltfBuilder *gb, AssetStore *st, const char *tex_name,
                                    bool *out_has_alpha, bool *out_has_semi) {
    *out_has_alpha = false;
    *out_has_semi  = false;
    if (!tex_name || !*tex_name || strcasecmp(tex_name, "NoTextureName") == 0) return -1;

    TexPngSlot *png = store_resolve_texture_png(st, tex_name);
    if (!png || !png->png_data || png->png_len == 0) return -1;
    *out_has_alpha = png->has_alpha;
    *out_has_semi  = png->has_semi_alpha;

    for (uint32_t i = 0; i < gb->img_count; i++) {
        if (strcasecmp(gb->imgs[i].name, tex_name) == 0) return (int32_t)i;
    }

    bb_align4(&gb->bin, 0);
    size_t off = gb->bin.len;
    bb_append(&gb->bin, png->png_data, png->png_len);
    bb_align4(&gb->bin, 0);
    uint32_t bv = gb_add_bv(gb, off, png->png_len, 0);

    if (gb->img_count >= gb->img_cap) {
        gb->img_cap = gb->img_cap ? gb->img_cap * 2 : 16;
        gb->imgs = (GltfImage *)realloc(gb->imgs, gb->img_cap * sizeof(GltfImage));
    }
    uint32_t idx = gb->img_count++;
    gb->imgs[idx].bv_idx = bv;
    snprintf(gb->imgs[idx].name, sizeof(gb->imgs[idx].name), "%s", tex_name);
    return (int32_t)idx;
}

static uint32_t gb_add_material(GltfBuilder *gb, AssetStore *st, const KmfMaterial *km) {
    bool ha = false, hs = false;
    int32_t img = gb_add_or_find_image(gb, st, km->tex_name, &ha, &hs);
    /* Deduplicate identical materials across clips/submeshes */
    for (uint32_t i = 0; i < gb->mat_count; i++) {
        if (gb->mats[i].tex_idx == img &&
            gb->mats[i].flags == km->flags &&
            gb->mats[i].tex_has_alpha == ha &&
            gb->mats[i].tex_has_semi_alpha == hs) {
            return i;
        }
    }
    if (gb->mat_count >= gb->mat_cap) {
        gb->mat_cap = gb->mat_cap ? gb->mat_cap * 2 : 16;
        gb->mats = (GltfMaterial *)realloc(gb->mats, gb->mat_cap * sizeof(GltfMaterial));
    }
    uint32_t idx = gb->mat_count++;
    snprintf(gb->mats[idx].name, sizeof(gb->mats[idx].name), "%s",
             km->name[0] ? km->name : (km->tex_name[0] ? km->tex_name : "material"));
    gb->mats[idx].tex_idx            = img;
    gb->mats[idx].flags              = km->flags;
    gb->mats[idx].tex_has_alpha      = ha;
    gb->mats[idx].tex_has_semi_alpha = hs;
    return idx;
}

static void dk2_to_gltf_vec3(const float in[3], float out[3]) {
    /* DK2 local space is -Z up; +90 deg X rotation maps (x, y, z) -> (x, -z, y) (+Y up) */
    out[0] =  in[0];
    out[1] = -in[2];
    out[2] =  in[1];
}

static uint32_t gb_emit_position_accessor(GltfBuilder *gb, const KmfModel *km,
                                          const KmfSubmesh *sm, const float *frame_pos) {
    uint32_t vcnt = sm->vert_count;
    bb_align4(&gb->bin, 0);
    size_t pos_off = gb->bin.len;
    float pmin[3] = { 1e30f,  1e30f,  1e30f };
    float pmax[3] = {-1e30f, -1e30f, -1e30f };
    for (uint32_t vi = 0; vi < vcnt; vi++) {
        uint32_t pidx = sm->verts[vi].pos_idx;
        if (pidx >= km->vert_count) pidx = 0;
        float gpos[3];
        dk2_to_gltf_vec3(frame_pos + (size_t)pidx * 3u, gpos);
        for (int k = 0; k < 3; k++) {
            if (!isfinite(gpos[k])) gpos[k] = 0.0f;
            if (gpos[k] < pmin[k]) pmin[k] = gpos[k];
            if (gpos[k] > pmax[k]) pmax[k] = gpos[k];
            bb_append_f32(&gb->bin, gpos[k]);
        }
    }
    uint32_t bv_pos = gb_add_bv(gb, pos_off, (size_t)vcnt * 12u, 34962u);
    GltfAccessor a_pos = { bv_pos, 5126u, vcnt, "VEC3", true,
                           { pmin[0], pmin[1], pmin[2] }, { pmax[0], pmax[1], pmax[2] } };
    return gb_add_acc(gb, &a_pos);
}

/* Internal helper: build mesh/frame nodes for one KMF clip.
 * If is_bundled is true, creates a non-root clip container node whose scale can
 * be toggled by multi-clip animations, and appends clip channels to out_anim_idx. */
static bool gb_append_kmf_clip_ex(GltfBuilder *gb, AssetStore *st, const KmfModel *km,
                                  const char *node_name, const float *opt_translation,
                                  AnimMode anim_mode, float fps,
                                  bool is_bundled, bool initially_visible,
                                  uint32_t *out_clip_node_idx, uint32_t *out_anim_idx,
                                  float *out_duration) {
    if (km->fmt != 1u && km->fmt != 2u) return false;
    if (km->submesh_count == 0 || km->vert_count == 0 || !km->positions) return false;

    uint32_t *mat_map = NULL;
    if (km->mat_count > 0) {
        mat_map = (uint32_t *)malloc(km->mat_count * sizeof(uint32_t));
        if (!mat_map) return false;
        for (uint32_t i = 0; i < km->mat_count; i++) {
            mat_map[i] = gb_add_material(gb, st, &km->mats[i]);
        }
    }

    bool do_anim = (anim_mode != ANIM_MODE_NONE) && (km->fmt == 2u) &&
                   (km->sampled_count > 1u) && km->has_motion;
    uint32_t morph_count = (do_anim && anim_mode == ANIM_MODE_MORPH) ? (km->sampled_count - 1u) : 0u;

    GltfPrimitive *base_prims = (GltfPrimitive *)calloc(km->submesh_count, sizeof(GltfPrimitive));
    uint32_t *valid_sm_idx = (uint32_t *)malloc(km->submesh_count * sizeof(uint32_t));
    if (!base_prims || !valid_sm_idx) {
        free(mat_map); free(base_prims); free(valid_sm_idx);
        return false;
    }
    uint32_t valid_prims = 0;

    for (uint32_t si = 0; si < km->submesh_count; si++) {
        const KmfSubmesh *sm = &km->submeshes[si];
        if (sm->tri_count == 0 || sm->vert_count == 0 || !sm->tris || !sm->verts) continue;

        uint32_t vcnt = sm->vert_count;
        uint32_t icnt = 0;
        uint16_t *indices = (uint16_t *)malloc((size_t)sm->tri_count * 3u * sizeof(uint16_t));
        if (!indices) continue;
        for (uint32_t t = 0; t < sm->tri_count; t++) {
            uint8_t i0 = sm->tris[t * 3u + 0u];
            uint8_t i1 = sm->tris[t * 3u + 1u];
            uint8_t i2 = sm->tris[t * 3u + 2u];
            if (i0 < vcnt && i1 < vcnt && i2 < vcnt && i0 != i1 && i1 != i2 && i0 != i2) {
                indices[icnt++] = (uint16_t)i0;
                indices[icnt++] = (uint16_t)i2;
                indices[icnt++] = (uint16_t)i1;
            }
        }
        if (icnt == 0) { free(indices); continue; }

        valid_sm_idx[valid_prims] = si;
        GltfPrimitive *pr = &base_prims[valid_prims++];
        pr->mat_idx = (mat_map && sm->mat_idx < km->mat_count) ? (int32_t)mat_map[sm->mat_idx] : -1;

        /* 1. Frame-0 POSITION */
        pr->acc_pos = gb_emit_position_accessor(gb, km, sm, km->positions);

        /* 2. NORMAL */
        bb_align4(&gb->bin, 0);
        size_t nrm_off = gb->bin.len;
        for (uint32_t vi = 0; vi < vcnt; vi++) {
            float dn[3] = { sm->verts[vi].nx, sm->verts[vi].ny, sm->verts[vi].nz };
            float gn[3];
            dk2_to_gltf_vec3(dn, gn);
            float len2 = gn[0] * gn[0] + gn[1] * gn[1] + gn[2] * gn[2];
            if (len2 > 1e-10f) {
                float inv = 1.0f / sqrtf(len2);
                gn[0] *= inv; gn[1] *= inv; gn[2] *= inv;
            } else {
                gn[0] = 0.0f; gn[1] = 1.0f; gn[2] = 0.0f;
            }
            bb_append_f32(&gb->bin, gn[0]);
            bb_append_f32(&gb->bin, gn[1]);
            bb_append_f32(&gb->bin, gn[2]);
        }
        uint32_t bv_nrm = gb_add_bv(gb, nrm_off, (size_t)vcnt * 12u, 34962u);
        GltfAccessor a_nrm = { bv_nrm, 5126u, vcnt, "VEC3", false, {0}, {0} };
        pr->acc_nrm = gb_add_acc(gb, &a_nrm);

        /* 3. TEXCOORD_0 */
        bb_align4(&gb->bin, 0);
        size_t uv_off = gb->bin.len;
        for (uint32_t vi = 0; vi < vcnt; vi++) {
            bb_append_f32(&gb->bin, sm->verts[vi].u);
            bb_append_f32(&gb->bin, sm->verts[vi].v);
        }
        uint32_t bv_uv = gb_add_bv(gb, uv_off, (size_t)vcnt * 8u, 34962u);
        GltfAccessor a_uv = { bv_uv, 5126u, vcnt, "VEC2", false, {0}, {0} };
        pr->acc_uv = gb_add_acc(gb, &a_uv);

        /* 4. INDICES */
        bb_align4(&gb->bin, 0);
        size_t idx_off = gb->bin.len;
        for (uint32_t i = 0; i < icnt; i++) bb_append_u16(&gb->bin, indices[i]);
        free(indices);
        uint32_t bv_idx = gb_add_bv(gb, idx_off, (size_t)icnt * 2u, 34963u);
        bb_align4(&gb->bin, 0);
        GltfAccessor a_idx = { bv_idx, 5123u, icnt, "SCALAR", false, {0}, {0} };
        pr->acc_idx = gb_add_acc(gb, &a_idx);

        /* 5. Morph targets (ANIM_MODE_MORPH) */
        if (morph_count > 0) {
            pr->morph_count = morph_count;
            pr->acc_morph_pos = (uint32_t *)malloc(morph_count * sizeof(uint32_t));
            if (pr->acc_morph_pos) {
                for (uint32_t mi = 0; mi < morph_count; mi++) {
                    const float *frame_pos = km->positions + (size_t)(mi + 1u) * (size_t)km->vert_count * 3u;
                    bb_align4(&gb->bin, 0);
                    size_t m_off = gb->bin.len;
                    float dmin[3] = { 1e30f,  1e30f,  1e30f };
                    float dmax[3] = {-1e30f, -1e30f, -1e30f };
                    for (uint32_t vi = 0; vi < vcnt; vi++) {
                        uint32_t pidx = sm->verts[vi].pos_idx;
                        if (pidx >= km->vert_count) pidx = 0;
                        float p0[3], pk[3];
                        dk2_to_gltf_vec3(km->positions + (size_t)pidx * 3u, p0);
                        dk2_to_gltf_vec3(frame_pos + (size_t)pidx * 3u, pk);
                        for (int k = 0; k < 3; k++) {
                            float d = pk[k] - p0[k];
                            if (!isfinite(d)) d = 0.0f;
                            if (d < dmin[k]) dmin[k] = d;
                            if (d > dmax[k]) dmax[k] = d;
                            bb_append_f32(&gb->bin, d);
                        }
                    }
                    uint32_t bv_m = gb_add_bv(gb, m_off, (size_t)vcnt * 12u, 34962u);
                    GltfAccessor a_m = { bv_m, 5126u, vcnt, "VEC3", true,
                                         { dmin[0], dmin[1], dmin[2] }, { dmax[0], dmax[1], dmax[2] } };
                    pr->acc_morph_pos[mi] = gb_add_acc(gb, &a_m);
                }
            } else {
                pr->morph_count = 0;
            }
        }
    }

    free(mat_map);
    if (valid_prims == 0) {
        free(base_prims);
        free(valid_sm_idx);
        return false;
    }

    const char *label = (node_name && *node_name) ? node_name
                      : (km->mesh_name[0] ? km->mesh_name : "mesh");
    char anim_label[128];
    snprintf(anim_label, sizeof(anim_label), "%s", label);
    char *dot = strrchr(anim_label, '.');
    if (dot && strcasecmp(dot, ".kmf") == 0) *dot = '\0';

    /* Emit animation timestamps accessor if animated */
    uint32_t acc_time = 0;
    uint32_t time_key_count = 0;
    uint32_t anim_idx = 0;
    bool created_anim = false;
    float duration = 0.1f;

    if (do_anim || (is_bundled && anim_mode != ANIM_MODE_NONE)) {
        anim_idx = gb_add_anim(gb, anim_label);
        created_anim = true;
    }

    if (do_anim) {
        uint32_t kf_count = km->sampled_count;
        time_key_count = (anim_mode == ANIM_MODE_FRAMES) ? (kf_count + 1u) : kf_count;
        bb_align4(&gb->bin, 0);
        size_t t_off = gb->bin.len;
        float tmin = 0.0f, tmax = 0.0f;
        for (uint32_t k = 0; k < kf_count; k++) {
            float t = (float)km->sampled_frames[k] / fps;
            if (k == 0 || t < tmin) tmin = t;
            if (k == 0 || t > tmax) tmax = t;
            bb_append_f32(&gb->bin, t);
        }
        if (anim_mode == ANIM_MODE_FRAMES) {
            float step = (kf_count >= 2u)
                       ? (float)(km->sampled_frames[kf_count - 1u] - km->sampled_frames[kf_count - 2u])
                       : 1.0f;
            if (step < 1.0f) step = 1.0f;
            float tend = ((float)km->sampled_frames[kf_count - 1u] + step) / fps;
            if (tend > tmax) tmax = tend;
            bb_append_f32(&gb->bin, tend);
        }
        duration = (tmax > 0.0f) ? tmax : 0.1f;
        uint32_t bv_t = gb_add_bv(gb, t_off, (size_t)time_key_count * 4u, 0);
        GltfAccessor a_t = { bv_t, 5126u, time_key_count, "SCALAR", true, { tmin, 0, 0 }, { tmax, 0, 0 } };
        acc_time = gb_add_acc(gb, &a_t);
    }

    uint32_t clip_node_idx = 0;
    if (do_anim && anim_mode == ANIM_MODE_FRAMES) {
        uint32_t kf_count = km->sampled_count;
        clip_node_idx = gb_add_node(gb, anim_label, -1, !is_bundled);
        if (opt_translation) {
            dk2_to_gltf_vec3(opt_translation, gb->nodes[clip_node_idx].translation);
            gb->nodes[clip_node_idx].has_translation = true;
        }
        if (is_bundled) {
            float sv = initially_visible ? 1.0f : 0.0f;
            gb->nodes[clip_node_idx].has_scale = true;
            gb->nodes[clip_node_idx].scale[0] = sv;
            gb->nodes[clip_node_idx].scale[1] = sv;
            gb->nodes[clip_node_idx].scale[2] = sv;
        }
        uint32_t *child_ids = (uint32_t *)malloc(kf_count * sizeof(uint32_t));
        if (!child_ids) {
            free(base_prims);
            free(valid_sm_idx);
            return false;
        }

        for (uint32_t k = 0; k < kf_count; k++) {
            char fname[192];
            if (is_bundled) {
                snprintf(fname, sizeof(fname), "%s_f%03u", anim_label, km->sampled_frames[k]);
            } else {
                snprintf(fname, sizeof(fname), "frame_%03u", km->sampled_frames[k]);
            }
            GltfPrimitive *fprims = NULL;
            if (k == 0) {
                fprims = base_prims;
            } else {
                fprims = (GltfPrimitive *)calloc(valid_prims, sizeof(GltfPrimitive));
                if (!fprims) continue;
                const float *frame_pos = km->positions + (size_t)k * (size_t)km->vert_count * 3u;
                for (uint32_t pi = 0; pi < valid_prims; pi++) {
                    fprims[pi] = base_prims[pi];
                    fprims[pi].morph_count   = 0;
                    fprims[pi].acc_morph_pos = NULL;
                    fprims[pi].acc_pos = gb_emit_position_accessor(
                        gb, km, &km->submeshes[valid_sm_idx[pi]], frame_pos);
                }
            }
            uint32_t midx = gb_add_mesh(gb, fname, fprims, valid_prims, 0);
            uint32_t cidx = gb_add_node(gb, fname, (int32_t)midx, false);
            gb->nodes[cidx].has_scale = true;
            float s0 = (k == 0) ? 1.0f : 0.0f;
            gb->nodes[cidx].scale[0] = s0;
            gb->nodes[cidx].scale[1] = s0;
            gb->nodes[cidx].scale[2] = s0;
            child_ids[k] = cidx;

            bb_align4(&gb->bin, 0);
            size_t s_off = gb->bin.len;
            for (uint32_t t = 0; t < time_key_count; t++) {
                bool visible = (t == k) || (k == kf_count - 1u && t == time_key_count - 1u);
                float sv = visible ? 1.0f : 0.0f;
                bb_append_f32(&gb->bin, sv);
                bb_append_f32(&gb->bin, sv);
                bb_append_f32(&gb->bin, sv);
            }
            uint32_t bv_s = gb_add_bv(gb, s_off, (size_t)time_key_count * 12u, 0);
            GltfAccessor a_s = { bv_s, 5126u, time_key_count, "VEC3", true,
                                 { 0.0f, 0.0f, 0.0f }, { 1.0f, 1.0f, 1.0f } };
            uint32_t acc_s = gb_add_acc(gb, &a_s);
            gb_anim_add_chan(gb, anim_idx, cidx, "scale", "STEP", acc_time, acc_s);
        }
        gb->nodes[clip_node_idx].children    = child_ids;
        gb->nodes[clip_node_idx].child_count = kf_count;
    } else {
        uint32_t midx = gb_add_mesh(gb, anim_label, base_prims, valid_prims, morph_count);
        clip_node_idx = gb_add_node(gb, anim_label, (int32_t)midx, !is_bundled);
        if (opt_translation) {
            dk2_to_gltf_vec3(opt_translation, gb->nodes[clip_node_idx].translation);
            gb->nodes[clip_node_idx].has_translation = true;
        }
        if (is_bundled) {
            float sv = initially_visible ? 1.0f : 0.0f;
            gb->nodes[clip_node_idx].has_scale = true;
            gb->nodes[clip_node_idx].scale[0] = sv;
            gb->nodes[clip_node_idx].scale[1] = sv;
            gb->nodes[clip_node_idx].scale[2] = sv;
        }
        if (morph_count > 0) {
            uint32_t kf_count = km->sampled_count;
            bb_align4(&gb->bin, 0);
            size_t w_off = gb->bin.len;
            for (uint32_t k = 0; k < kf_count; k++) {
                for (uint32_t m = 0; m < morph_count; m++) {
                    float w = (k > 0 && m == k - 1u) ? 1.0f : 0.0f;
                    bb_append_f32(&gb->bin, w);
                }
            }
            uint32_t bv_w = gb_add_bv(gb, w_off, (size_t)kf_count * morph_count * 4u, 0);
            GltfAccessor a_w = { bv_w, 5126u, kf_count * morph_count, "SCALAR", true,
                                 { 0.0f, 0.0f, 0.0f }, { 1.0f, 0.0f, 0.0f } };
            uint32_t acc_w = gb_add_acc(gb, &a_w);
            gb_anim_add_chan(gb, anim_idx, clip_node_idx, "weights", "LINEAR", acc_time, acc_w);
        }
    }

    if (out_clip_node_idx) *out_clip_node_idx = clip_node_idx;
    if (out_anim_idx && created_anim) *out_anim_idx = anim_idx;
    if (out_duration) *out_duration = duration;
    free(valid_sm_idx);
    return true;
}

static bool gb_append_kmf_mesh(GltfBuilder *gb, AssetStore *st, const KmfModel *km,
                               const char *node_name, const float *opt_translation,
                               AnimMode anim_mode, float fps) {
    return gb_append_kmf_clip_ex(gb, st, km, node_name, opt_translation, anim_mode, fps,
                                 false, true, NULL, NULL, NULL);
}

static bool gb_write_glb(GltfBuilder *gb, const char *path) {
    if (gb->node_count == 0 || gb->bin.oom) return false;
    bb_align4(&gb->bin, 0);

    ByteBuf js;
    bb_init(&js, 8192);
    bb_printf(&js, "{\"asset\":{\"version\":\"2.0\",\"generator\":\"dk2-recomp model-dumper\"},\"scene\":0,\"scenes\":[{\"nodes\":[");
    bool first_root = true;
    for (uint32_t i = 0; i < gb->node_count; i++) {
        if (!gb->nodes[i].is_root) continue;
        if (!first_root) bb_append_u8(&js, ',');
        first_root = false;
        bb_printf(&js, "%u", i);
    }
    bb_printf(&js, "]}],\"nodes\":[");
    for (uint32_t i = 0; i < gb->node_count; i++) {
        const GltfNode *nd = &gb->nodes[i];
        if (i) bb_append_u8(&js, ',');
        bb_printf(&js, "{\"name\":");
        bb_json_str(&js, nd->name);
        if (nd->mesh_idx >= 0) {
            bb_printf(&js, ",\"mesh\":%d", nd->mesh_idx);
        }
        if (nd->has_translation) {
            bb_printf(&js, ",\"translation\":[%.9g,%.9g,%.9g]",
                      nd->translation[0], nd->translation[1], nd->translation[2]);
        }
        if (nd->has_scale) {
            bb_printf(&js, ",\"scale\":[%.9g,%.9g,%.9g]",
                      nd->scale[0], nd->scale[1], nd->scale[2]);
        }
        if (nd->child_count > 0 && nd->children) {
            bb_printf(&js, ",\"children\":[");
            for (uint32_t c = 0; c < nd->child_count; c++) {
                if (c) bb_append_u8(&js, ',');
                bb_printf(&js, "%u", nd->children[c]);
            }
            bb_append_u8(&js, ']');
        }
        bb_append_u8(&js, '}');
    }

    bb_printf(&js, "],\"meshes\":[");
    for (uint32_t i = 0; i < gb->mesh_count; i++) {
        const GltfMesh *ms = &gb->meshes[i];
        if (i) bb_append_u8(&js, ',');
        bb_printf(&js, "{\"name\":");
        bb_json_str(&js, ms->name);
        bb_printf(&js, ",\"primitives\":[");
        for (uint32_t p = 0; p < ms->prim_count; p++) {
            const GltfPrimitive *pr = &ms->prims[p];
            if (p) bb_append_u8(&js, ',');
            bb_printf(&js, "{\"attributes\":{\"POSITION\":%u,\"NORMAL\":%u,\"TEXCOORD_0\":%u},\"indices\":%u",
                      pr->acc_pos, pr->acc_nrm, pr->acc_uv, pr->acc_idx);
            if (pr->mat_idx >= 0) bb_printf(&js, ",\"material\":%d", pr->mat_idx);
            if (pr->morph_count > 0 && pr->acc_morph_pos) {
                bb_printf(&js, ",\"targets\":[");
                for (uint32_t m = 0; m < pr->morph_count; m++) {
                    if (m) bb_append_u8(&js, ',');
                    bb_printf(&js, "{\"POSITION\":%u}", pr->acc_morph_pos[m]);
                }
                bb_append_u8(&js, ']');
            }
            bb_append_u8(&js, '}');
        }
        bb_append_u8(&js, ']');
        if (ms->morph_count > 0) {
            bb_printf(&js, ",\"weights\":[");
            for (uint32_t m = 0; m < ms->morph_count; m++) {
                if (m) bb_append_u8(&js, ',');
                bb_append_u8(&js, '0');
            }
            bb_append_u8(&js, ']');
        }
        bb_append_u8(&js, '}');
    }
    bb_append_u8(&js, ']');

    if (gb->mat_count > 0) {
        bb_printf(&js, ",\"materials\":[");
        for (uint32_t i = 0; i < gb->mat_count; i++) {
            const GltfMaterial *mt = &gb->mats[i];
            if (i) bb_append_u8(&js, ',');
            bool is_spec   = (mt->flags & 0x40u) != 0;
            bool is_double = (mt->flags & 0x02u) != 0;
            bool is_blend  = ((mt->flags & (0x04u | 0x08u)) != 0) || mt->tex_has_semi_alpha;
            bool is_mask   = !is_blend && (((mt->flags & 0x01u) != 0) || mt->tex_has_alpha);

            bb_printf(&js, "{\"name\":");
            bb_json_str(&js, mt->name);
            bb_printf(&js, ",\"pbrMetallicRoughness\":{\"metallicFactor\":%.2f,\"roughnessFactor\":%.2f",
                      is_spec ? 0.25f : 0.0f, is_spec ? 0.35f : 0.85f);
            if (mt->tex_idx >= 0) {
                bb_printf(&js, ",\"baseColorTexture\":{\"index\":%d}", mt->tex_idx);
            }
            bb_append_u8(&js, '}');
            if (is_double) bb_printf(&js, ",\"doubleSided\":true");
            if (is_blend) {
                bb_printf(&js, ",\"alphaMode\":\"BLEND\"");
            } else if (is_mask) {
                bb_printf(&js, ",\"alphaMode\":\"MASK\",\"alphaCutoff\":0.5");
            }
            bb_append_u8(&js, '}');
        }
        bb_append_u8(&js, ']');
    }

    if (gb->img_count > 0) {
        bb_printf(&js, ",\"samplers\":[{\"magFilter\":9729,\"minFilter\":9987,\"wrapS\":10497,\"wrapT\":10497}]");
        bb_printf(&js, ",\"textures\":[");
        for (uint32_t i = 0; i < gb->img_count; i++) {
            if (i) bb_append_u8(&js, ',');
            bb_printf(&js, "{\"sampler\":0,\"source\":%u}", i);
        }
        bb_printf(&js, "],\"images\":[");
        for (uint32_t i = 0; i < gb->img_count; i++) {
            if (i) bb_append_u8(&js, ',');
            bb_printf(&js, "{\"name\":");
            bb_json_str(&js, gb->imgs[i].name);
            bb_printf(&js, ",\"bufferView\":%u,\"mimeType\":\"image/png\"}", gb->imgs[i].bv_idx);
        }
        bb_append_u8(&js, ']');
    }

    bool has_nonempty_anim = false;
    for (uint32_t ai = 0; ai < gb->anim_count; ai++) {
        if (gb->anims[ai].chan_count > 0) { has_nonempty_anim = true; break; }
    }
    if (has_nonempty_anim) {
        bb_printf(&js, ",\"animations\":[");
        bool first_anim = true;
        for (uint32_t ai = 0; ai < gb->anim_count; ai++) {
            const GltfAnimation *a = &gb->anims[ai];
            if (a->chan_count == 0) continue;
            if (!first_anim) bb_append_u8(&js, ',');
            first_anim = false;
            bb_printf(&js, "{\"name\":");
            bb_json_str(&js, a->name[0] ? a->name : "Anim");
            bb_printf(&js, ",\"channels\":[");
            for (uint32_t i = 0; i < a->chan_count; i++) {
                const GltfAnimChannel *ch = &a->chans[i];
                if (i) bb_append_u8(&js, ',');
                bb_printf(&js, "{\"sampler\":%u,\"target\":{\"node\":%u,\"path\":\"%s\"}}",
                          i, ch->node_idx, ch->path);
            }
            bb_printf(&js, "],\"samplers\":[");
            for (uint32_t i = 0; i < a->chan_count; i++) {
                const GltfAnimChannel *ch = &a->chans[i];
                if (i) bb_append_u8(&js, ',');
                bb_printf(&js, "{\"input\":%u,\"interpolation\":\"%s\",\"output\":%u}",
                          ch->acc_input, ch->interpolation, ch->acc_output);
            }
            bb_printf(&js, "]}");
        }
        bb_append_u8(&js, ']');
    }

    bb_printf(&js, ",\"accessors\":[");
    for (uint32_t i = 0; i < gb->acc_count; i++) {
        const GltfAccessor *a = &gb->accs[i];
        if (i) bb_append_u8(&js, ',');
        bb_printf(&js, "{\"bufferView\":%u,\"componentType\":%u,\"count\":%u,\"type\":\"%s\"",
                  a->buffer_view, a->component_type, a->count, a->type);
        if (a->has_minmax) {
            if (strcmp(a->type, "SCALAR") == 0) {
                bb_printf(&js, ",\"min\":[%.9g],\"max\":[%.9g]", a->min_v[0], a->max_v[0]);
            } else {
                bb_printf(&js, ",\"min\":[%.9g,%.9g,%.9g],\"max\":[%.9g,%.9g,%.9g]",
                          a->min_v[0], a->min_v[1], a->min_v[2],
                          a->max_v[0], a->max_v[1], a->max_v[2]);
            }
        }
        bb_append_u8(&js, '}');
    }

    bb_printf(&js, "],\"bufferViews\":[");
    for (uint32_t i = 0; i < gb->bv_count; i++) {
        const GltfBufView *bv = &gb->bvs[i];
        if (i) bb_append_u8(&js, ',');
        bb_printf(&js, "{\"buffer\":0,\"byteOffset\":%zu,\"byteLength\":%zu",
                  bv->byte_offset, bv->byte_length);
        if (bv->target != 0) bb_printf(&js, ",\"target\":%u", bv->target);
        bb_append_u8(&js, '}');
    }
    bb_printf(&js, "],\"buffers\":[{\"byteLength\":%zu}]}", gb->bin.len);

    if (js.oom) {
        bb_free(&js);
        return false;
    }
    bb_align4(&js, 0x20u);

    uint32_t total_len = (uint32_t)(12u + 8u + js.len + 8u + gb->bin.len);
    uint8_t glb_hdr[20];
    uint8_t bin_hdr[8];
    memcpy(glb_hdr + 0, "glTF", 4);
    uint32_t v2 = 2u, jlen = (uint32_t)js.len, jtype = 0x4E4F534Au;
    uint32_t blen = (uint32_t)gb->bin.len, btype = 0x004E4942u;
    memcpy(glb_hdr + 4, &v2, 4);
    memcpy(glb_hdr + 8, &total_len, 4);
    memcpy(glb_hdr + 12, &jlen, 4);
    memcpy(glb_hdr + 16, &jtype, 4);
    memcpy(bin_hdr + 0, &blen, 4);
    memcpy(bin_hdr + 4, &btype, 4);

    FILE *fp = fopen(path, "wb");
    if (!fp) {
        bb_free(&js);
        return false;
    }
    bool ok = (fwrite(glb_hdr, 1, 20, fp) == 20) &&
              (fwrite(js.data, 1, js.len, fp) == js.len) &&
              (fwrite(bin_hdr, 1, 8, fp) == 8) &&
              (gb->bin.len == 0 || fwrite(gb->bin.data, 1, gb->bin.len, fp) == gb->bin.len);
    fclose(fp);
    bb_free(&js);
    return ok;
}

static void sanitize_output_stem(const char *kmf_name, char *out, size_t cap) {
    const char *base = kmf_name;
    for (const char *p = kmf_name; *p; p++) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    size_t n = 0;
    for (const char *p = base; *p && n + 1 < cap; p++) {
        char c = *p;
        if (c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            c = '_';
        }
        out[n++] = c;
    }
    out[n] = '\0';
    if (n >= 4 && strcasecmp(out + n - 4, ".kmf") == 0) {
        out[n - 4] = '\0';
    }
}

static bool entry_matches_cli(const DumpConfig *cfg, const char *name) {
    if (cfg->exact_count > 0) {
        char stem[256];
        sanitize_output_stem(name, stem, sizeof(stem));
        for (int i = 0; i < cfg->exact_count; i++) {
            if (strcasecmp(name, cfg->exact_names[i]) == 0 ||
                strcasecmp(stem, cfg->exact_names[i]) == 0) {
                return true;
            }
        }
        return false;
    }
    if (cfg->filter && *cfg->filter) {
        return str_contains_ci(name, cfg->filter);
    }
    return true;
}

/* =========================================================================
 * KWD Entity Bundling (Data/editor/{Creatures,Doors,Traps,Objects}.kwd)
 *
 * Groups all KMF animation clips belonging to the same creature, door, trap,
 * or animated object into a single multi-animation .glb file.
 * ========================================================================= */

typedef enum {
    BUNDLE_CREATURE = 0,
    BUNDLE_DOOR     = 1,
    BUNDLE_TRAP     = 2,
    BUNDLE_OBJECT   = 3
} BundleCategory;

typedef struct {
    char     clip_name[96];
    uint32_t wad_idx;
} BundleClip;

typedef struct {
    char           name[128];
    BundleCategory category;
    BundleClip    *clips;
    uint32_t       clip_count;
    uint32_t       clip_cap;
} EntityBundle;

typedef struct {
    EntityBundle *items;
    uint32_t      count;
    uint32_t      cap;
    bool         *wad_claimed; /* length = store.wad_count */
} BundleList;

static void bundle_list_free(BundleList *bl) {
    if (bl->items) {
        for (uint32_t i = 0; i < bl->count; i++) free(bl->items[i].clips);
        free(bl->items);
    }
    free(bl->wad_claimed);
    memset(bl, 0, sizeof(*bl));
}

static EntityBundle *bundle_list_add(BundleList *bl, const char *name, BundleCategory cat) {
    if (bl->count >= bl->cap) {
        bl->cap = bl->cap ? bl->cap * 2 : 64;
        bl->items = (EntityBundle *)realloc(bl->items, bl->cap * sizeof(EntityBundle));
    }
    EntityBundle *eb = &bl->items[bl->count++];
    memset(eb, 0, sizeof(*eb));
    snprintf(eb->name, sizeof(eb->name), "%s", name);
    eb->category = cat;
    return eb;
}

static void bundle_add_clip_unique(EntityBundle *eb, const char *clip_name, uint32_t wad_idx) {
    for (uint32_t i = 0; i < eb->clip_count; i++) {
        if (eb->clips[i].wad_idx == wad_idx) return;
    }
    char unique_name[96];
    snprintf(unique_name, sizeof(unique_name), "%s", clip_name);
    for (uint32_t suffix = 2; suffix < 64; suffix++) {
        bool dup = false;
        for (uint32_t i = 0; i < eb->clip_count; i++) {
            if (strcasecmp(eb->clips[i].clip_name, unique_name) == 0) {
                dup = true;
                break;
            }
        }
        if (!dup) break;
        snprintf(unique_name, sizeof(unique_name), "%s_%u", clip_name, suffix);
    }
    if (eb->clip_count >= eb->clip_cap) {
        eb->clip_cap = eb->clip_cap ? eb->clip_cap * 2 : 16;
        eb->clips = (BundleClip *)realloc(eb->clips, eb->clip_cap * sizeof(BundleClip));
    }
    BundleClip *bc = &eb->clips[eb->clip_count++];
    snprintf(bc->clip_name, sizeof(bc->clip_name), "%s", unique_name);
    bc->wad_idx = wad_idx;
}

typedef struct {
    uint32_t    offset;
    const char *label;
} KwdSlotDef;

static const KwdSlotDef kCreatureSlots[] = {
    { 1712, "Idle1" },        { 2636, "Idle2" },        { 4311, "Idle3" },
    { 4227, "Melee2" },       { 4395, "Idle4" },        { 4479, "Idle3b" },
    { 4563, "Idle4b" },       {  116, "Walk" },         {  200, "Run" },
    { 4815, "WalkBack" },     { 5175, "StealthWalk" },  {  452, "Melee" },
    {  536, "Magic" },        {  368, "RecoilFront" },  { 1796, "RecoilBack" },
    {  620, "Die" },          { 5259, "DiePose" },      { 2048, "Fallback" },
    { 2300, "Getup" },        {  704, "Happy" },        {  788, "Angry" },
    { 2384, "Dance" },        { 1964, "Pray" },         { 1124, "Eat" },
    { 1628, "Drink" },        { 1040, "Sleep" },        { 1208, "Research" },
    { 1880, "Building" },     { 4647, "Dig2" },         {  872, "Stunned" },
    {  956, "Swing" },        {  284, "Dragged" },      { 1460, "Torture" },
    { 2132, "Electrocuted" }, { 2216, "Electrocute" },  { 2552, "Entrance" },
    { 2468, "Drunk" },        { 2888, "Drunk2" },       { 4049, "DrunkIdle" },
    { 2720, "Special1" },     { 2804, "Special2" },     { 2972, "Special3" },
    { 5091, "Pose" }
};

static const KwdSlotDef kDoorSlots[] = {
    {  32, "Closed" }, { 368, "Open" }, { 452, "Close" }
};

static const KwdSlotDef kTrapSlots[] = {
    {  32, "Idle" }, { 368, "Active" }, { 527, "Base" }
};

static const KwdSlotDef kObjectSlots[] = {
    {  32, "Idle" }, { 284, "Swing" }, { 452, "Action1" },
    { 536, "Action2" }, { 620, "Action3" }, { 704, "Action4" }
};

static void read_cstr_fixed(const uint8_t *src, size_t max_len, char *out, size_t out_cap) {
    size_t n = 0;
    while (n < max_len && n + 1 < out_cap && src[n] != 0) {
        out[n] = (char)src[n];
        n++;
    }
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '\t')) out[--n] = '\0';
}

static bool kmf_entry_is_anim(const AssetStore *st, uint32_t wad_idx) {
    size_t len = 0;
    uint8_t *buf = store_load_kmf_bytes(st, wad_idx, &len);
    if (!buf) return false;
    bool is_a = (len >= 28 && memcmp(buf, "KMSH", 4) == 0 && rd_u32(buf + 20) == 2u);
    free(buf);
    return is_a;
}

static void derive_clip_suffix(const char *kmf_name, char *out, size_t cap) {
    char stem[128];
    sanitize_output_stem(kmf_name, stem, sizeof(stem));
    const char *sep = NULL;
    for (const char *p = stem; *p; p++) {
        if (*p == '-' || *p == '_') { sep = p + 1; break; }
    }
    if (sep && *sep) {
        snprintf(out, cap, "%s", sep);
    } else {
        snprintf(out, cap, "%s", stem);
    }
}

static void load_single_kwd(const AssetStore *st, BundleList *bl,
                            const char *rel_path, size_t rec_sz,
                            BundleCategory cat,
                            const KwdSlotDef *slots, size_t slot_count,
                            bool require_multi_or_anim) {
    char host_path[1024];
    if (!resolve_path_ci(st->game_dir, rel_path, host_path, sizeof(host_path))) return;
    FILE *fp = fopen(host_path, "rb");
    if (!fp) return;
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsz < 56 || fsz > 16 * 1024 * 1024) { fclose(fp); return; }
    uint8_t *buf = (uint8_t *)malloc((size_t)fsz);
    if (!buf || fread(buf, 1, (size_t)fsz, fp) != (size_t)fsz) {
        free(buf); fclose(fp); return;
    }
    fclose(fp);

    const uint8_t *body = buf + 56;
    size_t body_len = (size_t)fsz - 56;
    size_t nrec = body_len / rec_sz;

    for (size_t r = 0; r < nrec; r++) {
        const uint8_t *rec = body + r * rec_sz;
        char ename[128];
        read_cstr_fixed(rec, 32, ename, sizeof(ename));
        if (!ename[0]) continue;

        /* Skip campaign-boss "Unique *" clones in Creatures.kwd and dummy entries */
        if (cat == BUNDLE_CREATURE && strncasecmp(ename, "Unique ", 7) == 0) continue;
        if (cat == BUNDLE_TRAP && strcasecmp(ename, "Magic Door") == 0) continue;

        /* Collect valid WAD clips for this entity */
        BundleClip tmp_clips[64];
        uint32_t tmp_cnt = 0;
        bool any_anim = false;
        for (size_t s = 0; s < slot_count && tmp_cnt < 64; s++) {
            if (slots[s].offset + 4 > rec_sz) continue;
            char cname[128];
            read_cstr_fixed(rec + slots[s].offset, 64, cname, sizeof(cname));
            if (!cname[0]) continue;
            int32_t widx = wad_find_by_name(st, cname);
            if (widx < 0) continue;
            bool dup = false;
            for (uint32_t k = 0; k < tmp_cnt; k++) {
                if (tmp_clips[k].wad_idx == (uint32_t)widx) { dup = true; break; }
            }
            if (dup) continue;
            if (!any_anim && kmf_entry_is_anim(st, (uint32_t)widx)) any_anim = true;

            /* For Objects, derive descriptive animation name from KMF filename when nicer */
            const char *lbl = slots[s].label;
            char derived[96];
            if (cat == BUNDLE_OBJECT) {
                derive_clip_suffix(st->wad_entries[widx].name, derived, sizeof(derived));
                lbl = derived;
            }
            snprintf(tmp_clips[tmp_cnt].clip_name, sizeof(tmp_clips[tmp_cnt].clip_name), "%s", lbl);
            tmp_clips[tmp_cnt].wad_idx = (uint32_t)widx;
            tmp_cnt++;
        }

        if (tmp_cnt == 0) continue;
        if (require_multi_or_anim && (tmp_cnt < 2 || !any_anim)) continue;

        EntityBundle *eb = bundle_list_add(bl, ename, cat);
        for (uint32_t k = 0; k < tmp_cnt; k++) {
            bundle_add_clip_unique(eb, tmp_clips[k].clip_name, tmp_clips[k].wad_idx);
            bl->wad_claimed[tmp_clips[k].wad_idx] = true;
        }
    }

    free(buf);
}

/* Absorb remaining unreferenced same-prefix animation clips into their creature
 * (e.g. StoneKnight-Pray, StoneKnight-Happy, StoneKnight-Angry, StoneKni-Dragged_Pose,
 * REA3_Dance, Imp_Angry, Imp_Pull) while ignoring Start/End transitions and ghost overlays. */
static void absorb_extra_creature_clips(const AssetStore *st, BundleList *bl) {
    typedef struct {
        char     prefix[64];
        uint32_t bundle_idx;
        bool     ambiguous;
    } PrefixMap;

    PrefixMap pmaps[256];
    uint32_t pcnt = 0;

    for (uint32_t bi = 0; bi < bl->count; bi++) {
        const EntityBundle *eb = &bl->items[bi];
        if (eb->category != BUNDLE_CREATURE) continue;
        for (uint32_t ci = 0; ci < eb->clip_count; ci++) {
            char stem[128];
            sanitize_output_stem(st->wad_entries[eb->clips[ci].wad_idx].name, stem, sizeof(stem));
            const char *sep = NULL;
            for (const char *p = stem; *p; p++) {
                if (*p == '-' || *p == '_') { sep = p; break; }
            }
            if (!sep) continue;
            size_t plen = (size_t)(sep - stem);
            if (plen < 3 || plen >= 60) continue;
            char pref[64];
            memcpy(pref, stem, plen);
            pref[plen] = '\0';
            if (strncasecmp(pref, "Creature", 8) == 0 || strcasecmp(pref, "G") == 0) continue;

            bool found = false;
            for (uint32_t k = 0; k < pcnt; k++) {
                if (strcasecmp(pmaps[k].prefix, pref) == 0) {
                    if (pmaps[k].bundle_idx != bi) pmaps[k].ambiguous = true;
                    found = true;
                    break;
                }
            }
            if (!found && pcnt < 256) {
                snprintf(pmaps[pcnt].prefix, sizeof(pmaps[pcnt].prefix), "%s", pref);
                pmaps[pcnt].bundle_idx = bi;
                pmaps[pcnt].ambiguous  = false;
                pcnt++;
            }
        }
    }

    for (uint32_t wi = 0; wi < st->wad_count; wi++) {
        if (bl->wad_claimed[wi]) continue;
        const char *wname = st->wad_entries[wi].name;
        if (strncasecmp(wname, "G_", 2) == 0 || strncasecmp(wname, "Group_", 6) == 0) continue;
        char stem[128];
        sanitize_output_stem(wname, stem, sizeof(stem));
        size_t slen = strlen(stem);
        /* Skip transition clips (*Start / *End) and beds */
        if ((slen > 5 && strcasecmp(stem + slen - 5, "Start") == 0) ||
            (slen > 3 && strcasecmp(stem + slen - 3, "End") == 0) ||
            str_contains_ci(stem, "bed")) {
            continue;
        }
        const char *sep = NULL;
        for (const char *p = stem; *p; p++) {
            if (*p == '-' || *p == '_') { sep = p; break; }
        }
        if (!sep || !sep[1]) continue;
        size_t plen = (size_t)(sep - stem);
        if (plen < 3) continue;

        int32_t match_bi = -1;
        for (uint32_t k = 0; k < pcnt; k++) {
            if (pmaps[k].ambiguous) continue;
            size_t mplen = strlen(pmaps[k].prefix);
            if ((plen == mplen && strncasecmp(stem, pmaps[k].prefix, plen) == 0) ||
                (mplen >= 8 && plen == 8 && strncasecmp(stem, pmaps[k].prefix, 8) == 0)) {
                match_bi = (int32_t)pmaps[k].bundle_idx;
                break;
            }
        }
        if (match_bi < 0) continue;
        if (!kmf_entry_is_anim(st, wi) && !str_contains_ci(stem, "Pose")) continue;

        bundle_add_clip_unique(&bl->items[match_bi], sep + 1, wi);
        bl->wad_claimed[wi] = true;
    }
}

static void build_kwd_bundles(const AssetStore *st, BundleList *bl) {
    memset(bl, 0, sizeof(*bl));
    bl->wad_claimed = (bool *)calloc(st->wad_count ? st->wad_count : 1, sizeof(bool));
    if (!bl->wad_claimed) return;

    load_single_kwd(st, bl, "Data/editor/Creatures.kwd", 5449, BUNDLE_CREATURE,
                    kCreatureSlots, sizeof(kCreatureSlots) / sizeof(kCreatureSlots[0]), false);
    load_single_kwd(st, bl, "Data/editor/Doors.kwd", 616, BUNDLE_DOOR,
                    kDoorSlots, sizeof(kDoorSlots) / sizeof(kDoorSlots[0]), true);
    load_single_kwd(st, bl, "Data/editor/Traps.kwd", 579, BUNDLE_TRAP,
                    kTrapSlots, sizeof(kTrapSlots) / sizeof(kTrapSlots[0]), true);
    load_single_kwd(st, bl, "Data/editor/Objects.kwd", 894, BUNDLE_OBJECT,
                    kObjectSlots, sizeof(kObjectSlots) / sizeof(kObjectSlots[0]), true);
    absorb_extra_creature_clips(st, bl);
}

static uint32_t gb_emit_const_scale_acc(GltfBuilder *gb, float s) {
    bb_align4(&gb->bin, 0);
    size_t off = gb->bin.len;
    for (int i = 0; i < 6; i++) bb_append_f32(&gb->bin, s);
    uint32_t bv = gb_add_bv(gb, off, 24u, 0);
    GltfAccessor a = { bv, 5126u, 2u, "VEC3", true, { s, s, s }, { s, s, s } };
    return gb_add_acc(gb, &a);
}

static bool export_bundled_entity(AssetStore *st, const EntityBundle *eb,
                                  const DumpConfig *cfg, const char *out_path,
                                  uint32_t *out_anim_count) {
    if (eb->clip_count == 0) return false;
    uint32_t parse_max_frames = (cfg->anim_mode == ANIM_MODE_NONE) ? 1u : cfg->max_frames;

    /* Pick default rest-pose clip (prefer Idle1 -> Idle -> Idle2 -> Walk -> first) */
    uint32_t default_ci = 0;
    static const char *const kPrefRest[] = { "Idle1", "Idle", "Idle2", "Closed", "Open", "Walk" };
    for (size_t pi = 0; pi < sizeof(kPrefRest) / sizeof(kPrefRest[0]); pi++) {
        bool found = false;
        for (uint32_t ci = 0; ci < eb->clip_count; ci++) {
            if (strcasecmp(eb->clips[ci].clip_name, kPrefRest[pi]) == 0) {
                default_ci = ci;
                found = true;
                break;
            }
        }
        if (found) break;
    }

    GltfBuilder gb;
    gb_init(&gb);

    /* Single-clip bundle falls back to normal single-model export */
    if (eb->clip_count == 1u) {
        size_t len = 0;
        uint8_t *buf = store_load_kmf_bytes(st, eb->clips[0].wad_idx, &len);
        bool ok = false;
        if (buf) {
            KmfModel km;
            if (kmf_parse(buf, len, parse_max_frames, &km)) {
                ok = gb_append_kmf_mesh(&gb, st, &km, eb->name, NULL, cfg->anim_mode, cfg->fps);
                kmf_free(&km);
            }
            free(buf);
        }
        if (ok) ok = gb_write_glb(&gb, out_path);
        if (out_anim_count) *out_anim_count = gb.anim_count;
        gb_free(&gb);
        return ok;
    }

    /* Multi-clip bundled GLB: root node + N clip container children + N animations */
    uint32_t root_nidx = gb_add_node(&gb, eb->name, -1, true);
    uint32_t *clip_nodes = (uint32_t *)calloc(eb->clip_count, sizeof(uint32_t));
    uint32_t *clip_anims = (uint32_t *)calloc(eb->clip_count, sizeof(uint32_t));
    float    *clip_durs  = (float *)calloc(eb->clip_count, sizeof(float));
    uint32_t  built_cnt  = 0;

    if (!clip_nodes || !clip_anims || !clip_durs) {
        free(clip_nodes); free(clip_anims); free(clip_durs);
        gb_free(&gb);
        return false;
    }

    for (uint32_t ci = 0; ci < eb->clip_count; ci++) {
        size_t len = 0;
        uint8_t *buf = store_load_kmf_bytes(st, eb->clips[ci].wad_idx, &len);
        if (!buf) continue;
        KmfModel km;
        bool parsed = kmf_parse(buf, len, parse_max_frames, &km);
        free(buf);
        if (!parsed) continue;
        if (km.fmt != 1u && km.fmt != 2u) { kmf_free(&km); continue; }

        uint32_t cnode = 0, canim = 0;
        float cdur = 0.1f;
        bool init_vis = (ci == default_ci);
        if (gb_append_kmf_clip_ex(&gb, st, &km, eb->clips[ci].clip_name, NULL,
                                  cfg->anim_mode, cfg->fps, true, init_vis,
                                  &cnode, &canim, &cdur)) {
            clip_nodes[built_cnt] = cnode;
            clip_anims[built_cnt] = canim;
            clip_durs[built_cnt]  = cdur;
            built_cnt++;
        }
        kmf_free(&km);
    }

    if (built_cnt == 0) {
        free(clip_nodes); free(clip_anims); free(clip_durs);
        gb_free(&gb);
        return false;
    }

    /* Ensure at least one clip is visible at rest pose if default_ci failed to parse */
    bool any_vis = false;
    for (uint32_t i = 0; i < built_cnt; i++) {
        if (gb.nodes[clip_nodes[i]].scale[0] > 0.5f) { any_vis = true; break; }
    }
    if (!any_vis) {
        gb.nodes[clip_nodes[0]].scale[0] = 1.0f;
        gb.nodes[clip_nodes[0]].scale[1] = 1.0f;
        gb.nodes[clip_nodes[0]].scale[2] = 1.0f;
    }

    gb.nodes[root_nidx].children    = clip_nodes;
    gb.nodes[root_nidx].child_count = built_cnt;

    /* Add clip-visibility STEP tracks to every animation so switching clips in
     * Godot / Blender / Three.js cleanly shows only the active clip. */
    if (cfg->anim_mode != ANIM_MODE_NONE && built_cnt > 1u) {
        uint32_t acc_vis_on  = gb_emit_const_scale_acc(&gb, 1.0f);
        uint32_t acc_vis_off = gb_emit_const_scale_acc(&gb, 0.0f);

        for (uint32_t i = 0; i < built_cnt; i++) {
            float dur = (clip_durs[i] > 0.0f) ? clip_durs[i] : 0.1f;
            bb_align4(&gb.bin, 0);
            size_t toff = gb.bin.len;
            bb_append_f32(&gb.bin, 0.0f);
            bb_append_f32(&gb.bin, dur);
            uint32_t bv_t = gb_add_bv(&gb, toff, 8u, 0);
            GltfAccessor a_t = { bv_t, 5126u, 2u, "SCALAR", true, { 0.0f, 0, 0 }, { dur, 0, 0 } };
            uint32_t acc_t = gb_add_acc(&gb, &a_t);

            for (uint32_t j = 0; j < built_cnt; j++) {
                gb_anim_add_chan(&gb, clip_anims[i], clip_nodes[j], "scale", "STEP",
                                 acc_t, (j == i) ? acc_vis_on : acc_vis_off);
            }
        }
    }

    bool ok = gb_write_glb(&gb, out_path);
    if (out_anim_count) *out_anim_count = gb.anim_count;
    free(clip_anims);
    free(clip_durs);
    gb_free(&gb); /* frees clip_nodes via gb.nodes[root_nidx].children */
    return ok;
}

static const char *bundle_category_dir(BundleCategory cat) {
    switch (cat) {
        case BUNDLE_CREATURE: return "creatures";
        case BUNDLE_DOOR:     return "doors";
        case BUNDLE_TRAP:     return "traps";
        case BUNDLE_OBJECT:   return "objects";
        default:              return "animated";
    }
}

static const char *bundle_category_tag(BundleCategory cat) {
    switch (cat) {
        case BUNDLE_CREATURE: return "CREATURE";
        case BUNDLE_DOOR:     return "DOOR    ";
        case BUNDLE_TRAP:     return "TRAP    ";
        case BUNDLE_OBJECT:   return "OBJECT  ";
        default:              return "BUNDLE  ";
    }
}

static void print_usage(const char *prog) {
    printf(
        "Usage: %s [options] [model_or_creature_name ...]\n"
        "\n"
        "Export Dungeon Keeper 2 KMF 3D models from Data/Meshes.WAD to glTF 2.0 (.glb)\n"
        "with embedded PNG textures from DK2TextureCache/EngineTextures.{dir,dat}.\n"
        "\n"
        "By default, animations belonging to the same creature, door, trap, or animated\n"
        "object (from Data/editor/*.kwd) are baked into ONE multi-animation .glb file.\n"
        "\n"
        "Options:\n"
        "  -g, --game-dir <path>    DK2 installation directory (default: $DK2_GAME_DIR or '.')\n"
        "  -o, --out <dir>          Output directory (default: models/dump)\n"
        "  -a, --anim <mode>        Animation export mode (default: frames):\n"
        "                             frames  Per-frame nodes with STEP visibility (works in all viewers)\n"
        "                             morph   Single mesh per clip with morph targets & LINEAR interpolation\n"
        "                             none    Static frame-0 pose only\n"
        "      --no-group           Export one .glb per .kmf clip instead of bundling creatures/doors/traps\n"
        "      --only-creatures     Export/list only bundled creatures (e.g. Imp, Horny, Stone Knight)\n"
        "      --only-grouped       Export/list only bundled entities (creatures, doors, traps, anim objects)\n"
        "      --max-frames <N>     Max sampled frames per animation clip (default: 64)\n"
        "      --fps <F>            Animation playback rate in FPS (default: 20)\n"
        "  -f, --filter <substr>    Export/list only models matching <substr> (case-insensitive)\n"
        "      --only-anim          Export/list only animated models\n"
        "      --only-static        Export/list only static (MESH/GROP) models\n"
        "      --split-dirs         Organize output into creatures/, doors/, traps/, objects/, static/, ...\n"
        "  -l, --list               List matching models/bundles with animation counts (no files written)\n"
        "  -q, --quiet              Suppress progress output\n"
        "  -h, --help               Show this help message\n"
        "\n"
        "Examples:\n"
        "  %s --game-dir \"/path/to/Dungeon Keeper 2\" --out models/dump --split-dirs\n"
        "  %s --game-dir \"/path/to/Dungeon Keeper 2\" --only-creatures --out models/creatures\n"
        "  %s --game-dir \"/path/to/Dungeon Keeper 2\" \"Stone Knight\" \"Imp\" \"Horny\"\n"
        "  %s --game-dir \"/path/to/Dungeon Keeper 2\" --anim morph \"Stone Knight\"\n",
        prog, prog, prog, prog, prog);
}

int main(int argc, char **argv) {
    DumpConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.game_dir       = getenv("DK2_GAME_DIR");
    if (!cfg.game_dir || !*cfg.game_dir) cfg.game_dir = ".";
    cfg.out_dir        = "models/dump";
    cfg.anim_mode      = ANIM_MODE_FRAMES;
    cfg.max_frames     = 64;
    cfg.fps            = 20.0f;
    cfg.group_entities = true;

    const char **exact = (const char **)calloc((size_t)(argc + 1), sizeof(char *));
    if (!exact) return 1;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(argv[0]);
            free(exact);
            return 0;
        } else if ((strcmp(arg, "-g") == 0 || strcmp(arg, "--game-dir") == 0) && i + 1 < argc) {
            cfg.game_dir = argv[++i];
        } else if ((strcmp(arg, "-o") == 0 || strcmp(arg, "--out") == 0) && i + 1 < argc) {
            cfg.out_dir = argv[++i];
        } else if ((strcmp(arg, "-f") == 0 || strcmp(arg, "--filter") == 0) && i + 1 < argc) {
            cfg.filter = argv[++i];
        } else if ((strcmp(arg, "-a") == 0 || strcmp(arg, "--anim") == 0) && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcasecmp(m, "frames") == 0)      cfg.anim_mode = ANIM_MODE_FRAMES;
            else if (strcasecmp(m, "morph") == 0)  cfg.anim_mode = ANIM_MODE_MORPH;
            else if (strcasecmp(m, "none") == 0)   cfg.anim_mode = ANIM_MODE_NONE;
            else {
                fprintf(stderr, "error: invalid --anim mode '%s' (expected: frames, morph, none)\n", m);
                free(exact);
                return 1;
            }
        } else if (strcmp(arg, "--no-group") == 0 || strcmp(arg, "--per-clip") == 0) {
            cfg.group_entities = false;
        } else if (strcmp(arg, "--only-creatures") == 0) {
            cfg.only_creatures = true;
            cfg.only_grouped   = true;
            cfg.group_entities = true;
        } else if (strcmp(arg, "--only-grouped") == 0) {
            cfg.only_grouped   = true;
            cfg.group_entities = true;
        } else if (strcmp(arg, "--max-frames") == 0 && i + 1 < argc) {
            int n = atoi(argv[++i]);
            if (n < 1 || n > 1024) {
                fprintf(stderr, "error: --max-frames must be between 1 and 1024\n");
                free(exact);
                return 1;
            }
            cfg.max_frames = (uint32_t)n;
        } else if (strcmp(arg, "--fps") == 0 && i + 1 < argc) {
            float f = (float)atof(argv[++i]);
            if (f <= 0.0f || f > 240.0f) {
                fprintf(stderr, "error: --fps must be between 0 and 240\n");
                free(exact);
                return 1;
            }
            cfg.fps = f;
        } else if (strcmp(arg, "--only-anim") == 0) {
            cfg.only_anim = true;
        } else if (strcmp(arg, "--only-static") == 0) {
            cfg.only_static = true;
        } else if (strcmp(arg, "--split-dirs") == 0) {
            cfg.split_dirs = true;
        } else if (strcmp(arg, "-l") == 0 || strcmp(arg, "--list") == 0) {
            cfg.list_only = true;
        } else if (strcmp(arg, "-q") == 0 || strcmp(arg, "--quiet") == 0) {
            cfg.quiet = true;
        } else if (arg[0] == '-') {
            fprintf(stderr, "error: unknown option '%s' (try --help)\n", arg);
            free(exact);
            return 1;
        } else {
            exact[cfg.exact_count++] = arg;
        }
    }
    cfg.exact_names = exact;

    AssetStore store;
    memset(&store, 0, sizeof(store));
    store.game_dir = cfg.game_dir;

    if (!store_load_meshes_wad(&store)) {
        free(exact);
        return 1;
    }

    BundleList bundles;
    memset(&bundles, 0, sizeof(bundles));
    if (cfg.group_entities) {
        build_kwd_bundles(&store, &bundles);
    }

    if (!cfg.list_only) {
        store_load_engine_textures(&store);
        if (!mkdir_p(cfg.out_dir)) {
            fprintf(stderr, "error: failed to create output directory '%s'\n", cfg.out_dir);
            bundle_list_free(&bundles);
            store_free(&store);
            free(exact);
            return 1;
        }
        if (cfg.split_dirs) {
            static const char *const kSubs[] = {
                "creatures", "doors", "traps", "objects", "animated", "static", "groups"
            };
            for (size_t i = 0; i < sizeof(kSubs) / sizeof(kSubs[0]); i++) {
                char sub[1200];
                snprintf(sub, sizeof(sub), "%s/%s", cfg.out_dir, kSubs[i]);
                mkdir_p(sub);
            }
        }
    }

    uint32_t exported = 0, failed = 0, skipped = 0;
    uint32_t cnt_bundles = 0, cnt_bundle_anims = 0;
    uint32_t cnt_mesh = 0, cnt_anim = 0, cnt_anim_moving = 0, cnt_grop = 0;

    /* 1. Export bundled multi-animation entities (creatures, doors, traps, anim objects) */
    if (cfg.group_entities && !cfg.only_static) {
        for (uint32_t bi = 0; bi < bundles.count; bi++) {
            const EntityBundle *eb = &bundles.items[bi];
            if (cfg.only_creatures && eb->category != BUNDLE_CREATURE) continue;
            if (!entry_matches_cli(&cfg, eb->name)) continue;

            if (cfg.list_only) {
                printf("  [%s %2u clips] %-32s (", bundle_category_tag(eb->category),
                       eb->clip_count, eb->name);
                for (uint32_t c = 0; c < eb->clip_count && c < 6; c++) {
                    if (c) printf(", ");
                    printf("%s", eb->clips[c].clip_name);
                }
                if (eb->clip_count > 6) printf(", ... +%u", eb->clip_count - 6);
                printf(")\n");
                cnt_bundles++;
                cnt_bundle_anims += eb->clip_count;
                exported++;
                continue;
            }

            char stem[256], out_path[1400];
            sanitize_output_stem(eb->name, stem, sizeof(stem));
            if (cfg.split_dirs) {
                snprintf(out_path, sizeof(out_path), "%s/%s/%s.glb",
                         cfg.out_dir, bundle_category_dir(eb->category), stem);
            } else {
                snprintf(out_path, sizeof(out_path), "%s/%s.glb", cfg.out_dir, stem);
            }

            uint32_t n_anims = 0;
            if (export_bundled_entity(&store, eb, &cfg, out_path, &n_anims)) {
                cnt_bundles++;
                cnt_bundle_anims += n_anims;
                exported++;
                if (!cfg.quiet) {
                    fprintf(stderr, "model-dumper: [%s] %s.glb (%u animations)\n",
                            bundle_category_dir(eb->category), stem, n_anims);
                }
            } else {
                failed++;
            }
        }
    }

    /* 2. Export remaining standalone (unclaimed) WAD entries */
    if (!cfg.only_grouped) {
        for (uint32_t i = 0; i < store.wad_count; i++) {
            if (cfg.group_entities && bundles.wad_claimed && bundles.wad_claimed[i]) continue;
            const WadEntry *we = &store.wad_entries[i];
            if (!entry_matches_cli(&cfg, we->name)) continue;

            size_t kmf_len = 0;
            uint8_t *kmf_buf = store_load_kmf_bytes(&store, i, &kmf_len);
            if (!kmf_buf) { failed++; continue; }

            uint32_t parse_max_frames = (cfg.anim_mode == ANIM_MODE_NONE && !cfg.list_only) ? 1u : cfg.max_frames;
            KmfModel km;
            bool parsed = kmf_parse(kmf_buf, kmf_len, parse_max_frames, &km);
            free(kmf_buf);
            if (!parsed) { failed++; continue; }

            bool is_anim = (km.fmt == 2u && km.frame_count > 1u && km.has_motion);
            if (cfg.only_anim && !is_anim) { kmf_free(&km); skipped++; continue; }
            if (cfg.only_static && is_anim) { kmf_free(&km); skipped++; continue; }

            if (km.fmt == 1u) cnt_mesh++;
            else if (km.fmt == 2u) {
                cnt_anim++;
                if (is_anim) cnt_anim_moving++;
            } else if (km.fmt == 3u) cnt_grop++;

            if (cfg.list_only) {
                if (km.fmt == 1u) {
                    printf("  [MESH]          %-40s (%u verts, %u submeshes)\n",
                           we->name, km.vert_count, km.submesh_count);
                } else if (km.fmt == 2u) {
                    printf("  [ANIM %3uf%s] %-40s (%u verts, %u submeshes)\n",
                           km.frame_count, is_anim ? "   " : " 0d",
                           we->name, km.vert_count, km.submesh_count);
                } else if (km.fmt == 3u) {
                    printf("  [GROP %2u elems] %-40s\n", km.elem_count, we->name);
                }
                kmf_free(&km);
                exported++;
                continue;
            }

            GltfBuilder gb;
            gb_init(&gb);
            bool ok = false;

            if (km.fmt == 3u) {
                uint32_t appended = 0;
                for (uint32_t e = 0; e < km.elem_count; e++) {
                    int32_t child_idx = wad_find_by_name(&store, km.elems[e].child_name);
                    if (child_idx < 0) continue;
                    size_t clen = 0;
                    uint8_t *cbuf = store_load_kmf_bytes(&store, (uint32_t)child_idx, &clen);
                    if (!cbuf) continue;
                    KmfModel child;
                    if (kmf_parse(cbuf, clen, 1u, &child)) {
                        if (gb_append_kmf_mesh(&gb, &store, &child, km.elems[e].child_name,
                                               km.elems[e].offset, ANIM_MODE_NONE, cfg.fps)) {
                            appended++;
                        }
                        kmf_free(&child);
                    }
                    free(cbuf);
                }
                ok = (appended > 0);
            } else {
                ok = gb_append_kmf_mesh(&gb, &store, &km, we->name, NULL, cfg.anim_mode, cfg.fps);
            }

            if (ok) {
                char stem[256], out_path[1400];
                sanitize_output_stem(we->name, stem, sizeof(stem));
                if (cfg.split_dirs) {
                    const char *sub = (km.fmt == 3u) ? "groups" : (is_anim ? "animated" : "static");
                    snprintf(out_path, sizeof(out_path), "%s/%s/%s.glb", cfg.out_dir, sub, stem);
                } else {
                    bool collides = false;
                    if (cfg.group_entities) {
                        for (uint32_t bi = 0; bi < bundles.count; bi++) {
                            char bstem[256];
                            sanitize_output_stem(bundles.items[bi].name, bstem, sizeof(bstem));
                            if (strcasecmp(bstem, stem) == 0) { collides = true; break; }
                        }
                    }
                    snprintf(out_path, sizeof(out_path), "%s/%s%s.glb",
                             cfg.out_dir, stem, collides ? "_static" : "");
                }
                ok = gb_write_glb(&gb, out_path);
            }

            gb_free(&gb);
            kmf_free(&km);

            if (ok) {
                exported++;
                if (!cfg.quiet && (exported % 250u == 0u)) {
                    fprintf(stderr, "model-dumper: exported %u models...\n", exported);
                }
            } else {
                failed++;
            }
        }
    }

    if (!cfg.quiet) {
        const char *mode_str = (cfg.anim_mode == ANIM_MODE_FRAMES) ? "frames"
                             : (cfg.anim_mode == ANIM_MODE_MORPH)  ? "morph" : "none";
        if (cfg.list_only) {
            printf("Total matching: %u (bundled entities: %u [%u clips], standalone MESH: %u, ANIM: %u [%u moving], GROP: %u, skipped: %u)\n",
                   exported, cnt_bundles, cnt_bundle_anims, cnt_mesh, cnt_anim, cnt_anim_moving, cnt_grop, skipped);
        } else {
            printf("model-dumper: exported %u GLB models to '%s' (failed=%u, skipped=%u, textures=%u, anim=%s)\n"
                   "  breakdown: %u bundled entities (%u total animations), %u static MESH, %u standalone ANIM (%u moving), %u GROP\n",
                   exported, cfg.out_dir, failed, skipped, store.tex_decoded_count, mode_str,
                   cnt_bundles, cnt_bundle_anims, cnt_mesh, cnt_anim, cnt_anim_moving, cnt_grop);
        }
    }

    bundle_list_free(&bundles);
    store_free(&store);
    free(exact);
    return (failed > 0 && exported == 0) ? 1 : 0;
}

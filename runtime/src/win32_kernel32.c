#include "win32_hle.h"
#include "recomp_log.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifdef _WIN32
#include <direct.h>
#define DK2_MKDIR(p) _mkdir(p)
#define DK2_RMDIR(p) _rmdir(p)
#else
#define DK2_MKDIR(p) mkdir((p), 0755)
#define DK2_RMDIR(p) rmdir(p)
#endif

static bool mkdir_p_host(const char *dir) {
    if (!dir || !dir[0]) return false;
    char tmp[1024];
    size_t len = strlen(dir);
    if (len >= sizeof(tmp)) return false;
    memcpy(tmp, dir, len + 1);
    while (len > 1 && (tmp[len - 1] == '/' || tmp[len - 1] == '\\')) {
        tmp[--len] = '\0';
    }
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            if (tmp[0] && !(strlen(tmp) == 2 && tmp[1] == ':')) {
                DK2_MKDIR(tmp);
            }
            *p = saved;
        }
    }
    if (DK2_MKDIR(tmp) == 0 || errno == EEXIST) return true;
    struct stat st;
    return (stat(tmp, &st) == 0 && S_ISDIR(st.st_mode));
}

static void ensure_parent_dir_host(const char *file_path) {
    if (!file_path) return;
    const char *sep = strrchr(file_path, '/');
    const char *bsep = strrchr(file_path, '\\');
    if (bsep && (!sep || bsep > sep)) sep = bsep;
    if (!sep || sep == file_path) return;
    size_t dlen = (size_t)(sep - file_path);
    if (dlen >= 1024) return;
    char dir[1024];
    memcpy(dir, file_path, dlen);
    dir[dlen] = '\0';
    mkdir_p_host(dir);
}

static void dk2_localtime(const time_t *t, struct tm *out) {
#ifdef _WIN32
    localtime_s(out, t);
#else
    localtime_r(t, out);
#endif
}

static void dk2_gmtime(const time_t *t, struct tm *out) {
#ifdef _WIN32
    gmtime_s(out, t);
#else
    gmtime_r(t, out);
#endif
}

static char *dk2_strcasestr(const char *haystack, const char *needle) {
    if (!*needle) return (char *)haystack;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return (char *)p;
    }
    return NULL;
}

static int64_t dk2_utc_offset_sec(const time_t *t) {
#ifdef _WIN32
    struct tm lt, gt;
    localtime_s(&lt, t);
    gmtime_s(&gt, t);
    return (int64_t)difftime(mktime(&lt), mktime(&gt));
#else
    struct tm lt;
    localtime_r(t, &lt);
    return (int64_t)lt.tm_gmtoff;
#endif
}

#define IAT_TRAMPOLINE_BASE 0xFF000000u
#define FILE_HANDLE_BASE    0x00001000u
#define MAP_HANDLE_BASE     0x00002000u
#define FIND_HANDLE_BASE    0x00004000u
#define MAX_OPEN_FILES      256
#define MAX_FILE_MAPPINGS   64
#define MAX_FIND_HANDLES    32

typedef struct {
    char     name[260];
    uint32_t attrs;
    uint32_t size_lo;
    uint32_t size_hi;
    uint64_t filetime;
} Win32FindEntry;

typedef struct {
    bool            used;
    Win32FindEntry *entries;
    uint32_t        count;
    uint32_t        index;
} Win32FindHandle;

static Win32FindHandle g_find_handles[MAX_FIND_HANDLES];

static bool win32_wildcard_match(const char *pat, const char *str) {
    /* Win32 quirk: "*.*" matches all files, even without a dot */
    if (strcmp(pat, "*.*") == 0 || strcmp(pat, "*") == 0) return true;
    const char *p = pat, *s = str;
    const char *star_p = NULL, *star_s = NULL;
    while (*s) {
        if (*p == '*') {
            star_p = p++;
            star_s = s;
        } else if (*p == '?' || tolower((unsigned char)*p) == tolower((unsigned char)*s)) {
            p++;
            s++;
        } else if (star_p) {
            p = star_p + 1;
            s = ++star_s;
        } else {
            return false;
        }
    }
    while (*p == '*') p++;
    return *p == '\0';
}

static void write_find_data(CpuState *c, uint32_t data_va, const Win32FindEntry *e) {
    if (!data_va || (uint64_t)data_va + 320u > c->mem_size) return;
    memset(c->mem + data_va, 0, 320u);
    mem_w32(c, data_va + 0u,  e->attrs);
    uint32_t ft_lo = (uint32_t)(e->filetime & 0xFFFFFFFFu);
    uint32_t ft_hi = (uint32_t)(e->filetime >> 32);
    mem_w32(c, data_va + 4u,  ft_lo); mem_w32(c, data_va + 8u,  ft_hi); /* ftCreationTime */
    mem_w32(c, data_va + 12u, ft_lo); mem_w32(c, data_va + 16u, ft_hi); /* ftLastAccessTime */
    mem_w32(c, data_va + 20u, ft_lo); mem_w32(c, data_va + 24u, ft_hi); /* ftLastWriteTime */
    mem_w32(c, data_va + 28u, e->size_hi);
    mem_w32(c, data_va + 32u, e->size_lo);
    snprintf((char *)(c->mem + data_va + 44u), 260, "%s", e->name);
}

typedef struct {
    bool     used;
    FILE    *file;
    uint32_t size;
} GuestFileMapping;

static GuestFileMapping g_file_mappings[MAX_FILE_MAPPINGS];

static uint32_t g_heap_cursor = 0x03000000u;
static uint32_t g_cmdline_va  = 0;
static uint32_t g_env_va      = 0;
static uint32_t g_tls_slots[64];
static uint32_t g_tls_next    = 1;
static uint32_t g_last_error  = 0;
static char     g_game_dir[1024];
static char     g_exe_path[1024];
static FILE    *g_open_files[MAX_OPEN_FILES];

static const char *guest_cstr(const CpuState *c, uint32_t va) {
    if (va == 0 || va >= c->mem_size) return "";
    return (const char *)(c->mem + va);
}

/* Resolves a Windows relative/drive path case-insensitively inside g_game_dir. */
static void resolve_guest_path(const char *win_path, char *out, size_t out_cap);
void win32_resolve_guest_path(const char *win_path, char *out, size_t out_cap) {
    resolve_guest_path(win_path, out, out_cap);
}
static void resolve_guest_path(const char *win_path, char *out, size_t out_cap) {
    char norm[1024];
    size_t ni = 0;
    const char *p = win_path ? win_path : "";
    if (p[0] && p[1] == ':') {
        p += 2;
        if (*p == '\\' || *p == '/') p++;
    }
    while (*p == '\\' || *p == '/') p++;
    /* Strip virtual install prefix "DKII\" if present */
    if (strncasecmp(p, "DKII\\", 5) == 0 || strncasecmp(p, "DKII/", 5) == 0) {
        p += 5;
    } else if (strcasecmp(p, "DKII") == 0) {
        p += 4;
    }
    while (*p == '\\' || *p == '/') p++;
    for (; *p && ni + 1 < sizeof(norm); p++) {
        norm[ni++] = (*p == '\\') ? '/' : *p;
    }
    norm[ni] = '\0';

    /* Upscale tiny in-game bitmap fonts for crisp readability at 1024x768+ (disable with DK2_LARGE_FONT=0) */
    const char *lf = getenv("DK2_LARGE_FONT");
    if (!lf || strcmp(lf, "0") != 0) {
        char *f14 = dk2_strcasestr(norm, "FONT_INGAME14.bf4");
        if (f14) memcpy(f14 + 11, "20", 2);
        char *f10 = dk2_strcasestr(norm, "FONT_INGAME10.bf4");
        if (f10) memcpy(f10 + 11, "16", 2);
    }

    /* Walk components case-insensitively under g_game_dir */
    char cur[1024];
    snprintf(cur, sizeof(cur), "%s", g_game_dir);
    char *save = NULL;
    char *tok = strtok_r(norm, "/", &save);
    while (tok) {
        if (strcmp(tok, ".") == 0) {
            tok = strtok_r(NULL, "/", &save);
            continue;
        }
        DIR *d = opendir(cur);
        char matched[256];
        snprintf(matched, sizeof(matched), "%s", tok);
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL) {
                if (strcasecmp(de->d_name, tok) == 0) {
                    snprintf(matched, sizeof(matched), "%s", de->d_name);
                    break;
                }
            }
            closedir(d);
        }
        size_t clen = strlen(cur);
        if (clen + 1 + strlen(matched) + 1 < sizeof(cur)) {
            cur[clen] = '/';
            strcpy(cur + clen + 1, matched);
        }
        tok = strtok_r(NULL, "/", &save);
    }
    snprintf(out, out_cap, "%s", cur);
}

#define GUEST_ALLOC_MAGIC   0x444B3241u /* "DK2A" */
#define GUEST_FREE_MAGIC    0x444B3246u /* "DK2F" */
#define GUEST_FREE_BUCKETS  28

static pthread_mutex_t g_heap_mutex = PTHREAD_MUTEX_INITIALIZER;
static uint32_t        g_free_lists[GUEST_FREE_BUCKETS];

static int guest_heap_bucket(uint32_t aligned) {
    /* Bucket b holds blocks with block_size in [16 << b, 32 << b). */
    int b = 0;
    uint32_t s = aligned >> 4;
    while (s > 1u && b < GUEST_FREE_BUCKETS - 1) {
        s >>= 1;
        b++;
    }
    return b;
}

uint32_t win32_guest_alloc(CpuState *cpu, uint32_t size, bool zero_init) {
    uint32_t aligned = (size + 15u) & ~15u;
    if (aligned == 0) aligned = 16;

    pthread_mutex_lock(&g_heap_mutex);

    /* Try to reuse a freed block from the matching or next size-class bucket. */
    int b0 = guest_heap_bucket(aligned);
    for (int b = b0; b <= b0 + 1 && b < GUEST_FREE_BUCKETS; b++) {
        uint32_t prev = 0;
        uint32_t cur = g_free_lists[b];
        int steps = 0;
        while (cur && steps < 16) {
            uint32_t bsz = mem_r32(cpu, cur - 12u);
            uint32_t nxt = mem_r32(cpu, cur - 4u);
            if (bsz >= aligned) {
                if (prev) mem_w32(cpu, prev - 4u, nxt);
                else      g_free_lists[b] = nxt;
                mem_w32(cpu, cur - 16u, size);
                mem_w32(cpu, cur - 8u, GUEST_ALLOC_MAGIC);
                mem_w32(cpu, cur - 4u, 0u);
                pthread_mutex_unlock(&g_heap_mutex);
                /* Always zero reused blocks so callers assuming calloc-like zeroed RAM stay safe. */
                memset(cpu->mem + cur, 0, aligned);
                return cur;
            }
            prev = cur;
            cur = nxt;
            steps++;
        }
    }

    /* Reserve 16-byte header: [0]=req_size (HeapSize), [4]=block_size, [8]=magic, [12]=next_free */
    if ((uint64_t)g_heap_cursor + 16u + aligned >= cpu->mem_size) {
        pthread_mutex_unlock(&g_heap_mutex);
        return 0;
    }
    mem_w32(cpu, g_heap_cursor + 0u, size);
    mem_w32(cpu, g_heap_cursor + 4u, aligned);
    mem_w32(cpu, g_heap_cursor + 8u, GUEST_ALLOC_MAGIC);
    mem_w32(cpu, g_heap_cursor + 12u, 0u);
    uint32_t addr = g_heap_cursor + 16u;
    g_heap_cursor += 16u + aligned;
    pthread_mutex_unlock(&g_heap_mutex);

    if (zero_init) {
        memset(cpu->mem + addr, 0, aligned);
    }
    return addr;
}

void win32_guest_free(CpuState *cpu, uint32_t addr) {
    if (!cpu || addr < 0x03000010u || addr >= cpu->mem_size || (addr & 15u) != 0) {
        return;
    }
    pthread_mutex_lock(&g_heap_mutex);
    if (mem_r32(cpu, addr - 8u) != GUEST_ALLOC_MAGIC) {
        pthread_mutex_unlock(&g_heap_mutex);
        return;
    }
    uint32_t bsz = mem_r32(cpu, addr - 12u);
    if (bsz < 16u || (uint64_t)addr + bsz > cpu->mem_size) {
        pthread_mutex_unlock(&g_heap_mutex);
        return;
    }
    int b = guest_heap_bucket(bsz);
    mem_w32(cpu, addr - 8u, GUEST_FREE_MAGIC);
    mem_w32(cpu, addr - 4u, g_free_lists[b]);
    g_free_lists[b] = addr;
    pthread_mutex_unlock(&g_heap_mutex);
}

bool win32_hle_init(CpuState *cpu, const char *game_dir, const char *exe_path, const char *extra_args) {
    snprintf(g_game_dir, sizeof(g_game_dir), "%s", game_dir);
    snprintf(g_exe_path, sizeof(g_exe_path), "%s", exe_path);
    memset(g_open_files, 0, sizeof(g_open_files));

    /* Minimal TEB at fs_base: [0]=SEH chain (-1), [4]=stack top, [8]=stack base, [0x18]=self */
    mem_w32(cpu, cpu->fs_base + 0x00, 0xFFFFFFFFu);
    mem_w32(cpu, cpu->fs_base + 0x04, 0x02000000u);
    mem_w32(cpu, cpu->fs_base + 0x08, 0x01F80000u);
    mem_w32(cpu, cpu->fs_base + 0x18, cpu->fs_base);

    /* Command line & empty environment block in guest RAM */
    char cmd[1024];
    if (extra_args && extra_args[0]) {
        snprintf(cmd, sizeof(cmd), "C:\\DKII\\DKII.EXE %s", extra_args);
    } else {
        snprintf(cmd, sizeof(cmd), "C:\\DKII\\DKII.EXE");
    }
    g_cmdline_va = win32_guest_alloc(cpu, (uint32_t)strlen(cmd) + 16, true);
    memcpy(cpu->mem + g_cmdline_va, cmd, strlen(cmd) + 1);
    g_env_va = win32_guest_alloc(cpu, 64, true);

    /* Populate IAT slots with synthetic trampoline addresses (or data pointers for imported GUIDs) */
    for (uint32_t i = 0; i < g_recomp_iat_count; i++) {
        if (strcasecmp(g_recomp_iat_table[i].dll, "weanetr.dll") == 0 &&
            (strstr(g_recomp_iat_table[i].name, "BFAID_INet") ||
             strstr(g_recomp_iat_table[i].name, "BFAID_MODEM"))) {
            win32_net_init_iat_data(cpu, g_recomp_iat_table[i].iat_va, g_recomp_iat_table[i].name);
        } else {
            mem_w32(cpu, g_recomp_iat_table[i].iat_va, IAT_TRAMPOLINE_BASE + i);
        }
    }
    return true;
}

void win32_hle_shutdown(void) {
    static bool s_done = false;
    if (s_done) return;
    s_done = true;
    win32_net_shutdown();
    win32_audio_shutdown();
    win32_ui_shutdown();
    for (int i = 0; i < MAX_OPEN_FILES; i++) {
        if (g_open_files[i]) {
            fclose(g_open_files[i]);
            g_open_files[i] = NULL;
        }
    }
    for (int i = 0; i < MAX_FILE_MAPPINGS; i++) {
        if (g_file_mappings[i].used) {
            if (g_file_mappings[i].file) fclose(g_file_mappings[i].file);
            g_file_mappings[i].file = NULL;
            g_file_mappings[i].used = false;
        }
    }
}

static inline uint32_t stdcall_arg(const CpuState *c, uint32_t idx) {
    return mem_r32(c, c->esp + 4u + idx * 4u);
}

static inline void stdcall_ret(CpuState *c, uint32_t nargs, uint32_t retval) {
    c->eip = cpu_pop32(c);
    c->esp += nargs * 4u;
    c->eax = retval;
}

bool win32_hle_try_dispatch(CpuState *cpu, uint32_t target_va) {
    if ((target_va & 0xFF000000u) == 0xFE000000u) {
        return win32_dispatch_com(cpu, target_va);
    }
    if ((target_va & 0xFF000000u) != IAT_TRAMPOLINE_BASE) {
        return false;
    }
    uint32_t idx = target_va - IAT_TRAMPOLINE_BASE;
    if (idx >= g_recomp_iat_count) {
        return false;
    }
    const RecompIatEntry *ent = &g_recomp_iat_table[idx];
    if (strcasecmp(ent->dll, "KERNEL32.dll") == 0) {
        if (win32_dispatch_kernel32(cpu, ent->name)) return true;
    } else if (strcasecmp(ent->dll, "USER32.dll") == 0 ||
               strcasecmp(ent->dll, "GDI32.dll") == 0 ||
               strcasecmp(ent->dll, "ADVAPI32.dll") == 0 ||
               strcasecmp(ent->dll, "WINMM.dll") == 0 ||
               strcasecmp(ent->dll, "ole32.dll") == 0 ||
               strcasecmp(ent->dll, "IMM32.dll") == 0) {
        if (win32_dispatch_user32_gdi(cpu, ent->dll, ent->name)) return true;
    } else if (strcasecmp(ent->dll, "WSOCK32.dll") == 0) {
        if (win32_dispatch_wsock32(cpu, ent->name, ent->ordinal)) return true;
    } else if (strcasecmp(ent->dll, "weanetr.dll") == 0) {
        if (win32_dispatch_weanetr(cpu, ent->name)) return true;
    } else if (strcasecmp(ent->dll, "QMIXER.dll") == 0) {
        if (win32_dispatch_audio(cpu, ent->dll, ent->name)) return true;
    } else {
        if (win32_dispatch_directx(cpu, ent->dll, ent->name)) return true;
    }

    LOG_WARN("win32", "Unhandled import: %s!%s (ord=%u)", ent->dll, ent->name, ent->ordinal);
    stdcall_ret(cpu, 0, 0);
    return true;
}

bool win32_dispatch_kernel32(CpuState *c, const char *name) {
    if (strcmp(name, "GetVersion") == 0) {
        stdcall_ret(c, 0, 0xC0000A04u); /* Windows 98 SE */
        return true;
    }
    if (strcmp(name, "GetVersionExA") == 0) {
        uint32_t ptr = stdcall_arg(c, 0);
        if (ptr) {
            mem_w32(c, ptr + 4, 4);
            mem_w32(c, ptr + 8, 10);
            mem_w32(c, ptr + 12, 2222);
            mem_w32(c, ptr + 16, 1);
        }
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "HeapCreate") == 0) {
        stdcall_ret(c, 3, 0x01910000u);
        return true;
    }
    if (strcmp(name, "HeapDestroy") == 0) {
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "GetProcessHeap") == 0) {
        stdcall_ret(c, 0, 0x01910000u);
        return true;
    }
    if (strcmp(name, "HeapAlloc") == 0) {
        uint32_t flags = stdcall_arg(c, 1);
        uint32_t sz = stdcall_arg(c, 2);
        stdcall_ret(c, 3, win32_guest_alloc(c, sz, (flags & 8u) != 0));
        return true;
    }
    if (strcmp(name, "HeapReAlloc") == 0) {
        uint32_t flags = stdcall_arg(c, 1);
        uint32_t old_ptr = stdcall_arg(c, 2);
        uint32_t sz = stdcall_arg(c, 3);
        uint32_t np = win32_guest_alloc(c, sz, (flags & 8u) != 0);
        if (np && old_ptr && old_ptr < c->mem_size) {
            uint32_t old_sz = (old_ptr >= 0x03000010u && (old_ptr & 15u) == 0 &&
                               mem_r32(c, old_ptr - 8u) == GUEST_ALLOC_MAGIC)
                              ? mem_r32(c, old_ptr - 16u) : sz;
            uint32_t copy_n = old_sz < sz ? old_sz : sz;
            if ((uint64_t)old_ptr + copy_n > c->mem_size) copy_n = c->mem_size - old_ptr;
            memcpy(c->mem + np, c->mem + old_ptr, copy_n);
        }
        stdcall_ret(c, 4, np);
        return true;
    }
    if (strcmp(name, "HeapFree") == 0) {
        /* Intentionally do not recycle general Win32 heap blocks: DK2/QSound can retain
         * dangling pointers across level transitions/audio threads. Large DirectDraw
         * surface pixel buffers are explicitly recycled via win32_guest_free. */
        stdcall_ret(c, 3, 1);
        return true;
    }
    if (strcmp(name, "HeapSize") == 0) {
        uint32_t ptr = stdcall_arg(c, 2);
        uint32_t sz = (ptr >= 0x03000010u && ptr < c->mem_size) ? mem_r32(c, ptr - 16u) : 0u;
        stdcall_ret(c, 3, sz);
        return true;
    }
    if (strcmp(name, "GlobalAlloc") == 0) {
        uint32_t flags = stdcall_arg(c, 0);
        uint32_t sz = stdcall_arg(c, 1);
        stdcall_ret(c, 2, win32_guest_alloc(c, sz, (flags & 0x40u) != 0));
        return true;
    }
    if (strcmp(name, "GlobalFree") == 0 || strcmp(name, "LocalFree") == 0) {
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "GlobalLock") == 0) {
        stdcall_ret(c, 1, stdcall_arg(c, 0));
        return true;
    }
    if (strcmp(name, "GlobalUnlock") == 0) {
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "VirtualAlloc") == 0) {
        uint32_t addr = stdcall_arg(c, 0);
        uint32_t sz = stdcall_arg(c, 1);
        uint32_t res = addr;
        if (!res) {
            /* Align VirtualAlloc reservations to 64KB as Win32 guarantees (MSVC SBH relies on this) */
            pthread_mutex_lock(&g_heap_mutex);
            g_heap_cursor = (g_heap_cursor + 0xFFFFu) & ~0xFFFFu;
            uint32_t aligned_sz = (sz + 0xFFFFu) & ~0xFFFFu;
            if ((uint64_t)g_heap_cursor + aligned_sz < c->mem_size) {
                res = g_heap_cursor;
                g_heap_cursor += aligned_sz;
            }
            pthread_mutex_unlock(&g_heap_mutex);
            if (res) {
                memset(c->mem + res, 0, aligned_sz);
            }
        }
        stdcall_ret(c, 4, res);
        return true;
    }
    if (strcmp(name, "VirtualFree") == 0) {
        stdcall_ret(c, 3, 1);
        return true;
    }
    if (strcmp(name, "GlobalMemoryStatus") == 0) {
        uint32_t p = stdcall_arg(c, 0);
        if (p && (uint64_t)p + 32 <= c->mem_size) {
            mem_w32(c, p + 0, 32);
            mem_w32(c, p + 4, 20);
            mem_w32(c, p + 8,  256u * 1024u * 1024u);
            mem_w32(c, p + 12, 192u * 1024u * 1024u);
            mem_w32(c, p + 16, 512u * 1024u * 1024u);
            mem_w32(c, p + 20, 384u * 1024u * 1024u);
            mem_w32(c, p + 24, 512u * 1024u * 1024u);
            mem_w32(c, p + 28, 384u * 1024u * 1024u);
        }
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "InitializeCriticalSection") == 0 ||
        strcmp(name, "EnterCriticalSection") == 0 ||
        strcmp(name, "LeaveCriticalSection") == 0 ||
        strcmp(name, "DeleteCriticalSection") == 0) {
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "InterlockedIncrement") == 0) {
        uint32_t p = stdcall_arg(c, 0);
        uint32_t v = mem_r32(c, p) + 1;
        mem_w32(c, p, v);
        stdcall_ret(c, 1, v);
        return true;
    }
    if (strcmp(name, "InterlockedDecrement") == 0) {
        uint32_t p = stdcall_arg(c, 0);
        uint32_t v = mem_r32(c, p) - 1;
        mem_w32(c, p, v);
        stdcall_ret(c, 1, v);
        return true;
    }
    if (strcmp(name, "TlsAlloc") == 0) {
        uint32_t idx = (g_tls_next < 64) ? g_tls_next++ : 0xFFFFFFFFu;
        stdcall_ret(c, 0, idx);
        return true;
    }
    if (strcmp(name, "TlsFree") == 0) {
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "TlsSetValue") == 0) {
        uint32_t idx = stdcall_arg(c, 0);
        uint32_t val = stdcall_arg(c, 1);
        if (idx < 64) g_tls_slots[idx] = val;
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "TlsGetValue") == 0) {
        uint32_t idx = stdcall_arg(c, 0);
        stdcall_ret(c, 1, (idx < 64) ? g_tls_slots[idx] : 0);
        return true;
    }
    if (strcmp(name, "GetCommandLineA") == 0) {
        stdcall_ret(c, 0, g_cmdline_va);
        return true;
    }
    if (strcmp(name, "GetEnvironmentStrings") == 0 ||
        strcmp(name, "GetEnvironmentStringsA") == 0) {
        stdcall_ret(c, 0, g_env_va);
        return true;
    }
    if (strcmp(name, "GetEnvironmentStringsW") == 0) {
        stdcall_ret(c, 0, 0);
        return true;
    }
    if (strcmp(name, "FreeEnvironmentStringsA") == 0 ||
        strcmp(name, "FreeEnvironmentStringsW") == 0) {
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "GetStartupInfoA") == 0) {
        uint32_t p = stdcall_arg(c, 0);
        if (p && (uint64_t)p + 68 <= c->mem_size) {
            memset(c->mem + p, 0, 68);
            mem_w32(c, p, 68);
        }
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "GetStdHandle") == 0) {
        stdcall_ret(c, 1, 0x00000004u);
        return true;
    }
    if (strcmp(name, "GetFileType") == 0) {
        stdcall_ret(c, 1, 2); /* FILE_TYPE_CHAR */
        return true;
    }
    if (strcmp(name, "SetHandleCount") == 0) {
        stdcall_ret(c, 1, stdcall_arg(c, 0));
        return true;
    }
    if (strcmp(name, "GetACP") == 0 || strcmp(name, "GetOEMCP") == 0) {
        stdcall_ret(c, 0, 1252);
        return true;
    }
    if (strcmp(name, "GetCPInfo") == 0) {
        uint32_t p = stdcall_arg(c, 1);
        if (p && (uint64_t)p + 20 <= c->mem_size) {
            memset(c->mem + p, 0, 20);
            mem_w32(c, p, 1);
        }
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "GetStringTypeW") == 0) {
        stdcall_ret(c, 4, 0); /* Force ANSI fallback in MSVC CRT (just like Win98) */
        return true;
    }
    if (strcmp(name, "GetStringTypeA") == 0) {
        uint32_t src_va = stdcall_arg(c, 2);
        int32_t  cnt    = (int32_t)stdcall_arg(c, 3);
        uint32_t dst_va = stdcall_arg(c, 4);
        if (cnt < 0 && src_va < c->mem_size) cnt = (int32_t)strlen((const char *)(c->mem + src_va)) + 1;
        for (int32_t i = 0; i < cnt; i++) {
            unsigned char ch = mem_r8(c, src_va + (uint32_t)i);
            uint16_t flags = 0;
            if (isupper(ch)) flags |= 0x0001;
            if (islower(ch)) flags |= 0x0002;
            if (isdigit(ch)) flags |= 0x0004;
            if (isspace(ch)) flags |= 0x0008;
            if (ispunct(ch)) flags |= 0x0010;
            if (iscntrl(ch)) flags |= 0x0020;
            if (ch == ' ' || ch == '\t') flags |= 0x0040;
            if (isxdigit(ch)) flags |= 0x0080;
            if (isalpha(ch)) flags |= 0x0100;
            mem_w16(c, dst_va + (uint32_t)i * 2u, flags);
        }
        stdcall_ret(c, 5, 1);
        return true;
    }
    if (strcmp(name, "LCMapStringW") == 0) {
        stdcall_ret(c, 6, 0); /* Force ANSI fallback in MSVC CRT */
        return true;
    }
    if (strcmp(name, "LCMapStringA") == 0) {
        uint32_t flags  = stdcall_arg(c, 1);
        uint32_t src_va = stdcall_arg(c, 2);
        int32_t  scnt   = (int32_t)stdcall_arg(c, 3);
        uint32_t dst_va = stdcall_arg(c, 4);
        int32_t  dcnt   = (int32_t)stdcall_arg(c, 5);
        if (scnt < 0 && src_va < c->mem_size) scnt = (int32_t)strlen((const char *)(c->mem + src_va)) + 1;
        if (dcnt == 0 || dst_va == 0) {
            stdcall_ret(c, 6, (uint32_t)scnt);
            return true;
        }
        int32_t n = (scnt < dcnt) ? scnt : dcnt;
        for (int32_t i = 0; i < n; i++) {
            unsigned char ch = mem_r8(c, src_va + (uint32_t)i);
            if (flags & 0x0100u) ch = (unsigned char)tolower(ch);
            if (flags & 0x0200u) ch = (unsigned char)toupper(ch);
            mem_w8(c, dst_va + (uint32_t)i, ch);
        }
        stdcall_ret(c, 6, (uint32_t)n);
        return true;
    }
    if (strcmp(name, "MultiByteToWideChar") == 0) {
        uint32_t src_va = stdcall_arg(c, 2);
        int32_t  scnt   = (int32_t)stdcall_arg(c, 3);
        uint32_t dst_va = stdcall_arg(c, 4);
        int32_t  dcnt   = (int32_t)stdcall_arg(c, 5);
        if (scnt < 0 && src_va < c->mem_size) scnt = (int32_t)strlen((const char *)(c->mem + src_va)) + 1;
        if (dcnt == 0 || dst_va == 0) {
            stdcall_ret(c, 6, (uint32_t)scnt);
            return true;
        }
        int32_t n = (scnt < dcnt) ? scnt : dcnt;
        for (int32_t i = 0; i < n; i++) {
            mem_w16(c, dst_va + (uint32_t)i * 2u, mem_r8(c, src_va + (uint32_t)i));
        }
        stdcall_ret(c, 6, (uint32_t)n);
        return true;
    }
    if (strcmp(name, "WideCharToMultiByte") == 0) {
        uint32_t src_va = stdcall_arg(c, 2);
        int32_t  scnt   = (int32_t)stdcall_arg(c, 3);
        uint32_t dst_va = stdcall_arg(c, 4);
        int32_t  dcnt   = (int32_t)stdcall_arg(c, 5);
        if (scnt < 0) {
            scnt = 0;
            while (mem_r16(c, src_va + (uint32_t)scnt * 2u) != 0 && scnt < 4096) scnt++;
            scnt++;
        }
        if (dcnt == 0 || dst_va == 0) {
            stdcall_ret(c, 8, (uint32_t)scnt);
            return true;
        }
        int32_t n = (scnt < dcnt) ? scnt : dcnt;
        for (int32_t i = 0; i < n; i++) {
            mem_w8(c, dst_va + (uint32_t)i, (uint8_t)mem_r16(c, src_va + (uint32_t)i * 2u));
        }
        stdcall_ret(c, 8, (uint32_t)n);
        return true;
    }
    if (strcmp(name, "GetModuleHandleA") == 0) {
        uint32_t name_va = stdcall_arg(c, 0);
        stdcall_ret(c, 1, name_va == 0 ? g_recomp_image_base : 0x10000000u);
        return true;
    }
    if (strcmp(name, "GetModuleFileNameA") == 0) {
        uint32_t buf = stdcall_arg(c, 1);
        uint32_t cap = stdcall_arg(c, 2);
        const char *fake_win = "C:\\DKII\\DKII.EXE";
        uint32_t len = (uint32_t)strlen(fake_win);
        if (cap > 0 && buf < c->mem_size) {
            uint32_t n = (len < cap - 1) ? len : (cap - 1);
            memcpy(c->mem + buf, fake_win, n);
            c->mem[buf + n] = 0;
            stdcall_ret(c, 3, n);
        } else {
            stdcall_ret(c, 3, 0);
        }
        return true;
    }
    if (strcmp(name, "GetCurrentDirectoryA") == 0) {
        uint32_t cap = stdcall_arg(c, 0);
        uint32_t buf = stdcall_arg(c, 1);
        const char *dir = "C:\\DKII";
        uint32_t len = (uint32_t)strlen(dir);
        if (buf && cap > len && buf + len + 1 <= c->mem_size) {
            memcpy(c->mem + buf, dir, len + 1);
        }
        stdcall_ret(c, 2, len);
        return true;
    }
    if (strcmp(name, "SetCurrentDirectoryA") == 0) {
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "GetLogicalDriveStringsA") == 0) {
        uint32_t cap = stdcall_arg(c, 0);
        uint32_t buf = stdcall_arg(c, 1);
        const char drives[] = "C:\\\0D:\\\0";
        uint32_t len = 8; /* 2 drives * 4 bytes (excluding final extra NUL) */
        if (buf && cap >= len + 1 && buf + len + 1 <= c->mem_size) {
            memcpy(c->mem + buf, drives, len + 1);
        }
        stdcall_ret(c, 2, len);
        return true;
    }
    if (strcmp(name, "GetDriveTypeA") == 0) {
        const char *root = guest_cstr(c, stdcall_arg(c, 0));
        /* Report D:\ as DRIVE_CDROM (5) and C:\ as DRIVE_FIXED (3) */
        uint32_t dtype = (root[0] == 'D' || root[0] == 'd') ? 5u : 3u;
        stdcall_ret(c, 1, dtype);
        return true;
    }
    if (strcmp(name, "GetVolumeInformationA") == 0) {
        uint32_t vol_buf = stdcall_arg(c, 1);
        uint32_t vol_cap = stdcall_arg(c, 2);
        uint32_t ser_va  = stdcall_arg(c, 3);
        uint32_t max_va  = stdcall_arg(c, 4);
        uint32_t flg_va  = stdcall_arg(c, 5);
        uint32_t fs_buf  = stdcall_arg(c, 6);
        uint32_t fs_cap  = stdcall_arg(c, 7);
        if (vol_buf && vol_cap >= 5) memcpy(c->mem + vol_buf, "DKII", 5);
        if (ser_va) mem_w32(c, ser_va, 0x19990630u);
        if (max_va) mem_w32(c, max_va, 255u);
        if (flg_va) mem_w32(c, flg_va, 0u);
        if (fs_buf && fs_cap >= 5) memcpy(c->mem + fs_buf, "NTFS", 5);
        stdcall_ret(c, 8, 1);
        return true;
    }
    if (strcmp(name, "GetDiskFreeSpaceA") == 0) {
        uint32_t spc = stdcall_arg(c, 1);
        uint32_t bps = stdcall_arg(c, 2);
        uint32_t fc  = stdcall_arg(c, 3);
        uint32_t tc  = stdcall_arg(c, 4);
        if (spc) mem_w32(c, spc, 8);
        if (bps) mem_w32(c, bps, 512);
        if (fc)  mem_w32(c, fc,  262144u); /* 1 GB free (fits in signed int32) */
        if (tc)  mem_w32(c, tc,  262144u);
        stdcall_ret(c, 5, 1);
        return true;
    }
    if (strcmp(name, "GetSystemInfo") == 0) {
        uint32_t p = stdcall_arg(c, 0);
        if (p && (uint64_t)p + 36 <= c->mem_size) {
            memset(c->mem + p, 0, 36);
            mem_w32(c, p + 4, 4096);  /* dwPageSize */
            mem_w32(c, p + 8, 0x00010000u);
            mem_w32(c, p + 12, 0x7FFEFFFFu);
            mem_w32(c, p + 16, 1);    /* dwActiveProcessorMask */
            mem_w32(c, p + 20, 1);    /* dwNumberOfProcessors */
            mem_w32(c, p + 24, 586);  /* PROCESSOR_INTEL_PENTIUM */
            mem_w32(c, p + 28, 65536);
        }
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "GetSystemTime") == 0) {
        uint32_t p = stdcall_arg(c, 0);
        if (p && (uint64_t)p + 16 <= c->mem_size) {
            memset(c->mem + p, 0, 16);
            mem_w16(c, p + 0, 1999);
            mem_w16(c, p + 2, 6);
            mem_w16(c, p + 6, 30);
        }
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "CreateDirectoryA") == 0) {
        const char *win_path = guest_cstr(c, stdcall_arg(c, 0));
        char host_path[1024];
        resolve_guest_path(win_path, host_path, sizeof(host_path));
        struct stat st;
        if (stat(host_path, &st) == 0 && S_ISDIR(st.st_mode)) {
            g_last_error = 183; /* ERROR_ALREADY_EXISTS */
            stdcall_ret(c, 2, 0);
            return true;
        }
        if (mkdir_p_host(host_path)) {
            LOG_DEBUG("win32-fs", "CreateDirectoryA('%s') -> OK (%s)", win_path, host_path);
            g_last_error = 0;
            stdcall_ret(c, 2, 1);
        } else {
            LOG_WARN("win32-fs", "CreateDirectoryA('%s') -> FAILED (%s)", win_path, host_path);
            g_last_error = 3; /* ERROR_PATH_NOT_FOUND */
            stdcall_ret(c, 2, 0);
        }
        return true;
    }
    if (strcmp(name, "RemoveDirectoryA") == 0) {
        const char *win_path = guest_cstr(c, stdcall_arg(c, 0));
        char host_path[1024];
        resolve_guest_path(win_path, host_path, sizeof(host_path));
        if (DK2_RMDIR(host_path) == 0) {
            g_last_error = 0;
            stdcall_ret(c, 1, 1);
        } else {
            g_last_error = 2;
            stdcall_ret(c, 1, 0);
        }
        return true;
    }
    if (strcmp(name, "InterlockedExchange") == 0) {
        uint32_t ptr = stdcall_arg(c, 0);
        uint32_t val = stdcall_arg(c, 1);
        uint32_t old = ptr ? mem_r32(c, ptr) : 0;
        if (ptr) mem_w32(c, ptr, val);
        stdcall_ret(c, 2, old);
        return true;
    }
    if (strcmp(name, "InterlockedIncrement") == 0) {
        uint32_t ptr = stdcall_arg(c, 0);
        uint32_t val = ptr ? mem_r32(c, ptr) + 1u : 1u;
        if (ptr) mem_w32(c, ptr, val);
        stdcall_ret(c, 1, val);
        return true;
    }
    if (strcmp(name, "InterlockedDecrement") == 0) {
        uint32_t ptr = stdcall_arg(c, 0);
        uint32_t val = ptr ? mem_r32(c, ptr) - 1u : 0u;
        if (ptr) mem_w32(c, ptr, val);
        stdcall_ret(c, 1, val);
        return true;
    }
    if (strcmp(name, "IsDBCSLeadByte") == 0) {
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "IsDBCSLeadByteEx") == 0) {
        stdcall_ret(c, 2, 0);
        return true;
    }
    if (strcmp(name, "WaitForSingleObject") == 0) {
        stdcall_ret(c, 2, 0 /* WAIT_OBJECT_0 */);
        return true;
    }
    if (strcmp(name, "WaitForMultipleObjects") == 0) {
        stdcall_ret(c, 4, 0 /* WAIT_OBJECT_0 */);
        return true;
    }
    if (strcmp(name, "SetEvent") == 0) {
        uint32_t cmd = (0x0079cfa4u + 4u <= c->mem_size) ? mem_r32(c, 0x0079cfa4u) : 0u;
        if (cmd == 1u || cmd == 2u) {
            win32_input_pump_listeners(c);
        }
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "ReleaseMutex") == 0 || strcmp(name, "ResetEvent") == 0) {
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "ReleaseSemaphore") == 0) {
        uint32_t prev = stdcall_arg(c, 2);
        if (prev) mem_w32(c, prev, 1);
        stdcall_ret(c, 3, 1);
        return true;
    }
    if (strcmp(name, "CreateEventA") == 0) {
        stdcall_ret(c, 4, 0x00002003u);
        return true;
    }
    if (strcmp(name, "CreateThread") == 0) {
        uint32_t start  = stdcall_arg(c, 2);
        uint32_t param  = stdcall_arg(c, 3);
        uint32_t tid_va = stdcall_arg(c, 5);
        uint32_t fn     = (param && param + 0x50 <= c->mem_size) ? mem_r32(c, param + 0x48) : 0;
        uint32_t fn_arg = (param && param + 0x50 <= c->mem_size) ? mem_r32(c, param + 0x4c) : 0;
        if (fn == 0x0060d4a0u && fn_arg) {
            win32_audio_set_mgr(fn_arg);
        } else if (fn == 0x00522870u && fn_arg && (uint64_t)fn_arg + 0xFE00u <= c->mem_size) {
            mem_w32(c, fn_arg + 0xFDF6u, 1u);
            win32_net_set_game_mgr(fn_arg);
        } else if (fn == 0x00618190u && fn_arg && fn_arg + 0x10u <= c->mem_size) {
            uint32_t stream_mgr = mem_r32(c, fn_arg + 0x0cu);
            if (stream_mgr && stream_mgr + 0x10u <= c->mem_size) {
                mem_w32(c, stream_mgr + 0x0cu, mem_r32(c, stream_mgr + 0x0cu) | 2u);
            }
        }
        if (tid_va) mem_w32(c, tid_va, 2);
        LOG_DEBUG("win32", "CreateThread(start=0x%08x, param=0x%08x -> fn=0x%08x arg=0x%08x)",
                  start, param, fn, fn_arg);
        stdcall_ret(c, 6, 0x00002010u);
        return true;
    }
    if (strcmp(name, "SetThreadPriority") == 0) {
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "ResumeThread") == 0 || strcmp(name, "SuspendThread") == 0) {
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "GetExitCodeThread") == 0) {
        uint32_t p = stdcall_arg(c, 1);
        if (p) mem_w32(c, p, 0);
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "IsBadReadPtr") == 0 || strcmp(name, "IsBadWritePtr") == 0) {
        uint32_t ptr = stdcall_arg(c, 0);
        uint32_t sz  = stdcall_arg(c, 1);
        uint32_t bad = (ptr == 0 || (uint64_t)ptr + sz > c->mem_size) ? 1u : 0u;
        stdcall_ret(c, 2, bad);
        return true;
    }
    if (strcmp(name, "GetTimeZoneInformation") == 0) {
        uint32_t p = stdcall_arg(c, 0);
        if (p && (uint64_t)p + 172 <= c->mem_size) memset(c->mem + p, 0, 172);
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "CreateFileA") == 0) {
        const char *win_path = guest_cstr(c, stdcall_arg(c, 0));
        uint32_t access = stdcall_arg(c, 1);
        uint32_t disp   = stdcall_arg(c, 4);
        char host_path[1024];
        resolve_guest_path(win_path, host_path, sizeof(host_path));
        bool want_write = (access & (0x40000000u /* GENERIC_WRITE */ |
                                     0x10000000u /* GENERIC_ALL */ |
                                     0x00000002u /* FILE_WRITE_DATA */)) != 0;
        struct stat st;
        bool exists = (stat(host_path, &st) == 0 && !S_ISDIR(st.st_mode));
        FILE *f = NULL;
        uint32_t ok_err = 0;

        if (disp == 1u /* CREATE_NEW */) {
            if (exists) {
                g_last_error = 80; /* ERROR_FILE_EXISTS */
                stdcall_ret(c, 7, 0xFFFFFFFFu);
                return true;
            }
            ensure_parent_dir_host(host_path);
            f = fopen(host_path, "wb+");
        } else if (disp == 2u /* CREATE_ALWAYS */) {
            ensure_parent_dir_host(host_path);
            f = fopen(host_path, "wb+");
            if (exists) ok_err = 183; /* ERROR_ALREADY_EXISTS */
        } else if (disp == 4u /* OPEN_ALWAYS */) {
            if (exists) {
                f = fopen(host_path, want_write ? "rb+" : "rb");
                ok_err = 183; /* ERROR_ALREADY_EXISTS */
            } else {
                ensure_parent_dir_host(host_path);
                f = fopen(host_path, "wb+");
            }
        } else if (disp == 5u /* TRUNCATE_EXISTING */) {
            if (!exists) {
                g_last_error = 2; /* ERROR_FILE_NOT_FOUND */
                stdcall_ret(c, 7, 0xFFFFFFFFu);
                return true;
            }
            f = fopen(host_path, "wb+");
        } else {
            /* OPEN_EXISTING (3) or default */
            if (!exists) {
                LOG_TRACE("win32-fs", "CreateFileA('%s') -> NOT_FOUND (host='%s')", win_path, host_path);
                g_last_error = 2; /* ERROR_FILE_NOT_FOUND */
                stdcall_ret(c, 7, 0xFFFFFFFFu);
                return true;
            }
            f = fopen(host_path, want_write ? "rb+" : "rb");
        }

        if (!f) {
            LOG_WARN("win32-fs", "CreateFileA('%s', disp=%u) -> FAILED (host='%s')", win_path, disp, host_path);
            g_last_error = 2; /* ERROR_FILE_NOT_FOUND */
            stdcall_ret(c, 7, 0xFFFFFFFFu);
            return true;
        }
        for (uint32_t i = 0; i < MAX_OPEN_FILES; i++) {
            if (!g_open_files[i]) {
                g_open_files[i] = f;
                g_last_error = ok_err;
                LOG_TRACE("win32-fs", "CreateFileA('%s', disp=%u) -> handle 0x%x", win_path, disp, FILE_HANDLE_BASE + i);
                stdcall_ret(c, 7, FILE_HANDLE_BASE + i);
                return true;
            }
        }
        fclose(f);
        stdcall_ret(c, 7, 0xFFFFFFFFu);
        return true;
    }
    if (strcmp(name, "ReadFile") == 0) {
        uint32_t h = stdcall_arg(c, 0);
        uint32_t buf = stdcall_arg(c, 1);
        uint32_t n = stdcall_arg(c, 2);
        uint32_t out_read = stdcall_arg(c, 3);
        if (h >= FILE_HANDLE_BASE && h < FILE_HANDLE_BASE + MAX_OPEN_FILES &&
            g_open_files[h - FILE_HANDLE_BASE] && (uint64_t)buf + n <= c->mem_size) {
            size_t got = fread(c->mem + buf, 1, n, g_open_files[h - FILE_HANDLE_BASE]);
            if (out_read) mem_w32(c, out_read, (uint32_t)got);
            stdcall_ret(c, 5, 1);
            return true;
        }
        if (out_read) mem_w32(c, out_read, 0);
        stdcall_ret(c, 5, 0);
        return true;
    }
    if (strcmp(name, "WriteFile") == 0) {
        uint32_t h = stdcall_arg(c, 0);
        uint32_t buf = stdcall_arg(c, 1);
        uint32_t n = stdcall_arg(c, 2);
        uint32_t out_written = stdcall_arg(c, 3);
        if (h >= FILE_HANDLE_BASE && h < FILE_HANDLE_BASE + MAX_OPEN_FILES &&
            g_open_files[h - FILE_HANDLE_BASE] && (uint64_t)buf + n <= c->mem_size) {
            size_t put = fwrite(c->mem + buf, 1, n, g_open_files[h - FILE_HANDLE_BASE]);
            fflush(g_open_files[h - FILE_HANDLE_BASE]);
            if (n > 0 && n < 256) {
                bool is_text = true;
                for (uint32_t k = 0; k < n; k++) {
                    uint8_t ch = c->mem[buf + k];
                    if (ch != '\n' && ch != '\r' && ch != '\t' && (ch < 0x20u || ch > 0x7Eu)) {
                        is_text = false;
                        break;
                    }
                }
                if (is_text) {
                    const char *text = (const char *)(c->mem + buf);
                    uint32_t pos = 0;
                    while (pos < n) {
                        uint32_t end = pos;
                        while (end < n && text[end] != '\n' && text[end] != '\r') end++;
                        uint32_t len = end - pos;
                        bool has_non_ws = false;
                        for (uint32_t k = 0; k < len; k++) {
                            if (text[pos + k] != ' ' && text[pos + k] != '\t') {
                                has_non_ws = true;
                                break;
                            }
                        }
                        if (has_non_ws) {
                            LOG_DEBUG("dk2-log", "%.*s", (int)len, text + pos);
                        }
                        pos = end + 1u;
                    }
                }
            }
            if (out_written) mem_w32(c, out_written, (uint32_t)put);
            stdcall_ret(c, 5, 1);
            return true;
        }
        if (out_written) mem_w32(c, out_written, n);
        stdcall_ret(c, 5, 1);
        return true;
    }
    if (strcmp(name, "SetFilePointer") == 0) {
        uint32_t h = stdcall_arg(c, 0);
        int32_t  dist = (int32_t)stdcall_arg(c, 1);
        uint32_t method = stdcall_arg(c, 3);
        if (h >= FILE_HANDLE_BASE && h < FILE_HANDLE_BASE + MAX_OPEN_FILES &&
            g_open_files[h - FILE_HANDLE_BASE]) {
            FILE *f = g_open_files[h - FILE_HANDLE_BASE];
            int whence = (method == 1) ? SEEK_CUR : (method == 2) ? SEEK_END : SEEK_SET;
            fseek(f, dist, whence);
            stdcall_ret(c, 4, (uint32_t)ftell(f));
            return true;
        }
        stdcall_ret(c, 4, 0xFFFFFFFFu);
        return true;
    }
    if (strcmp(name, "GetFileSize") == 0) {
        uint32_t h = stdcall_arg(c, 0);
        uint32_t hi_ptr = stdcall_arg(c, 1);
        if (h >= FILE_HANDLE_BASE && h < FILE_HANDLE_BASE + MAX_OPEN_FILES &&
            g_open_files[h - FILE_HANDLE_BASE]) {
            FILE *f = g_open_files[h - FILE_HANDLE_BASE];
            long cur = ftell(f);
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fseek(f, cur, SEEK_SET);
            if (hi_ptr) mem_w32(c, hi_ptr, 0);
            stdcall_ret(c, 2, (uint32_t)sz);
            return true;
        }
        stdcall_ret(c, 2, 0xFFFFFFFFu);
        return true;
    }
    if (strcmp(name, "CloseHandle") == 0) {
        uint32_t h = stdcall_arg(c, 0);
        if (h >= FILE_HANDLE_BASE && h < FILE_HANDLE_BASE + MAX_OPEN_FILES &&
            g_open_files[h - FILE_HANDLE_BASE]) {
            fclose(g_open_files[h - FILE_HANDLE_BASE]);
            g_open_files[h - FILE_HANDLE_BASE] = NULL;
        } else if (h >= MAP_HANDLE_BASE && h < MAP_HANDLE_BASE + MAX_FILE_MAPPINGS &&
                   g_file_mappings[h - MAP_HANDLE_BASE].used) {
            if (g_file_mappings[h - MAP_HANDLE_BASE].file) {
                fclose(g_file_mappings[h - MAP_HANDLE_BASE].file);
            }
            g_file_mappings[h - MAP_HANDLE_BASE].file = NULL;
            g_file_mappings[h - MAP_HANDLE_BASE].used = false;
        }
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "CreateFileMappingA") == 0) {
        uint32_t hfile   = stdcall_arg(c, 0);
        uint32_t max_low = stdcall_arg(c, 4);
        uint32_t handle  = 0;
        FILE *dup_f = NULL;
        uint32_t sz = max_low;
        if (hfile >= FILE_HANDLE_BASE && hfile < FILE_HANDLE_BASE + MAX_OPEN_FILES &&
            g_open_files[hfile - FILE_HANDLE_BASE]) {
            FILE *src = g_open_files[hfile - FILE_HANDLE_BASE];
            int fd = dup(fileno(src));
            if (fd >= 0) {
                dup_f = fdopen(fd, "rb");
                if (dup_f) {
                    struct stat st;
                    if (fstat(fd, &st) == 0 && sz == 0) {
                        sz = (uint32_t)st.st_size;
                    }
                } else {
                    close(fd);
                }
            }
        }
        if (dup_f || hfile == 0xFFFFFFFFu) {
            for (uint32_t i = 0; i < MAX_FILE_MAPPINGS; i++) {
                if (!g_file_mappings[i].used) {
                    g_file_mappings[i].used = true;
                    g_file_mappings[i].file = dup_f;
                    g_file_mappings[i].size = sz;
                    handle = MAP_HANDLE_BASE + i;
                    break;
                }
            }
            if (!handle && dup_f) fclose(dup_f);
        }
        stdcall_ret(c, 6, handle);
        return true;
    }
    if (strcmp(name, "MapViewOfFile") == 0) {
        uint32_t hmap   = stdcall_arg(c, 0);
        uint32_t off_lo = stdcall_arg(c, 3);
        uint32_t nbytes = stdcall_arg(c, 4);
        uint32_t va = 0;
        if (hmap >= MAP_HANDLE_BASE && hmap < MAP_HANDLE_BASE + MAX_FILE_MAPPINGS &&
            g_file_mappings[hmap - MAP_HANDLE_BASE].used) {
            GuestFileMapping *m = &g_file_mappings[hmap - MAP_HANDLE_BASE];
            uint32_t len = nbytes ? nbytes : (m->size > off_lo ? m->size - off_lo : 0u);
            if (len > 0) {
                va = win32_guest_alloc(c, len, true);
                if (va && m->file) {
                    fseek(m->file, (long)off_lo, SEEK_SET);
                    (void)fread(c->mem + va, 1, len, m->file);
                }
            }
        }
        stdcall_ret(c, 5, va);
        return true;
    }
    if (strcmp(name, "UnmapViewOfFile") == 0) {
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "GetFileAttributesA") == 0) {
        char host_path[1024];
        resolve_guest_path(guest_cstr(c, stdcall_arg(c, 0)), host_path, sizeof(host_path));
        struct stat st;
        if (stat(host_path, &st) == 0) {
            stdcall_ret(c, 1, S_ISDIR(st.st_mode) ? 0x10u : 0x80u);
        } else {
            g_last_error = 2;
            stdcall_ret(c, 1, 0xFFFFFFFFu);
        }
        return true;
    }
    if (strcmp(name, "SetFileAttributesA") == 0) {
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "DeleteFileA") == 0) {
        char host_path[1024];
        resolve_guest_path(guest_cstr(c, stdcall_arg(c, 0)), host_path, sizeof(host_path));
        int ok = (remove(host_path) == 0) ? 1 : 0;
        if (!ok) g_last_error = 2;
        stdcall_ret(c, 1, (uint32_t)ok);
        return true;
    }
    if (strcmp(name, "MoveFileA") == 0) {
        char src_path[1024], dst_path[1024];
        resolve_guest_path(guest_cstr(c, stdcall_arg(c, 0)), src_path, sizeof(src_path));
        resolve_guest_path(guest_cstr(c, stdcall_arg(c, 1)), dst_path, sizeof(dst_path));
        int ok = (rename(src_path, dst_path) == 0) ? 1 : 0;
        if (!ok) g_last_error = 2;
        stdcall_ret(c, 2, (uint32_t)ok);
        return true;
    }
    if (strcmp(name, "FlushFileBuffers") == 0) {
        uint32_t h = stdcall_arg(c, 0);
        if (h >= FILE_HANDLE_BASE && h < FILE_HANDLE_BASE + MAX_OPEN_FILES) {
            FILE *f = g_open_files[h - FILE_HANDLE_BASE];
            if (f) fflush(f);
        }
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "SetEndOfFile") == 0) {
        uint32_t h = stdcall_arg(c, 0);
        if (h >= FILE_HANDLE_BASE && h < FILE_HANDLE_BASE + MAX_OPEN_FILES) {
            FILE *f = g_open_files[h - FILE_HANDLE_BASE];
            if (f) {
                fflush(f);
                long pos = ftell(f);
                if (pos >= 0) {
#ifdef _WIN32
                    (void)_chsize(fileno(f), pos);
#else
                    if (ftruncate(fileno(f), (off_t)pos) != 0) {}
#endif
                }
            }
        }
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "GetComputerNameA") == 0) {
        uint32_t buf_va  = stdcall_arg(c, 0);
        uint32_t size_va = stdcall_arg(c, 1);
        char cname[64] = "DK2HOST";
#ifdef _WIN32
        const char *env_cn = getenv("COMPUTERNAME");
        if (env_cn && env_cn[0]) snprintf(cname, sizeof(cname), "%s", env_cn);
#else
        if (gethostname(cname, sizeof(cname) - 1) == 0 && cname[0]) {
            cname[sizeof(cname) - 1] = '\0';
            char *dot = strchr(cname, '.');
            if (dot) *dot = '\0';
        } else {
            snprintf(cname, sizeof(cname), "DK2HOST");
        }
#endif
        uint32_t len = (uint32_t)strlen(cname);
        if (len > 15u) { len = 15u; cname[15] = '\0'; }
        uint32_t cap = (size_va && (uint64_t)size_va + 4u <= c->mem_size) ? mem_r32(c, size_va) : 0u;
        if (!buf_va || cap <= len || (uint64_t)buf_va + len + 1u > c->mem_size) {
            if (size_va && (uint64_t)size_va + 4u <= c->mem_size) mem_w32(c, size_va, len + 1u);
            g_last_error = 111; /* ERROR_BUFFER_OVERFLOW */
            stdcall_ret(c, 2, 0);
            return true;
        }
        memcpy(c->mem + buf_va, cname, len + 1u);
        mem_w32(c, size_va, len);
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "IsBadCodePtr") == 0) {
        uint32_t ptr = stdcall_arg(c, 0);
        stdcall_ret(c, 1, (ptr == 0 || ptr >= c->mem_size) ? 1u : 0u);
        return true;
    }
    if (strcmp(name, "ExitThread") == 0) {
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "SetEnvironmentVariableA") == 0 || strcmp(name, "SetStdHandle") == 0) {
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "GetLocaleInfoW") == 0 || strcmp(name, "GetLocaleInfoA") == 0) {
        stdcall_ret(c, 4, 0);
        return true;
    }
    if (strcmp(name, "CompareStringW") == 0) {
        stdcall_ret(c, 6, 0);
        return true;
    }
    if (strcmp(name, "CompareStringA") == 0) {
        uint32_t flags = stdcall_arg(c, 1);
        uint32_t s1_va = stdcall_arg(c, 2);
        int32_t  c1    = (int32_t)stdcall_arg(c, 3);
        uint32_t s2_va = stdcall_arg(c, 4);
        int32_t  c2    = (int32_t)stdcall_arg(c, 5);
        const char *s1 = (s1_va < c->mem_size) ? (const char *)(c->mem + s1_va) : "";
        const char *s2 = (s2_va < c->mem_size) ? (const char *)(c->mem + s2_va) : "";
        size_t l1 = (c1 < 0) ? strlen(s1) : (size_t)c1;
        size_t l2 = (c2 < 0) ? strlen(s2) : (size_t)c2;
        size_t lm = (l1 < l2) ? l1 : l2;
        int cmp = (flags & 1u) ? strncasecmp(s1, s2, lm) : strncmp(s1, s2, lm);
        if (cmp == 0) cmp = (l1 < l2) ? -1 : (l1 > l2 ? 1 : 0);
        stdcall_ret(c, 6, (cmp < 0) ? 1u : (cmp > 0 ? 3u : 2u));
        return true;
    }
    if (strcmp(name, "FindFirstFileA") == 0) {
        const char *pattern = guest_cstr(c, stdcall_arg(c, 0));
        uint32_t data_va = stdcall_arg(c, 1);

        /* Split guest pattern into directory + wildcard filename */
        char dir_guest[1024];
        const char *wild = pattern;
        const char *last_sep = NULL;
        for (const char *p = pattern; *p; p++) {
            if (*p == '\\' || *p == '/') last_sep = p;
        }
        if (last_sep) {
            size_t dlen = (size_t)(last_sep - pattern);
            if (dlen >= sizeof(dir_guest)) dlen = sizeof(dir_guest) - 1;
            memcpy(dir_guest, pattern, dlen);
            dir_guest[dlen] = '\0';
            wild = last_sep + 1;
        } else {
            dir_guest[0] = '\0';
        }

        char host_dir[1024];
        resolve_guest_path(dir_guest, host_dir, sizeof(host_dir));

        DIR *dir = opendir(host_dir);
        if (!dir) {
            g_last_error = 2; /* ERROR_FILE_NOT_FOUND */
            stdcall_ret(c, 2, 0xFFFFFFFFu);
            return true;
        }

        Win32FindEntry *entries = NULL;
        uint32_t count = 0, cap = 0;
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
            if (!win32_wildcard_match(wild, de->d_name)) continue;

            char full[1400];
            snprintf(full, sizeof(full), "%s/%s", host_dir, de->d_name);
            struct stat st;
            if (stat(full, &st) != 0) continue;

            if (count == cap) {
                uint32_t ncap = cap ? cap * 2u : 16u;
                Win32FindEntry *ne = (Win32FindEntry *)realloc(entries, (size_t)ncap * sizeof(Win32FindEntry));
                if (!ne) break;
                entries = ne;
                cap = ncap;
            }
            Win32FindEntry *e = &entries[count++];
            snprintf(e->name, sizeof(e->name), "%s", de->d_name);
            e->attrs   = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
            e->size_lo = (uint32_t)((uint64_t)st.st_size & 0xFFFFFFFFu);
            e->size_hi = (uint32_t)((uint64_t)st.st_size >> 32);
            e->filetime = ((uint64_t)st.st_mtime + 11644473600ULL) * 10000000ULL;
        }
        closedir(dir);

        if (count == 0) {
            free(entries);
            g_last_error = 2; /* ERROR_FILE_NOT_FOUND */
            stdcall_ret(c, 2, 0xFFFFFFFFu);
            return true;
        }

        int slot = -1;
        for (int i = 0; i < MAX_FIND_HANDLES; i++) {
            if (!g_find_handles[i].used) { slot = i; break; }
        }
        if (slot < 0) {
            free(entries);
            g_last_error = 4; /* ERROR_TOO_MANY_OPEN_FILES */
            stdcall_ret(c, 2, 0xFFFFFFFFu);
            return true;
        }

        g_find_handles[slot].used    = true;
        g_find_handles[slot].entries = entries;
        g_find_handles[slot].count   = count;
        g_find_handles[slot].index   = 1;
        write_find_data(c, data_va, &entries[0]);
        stdcall_ret(c, 2, FIND_HANDLE_BASE + (uint32_t)slot);
        return true;
    }
    if (strcmp(name, "FindNextFileA") == 0) {
        uint32_t h = stdcall_arg(c, 0);
        uint32_t data_va = stdcall_arg(c, 1);
        if (h >= FIND_HANDLE_BASE && h < FIND_HANDLE_BASE + MAX_FIND_HANDLES) {
            Win32FindHandle *fh = &g_find_handles[h - FIND_HANDLE_BASE];
            if (fh->used && fh->index < fh->count) {
                write_find_data(c, data_va, &fh->entries[fh->index++]);
                stdcall_ret(c, 2, 1);
                return true;
            }
        }
        g_last_error = 18; /* ERROR_NO_MORE_FILES */
        stdcall_ret(c, 2, 0);
        return true;
    }
    if (strcmp(name, "FindClose") == 0) {
        uint32_t h = stdcall_arg(c, 0);
        if (h >= FIND_HANDLE_BASE && h < FIND_HANDLE_BASE + MAX_FIND_HANDLES) {
            Win32FindHandle *fh = &g_find_handles[h - FIND_HANDLE_BASE];
            if (fh->used) {
                free(fh->entries);
                fh->entries = NULL;
                fh->count = 0;
                fh->index = 0;
                fh->used = false;
            }
        }
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "GetFullPathNameA") == 0) {
        const char *rel = guest_cstr(c, stdcall_arg(c, 0));
        uint32_t cap = stdcall_arg(c, 1);
        uint32_t buf = stdcall_arg(c, 2);
        uint32_t fp  = stdcall_arg(c, 3);
        char full[512];
        snprintf(full, sizeof(full), "C:\\DKII\\%s", rel);
        uint32_t len = (uint32_t)strlen(full);
        if (buf && cap > len && (uint64_t)buf + len + 1 <= c->mem_size) {
            memcpy(c->mem + buf, full, len + 1);
            if (fp) {
                const char *sl = strrchr(full, '\\');
                mem_w32(c, fp, sl ? (buf + (uint32_t)(sl + 1 - full)) : buf);
            }
        }
        stdcall_ret(c, 4, len);
        return true;
    }
    if (strcmp(name, "CreateMutexA") == 0 || strcmp(name, "CreateEventA") == 0 ||
        strcmp(name, "CreateSemaphoreA") == 0) {
        g_last_error = 0;
        stdcall_ret(c, (strcmp(name, "CreateMutexA") == 0) ? 3 : 4, 0x00002000u);
        return true;
    }
    if (strcmp(name, "GetCurrentThreadId") == 0 || strcmp(name, "GetCurrentProcessId") == 0 ||
        strcmp(name, "GetCurrentThread") == 0 || strcmp(name, "GetCurrentProcess") == 0) {
        stdcall_ret(c, 0, 1000);
        return true;
    }
    if (strcmp(name, "GetTickCount") == 0) {
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint32_t ms = (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
        stdcall_ret(c, 0, ms);
        return true;
    }
    if (strcmp(name, "GetDateFormatA") == 0) {
        /* int GetDateFormatA(LCID, DWORD, const SYSTEMTIME*, LPCSTR, LPSTR, int) */
        uint32_t st_va  = stdcall_arg(c, 2);
        uint32_t out_va = stdcall_arg(c, 4);
        int32_t  cch    = (int32_t)stdcall_arg(c, 5);
        uint16_t yr = 2000, mo = 1, dy = 1;
        if (st_va && (uint64_t)st_va + 16 <= c->mem_size) {
            yr = mem_r16(c, st_va + 0);
            mo = mem_r16(c, st_va + 2);
            dy = mem_r16(c, st_va + 6);
        } else {
            time_t now = time(NULL);
            struct tm lt;
            dk2_localtime(&now, &lt);
            yr = (uint16_t)(lt.tm_year + 1900);
            mo = (uint16_t)(lt.tm_mon + 1);
            dy = (uint16_t)lt.tm_mday;
        }
        char buf[32];
        int len = snprintf(buf, sizeof(buf), "%02u/%02u/%04u", (unsigned)dy, (unsigned)mo, (unsigned)yr);
        uint32_t need = (uint32_t)len + 1u;
        if (cch == 0) {
            stdcall_ret(c, 6, need);
            return true;
        }
        if (out_va && cch > 0 && (uint64_t)out_va + (uint32_t)cch <= c->mem_size) {
            uint32_t n = (need <= (uint32_t)cch) ? need : (uint32_t)cch;
            memcpy(c->mem + out_va, buf, n - 1u);
            c->mem[out_va + n - 1u] = '\0';
            stdcall_ret(c, 6, n);
            return true;
        }
        stdcall_ret(c, 6, 0);
        return true;
    }
    if (strcmp(name, "GetTimeFormatA") == 0) {
        /* int GetTimeFormatA(LCID, DWORD, const SYSTEMTIME*, LPCSTR, LPSTR, int) */
        uint32_t st_va  = stdcall_arg(c, 2);
        uint32_t out_va = stdcall_arg(c, 4);
        int32_t  cch    = (int32_t)stdcall_arg(c, 5);
        uint16_t hr = 0, mn = 0, sc = 0;
        if (st_va && (uint64_t)st_va + 16 <= c->mem_size) {
            hr = mem_r16(c, st_va + 8);
            mn = mem_r16(c, st_va + 10);
            sc = mem_r16(c, st_va + 12);
        } else {
            time_t now = time(NULL);
            struct tm lt;
            dk2_localtime(&now, &lt);
            hr = (uint16_t)lt.tm_hour;
            mn = (uint16_t)lt.tm_min;
            sc = (uint16_t)lt.tm_sec;
        }
        char buf[32];
        int len = snprintf(buf, sizeof(buf), "%02u:%02u:%02u", (unsigned)hr, (unsigned)mn, (unsigned)sc);
        uint32_t need = (uint32_t)len + 1u;
        if (cch == 0) {
            stdcall_ret(c, 6, need);
            return true;
        }
        if (out_va && cch > 0 && (uint64_t)out_va + (uint32_t)cch <= c->mem_size) {
            uint32_t n = (need <= (uint32_t)cch) ? need : (uint32_t)cch;
            memcpy(c->mem + out_va, buf, n - 1u);
            c->mem[out_va + n - 1u] = '\0';
            stdcall_ret(c, 6, n);
            return true;
        }
        stdcall_ret(c, 6, 0);
        return true;
    }
    if (strcmp(name, "FileTimeToLocalFileTime") == 0) {
        uint32_t src = stdcall_arg(c, 0);
        uint32_t dst = stdcall_arg(c, 1);
        if (src && dst && (uint64_t)src + 8 <= c->mem_size && (uint64_t)dst + 8 <= c->mem_size) {
            uint64_t ft = (uint64_t)mem_r32(c, src) | ((uint64_t)mem_r32(c, src + 4) << 32);
            time_t now = time(NULL);
            int64_t off_100ns = dk2_utc_offset_sec(&now) * 10000000LL;
            uint64_t lft = (uint64_t)((int64_t)ft + off_100ns);
            mem_w32(c, dst + 0, (uint32_t)(lft & 0xFFFFFFFFu));
            mem_w32(c, dst + 4, (uint32_t)(lft >> 32));
        }
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "FileTimeToSystemTime") == 0) {
        uint32_t src = stdcall_arg(c, 0);
        uint32_t dst = stdcall_arg(c, 1);
        if (src && dst && (uint64_t)src + 8 <= c->mem_size && (uint64_t)dst + 16 <= c->mem_size) {
            uint64_t ft = (uint64_t)mem_r32(c, src) | ((uint64_t)mem_r32(c, src + 4) << 32);
            uint64_t total_sec = ft / 10000000ULL;
            uint16_t ms = (uint16_t)((ft / 10000ULL) % 1000ULL);
            time_t unix_sec = (total_sec > 11644473600ULL) ? (time_t)(total_sec - 11644473600ULL) : 0;
            struct tm tmv;
            dk2_gmtime(&unix_sec, &tmv);
            mem_w16(c, dst + 0,  (uint16_t)(tmv.tm_year + 1900));
            mem_w16(c, dst + 2,  (uint16_t)(tmv.tm_mon + 1));
            mem_w16(c, dst + 4,  (uint16_t)tmv.tm_wday);
            mem_w16(c, dst + 6,  (uint16_t)tmv.tm_mday);
            mem_w16(c, dst + 8,  (uint16_t)tmv.tm_hour);
            mem_w16(c, dst + 10, (uint16_t)tmv.tm_min);
            mem_w16(c, dst + 12, (uint16_t)tmv.tm_sec);
            mem_w16(c, dst + 14, ms);
        }
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "CompareFileTime") == 0) {
        uint32_t p1 = stdcall_arg(c, 0);
        uint32_t p2 = stdcall_arg(c, 1);
        uint64_t ft1 = (p1 && (uint64_t)p1 + 8 <= c->mem_size)
            ? ((uint64_t)mem_r32(c, p1) | ((uint64_t)mem_r32(c, p1 + 4) << 32)) : 0;
        uint64_t ft2 = (p2 && (uint64_t)p2 + 8 <= c->mem_size)
            ? ((uint64_t)mem_r32(c, p2) | ((uint64_t)mem_r32(c, p2 + 4) << 32)) : 0;
        uint32_t res = (ft1 < ft2) ? 0xFFFFFFFFu : ((ft1 > ft2) ? 1u : 0u);
        stdcall_ret(c, 2, res);
        return true;
    }
    if (strcmp(name, "GetLocalTime") == 0 || strcmp(name, "GetSystemTime") == 0) {
        uint32_t p = stdcall_arg(c, 0);
        if (p && (uint64_t)p + 16 <= c->mem_size) {
            time_t now = time(NULL);
            struct tm *tmv = localtime(&now);
            mem_w16(c, p + 0, (uint16_t)(tmv->tm_year + 1900));
            mem_w16(c, p + 2, (uint16_t)(tmv->tm_mon + 1));
            mem_w16(c, p + 4, (uint16_t)tmv->tm_wday);
            mem_w16(c, p + 6, (uint16_t)tmv->tm_mday);
            mem_w16(c, p + 8, (uint16_t)tmv->tm_hour);
            mem_w16(c, p + 10, (uint16_t)tmv->tm_min);
            mem_w16(c, p + 12, (uint16_t)tmv->tm_sec);
            mem_w16(c, p + 14, 0);
        }
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "QueryPerformanceCounter") == 0) {
        uint32_t p = stdcall_arg(c, 0);
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t ns = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        if (p) mem_w64(c, p, ns);
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "QueryPerformanceFrequency") == 0) {
        uint32_t p = stdcall_arg(c, 0);
        if (p) mem_w64(c, p, 1000000000ull);
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "Sleep") == 0) {
        uint32_t ms = stdcall_arg(c, 0);
        win32_net_pump(c);
        if (ms > 0 && ms < 5000) usleep(ms * 1000u);
        win32_net_pump(c);
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "LoadLibraryA") == 0) {
        const char *lib = guest_cstr(c, stdcall_arg(c, 0));
        LOG_DEBUG("win32", "LoadLibraryA('%s')", lib);
        stdcall_ret(c, 1, 0x20000000u);
        return true;
    }
    if (strcmp(name, "FreeLibrary") == 0) {
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "GetProcAddress") == 0) {
        const char *sym = guest_cstr(c, stdcall_arg(c, 1));
        LOG_DEBUG("win32", "GetProcAddress('%s') -> 0", sym);
        stdcall_ret(c, 2, 0);
        return true;
    }
    if (strcmp(name, "GetLastError") == 0) {
        stdcall_ret(c, 0, g_last_error);
        return true;
    }
    if (strcmp(name, "SetLastError") == 0) {
        g_last_error = stdcall_arg(c, 0);
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "SetUnhandledExceptionFilter") == 0) {
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "lstrcpyA") == 0) {
        uint32_t dst = stdcall_arg(c, 0);
        uint32_t src = stdcall_arg(c, 1);
        if (dst < c->mem_size && src < c->mem_size) {
            strcpy((char *)(c->mem + dst), (const char *)(c->mem + src));
        }
        stdcall_ret(c, 2, dst);
        return true;
    }
    if (strcmp(name, "lstrlenA") == 0) {
        stdcall_ret(c, 1, (uint32_t)strlen(guest_cstr(c, stdcall_arg(c, 0))));
        return true;
    }
    if (strcmp(name, "lstrcatA") == 0) {
        uint32_t dst = stdcall_arg(c, 0);
        uint32_t src = stdcall_arg(c, 1);
        if (dst < c->mem_size && src < c->mem_size) {
            strcat((char *)(c->mem + dst), (const char *)(c->mem + src));
        }
        stdcall_ret(c, 2, dst);
        return true;
    }
    if (strcmp(name, "lstrcmpA") == 0) {
        int r = strcmp(guest_cstr(c, stdcall_arg(c, 0)), guest_cstr(c, stdcall_arg(c, 1)));
        stdcall_ret(c, 2, (uint32_t)r);
        return true;
    }
    if (strcmp(name, "lstrcmpiA") == 0) {
        int r = strcasecmp(guest_cstr(c, stdcall_arg(c, 0)), guest_cstr(c, stdcall_arg(c, 1)));
        stdcall_ret(c, 2, (uint32_t)r);
        return true;
    }
    if (strcmp(name, "OutputDebugStringA") == 0) {
        LOG_DEBUG("dk2-dbg", "%s", guest_cstr(c, stdcall_arg(c, 0)));
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "RtlUnwind") == 0) {
        uint32_t target_frame = stdcall_arg(c, 0);
        uint32_t ret_val      = stdcall_arg(c, 3);
        uint32_t reg = mem_r32(c, c->fs_base);
        int guard = 0;
        while (reg != 0xFFFFFFFFu && reg != 0u && reg != target_frame && guard++ < 1024) {
            if (reg + 8u > c->mem_size) break;
            uint32_t next = mem_r32(c, reg);
            mem_w32(c, c->fs_base, next);
            reg = next;
        }
        stdcall_ret(c, 4, ret_val);
        return true;
    }
    if (strcmp(name, "ExitProcess") == 0) {
        uint32_t code = stdcall_arg(c, 0);
        LOG_INFO("win32", "KERNEL32!ExitProcess(%u)", code);
        win32_hle_shutdown();
        exit((int)code);
    }
    return false;
}

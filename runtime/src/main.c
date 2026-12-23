#include "recomp_cpu.h"
#include "recomp_dispatch.h"
#include "recomp_log.h"
#include "win32_hle.h"
#include "vk_renderer.h"

#include <signal.h>
#include <stdlib.h>
#include <unistd.h>

static volatile sig_atomic_t g_sig_count = 0;
static void on_termination_signal(int sig) {
    (void)sig;
    if (++g_sig_count == 1) {
        win32_request_quit();
    } else {
        _exit(0);
    }
}

static bool load_pe_into_guest_mem(CpuState *cpu, const char *exe_path) {
    FILE *f = fopen(exe_path, "rb");
    if (!f) {
        LOG_ERROR("recomp", "Failed to open PE binary: %s", exe_path);
        return false;
    }
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsize < 0x100) {
        fclose(f);
        return false;
    }
    uint8_t *raw = (uint8_t *)malloc((size_t)fsize);
    if (!raw || fread(raw, 1, (size_t)fsize, f) != (size_t)fsize) {
        free(raw);
        fclose(f);
        return false;
    }
    fclose(f);

    uint32_t pe_off = 0;
    memcpy(&pe_off, raw + 0x3C, 4);
    uint16_t nsec = 0, opt_sz = 0;
    memcpy(&nsec, raw + pe_off + 6, 2);
    memcpy(&opt_sz, raw + pe_off + 20, 2);
    uint32_t opt_off = pe_off + 24;
    uint32_t img_base = 0, size_of_headers = 0;
    memcpy(&img_base, raw + opt_off + 28, 4);
    memcpy(&size_of_headers, raw + opt_off + 60, 4);

    if ((uint64_t)img_base + size_of_headers <= cpu->mem_size) {
        memcpy(cpu->mem + img_base, raw, size_of_headers);
    }

    uint32_t sec_off = opt_off + opt_sz;
    for (uint16_t i = 0; i < nsec; i++) {
        const uint8_t *s = raw + sec_off + i * 40;
        uint32_t vsize = 0, rva = 0, rsize = 0, rptr = 0;
        memcpy(&vsize, s + 8, 4);
        memcpy(&rva, s + 12, 4);
        memcpy(&rsize, s + 16, 4);
        memcpy(&rptr, s + 20, 4);
        uint32_t dst_va = img_base + rva;
        if (rsize > 0 && (uint64_t)rptr + rsize <= (uint64_t)fsize &&
            (uint64_t)dst_va + rsize <= cpu->mem_size) {
            memcpy(cpu->mem + dst_va, raw + rptr, rsize);
        }
    }

    free(raw);
    LOG_INFO("recomp", "Loaded %u PE sections from %s at 0x%08x", nsec, exe_path, img_base);
    return true;
}

int main(int argc, char **argv) {
    const char *game_dir = "/mnt/Games2T/SteamLibrary/steamapps/common/Dungeon Keeper 2";
    bool dry_run = false;
    char extra_args[512] = {0};

    const char *log_env = getenv("DK2_LOG_LEVEL");
    if (log_env && log_env[0]) {
        RecompLogLevel lvl;
        if (recomp_log_parse_level(log_env, &lvl)) {
            recomp_log_set_level(lvl);
        } else {
            LOG_WARN("recomp", "Ignoring invalid DK2_LOG_LEVEL='%s' (expected: trace, debug, info, warn, error, off)", log_env);
        }
    }

    const char *ren_env = getenv("DK2_RENDERER");
    if (ren_env) {
        if (strcasecmp(ren_env, "opengl") == 0 || strcasecmp(ren_env, "gl") == 0) {
            vk_renderer_set_enabled(false);
        } else if (strcasecmp(ren_env, "vulkan") == 0 || strcasecmp(ren_env, "vk") == 0) {
            vk_renderer_set_enabled(true);
        }
    }

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--game-dir") == 0 && i + 1 < argc) {
            game_dir = argv[++i];
        } else if (strcmp(argv[i], "--log-level") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "[ERROR] [recomp] Missing value for --log-level (expected: trace, debug, info, warn, error, off)\n");
                return 1;
            }
            const char *lvl_str = argv[++i];
            RecompLogLevel lvl;
            if (!recomp_log_parse_level(lvl_str, &lvl)) {
                fprintf(stderr, "[ERROR] [recomp] Invalid --log-level '%s' (expected: trace, debug, info, warn, error, off)\n", lvl_str);
                return 1;
            }
            recomp_log_set_level(lvl);
        } else if (strncmp(argv[i], "--log-level=", 12) == 0) {
            const char *lvl_str = argv[i] + 12;
            RecompLogLevel lvl;
            if (!recomp_log_parse_level(lvl_str, &lvl)) {
                fprintf(stderr, "[ERROR] [recomp] Invalid --log-level='%s' (expected: trace, debug, info, warn, error, off)\n", lvl_str);
                return 1;
            }
            recomp_log_set_level(lvl);
        } else if (strcmp(argv[i], "--vulkan") == 0) {
            vk_renderer_set_enabled(true);
        } else if (strcmp(argv[i], "--opengl") == 0) {
            vk_renderer_set_enabled(false);
        } else if (strcmp(argv[i], "--dry-run") == 0) {
            dry_run = true;
        } else if (strcmp(argv[i], "--") != 0) {
            size_t cur = strlen(extra_args);
            if (cur + strlen(argv[i]) + 2 < sizeof(extra_args)) {
                if (cur > 0) extra_args[cur++] = ' ';
                strcpy(extra_args + cur, argv[i]);
            }
        }
    }

    /* Movies are played natively via FFmpeg + SDL2 (win32_movie.c);
       set DK2_NOMOVIES=1 or pass -nomovies to skip them. */
    const char *nomovies_env = getenv("DK2_NOMOVIES");
    if (nomovies_env && strcmp(nomovies_env, "1") == 0 && strstr(extra_args, "-nomovies") == NULL) {
        size_t cur = strlen(extra_args);
        if (cur + 11 < sizeof(extra_args)) {
            if (cur > 0) extra_args[cur++] = ' ';
            strcpy(extra_args + cur, "-nomovies");
        }
    }

    /* Enable 3D animated Main Menu (CFrontEndComponent3D) by default when not launching
       directly into a level with -level; set DK2_FE2D=1 to force the 2D static menu fallback. */
    const char *fe2d_env = getenv("DK2_FE2D");
    bool has_level_arg = false;
    for (int i = 1; i < argc; i++) {
        if (strcasecmp(argv[i], "-level") == 0) {
            has_level_arg = true;
            break;
        }
    }
    if (!has_level_arg && (!fe2d_env || strcmp(fe2d_env, "1") != 0) && strstr(extra_args, "-FE3D") == NULL) {
        size_t cur = strlen(extra_args);
        if (cur + 7 < sizeof(extra_args)) {
            if (cur > 0) extra_args[cur++] = ' ';
            strcpy(extra_args + cur, "-FE3D");
        }
    }

    char exe_path[1024];
    snprintf(exe_path, sizeof(exe_path), "%s/DKII.EXE", game_dir);

    CpuState cpu;
    memset(&cpu, 0, sizeof(cpu));
    cpu.mem_size = 1024u * 1024u * 1024u; /* 1 GB flat 32-bit guest RAM (demand-paged) */
    cpu.mem = (uint8_t *)calloc(1, cpu.mem_size);
    if (!cpu.mem) {
        LOG_ERROR("recomp", "Failed to allocate 1 GB guest RAM");
        return 1;
    }

    cpu.esp = 0x02000000u - 0x1000u;
    cpu.ebp = cpu.esp;
    cpu.fs_base = 0x01F00000u;
    cpu.fpu_cw = 0x037Fu;

    if (!load_pe_into_guest_mem(&cpu, exe_path)) {
        free(cpu.mem);
        return 1;
    }
    if (!win32_hle_init(&cpu, game_dir, exe_path, extra_args)) {
        free(cpu.mem);
        return 1;
    }

    LOG_INFO("recomp", "Ready: %u lifted functions, %u IAT imports, entry=0x%08x",
             g_recomp_fn_count, g_recomp_iat_count, g_recomp_entry_va);

    signal(SIGINT, on_termination_signal);
    signal(SIGTERM, on_termination_signal);

    if (!dry_run) {
        /* Push sentinel return address and enter lifted CRT entry point */
        cpu_push32(&cpu, 0xDEAD0000u);
        recomp_call_indirect(&cpu, g_recomp_entry_va);
        LOG_INFO("recomp", "Entry returned (EAX=0x%08x)", cpu.eax);
    }

    win32_hle_shutdown();
    free(cpu.mem);
    return 0;
}

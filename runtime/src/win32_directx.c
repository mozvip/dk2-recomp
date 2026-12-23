#include "win32_hle.h"
#include "recomp_overlay.h"
#include "tex_replace.h"
#include "vk_renderer.h"

#include <SDL.h>
#include <SDL_opengl.h>
#include <stdlib.h>
#include <strings.h>

#define COM_DDRAW_BASE    0xFE000100u
#define COM_DDRAW1_BASE   0xFE000180u
#define COM_SURFACE_BASE  0xFE000200u
#define COM_D3D_BASE      0xFE000300u
#define COM_D3DDEV_BASE   0xFE000400u
#define COM_D3DVP_BASE    0xFE000500u
#define COM_GENERIC_BASE  0xFE000600u
#define COM_DINPUT_BASE   0xFE000700u
#define COM_DIDEV_BASE    0xFE000800u
#define COM_D3DTEX_BASE   0xFE000900u

static uint32_t      g_ddraw1_obj_va  = 0;
static uint32_t      g_ddraw_obj_va   = 0;
static uint32_t      g_d3d_obj_va     = 0;
static uint32_t      g_d3ddev_obj_va  = 0;
static uint32_t      g_d3dvp_obj_va   = 0;
static uint32_t      g_primary_surf   = 0;
static uint32_t      g_back_surf      = 0;
static uint32_t      g_fb_va          = 0;
static uint32_t      g_fb_width       = 1024;
static uint32_t      g_fb_height      = 768;
static uint32_t      g_fb_bpp         = 32;
static SDL_GLContext g_gl_ctx         = NULL;
static uint32_t      g_stat_draw_calls  = 0;
static uint32_t      g_stat_triangles   = 0;
static uint32_t      g_stat_vertices    = 0;
static uint32_t      g_stat_tex_uploads = 0;
static uint32_t      g_stat_tex_binds   = 0;
static uint64_t      g_stat_d3d_ticks   = 0;
static double        g_last_fb_clear_ms = 0.0;
static double        g_last_swap_ms     = 0.0;
static GLuint        g_fb_gl_tex      = 0;
static uint32_t      g_fb_tex_w       = 0;
static uint32_t      g_fb_tex_h       = 0;
static uint32_t     *g_rgba_scratch   = NULL;
static size_t        g_rgba_cap       = 0;
static uint32_t      g_rgb565_lut[65536];
static bool          g_rgb565_lut_ready = false;

static void ensure_rgb565_lut(void) {
    if (g_rgb565_lut_ready) return;
    for (uint32_t v = 0; v < 65536u; v++) {
        uint32_t r = ((v >> 11) & 0x1Fu) * 255u / 31u;
        uint32_t g = ((v >> 5)  & 0x3Fu) * 255u / 63u;
        uint32_t b = (v & 0x1Fu) * 255u / 31u;
        g_rgb565_lut[v] = 0xFF000000u | (b << 16) | (g << 8) | r;
    }
    g_rgb565_lut_ready = true;
}

typedef struct { uint32_t y0, y1; } FbRowBand;
static FbRowBand     g_hud_bands[64];
static uint32_t      g_hud_band_count = 0;
static bool          g_d3d_drew       = false;
static bool          g_d3d_cam_captured = false;
static bool          g_d3d_active     = false;
static uint32_t      g_frame_num      = 0;
static uint32_t      g_d3d_cur_tex    = 0;
static uint32_t      g_d3d_src_blend  = 2; /* D3DBLEND_ONE */
static uint32_t      g_d3d_dst_blend  = 1; /* D3DBLEND_ZERO */
static bool          g_d3d_alpha_blend = false;
static bool          g_d3d_alpha_test  = false;
static uint32_t      g_d3d_alpha_ref   = 0;
static uint32_t      g_d3d_alpha_func  = 8; /* D3DCMP_ALWAYS */
static bool          g_d3d_z_enable    = true;
static bool          g_d3d_z_write     = true;
static uint32_t      g_d3d_z_func      = 4; /* D3DCMP_LESSEQUAL */
static bool          g_d3d_fog_enable  = false;
static uint32_t      g_d3d_fog_color   = 0;
static float         g_d3d_fog_start   = 0.0f;
static float         g_d3d_fog_end     = 1.0f;
static uint32_t      g_d3d_addr_u      = 1; /* D3DTADDRESS_WRAP */
static uint32_t      g_d3d_addr_v      = 1; /* D3DTADDRESS_WRAP */
static uint32_t      g_d3d_color_op    = 4; /* D3DTOP_MODULATE */
static uint32_t      g_d3d_color_arg1  = 2; /* D3DTA_TEXTURE */
static uint32_t      g_d3d_color_arg2  = 0; /* D3DTA_DIFFUSE */
static uint32_t      g_d3d_alpha_op    = 4; /* D3DTOP_MODULATE */
static uint32_t      g_d3d_alpha_arg1  = 2; /* D3DTA_TEXTURE */
static uint32_t      g_d3d_alpha_arg2  = 0; /* D3DTA_DIFFUSE */
static uint32_t      g_d3d_tfactor     = 0xFFFFFFFFu;

static inline uint32_t stdcall_arg(const CpuState *c, uint32_t idx) {
    return mem_r32(c, c->esp + 4u + idx * 4u);
}

static inline void stdcall_ret(CpuState *c, uint32_t nargs, uint32_t retval) {
    c->eip = cpu_pop32(c);
    c->esp += nargs * 4u;
    c->eax = retval;
}

static uint32_t create_com_object(CpuState *c, uint32_t vtable_base, uint32_t num_methods) {
    /* Cache one shared vtable per COM interface base to avoid leaking vtables on surface/texture churn. */
    static struct { uint32_t base; uint32_t count; uint32_t vt_va; } s_vt_cache[16];
    static int s_vt_count = 0;
    uint32_t vt_va = 0;
    for (int i = 0; i < s_vt_count; i++) {
        if (s_vt_cache[i].base == vtable_base && s_vt_cache[i].count >= num_methods) {
            vt_va = s_vt_cache[i].vt_va;
            break;
        }
    }
    if (!vt_va) {
        vt_va = win32_guest_alloc(c, num_methods * 4u, true);
        if (!vt_va) return 0;
        for (uint32_t i = 0; i < num_methods; i++) {
            mem_w32(c, vt_va + i * 4u, vtable_base + i);
        }
        if (s_vt_count < 16) {
            s_vt_cache[s_vt_count].base = vtable_base;
            s_vt_cache[s_vt_count].count = num_methods;
            s_vt_cache[s_vt_count].vt_va = vt_va;
            s_vt_count++;
        }
    }
    uint32_t obj_va = win32_guest_alloc(c, 48u, true);
    if (!obj_va) return 0;
    mem_w32(c, obj_va, vt_va);
    return obj_va;
}

static void release_ddraw_surface(CpuState *c, uint32_t surf) {
    if (!surf || surf >= c->mem_size) return;
    if (surf == g_primary_surf || surf == g_back_surf) return;
    uint32_t ref = mem_r32(c, surf + 32);
    if (ref > 1u) {
        mem_w32(c, surf + 32, ref - 1u);
        return;
    }
    mem_w32(c, surf + 32, 0u);
    uint32_t meta = mem_r32(c, surf + 12);
    if (!(meta & 0x100u)) {
        uint32_t pva = mem_r32(c, surf + 4);
        if (pva && pva != g_fb_va) {
            win32_guest_free(c, pva);
        }
        mem_w32(c, surf + 4, 0u);
    }
}

static void fill_ddpixelformat(CpuState *c, uint32_t pf_va, uint32_t bpp) {
    memset(c->mem + pf_va, 0, 32);
    mem_w32(c, pf_va + 0, 32);       /* dwSize */
    mem_w32(c, pf_va + 4, 0x00000040u); /* DDPF_RGB */
    mem_w32(c, pf_va + 12, bpp);     /* dwRGBBitCount */
    if (bpp == 16) {
        mem_w32(c, pf_va + 16, 0xF800u);
        mem_w32(c, pf_va + 20, 0x07E0u);
        mem_w32(c, pf_va + 24, 0x001Fu);
    } else {
        mem_w32(c, pf_va + 16, 0x00FF0000u);
        mem_w32(c, pf_va + 20, 0x0000FF00u);
        mem_w32(c, pf_va + 24, 0x000000FFu);
    }
}

static bool g_vk_ctx_ready = false;

static bool ensure_gl_context(void) {
    if (vk_renderer_is_enabled()) {
        if (__builtin_expect(g_vk_ctx_ready, 1)) return true;
        SDL_Window *win = (SDL_Window *)win32_ensure_sdl_window("Dungeon Keeper II (dk2-recomp)",
                                                                (int)g_fb_width, (int)g_fb_height);
        if (!win) return false;
        if (vk_renderer_is_enabled()) {
            if (vk_renderer_init(win, g_fb_width, g_fb_height)) {
                recomp_overlay_init_vulkan(win);
                g_vk_ctx_ready = true;
                return true;
            }
            fprintf(stderr, "[win32-vk] Vulkan initialization failed, falling back to OpenGL\n");
            vk_renderer_shutdown();
            vk_renderer_set_enabled(false);
            win32_destroy_sdl_window();
        }
    }
    if (__builtin_expect(g_gl_ctx != NULL, 1)) return true;
    SDL_Window *win = (SDL_Window *)win32_ensure_sdl_window("Dungeon Keeper II (dk2-recomp)",
                                                            (int)g_fb_width, (int)g_fb_height);
    if (!win) return false;
    g_gl_ctx = SDL_GL_CreateContext(win);
    if (!g_gl_ctx) {
        fprintf(stderr, "[win32-gl] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        return false;
    }
    SDL_GL_SetSwapInterval(1);
    glEnable(0x809Du /* GL_MULTISAMPLE */);
    {
        int samples = 0;
        SDL_GL_GetAttribute(SDL_GL_MULTISAMPLESAMPLES, &samples);
        GLfloat max_aniso = 1.0f;
        glGetFloatv(0x84FFu /* GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT */, &max_aniso);
        if (glGetError() != GL_NO_ERROR || max_aniso < 1.0f) max_aniso = 1.0f;
        if (max_aniso > 16.0f) max_aniso = 16.0f;
        printf("[win32-gl] Quality: %dx MSAA, %.0fx Anisotropic Filtering\n",
               samples > 1 ? samples : 1, max_aniso);
    }
    glGenTextures(1, &g_fb_gl_tex);
    glBindTexture(GL_TEXTURE_2D, g_fb_gl_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    recomp_overlay_init(win, g_gl_ctx);
    return true;
}

static uint32_t *ensure_rgba_scratch(size_t count) {
    if (count > g_rgba_cap) {
        g_rgba_scratch = (uint32_t *)realloc(g_rgba_scratch, count * 4u);
        g_rgba_cap = count;
    }
    return g_rgba_scratch;
}

static GLenum d3d_cmp_to_gl(uint32_t fn) {
    switch (fn) {
        case 1: return GL_NEVER;
        case 2: return GL_LESS;
        case 3: return GL_EQUAL;
        case 4: return GL_LEQUAL;
        case 5: return GL_GREATER;
        case 6: return GL_NOTEQUAL;
        case 7: return GL_GEQUAL;
        case 8: return GL_ALWAYS;
        default: return GL_LEQUAL;
    }
}

static GLenum d3d_ta_to_gl(uint32_t arg) {
    switch (arg & 0x0Fu) {
        case 0: return GL_PRIMARY_COLOR; /* D3DTA_DIFFUSE */
        case 2: return GL_TEXTURE;       /* D3DTA_TEXTURE */
        case 3: return GL_CONSTANT;      /* D3DTA_TFACTOR */
        default: return GL_PRIMARY_COLOR;
    }
}

static GLenum d3d_wrap_to_gl(uint32_t mode) {
    return (mode == 3u) ? GL_CLAMP_TO_EDGE : GL_REPEAT;
}

static GLenum d3d_blend_to_gl(uint32_t b) {
    switch (b) {
        case 1: return GL_ZERO;
        case 2: return GL_ONE;
        case 3: return GL_SRC_COLOR;
        case 4: return GL_ONE_MINUS_SRC_COLOR;
        case 5: return GL_SRC_ALPHA;
        case 6: return GL_ONE_MINUS_SRC_ALPHA;
        case 7: return GL_DST_ALPHA;
        case 8: return GL_ONE_MINUS_DST_ALPHA;
        case 9: return GL_DST_COLOR;
        case 10: return GL_ONE_MINUS_DST_COLOR;
        default: return GL_ONE;
    }
}

static GLuint gl_bind_surface_texture(CpuState *c, uint32_t surf_va) {
    if (!surf_va || surf_va + 24 > c->mem_size) return 0;
    uint32_t pva  = mem_r32(c, surf_va + 4);
    uint32_t wh   = mem_r32(c, surf_va + 8);
    uint32_t meta = mem_r32(c, surf_va + 12);
    uint32_t w    = wh & 0xFFFFu;
    uint32_t h    = (wh >> 16) & 0xFFFFu;
    uint32_t bpp  = meta & 0xFFu;
    uint32_t fmt  = (meta >> 12) & 0xFu; /* 0=565, 1=1555, 2=4444, 3=8888 */
    GLuint   tid  = mem_r32(c, surf_va + 16);
    uint32_t dirty = mem_r32(c, surf_va + 20);
    if (!pva || w == 0 || h == 0 || w > 2048 || h > 2048) return 0;
    if (vk_renderer_is_enabled()) {
        g_stat_tex_binds++;
        if (!tid || dirty) {
            g_stat_tex_uploads++;
            uint32_t *rgba = ensure_rgba_scratch((size_t)w * h);
            if (rgba) {
                uint32_t npix = w * h;
                if (bpp == 16 && fmt == 2) {
                    for (uint32_t i = 0; i < npix; i++) {
                        uint16_t v = mem_r16(c, pva + i * 2u);
                        uint32_t a = ((v >> 12) & 0xFu) * 17u;
                        uint32_t r = ((v >> 8)  & 0xFu) * 17u;
                        uint32_t g = ((v >> 4)  & 0xFu) * 17u;
                        uint32_t b = (v & 0xFu) * 17u;
                        rgba[i] = (a << 24) | (b << 16) | (g << 8) | r;
                    }
                } else if (bpp == 16 && fmt == 1) {
                    for (uint32_t i = 0; i < npix; i++) {
                        uint16_t v = mem_r16(c, pva + i * 2u);
                        uint32_t a = (v & 0x8000u) ? 255u : 0u;
                        uint32_t r = ((v >> 10) & 0x1Fu) * 255u / 31u;
                        uint32_t g = ((v >> 5)  & 0x1Fu) * 255u / 31u;
                        uint32_t b = (v & 0x1Fu) * 255u / 31u;
                        rgba[i] = (a << 24) | (b << 16) | (g << 8) | r;
                    }
                } else if (bpp == 16) {
                    ensure_rgb565_lut();
                    const uint16_t *src = (const uint16_t *)(c->mem + pva);
                    for (uint32_t i = 0; i < npix; i++) rgba[i] = g_rgb565_lut[src[i]];
                } else {
                    for (uint32_t i = 0; i < npix; i++) {
                        uint32_t v = mem_r32(c, pva + i * 4u);
                        uint32_t a = (v >> 24) & 0xFFu;
                        uint32_t r = (v >> 16) & 0xFFu;
                        uint32_t g = (v >> 8)  & 0xFFu;
                        uint32_t b = v & 0xFFu;
                        rgba[i] = (a << 24) | (b << 16) | (g << 8) | r;
                    }
                }
                uint32_t up_w = w, up_h = h;
                const uint32_t *up_rgba = rgba;
                uint32_t nrm_w = 0, nrm_h = 0;
                const uint32_t *nrm_rgba = NULL;
                /* Dynamic animated atlases (re-uploaded 3+ times on the same surface) skip
                 * 64 KB FNV-1a hashing unless texture dumping is actively enabled. */
                uint32_t reup_cnt = mem_r32(c, surf_va + 44);
                bool is_dyn_atlas = (tid != 0 && reup_cnt >= 2u);
                if (!is_dyn_atlas || g_recomp_cfg.dump_textures) {
                    tex_replace_process_ex(w, h, rgba, &up_w, &up_h, &up_rgba,
                                           &nrm_w, &nrm_h, &nrm_rgba);
                }
                if (tid != 0 && reup_cnt < 1000u) {
                    mem_w32(c, surf_va + 44, reup_cnt + 1u);
                }
                tid = vk_renderer_upload_texture(tid, up_w, up_h, up_rgba, true);
                if (tid && (!is_dyn_atlas || nrm_rgba != NULL)) {
                    vk_renderer_upload_normal_map(tid, nrm_w, nrm_h, nrm_rgba, true);
                }
                mem_w32(c, surf_va + 16, tid);
            }
            mem_w32(c, surf_va + 20, 0);
        }
        return tid;
    }
    if (!tid) {
        glGenTextures(1, &tid);
        mem_w32(c, surf_va + 16, tid);
        dirty = 1;
    }
    glBindTexture(GL_TEXTURE_2D, tid);
    g_stat_tex_binds++;
    if (dirty) {
        g_stat_tex_uploads++;
        uint32_t *rgba = ensure_rgba_scratch((size_t)w * h);
        if (rgba) {
            uint32_t npix = w * h;
            if (bpp == 16 && fmt == 2) { /* ARGB4444 */
                for (uint32_t i = 0; i < npix; i++) {
                    uint16_t v = mem_r16(c, pva + i * 2u);
                    uint32_t a = ((v >> 12) & 0xFu) * 17u;
                    uint32_t r = ((v >> 8)  & 0xFu) * 17u;
                    uint32_t g = ((v >> 4)  & 0xFu) * 17u;
                    uint32_t b = (v & 0xFu) * 17u;
                    rgba[i] = (a << 24) | (b << 16) | (g << 8) | r;
                }
            } else if (bpp == 16 && fmt == 1) { /* ARGB1555 */
                for (uint32_t i = 0; i < npix; i++) {
                    uint16_t v = mem_r16(c, pva + i * 2u);
                    uint32_t a = (v & 0x8000u) ? 255u : 0u;
                    uint32_t r = ((v >> 10) & 0x1Fu) * 255u / 31u;
                    uint32_t g = ((v >> 5)  & 0x1Fu) * 255u / 31u;
                    uint32_t b = (v & 0x1Fu) * 255u / 31u;
                    rgba[i] = (a << 24) | (b << 16) | (g << 8) | r;
                }
            } else if (bpp == 16) { /* RGB565 */
                for (uint32_t i = 0; i < npix; i++) {
                    uint16_t v = mem_r16(c, pva + i * 2u);
                    uint32_t r = ((v >> 11) & 0x1Fu) * 255u / 31u;
                    uint32_t g = ((v >> 5)  & 0x3Fu) * 255u / 63u;
                    uint32_t b = (v & 0x1Fu) * 255u / 31u;
                    rgba[i] = 0xFF000000u | (b << 16) | (g << 8) | r;
                }
            } else { /* ARGB8888 */
                for (uint32_t i = 0; i < npix; i++) {
                    uint32_t v = mem_r32(c, pva + i * 4u);
                    uint32_t a = (v >> 24) & 0xFFu;
                    uint32_t r = (v >> 16) & 0xFFu;
                    uint32_t g = (v >> 8)  & 0xFFu;
                    uint32_t b = v & 0xFFu;
                    rgba[i] = (a << 24) | (b << 16) | (g << 8) | r;
                }
            }
            uint32_t up_w = w, up_h = h;
            const uint32_t *up_rgba = rgba;
            tex_replace_process(w, h, rgba, &up_w, &up_h, &up_rgba);
            bool pot = ((up_w & (up_w - 1u)) == 0) && ((up_h & (up_h - 1u)) == 0);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)up_w, (GLsizei)up_h, 0,
                         GL_RGBA, GL_UNSIGNED_BYTE, up_rgba);
            if (pot && (up_w > 1u || up_h > 1u)) {
                /* Generate full box-filtered mipmap pyramid for crisp trilinear filtering */
                uint32_t mw = up_w, mh = up_h;
                GLint level = 0;
                size_t half_pixels = (size_t)(up_w > 1u ? up_w / 2u : 1u) * (size_t)(up_h > 1u ? up_h / 2u : 1u);
                uint32_t *buf_a = (uint32_t *)malloc(half_pixels * 4u);
                uint32_t *buf_b = (uint32_t *)malloc(half_pixels * 4u);
                if (buf_a && buf_b) {
                    const uint32_t *cur = up_rgba;
                    uint32_t *dst = buf_a;
                    while (mw > 1u || mh > 1u) {
                        uint32_t nw = mw > 1u ? mw / 2u : 1u;
                        uint32_t nh = mh > 1u ? mh / 2u : 1u;
                        for (uint32_t y = 0; y < nh; y++) {
                            uint32_t sy0 = (y * 2u < mh) ? y * 2u : mh - 1u;
                            uint32_t sy1 = (sy0 + 1u < mh) ? sy0 + 1u : sy0;
                            for (uint32_t x = 0; x < nw; x++) {
                                uint32_t sx0 = (x * 2u < mw) ? x * 2u : mw - 1u;
                                uint32_t sx1 = (sx0 + 1u < mw) ? sx0 + 1u : sx0;
                                uint32_t p00 = cur[sy0 * mw + sx0];
                                uint32_t p10 = cur[sy0 * mw + sx1];
                                uint32_t p01 = cur[sy1 * mw + sx0];
                                uint32_t p11 = cur[sy1 * mw + sx1];
                                uint32_t r = ((p00 & 0xFFu) + (p10 & 0xFFu) + (p01 & 0xFFu) + (p11 & 0xFFu) + 2u) >> 2;
                                uint32_t g = (((p00 >> 8) & 0xFFu) + ((p10 >> 8) & 0xFFu) + ((p01 >> 8) & 0xFFu) + ((p11 >> 8) & 0xFFu) + 2u) >> 2;
                                uint32_t b = (((p00 >> 16) & 0xFFu) + ((p10 >> 16) & 0xFFu) + ((p01 >> 16) & 0xFFu) + ((p11 >> 16) & 0xFFu) + 2u) >> 2;
                                uint32_t a = (((p00 >> 24) & 0xFFu) + ((p10 >> 24) & 0xFFu) + ((p01 >> 24) & 0xFFu) + ((p11 >> 24) & 0xFFu) + 2u) >> 2;
                                dst[y * nw + x] = (a << 24) | (b << 16) | (g << 8) | r;
                            }
                        }
                        level++;
                        glTexImage2D(GL_TEXTURE_2D, level, GL_RGBA, (GLsizei)nw, (GLsizei)nh, 0,
                                     GL_RGBA, GL_UNSIGNED_BYTE, dst);
                        cur = dst;
                        dst = (dst == buf_a) ? buf_b : buf_a;
                        mw = nw;
                        mh = nh;
                    }
                }
                free(buf_a);
                free(buf_b);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
            } else {
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            }
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
            {
                static float s_gl_aniso = -1.0f;
                if (s_gl_aniso < 0.0f) {
                    GLfloat mx = 1.0f;
                    glGetFloatv(0x84FFu /* GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT */, &mx);
                    if (glGetError() != GL_NO_ERROR || mx < 1.0f) mx = 1.0f;
                    s_gl_aniso = (mx > 16.0f) ? 16.0f : mx;
                }
                if (s_gl_aniso > 1.0f) {
                    glTexParameterf(GL_TEXTURE_2D, 0x84FEu /* GL_TEXTURE_MAX_ANISOTROPY_EXT */, s_gl_aniso);
                }
            }
        }
        mem_w32(c, surf_va + 20, 0);
    }
    return tid;
}

static void d3d_draw_primitives(CpuState *c, uint32_t ptype, uint32_t fvf,
                                uint32_t verts_va, uint32_t vcnt,
                                uint32_t idx_va, uint32_t icnt) {
    if (!ensure_gl_context() || !verts_va || vcnt == 0) return;
    uint64_t d3d_t0 = SDL_GetPerformanceCounter();
    bool first_draw = !g_d3d_drew;
    g_d3d_drew = true;
    g_d3d_active = true;
    g_stat_draw_calls++;
    {
        uint32_t n = (idx_va && icnt) ? icnt : vcnt;
        g_stat_vertices += n;
        if (ptype == 4u) g_stat_triangles += n / 3u;
        else if ((ptype == 5u || ptype == 6u) && n >= 2u) g_stat_triangles += n - 2u;
    }

    if (vk_renderer_is_enabled()) {
        bool is_3d_draw = g_d3d_z_enable && g_d3d_z_write && (g_d3d_z_func != 8u);
        if ((first_draw || (is_3d_draw && !g_d3d_cam_captured)) &&
            c && c->mem && 0x00760b04u <= c->mem_size) {
            VkDk2Camera cam = {0};
            memcpy(cam.pos, c->mem + 0x00760ab8u, 3 * sizeof(float));
            memcpy(cam.rot, c->mem + 0x00760ac4u, 9 * sizeof(float));
            memcpy(&cam.proj_scale, c->mem + 0x00760ae8u, sizeof(float));
            memcpy(&cam.cx,         c->mem + 0x00760afcu, sizeof(float));
            memcpy(&cam.cy,         c->mem + 0x00760b00u, sizeof(float));
            bool finite_ok = isfinite(cam.proj_scale) && isfinite(cam.cx) && isfinite(cam.cy) &&
                             isfinite(cam.pos[0]) && isfinite(cam.pos[1]) && isfinite(cam.pos[2]);
            cam.valid = finite_ok && (cam.proj_scale > 10.0f && cam.proj_scale < 100000.0f &&
                                      cam.cx > 0.0f && cam.cy > 0.0f);
            vk_renderer_set_camera(&cam);
            if (is_3d_draw && cam.valid) {
                g_d3d_cam_captured = true;
            }
        }
        uint32_t tid = 0;
        if (g_d3d_cur_tex) {
            uint32_t surf_va = mem_r32(c, g_d3d_cur_tex + 4);
            tid = gl_bind_surface_texture(c, surf_va ? surf_va : g_d3d_cur_tex);
        }
        bool tex_c = (g_d3d_color_op != 1u) &&
                     !((g_d3d_color_op == 2u && (g_d3d_color_arg1 & 0xFu) != 2u) ||
                       (g_d3d_color_op == 3u && (g_d3d_color_arg2 & 0xFu) != 2u));
        bool tex_a = (g_d3d_alpha_op != 1u) &&
                     !((g_d3d_alpha_op == 2u && (g_d3d_alpha_arg1 & 0xFu) != 2u) ||
                       (g_d3d_alpha_op == 3u && (g_d3d_alpha_arg2 & 0xFu) != 2u));
        bool use_tex = (tid && (tex_c || tex_a));

        bool has_rhw  = (fvf & 0x004u) != 0;
        uint32_t pos_sz = has_rhw ? 16u : 12u;
        bool has_diff = (fvf & 0x040u) != 0;
        bool has_spec = (fvf & 0x080u) != 0;
        uint32_t ntex = (fvf & 0xF00u) >> 8;
        uint32_t stride = pos_sz + (has_diff ? 4u : 0u) + (has_spec ? 4u : 0u) + ntex * 8u;
        uint32_t diff_off = pos_sz;
        uint32_t spec_off = pos_sz + (has_diff ? 4u : 0u);
        uint32_t tex_off  = pos_sz + (has_diff ? 4u : 0u) + (has_spec ? 4u : 0u);

        uint32_t fog_r = (g_d3d_fog_color >> 16) & 0xFFu;
        uint32_t fog_g = (g_d3d_fog_color >> 8)  & 0xFFu;
        uint32_t fog_b = g_d3d_fog_color & 0xFFu;

        uint32_t count = idx_va ? icnt : vcnt;
        static VkDk2Vertex *s_vk_vbuf = NULL;
        static uint32_t     s_vk_vcap = 0;
        if (count > s_vk_vcap) {
            s_vk_vcap = count < 4096u ? 4096u : count * 2u;
            s_vk_vbuf = (VkDk2Vertex *)realloc(s_vk_vbuf, (size_t)s_vk_vcap * sizeof(VkDk2Vertex));
        }
        uint32_t out_n = 0;
        const bool do_spec_fog = (g_d3d_fog_enable && has_spec);
        const bool do_uv       = (ntex > 0 && tid != 0);
        const uint32_t tfr = (g_d3d_tfactor >> 16) & 0xFFu;
        const uint32_t tfg = (g_d3d_tfactor >> 8)  & 0xFFu;
        const uint32_t tfb =  g_d3d_tfactor        & 0xFFu;
        const uint32_t tfa = (g_d3d_tfactor >> 24) & 0xFFu;
        const uint32_t ca1 = g_d3d_color_arg1 & 0xFu, ca2 = g_d3d_color_arg2 & 0xFu;
        const uint32_t aa1 = g_d3d_alpha_arg1 & 0xFu, aa2 = g_d3d_alpha_arg2 & 0xFu;
        const int tf_col_mode = (!use_tex)
            ? (((g_d3d_color_op == 2u && ca1 == 3u) || (g_d3d_color_op == 3u && ca2 == 3u)) ? 1
               : ((g_d3d_color_op == 4u && (ca1 == 3u || ca2 == 3u)) ? 2 : 0))
            : 0;
        const int tf_alp_mode = (!use_tex)
            ? (((g_d3d_alpha_op == 2u && aa1 == 3u) || (g_d3d_alpha_op == 3u && aa2 == 3u)) ? 1
               : ((g_d3d_alpha_op == 4u && (aa1 == 3u || aa2 == 3u)) ? 2 : 0))
            : 0;
        const bool vbuf_safe = ((uint64_t)verts_va + (uint64_t)vcnt * stride <= c->mem_size);
        const bool ibuf_safe = (!idx_va) || ((uint64_t)idx_va + (uint64_t)count * 2u <= c->mem_size);
        const uint8_t  * __restrict__ vbase = c->mem + verts_va;
        const uint16_t * __restrict__ ibase = (idx_va && ibuf_safe) ? (const uint16_t *)(c->mem + idx_va) : NULL;
        const float inv255 = 1.0f / 255.0f;

        if (vbuf_safe && ibuf_safe) {
            for (uint32_t i = 0; i < count; i++) {
                uint32_t vi = ibase ? (uint32_t)ibase[i] : i;
                if (__builtin_expect(vi >= vcnt, 0)) continue;
                const uint8_t *vp = vbase + (size_t)vi * stride;
                float sx, sy, sz, rhw = 1.0f;
                memcpy(&sx, vp + 0, 4);
                memcpy(&sy, vp + 4, 4);
                memcpy(&sz, vp + 8, 4);
                if (sz < 0.0f) sz = 0.0f; else if (sz > 1.0f) sz = 1.0f;
                if (has_rhw) memcpy(&rhw, vp + 12, 4);
                uint32_t cr = 255u, cg = 255u, cb = 255u, ca = 255u;
                if (has_diff) {
                    uint32_t col;
                    memcpy(&col, vp + diff_off, 4);
                    cr = (col >> 16) & 0xFFu;
                    cg = (col >> 8)  & 0xFFu;
                    cb =  col        & 0xFFu;
                    ca = (col >> 24) & 0xFFu;
                }
                if (do_spec_fog) {
                    uint32_t spec;
                    memcpy(&spec, vp + spec_off, 4);
                    uint32_t fa = (spec >> 24) & 0xFFu;
                    uint32_t inv = 255u - fa;
                    cr = (cr * fa + fog_r * inv) / 255u;
                    cg = (cg * fa + fog_g * inv) / 255u;
                    cb = (cb * fa + fog_b * inv) / 255u;
                }
                if (tf_col_mode == 1) {
                    cr = tfr; cg = tfg; cb = tfb;
                } else if (tf_col_mode == 2) {
                    cr = (cr * tfr) / 255u; cg = (cg * tfg) / 255u; cb = (cb * tfb) / 255u;
                }
                if (tf_alp_mode == 1) {
                    ca = tfa;
                } else if (tf_alp_mode == 2) {
                    ca = (ca * tfa) / 255u;
                }
                float u = 0.0f, v = 0.0f;
                if (do_uv) {
                    memcpy(&u, vp + tex_off + 0, 4);
                    memcpy(&v, vp + tex_off + 4, 4);
                }
                VkDk2Vertex *ov = &s_vk_vbuf[out_n++];
                ov->x = sx; ov->y = sy; ov->z = sz; ov->rhw = rhw;
                ov->r = (float)cr * inv255;
                ov->g = (float)cg * inv255;
                ov->b = (float)cb * inv255;
                ov->a = (float)ca * inv255;
                ov->u = u; ov->v = v;
            }
        }

        VkDk2DrawState st;
        st.fb_w        = g_fb_width;
        st.fb_h        = g_fb_height;
        st.ptype       = ptype;
        st.z_enable    = g_d3d_z_enable;
        st.z_write     = g_d3d_z_write;
        st.z_func      = g_d3d_z_func;
        st.alpha_blend = g_d3d_alpha_blend;
        st.src_blend   = g_d3d_src_blend;
        st.dst_blend   = g_d3d_dst_blend;
        st.alpha_test  = g_d3d_alpha_test;
        st.alpha_func  = g_d3d_alpha_func;
        st.alpha_ref   = g_d3d_alpha_ref;
        st.use_tex     = use_tex;
        st.tex_id      = tid;
        st.addr_u      = g_d3d_addr_u;
        st.addr_v      = g_d3d_addr_v;
        st.color_op    = g_d3d_color_op;
        st.color_arg1  = g_d3d_color_arg1;
        st.color_arg2  = g_d3d_color_arg2;
        st.alpha_op    = g_d3d_alpha_op;
        st.alpha_arg1  = g_d3d_alpha_arg1;
        st.alpha_arg2  = g_d3d_alpha_arg2;
        st.tfactor     = g_d3d_tfactor;
        st.fog_enable  = (g_d3d_fog_enable && !has_spec && g_d3d_fog_end > g_d3d_fog_start);
        st.fog_color   = g_d3d_fog_color;
        st.fog_start   = g_d3d_fog_start;
        st.fog_end     = g_d3d_fog_end;
        vk_renderer_draw_primitives(&st, s_vk_vbuf, out_n);
        g_stat_d3d_ticks += (SDL_GetPerformanceCounter() - d3d_t0);
        return;
    }

    if (first_draw) {
        SDL_Window *win = (SDL_Window *)win32_ensure_sdl_window(NULL, 0, 0);
        int win_w = (int)g_fb_width, win_h = (int)g_fb_height;
        if (win) SDL_GetWindowSize(win, &win_w, &win_h);
        int vp_x, vp_y, vp_w, vp_h;
        win32_compute_aspect_viewport(win_w, win_h, g_fb_width, g_fb_height, &vp_x, &vp_y, &vp_w, &vp_h);
        glViewport(vp_x, vp_y, vp_w, vp_h);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glOrtho(0.0, (double)g_fb_width, (double)g_fb_height, 0.0, 0.0, 1.0);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        glHint(GL_PERSPECTIVE_CORRECTION_HINT, GL_NICEST);
        glDisable(GL_CULL_FACE);
    }

    if (g_d3d_z_enable) {
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(d3d_cmp_to_gl(g_d3d_z_func));
    } else {
        glDisable(GL_DEPTH_TEST);
    }
    glDepthMask(g_d3d_z_write ? GL_TRUE : GL_FALSE);
    if (g_d3d_alpha_test) {
        glEnable(GL_ALPHA_TEST);
        glAlphaFunc(d3d_cmp_to_gl(g_d3d_alpha_func), (GLclampf)(g_d3d_alpha_ref & 0xFFu) / 255.0f);
    } else {
        glDisable(GL_ALPHA_TEST);
    }
    if (g_d3d_alpha_blend) {
        glEnable(GL_BLEND);
        glBlendFunc(d3d_blend_to_gl(g_d3d_src_blend), d3d_blend_to_gl(g_d3d_dst_blend));
    } else {
        glDisable(GL_BLEND);
    }

    GLuint tid = 0;
    if (g_d3d_cur_tex) {
        uint32_t surf_va = mem_r32(c, g_d3d_cur_tex + 4);
        tid = gl_bind_surface_texture(c, surf_va ? surf_va : g_d3d_cur_tex);
    }
    bool tex_c = (g_d3d_color_op != 1u) &&
                 !((g_d3d_color_op == 2u && (g_d3d_color_arg1 & 0xFu) != 2u) ||
                   (g_d3d_color_op == 3u && (g_d3d_color_arg2 & 0xFu) != 2u));
    bool tex_a = (g_d3d_alpha_op != 1u) &&
                 !((g_d3d_alpha_op == 2u && (g_d3d_alpha_arg1 & 0xFu) != 2u) ||
                   (g_d3d_alpha_op == 3u && (g_d3d_alpha_arg2 & 0xFu) != 2u));
    bool use_gl_tex = (tid && (tex_c || tex_a));
    if (use_gl_tex) {
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, tid);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, d3d_wrap_to_gl(g_d3d_addr_u));
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, d3d_wrap_to_gl(g_d3d_addr_v));
        GLfloat tfc[4] = {
            ((g_d3d_tfactor >> 16) & 0xFFu) / 255.0f,
            ((g_d3d_tfactor >> 8)  & 0xFFu) / 255.0f,
            (g_d3d_tfactor & 0xFFu) / 255.0f,
            ((g_d3d_tfactor >> 24) & 0xFFu) / 255.0f
        };
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
        glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, tfc);
        /* RGB combine */
        if (g_d3d_color_op == 2u) {
            glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_REPLACE);
            glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, d3d_ta_to_gl(g_d3d_color_arg1));
        } else if (g_d3d_color_op == 3u) {
            glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_REPLACE);
            glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, d3d_ta_to_gl(g_d3d_color_arg2));
        } else if (g_d3d_color_op == 7u) {
            glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_ADD);
            glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, d3d_ta_to_gl(g_d3d_color_arg1));
            glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, d3d_ta_to_gl(g_d3d_color_arg2));
        } else {
            glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE);
            glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_RGB, d3d_ta_to_gl(g_d3d_color_arg1));
            glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_RGB, d3d_ta_to_gl(g_d3d_color_arg2));
        }
        /* Alpha combine */
        if (g_d3d_alpha_op == 1u) {
            glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
            glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, GL_PRIMARY_COLOR);
        } else if (g_d3d_alpha_op == 2u) {
            glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
            glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, d3d_ta_to_gl(g_d3d_alpha_arg1));
        } else if (g_d3d_alpha_op == 3u) {
            glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
            glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, d3d_ta_to_gl(g_d3d_alpha_arg2));
        } else {
            glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_MODULATE);
            glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE0_ALPHA, d3d_ta_to_gl(g_d3d_alpha_arg1));
            glTexEnvi(GL_TEXTURE_ENV, GL_SOURCE1_ALPHA, d3d_ta_to_gl(g_d3d_alpha_arg2));
        }
    } else {
        glDisable(GL_TEXTURE_2D);
    }

    bool has_rhw  = (fvf & 0x004u) != 0;
    uint32_t pos_sz = has_rhw ? 16u : 12u;
    bool has_diff = (fvf & 0x040u) != 0;
    bool has_spec = (fvf & 0x080u) != 0;
    uint32_t ntex = (fvf & 0xF00u) >> 8;
    uint32_t stride = pos_sz + (has_diff ? 4u : 0u) + (has_spec ? 4u : 0u) + ntex * 8u;
    uint32_t diff_off = pos_sz;
    uint32_t spec_off = pos_sz + (has_diff ? 4u : 0u);
    uint32_t tex_off  = pos_sz + (has_diff ? 4u : 0u) + (has_spec ? 4u : 0u);

    if (g_d3d_fog_enable && !has_spec && g_d3d_fog_end > g_d3d_fog_start) {
        GLfloat fc[4] = {
            (GLfloat)((g_d3d_fog_color >> 16) & 0xFFu) / 255.0f,
            (GLfloat)((g_d3d_fog_color >> 8)  & 0xFFu) / 255.0f,
            (GLfloat)(g_d3d_fog_color & 0xFFu) / 255.0f,
            1.0f
        };
        glEnable(GL_FOG);
        glFogi(GL_FOG_MODE, GL_LINEAR);
        glFogfv(GL_FOG_COLOR, fc);
        glFogf(GL_FOG_START, g_d3d_fog_start);
        glFogf(GL_FOG_END, g_d3d_fog_end);
    } else {
        glDisable(GL_FOG);
    }

    GLenum gl_mode = GL_TRIANGLES;
    if (ptype == 1) gl_mode = GL_POINTS;
    else if (ptype == 2) gl_mode = GL_LINES;
    else if (ptype == 3) gl_mode = GL_LINE_STRIP;
    else if (ptype == 5) gl_mode = GL_TRIANGLE_STRIP;
    else if (ptype == 6) gl_mode = GL_TRIANGLE_FAN;

    uint32_t fog_r = (g_d3d_fog_color >> 16) & 0xFFu;
    uint32_t fog_g = (g_d3d_fog_color >> 8)  & 0xFFu;
    uint32_t fog_b = g_d3d_fog_color & 0xFFu;

    uint32_t count = idx_va ? icnt : vcnt;
    glBegin(gl_mode);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t vi = idx_va ? mem_r16(c, idx_va + i * 2u) : i;
        if (vi >= vcnt) continue;
        uint32_t vva = verts_va + vi * stride;
        if ((uint64_t)vva + stride > c->mem_size) continue;
        float sx, sy, sz, rhw = 1.0f;
        memcpy(&sx, c->mem + vva + 0, 4);
        memcpy(&sy, c->mem + vva + 4, 4);
        memcpy(&sz, c->mem + vva + 8, 4);
        if (sz < 0.0f) sz = 0.0f; else if (sz > 1.0f) sz = 1.0f;
        if (has_rhw) memcpy(&rhw, c->mem + vva + 12, 4);
        uint32_t cr = 255, cg = 255, cb = 255, ca = 255;
        if (has_diff) {
            uint32_t col = mem_r32(c, vva + diff_off);
            cr = (col >> 16) & 0xFFu;
            cg = (col >> 8)  & 0xFFu;
            cb = col & 0xFFu;
            ca = (col >> 24) & 0xFFu;
        }
        if (g_d3d_fog_enable && has_spec) {
            uint32_t spec = mem_r32(c, vva + spec_off);
            uint32_t fa = (spec >> 24) & 0xFFu; /* 255 = no fog, 0 = full fog */
            uint32_t inv = 255u - fa;
            cr = (cr * fa + fog_r * inv) / 255u;
            cg = (cg * fa + fog_g * inv) / 255u;
            cb = (cb * fa + fog_b * inv) / 255u;
        }
        if (!use_gl_tex) {
            uint32_t tfr = (g_d3d_tfactor >> 16) & 0xFFu;
            uint32_t tfg = (g_d3d_tfactor >> 8)  & 0xFFu;
            uint32_t tfb = g_d3d_tfactor & 0xFFu;
            uint32_t tfa = (g_d3d_tfactor >> 24) & 0xFFu;
            uint32_t ca1 = g_d3d_color_arg1 & 0xFu, ca2 = g_d3d_color_arg2 & 0xFu;
            if ((g_d3d_color_op == 2u && ca1 == 3u) || (g_d3d_color_op == 3u && ca2 == 3u)) {
                cr = tfr; cg = tfg; cb = tfb;
            } else if (g_d3d_color_op == 4u && (ca1 == 3u || ca2 == 3u)) {
                cr = (cr * tfr) / 255u; cg = (cg * tfg) / 255u; cb = (cb * tfb) / 255u;
            }
            uint32_t aa1 = g_d3d_alpha_arg1 & 0xFu, aa2 = g_d3d_alpha_arg2 & 0xFu;
            if ((g_d3d_alpha_op == 2u && aa1 == 3u) || (g_d3d_alpha_op == 3u && aa2 == 3u)) {
                ca = tfa;
            } else if (g_d3d_alpha_op == 4u && (aa1 == 3u || aa2 == 3u)) {
                ca = (ca * tfa) / 255u;
            }
        }
        glColor4ub((GLubyte)cr, (GLubyte)cg, (GLubyte)cb, (GLubyte)ca);
        if (ntex > 0 && tid) {
            float u, v;
            memcpy(&u, c->mem + vva + tex_off + 0, 4);
            memcpy(&v, c->mem + vva + tex_off + 4, 4);
            if (has_rhw && rhw > 1e-6f && rhw < 1e6f) {
                glTexCoord4f(u * rhw, v * rhw, 0.0f, rhw);
            } else {
                glTexCoord2f(u, v);
            }
        }
        glVertex3f(sx, sy, -sz);
    }
    glEnd();
    glDisable(GL_FOG);
    glDisable(GL_ALPHA_TEST);
    g_stat_d3d_ticks += (SDL_GetPerformanceCounter() - d3d_t0);
}

static void present_guest_framebuffer(CpuState *c) {
    if (!g_fb_va || (uint64_t)g_fb_va + g_fb_width * g_fb_height * (g_fb_bpp / 8u) > c->mem_size) {
        return;
    }
    if (g_d3d_active && !g_d3d_drew) {
        /* Avoid flashing a black 2D frame between 3D renders on cursor/HUD updates */
        win32_pump_sdl_events();
        win32_input_pump_listeners(c);
        win32_audio_pump(c);
        win32_net_pump(c);
        return;
    }
    g_frame_num++;
    uint32_t frame_num = g_frame_num;
    if (frame_num == 1 || frame_num == 3 || frame_num == 121 || frame_num == 130 || (frame_num % 60) == 0) {
        printf("[win32-dx] Present frame #%u (%ux%u@%ubpp, d3d=%d)\n",
               frame_num, g_fb_width, g_fb_height, g_fb_bpp, g_d3d_drew ? 1 : 0);
    }
    if (!ensure_gl_context()) return;
    SDL_Window *win = (SDL_Window *)win32_ensure_sdl_window(NULL, 0, 0);
    int win_w = (int)g_fb_width, win_h = (int)g_fb_height;
    if (win) SDL_GetWindowSize(win, &win_w, &win_h);

    static uint64_t s_perf_freq = 0;
    if (s_perf_freq == 0) s_perf_freq = SDL_GetPerformanceFrequency();
    uint64_t t_present_enter = SDL_GetPerformanceCounter();

    /* Upload 2D DirectDraw framebuffer (with black=transparent if compositing HUD over 3D) */
    uint64_t t_conv0 = t_present_enter;
    uint64_t t_conv1 = t_present_enter;
    uint64_t t_up0   = t_present_enter;
    uint64_t t_up1   = t_present_enter;
    uint32_t npix = g_fb_width * g_fb_height;
    uint32_t *rgba = ensure_rgba_scratch(npix);
    g_hud_band_count = 0;
    if (rgba) {
        ensure_rgb565_lut();
        bool overlay = g_d3d_drew;
        const uint8_t *fb_base = c->mem + g_fb_va;
        uint32_t w = g_fb_width;
        uint32_t h = g_fb_height;

        if (!overlay) {
            if (g_fb_bpp == 16) {
                const uint16_t *src = (const uint16_t *)fb_base;
                for (uint32_t i = 0; i < npix; i++) {
                    rgba[i] = g_rgb565_lut[src[i]];
                }
            } else {
                const uint32_t *src = (const uint32_t *)fb_base;
                for (uint32_t i = 0; i < npix; i++) {
                    uint32_t v = src[i];
                    rgba[i] = 0xFF000000u | ((v & 0xFFu) << 16) | (v & 0xFF00u) | ((v >> 16) & 0xFFu);
                }
            }
            g_hud_bands[0].y0 = 0;
            g_hud_bands[0].y1 = h;
            g_hud_band_count = 1;
        } else {
            /* Fast 64-bit scan to skip empty black rows and build compact dirty row bands */
            const uint32_t row_bytes = w * (g_fb_bpp / 8u);
            const uint32_t qwords_per_row = row_bytes / 8u;
            bool in_band = false;
            uint32_t cur_y0 = 0;
            for (uint32_t y = 0; y < h; y++) {
                const uint64_t *qrow = (const uint64_t *)(fb_base + (size_t)y * row_bytes);
                bool non_zero = false;
                for (uint32_t q = 0; q < qwords_per_row; q++) {
                    if (qrow[q] != 0) { non_zero = true; break; }
                }
                if (!non_zero && (row_bytes & 7u)) {
                    const uint8_t *tail = fb_base + (size_t)y * row_bytes + (size_t)qwords_per_row * 8u;
                    for (uint32_t b = 0; b < (row_bytes & 7u); b++) {
                        if (tail[b] != 0) { non_zero = true; break; }
                    }
                }
                if (non_zero) {
                    uint32_t *dst = rgba + (size_t)y * w;
                    if (g_fb_bpp == 16) {
                        const uint16_t *src = (const uint16_t *)(fb_base + (size_t)y * row_bytes);
                        for (uint32_t x = 0; x < w; x++) {
                            uint16_t v = src[x];
                            dst[x] = v ? g_rgb565_lut[v] : 0u;
                        }
                    } else {
                        const uint32_t *src = (const uint32_t *)(fb_base + (size_t)y * row_bytes);
                        for (uint32_t x = 0; x < w; x++) {
                            uint32_t v = src[x];
                            dst[x] = (v & 0x00FFFFFFu)
                                ? (0xFF000000u | ((v & 0xFFu) << 16) | (v & 0xFF00u) | ((v >> 16) & 0xFFu))
                                : 0u;
                        }
                    }
                    if (!in_band) {
                        in_band = true;
                        cur_y0 = y;
                    }
                } else if (in_band) {
                    /* Merge bands separated by <= 4 empty rows to avoid tiny texture sub-uploads */
                    if (g_hud_band_count > 0 && cur_y0 <= g_hud_bands[g_hud_band_count - 1].y1 + 4u) {
                        for (uint32_t fy = g_hud_bands[g_hud_band_count - 1].y1; fy < cur_y0; fy++) {
                            memset(rgba + (size_t)fy * w, 0, (size_t)w * 4u);
                        }
                        g_hud_bands[g_hud_band_count - 1].y1 = y;
                    } else if (g_hud_band_count < 64u) {
                        g_hud_bands[g_hud_band_count].y0 = cur_y0;
                        g_hud_bands[g_hud_band_count].y1 = y;
                        g_hud_band_count++;
                    } else {
                        for (uint32_t fy = g_hud_bands[63].y1; fy < cur_y0; fy++) {
                            memset(rgba + (size_t)fy * w, 0, (size_t)w * 4u);
                        }
                        g_hud_bands[63].y1 = y;
                    }
                    in_band = false;
                }
            }
            if (in_band) {
                if (g_hud_band_count > 0 && cur_y0 <= g_hud_bands[g_hud_band_count - 1].y1 + 4u) {
                    for (uint32_t fy = g_hud_bands[g_hud_band_count - 1].y1; fy < cur_y0; fy++) {
                        memset(rgba + (size_t)fy * w, 0, (size_t)w * 4u);
                    }
                    g_hud_bands[g_hud_band_count - 1].y1 = h;
                } else if (g_hud_band_count < 64u) {
                    g_hud_bands[g_hud_band_count].y0 = cur_y0;
                    g_hud_bands[g_hud_band_count].y1 = h;
                    g_hud_band_count++;
                } else {
                    for (uint32_t fy = g_hud_bands[63].y1; fy < cur_y0; fy++) {
                        memset(rgba + (size_t)fy * w, 0, (size_t)w * 4u);
                    }
                    g_hud_bands[63].y1 = h;
                }
            }
        }
        t_conv1 = SDL_GetPerformanceCounter();
        t_up0 = t_conv1;

        if (vk_renderer_is_enabled()) {
            VkHudBand vbands[64];
            for (uint32_t b = 0; b < g_hud_band_count; b++) {
                vbands[b].y0 = g_hud_bands[b].y0;
                vbands[b].y1 = g_hud_bands[b].y1;
            }
            vk_renderer_composite_hud(w, h, rgba, vbands, g_hud_band_count, overlay);
        } else if (g_hud_band_count > 0) {
            int vp_x, vp_y, vp_w, vp_h;
            win32_compute_aspect_viewport(win_w, win_h, w, h, &vp_x, &vp_y, &vp_w, &vp_h);
            if (!overlay) {
                glViewport(0, 0, win_w, win_h);
                glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT);
            }
            glViewport(vp_x, vp_y, vp_w, vp_h);
            glMatrixMode(GL_PROJECTION);
            glLoadIdentity();
            glOrtho(0.0, 1.0, 1.0, 0.0, -1.0, 1.0);
            glMatrixMode(GL_MODELVIEW);
            glLoadIdentity();
            glDisable(GL_DEPTH_TEST);
            glDepthMask(GL_FALSE);
            glEnable(GL_TEXTURE_2D);
            glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
            glBindTexture(GL_TEXTURE_2D, g_fb_gl_tex);
            if (g_fb_tex_w != w || g_fb_tex_h != h) {
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h,
                             0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
                g_fb_tex_w = w;
                g_fb_tex_h = h;
            }
            if (overlay) {
                glEnable(GL_BLEND);
                glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            } else {
                glDisable(GL_BLEND);
            }
            glColor4ub(255, 255, 255, 255);
            float inv_h = 1.0f / (float)h;
            for (uint32_t b = 0; b < g_hud_band_count; b++) {
                uint32_t y0 = g_hud_bands[b].y0;
                uint32_t y1 = g_hud_bands[b].y1;
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, (GLint)y0, (GLsizei)w, (GLsizei)(y1 - y0),
                                GL_RGBA, GL_UNSIGNED_BYTE, rgba + (size_t)y0 * w);
                float fy0 = (float)y0 * inv_h;
                float fy1 = (float)y1 * inv_h;
                glBegin(GL_QUADS);
                glTexCoord2f(0.0f, fy0); glVertex2f(0.0f, fy0);
                glTexCoord2f(1.0f, fy0); glVertex2f(1.0f, fy0);
                glTexCoord2f(1.0f, fy1); glVertex2f(1.0f, fy1);
                glTexCoord2f(0.0f, fy1); glVertex2f(0.0f, fy1);
                glEnd();
            }
        }
        t_up1 = SDL_GetPerformanceCounter();
    }
    static int s_esc_frame = -2;
    if (s_esc_frame == -2) {
        const char *ef = getenv("DK2_AUTO_ESC_FRAME");
        s_esc_frame = (ef && ef[0]) ? atoi(ef) : -1;
    }
    if (s_esc_frame > 0) {
        extern void win32_input_inject_key(uint8_t dik, uint8_t vk, bool down);
        if ((int)frame_num == s_esc_frame) win32_input_inject_key(0x01u, 0x1Bu, true);
        if ((int)frame_num == s_esc_frame + 2) win32_input_inject_key(0x01u, 0x1Bu, false);
    }
    /* High-res frame timing and ImGui F10 menu / FPS HUD render */
    static uint64_t s_prev_frame_end = 0;
    static double   s_last_frame_ms = 16.6667;
    uint64_t now_perf = SDL_GetPerformanceCounter();
    double to_ms = (s_perf_freq > 0) ? (1000.0 / (double)s_perf_freq) : 0.0;
    double work_ms = (s_prev_frame_end != 0) ? ((double)(now_perf - s_prev_frame_end) * to_ms) : 0.0;
    double d3d_ms  = (double)g_stat_d3d_ticks * to_ms;
    double conv_ms = (double)(t_conv1 - t_conv0) * to_ms;
    double up_ms   = (double)(t_up1 - t_up0) * to_ms;
    double pre_present_ms = (s_prev_frame_end != 0) ? ((double)(t_present_enter - s_prev_frame_end) * to_ms) : 0.0;
    double game_cpu_ms = pre_present_ms - d3d_ms - g_last_fb_clear_ms;
    if (game_cpu_ms < 0.0) game_cpu_ms = 0.0;

    static int s_prof_log = -1;
    if (s_prof_log < 0) {
        const char *pe = getenv("DK2_PROFILE");
        s_prof_log = (pe && pe[0] && atoi(pe) != 0) ? 1 : 0;
    }
    if (s_prof_log && (frame_num % 30) == 0) {
        printf("[prof] f=%u total=%.2fms work=%.2fms | game=%.2f d3d=%.2f(%u draws,%u tris,%u ups) conv=%.2f up=%.2f clr=%.2f swap=%.2f\n",
               frame_num, s_last_frame_ms, work_ms, game_cpu_ms, d3d_ms, g_stat_draw_calls,
               g_stat_triangles, g_stat_tex_uploads,
               conv_ms, up_ms, g_last_fb_clear_ms, g_last_swap_ms);
        if (vk_renderer_is_enabled()) {
            VkProfileStats vp;
            vk_renderer_get_profile_stats(&vp);
            if (vp.valid) {
                printf("[prof-vk] %ux%u %uxMSAA rt=%ux%u(tris=%u,lights=%u,pt=%d,spp=%d,bnc=%d) splits=%u syncUp=%u hudKB=%u\n"
                       "          GPU(ms): total=%.2f | pass1=%.2f hudCopy=%.2f | rtAS=%.2f rtTrace=%.2f rtTemp=%.2f rtDen0=%.2f rtDen1=%.2f | ssao=%.2f bloom=%.2f pass2=%.2f\n"
                       "          CPU-vk(ms): fenceWait=%.2f acquire=%.2f waterDet=%.2f rtPush=%.2f rtLights=%.2f\n",
                       vp.swap_w, vp.swap_h, vp.msaa, vp.rt_w, vp.rt_h,
                       vp.rt_tris, vp.rt_lights,
                       g_recomp_cfg.vk_rt_full_pt ? 1 : 0, g_recomp_cfg.vk_rt_spp, g_recomp_cfg.vk_rt_bounces,
                       vp.rp3d_splits, vp.tex_sync_uploads, vp.hud_upload_kb,
                       vp.gpu_total_ms, vp.gpu_pass1_ms, vp.gpu_hud_copy_ms,
                       vp.gpu_rt_as_ms, vp.gpu_rt_trace_ms, vp.gpu_rt_temporal_ms,
                       vp.gpu_rt_denoise0_ms, vp.gpu_rt_denoise1_ms,
                       vp.gpu_ssao_ms, vp.gpu_bloom_ms, vp.gpu_pass2_ms,
                       vp.cpu_fence_wait_ms, vp.cpu_acquire_ms, vp.cpu_water_det_ms,
                       vp.cpu_rt_push_ms, vp.cpu_rt_lights_ms);
            }
        }
        fflush(stdout);
    }
    static int s_exit_frame = -2;
    if (s_exit_frame == -2) {
        const char *xf = getenv("DK2_EXIT_FRAME");
        s_exit_frame = (xf && xf[0]) ? atoi(xf) : -1;
    }
    if (s_exit_frame > 0 && (int)frame_num >= s_exit_frame) {
        fflush(stdout);
        exit(0);
    }

    RecompFrameStats stats;
    stats.frame_num     = frame_num;
    stats.fb_w          = g_fb_width;
    stats.fb_h          = g_fb_height;
    stats.fb_bpp        = g_fb_bpp;
    stats.win_w         = win_w;
    stats.win_h         = win_h;
    stats.d3d_active    = g_d3d_active;
    stats.draw_calls    = g_stat_draw_calls;
    stats.triangles     = g_stat_triangles;
    stats.vertices      = g_stat_vertices;
    stats.tex_uploads   = g_stat_tex_uploads;
    stats.tex_binds     = g_stat_tex_binds;
    stats.frame_ms      = s_last_frame_ms;
    stats.work_ms       = work_ms;
    stats.game_cpu_ms   = game_cpu_ms;
    stats.d3d_draw_ms   = d3d_ms;
    stats.fb_convert_ms = conv_ms;
    stats.fb_upload_ms  = up_ms;
    stats.fb_clear_ms   = g_last_fb_clear_ms;
    stats.swap_ms       = g_last_swap_ms;

    if (!vk_renderer_is_enabled()) {
        recomp_overlay_render(&stats);
    }

    g_stat_draw_calls  = 0;
    g_stat_triangles   = 0;
    g_stat_vertices    = 0;
    g_stat_tex_uploads = 0;
    g_stat_tex_binds   = 0;
    g_stat_d3d_ticks   = 0;

    static int s_shot_frame = -1;
    if (s_shot_frame < 0) {
        const char *sf = getenv("DK2_SCREENSHOT_FRAME");
        s_shot_frame = (sf && sf[0]) ? atoi(sf) : 700;
    }
    const char *want_shot = NULL;
    if ((int)frame_num == s_shot_frame) {
        const char *shot = getenv("DK2_SCREENSHOT");
        if (shot && shot[0]) want_shot = shot;
    }

    int want_swap_interval = (g_recomp_cfg.fps_limit_enabled && g_recomp_cfg.fps_limit <= 60) ? 1 : 0;
    uint64_t t_swap0 = SDL_GetPerformanceCounter();
    if (vk_renderer_is_enabled()) {
        vk_renderer_end_and_present(want_swap_interval != 0,
                                    (VkOverlayRenderFn)recomp_overlay_render_vulkan, &stats,
                                    want_shot);
    } else {
        if (want_shot) {
            uint8_t *rgb = (uint8_t *)malloc((size_t)win_w * win_h * 3u);
            if (rgb) {
                glPixelStorei(GL_PACK_ALIGNMENT, 1);
                glReadPixels(0, 0, win_w, win_h, GL_RGB, GL_UNSIGNED_BYTE, rgb);
                FILE *fp = fopen(want_shot, "wb");
                if (fp) {
                    fprintf(fp, "P6\n%d %d\n255\n", win_w, win_h);
                    for (int y = win_h - 1; y >= 0; y--) {
                        fwrite(rgb + (size_t)y * win_w * 3u, 1, (size_t)win_w * 3u, fp);
                    }
                    fclose(fp);
                    printf("[win32-dx] Saved screenshot to %s (%dx%d)\n", want_shot, win_w, win_h);
                }
                free(rgb);
            }
        }
        static int s_cur_swap_interval = 1;
        if (want_swap_interval != s_cur_swap_interval) {
            SDL_GL_SetSwapInterval(want_swap_interval);
            s_cur_swap_interval = want_swap_interval;
        }
        if (win) SDL_GL_SwapWindow(win);
    }
    uint64_t after_swap = SDL_GetPerformanceCounter();
    g_last_swap_ms = (double)(after_swap - t_swap0) * to_ms;

    /* Configurable frame rate limiter */
    if (g_recomp_cfg.fps_limit_enabled && g_recomp_cfg.fps_limit > 0 && s_prev_frame_end != 0 && s_perf_freq > 0) {
        double target_ms = 1000.0 / (double)g_recomp_cfg.fps_limit;
        double elapsed_ms = (double)(after_swap - s_prev_frame_end) * to_ms;
        if (elapsed_ms < target_ms) {
            uint32_t sleep_ms = (uint32_t)(target_ms - elapsed_ms);
            if (sleep_ms > 0) SDL_Delay(sleep_ms);
            after_swap = SDL_GetPerformanceCounter();
        }
    }
    if (s_prev_frame_end != 0 && s_perf_freq > 0) {
        s_last_frame_ms = (double)(after_swap - s_prev_frame_end) * to_ms;
        recomp_set_frame_dt_ms(s_last_frame_ms);
    }
    s_prev_frame_end = after_swap;
    if (g_d3d_drew) {
        uint64_t t_clr0 = SDL_GetPerformanceCounter();
        if (!vk_renderer_is_enabled()) {
            glViewport(0, 0, win_w, win_h);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            glClear(GL_COLOR_BUFFER_BIT);
        }
        const uint32_t row_bytes = g_fb_width * (g_fb_bpp / 8u);
        for (uint32_t b = 0; b < g_hud_band_count; b++) {
            uint32_t y0 = g_hud_bands[b].y0;
            uint32_t y1 = g_hud_bands[b].y1;
            memset(c->mem + g_fb_va + (size_t)y0 * row_bytes, 0, (size_t)(y1 - y0) * row_bytes);
        }
        g_d3d_drew = false;
        g_d3d_cam_captured = false;
        g_last_fb_clear_ms = (double)(SDL_GetPerformanceCounter() - t_clr0) * to_ms;
    } else {
        g_last_fb_clear_ms = 0.0;
    }
    win32_pump_sdl_events();
    win32_input_pump_listeners(c);
    win32_audio_pump(c);
    win32_net_pump(c);
}

void win32_dx_present_movie_frame(uint32_t w, uint32_t h, const uint32_t *rgba) {
    if (w == 0 || h == 0 || !rgba) return;
    if (!ensure_gl_context()) return;

    SDL_Window *win = (SDL_Window *)win32_ensure_sdl_window("Dungeon Keeper II (dk2-recomp)",
                                                            (int)g_fb_width, (int)g_fb_height);
    int win_w = (int)g_fb_width, win_h = (int)g_fb_height;
    if (win) SDL_GetWindowSize(win, &win_w, &win_h);

    if (vk_renderer_is_enabled()) {
        VkHudBand band = { 0u, h };
        vk_renderer_composite_hud(w, h, rgba, &band, 1u, false);
        vk_renderer_end_and_present(false, NULL, NULL, NULL);
    } else {
        int vp_x, vp_y, vp_w, vp_h;
        win32_compute_aspect_viewport(win_w, win_h, w, h, &vp_x, &vp_y, &vp_w, &vp_h);
        glViewport(0, 0, win_w, win_h);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glViewport(vp_x, vp_y, vp_w, vp_h);
        glMatrixMode(GL_PROJECTION);
        glLoadIdentity();
        glOrtho(0.0, 1.0, 1.0, 0.0, -1.0, 1.0);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        glDisable(GL_DEPTH_TEST);
        glDepthMask(GL_FALSE);
        glDisable(GL_BLEND);
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glBindTexture(GL_TEXTURE_2D, g_fb_gl_tex);
        if (g_fb_tex_w != w || g_fb_tex_h != h) {
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h,
                         0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
            g_fb_tex_w = w;
            g_fb_tex_h = h;
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)w, (GLsizei)h,
                        GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        glColor4ub(255, 255, 255, 255);
        glBegin(GL_QUADS);
        glTexCoord2f(0.0f, 0.0f); glVertex2f(0.0f, 0.0f);
        glTexCoord2f(1.0f, 0.0f); glVertex2f(1.0f, 0.0f);
        glTexCoord2f(1.0f, 1.0f); glVertex2f(1.0f, 1.0f);
        glTexCoord2f(0.0f, 1.0f); glVertex2f(0.0f, 1.0f);
        glEnd();
        if (win) SDL_GL_SwapWindow(win);
    }
}

bool win32_dispatch_directx(CpuState *c, const char *dll, const char *name) {
    if (strcasecmp(dll, "DDRAW.dll") == 0) {
        if (strcmp(name, "DirectDrawEnumerateA") == 0) {
            uint32_t cb_va  = stdcall_arg(c, 0);
            uint32_t ctx_va = stdcall_arg(c, 1);
            printf("[win32-dx] DirectDrawEnumerateA(cb=0x%08x, ctx=0x%08x)\n", cb_va, ctx_va);
            if (cb_va) {
                const char *desc = "Primary Display Driver (dk2-recomp)";
                const char *drv  = "display";
                uint32_t desc_va = win32_guest_alloc(c, (uint32_t)strlen(desc) + 1, true);
                uint32_t drv_va  = win32_guest_alloc(c, (uint32_t)strlen(drv) + 1, true);
                memcpy(c->mem + desc_va, desc, strlen(desc) + 1);
                memcpy(c->mem + drv_va, drv, strlen(drv) + 1);
                /* stdcall callback: BOOL CALLBACK DDEnumCallback(GUID*, LPSTR desc, LPSTR name, LPVOID ctx) */
                cpu_push32(c, ctx_va);
                cpu_push32(c, drv_va);
                cpu_push32(c, desc_va);
                cpu_push32(c, 0); /* NULL = primary device GUID */
                cpu_push32(c, 0xDEAD0001u);
                recomp_call_indirect(c, cb_va);
            }
            stdcall_ret(c, 2, 0 /* DD_OK */);
            return true;
        }
        if (strcmp(name, "DirectDrawCreate") == 0) {
            uint32_t out_dd = stdcall_arg(c, 1);
            if (!g_ddraw1_obj_va) {
                g_ddraw1_obj_va = create_com_object(c, COM_DDRAW1_BASE, 32);
            }
            if (out_dd) mem_w32(c, out_dd, g_ddraw1_obj_va);
            printf("[win32-dx] DirectDrawCreate -> IDirectDraw1=0x%08x\n", g_ddraw1_obj_va);
            stdcall_ret(c, 3, 0 /* DD_OK */);
            return true;
        }
    }
    if (strcasecmp(dll, "DINPUT.dll") == 0 && strcmp(name, "DirectInputCreateA") == 0) {
        uint32_t out_di = stdcall_arg(c, 2);
        uint32_t obj = create_com_object(c, COM_DINPUT_BASE, 16);
        if (out_di) mem_w32(c, out_di, obj);
        printf("[win32-dx] DirectInputCreateA -> 0x%08x\n", obj);
        stdcall_ret(c, 4, 0);
        return true;
    }
    if (strcasecmp(dll, "DSOUND.dll") == 0 &&
        (strcmp(name, "DirectSoundCreate") == 0 || strcmp(name, "ord_1") == 0)) {
        uint32_t out_ds = stdcall_arg(c, 1);
        if (out_ds) mem_w32(c, out_ds, 0);
        printf("[win32-dx] DirectSoundCreate -> DSERR_NODRIVER\n");
        stdcall_ret(c, 3, 0x88780078u /* DSERR_NODRIVER */);
        return true;
    }
    fprintf(stderr, "[win32-dx] Stub %s!%s (ESP=0x%08x)\n", dll, name, c->esp);
    stdcall_ret(c, 0, 0);
    return true;
}

bool win32_dispatch_com(CpuState *c, uint32_t target_va) {
    /* IDirectDraw1 / IDirectDraw4 methods */
    if ((target_va >= COM_DDRAW_BASE && target_va < COM_DDRAW_BASE + 32) ||
        (target_va >= COM_DDRAW1_BASE && target_va < COM_DDRAW1_BASE + 32)) {
        bool is_dd1 = (target_va >= COM_DDRAW1_BASE);
        uint32_t slot = target_va - (is_dd1 ? COM_DDRAW1_BASE : COM_DDRAW_BASE);
        switch (slot) {
            case 0: { /* QueryInterface(this, riid, ppv) */
                uint32_t riid = stdcall_arg(c, 1);
                uint32_t ppv  = stdcall_arg(c, 2);
                uint32_t d1   = riid ? mem_r32(c, riid) : 0;
                uint32_t ret_obj = stdcall_arg(c, 0);
                /* IID_IDirect3D / IDirect3D2 / IDirect3D3 start with 0x3BBA0080 / 0x6AAE1EC1 / 0xBB223240 */
                if (d1 == 0x3BBA0080u || d1 == 0x6AAE1EC1u || d1 == 0xBB223240u) {
                    printf("[win32-dx] QueryInterface IID_IDirect3D* (d1=0x%08x)\n", d1);
                    if (!g_d3d_obj_va) g_d3d_obj_va = create_com_object(c, COM_D3D_BASE, 16);
                    ret_obj = g_d3d_obj_va;
                } else if (d1 == 0xB3A6F3E0u || d1 == 0x9C59509Au || d1 == 0x15E65EC0u) {
                    /* IID_IDirectDraw2 / IID_IDirectDraw4 / IID_IDirectDraw7 */
                    if (!g_ddraw_obj_va) g_ddraw_obj_va = create_com_object(c, COM_DDRAW_BASE, 32);
                    ret_obj = g_ddraw_obj_va;
                }
                if (ppv) mem_w32(c, ppv, ret_obj);
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 1: stdcall_ret(c, 1, 1); return true; /* AddRef */
            case 2: stdcall_ret(c, 1, 0); return true; /* Release */
            case 3: stdcall_ret(c, 1, 0); return true; /* Compact */
            case 6: { /* CreateSurface(this, lpDesc, lplpSurf, pUnk) */
                uint32_t desc_va  = stdcall_arg(c, 1);
                uint32_t out_surf = stdcall_arg(c, 2);
                uint32_t surf = create_com_object(c, COM_SURFACE_BASE, 40);
                if (!surf) {
                    if (out_surf) mem_w32(c, out_surf, 0);
                    stdcall_ret(c, 4, 0x8876017Cu /* DDERR_OUTOFVIDEOMEMORY */);
                    return true;
                }
                if (!g_fb_va) {
                    g_fb_va = win32_guest_alloc(c, 3840u * 2160u * 4u, true);
                }
                uint32_t dwFlags = desc_va ? mem_r32(c, desc_va + 4) : 0;
                uint32_t dwH     = (desc_va && (dwFlags & 2u)) ? mem_r32(c, desc_va + 8) : g_fb_height;
                uint32_t dwW     = (desc_va && (dwFlags & 4u)) ? mem_r32(c, desc_va + 12) : g_fb_width;
                uint32_t dwBpp   = (desc_va && (dwFlags & 0x1000u)) ? mem_r32(c, desc_va + 72 + 12) : g_fb_bpp;
                uint32_t dwAMask = (desc_va && (dwFlags & 0x1000u)) ? mem_r32(c, desc_va + 72 + 28) : 0;
                uint32_t dwCaps  = desc_va ? mem_r32(c, desc_va + 104) : 0;
                if (dwW == 0) dwW = g_fb_width;
                if (dwH == 0) dwH = g_fb_height;
                if (dwBpp != 8 && dwBpp != 16 && dwBpp != 24 && dwBpp != 32) dwBpp = g_fb_bpp;
                uint32_t fmt_id = (dwBpp == 32) ? 3u : (dwAMask == 0xF000u) ? 2u : (dwAMask == 0x8000u) ? 1u : 0u;
                bool is_screen = ((dwCaps & 0x00000200u /* PRIMARY */) != 0) ||
                                 ((dwCaps & 0x00000004u /* BACKBUFFER */) != 0) ||
                                 ((dwFlags & 6u) == 0);
                uint32_t pixels_va = g_fb_va;
                if (is_screen) {
                    if (!g_primary_surf) g_primary_surf = surf;
                    else if (!g_back_surf) g_back_surf = surf;
                    printf("[win32-dx] IDirectDraw::CreateSurface(PRIMARY %ux%u@%u) -> 0x%08x\n",
                           dwW, dwH, dwBpp, surf);
                } else {
                    uint32_t bytes = dwW * dwH * ((dwBpp + 7u) / 8u);
                    if (bytes == 0) bytes = 64;
                    pixels_va = win32_guest_alloc(c, bytes, true);
                    if (!pixels_va) {
                        win32_guest_free(c, surf);
                        if (out_surf) mem_w32(c, out_surf, 0);
                        stdcall_ret(c, 4, 0x8876017Cu /* DDERR_OUTOFVIDEOMEMORY */);
                        return true;
                    }
                }
                mem_w32(c, surf + 4, pixels_va);
                mem_w32(c, surf + 8, (dwW & 0xFFFFu) | ((dwH & 0xFFFFu) << 16));
                mem_w32(c, surf + 12, (dwBpp & 0xFFu) | (is_screen ? 0x100u : 0u) | (fmt_id << 12));
                mem_w32(c, surf + 16, 0);
                mem_w32(c, surf + 20, 1);
                mem_w32(c, surf + 32, 1); /* COM refcount */
                if (out_surf) mem_w32(c, out_surf, surf);
                stdcall_ret(c, 4, 0);
                return true;
            }
            case 8: { /* EnumDisplayModes(this, flags, desc, ctx, cb) */
                uint32_t ctx_va = stdcall_arg(c, 3);
                uint32_t cb_va  = stdcall_arg(c, 4);
                static const uint32_t modes[][3] = {
                    {640, 480, 16},   {640, 480, 32},
                    {800, 600, 16},   {800, 600, 32},
                    {1024, 768, 16},  {1024, 768, 32},
                    {1280, 720, 16},  {1280, 720, 32},
                    {1280, 800, 16},  {1280, 800, 32},
                    {1280, 1024, 16}, {1280, 1024, 32},
                    {1366, 768, 16},  {1366, 768, 32},
                    {1600, 900, 16},  {1600, 900, 32},
                    {1600, 1200, 16}, {1600, 1200, 32},
                    {1920, 1080, 16}, {1920, 1080, 32},
                    {1920, 1200, 16}, {1920, 1200, 32},
                    {2560, 1080, 16}, {2560, 1080, 32},
                    {2560, 1440, 16}, {2560, 1440, 32},
                    {2560, 1600, 16}, {2560, 1600, 32},
                    {3440, 1440, 16}, {3440, 1440, 32},
                    {3840, 1600, 16}, {3840, 1600, 32},
                    {3840, 2160, 16}, {3840, 2160, 32},
                };
                uint32_t desc_va = win32_guest_alloc(c, 124, true);
                for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]) && cb_va; i++) {
                    memset(c->mem + desc_va, 0, 124);
                    mem_w32(c, desc_va + 0, 124);
                    mem_w32(c, desc_va + 4, 0x0000100Eu);
                    mem_w32(c, desc_va + 8, modes[i][1]);
                    mem_w32(c, desc_va + 12, modes[i][0]);
                    mem_w32(c, desc_va + 16, modes[i][0] * (modes[i][2] / 8u));
                    fill_ddpixelformat(c, desc_va + 72, modes[i][2]);
                    cpu_push32(c, ctx_va);
                    cpu_push32(c, desc_va);
                    cpu_push32(c, 0xDEAD0002u);
                    recomp_call_indirect(c, cb_va);
                    if (c->eax == 0) break;
                }
                stdcall_ret(c, 5, 0);
                return true;
            }
            case 11: { /* GetCaps(this, lpDriverCaps, lpHELCaps) */
                uint32_t drv = stdcall_arg(c, 1);
                if (drv && (uint64_t)drv + 100 <= c->mem_size) {
                    mem_w32(c, drv + 4, 0x85407C01u); /* DDCAPS_3D | BLT | ... */
                    mem_w32(c, drv + 28, 64u * 1024u * 1024u); /* dwVidMemTotal */
                    mem_w32(c, drv + 32, 64u * 1024u * 1024u); /* dwVidMemFree */
                }
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 13: { /* GetDisplayMode(this, lpDesc) */
                uint32_t d = stdcall_arg(c, 1);
                if (d && (uint64_t)d + 108 <= c->mem_size) {
                    mem_w32(c, d + 8, g_fb_height);
                    mem_w32(c, d + 12, g_fb_width);
                    mem_w32(c, d + 16, g_fb_width * (g_fb_bpp / 8u));
                    fill_ddpixelformat(c, d + 72, g_fb_bpp);
                }
                stdcall_ret(c, 2, 0);
                return true;
            }
            case 19: /* RestoreDisplayMode(this) */
                stdcall_ret(c, 1, 0);
                return true;
            case 20: /* SetCooperativeLevel(this, hwnd, flags) */
                stdcall_ret(c, 3, 0);
                return true;
            case 21: { /* SetDisplayMode(this, w, h, bpp, [refresh, flags]) */
                g_fb_width  = stdcall_arg(c, 1);
                g_fb_height = stdcall_arg(c, 2);
                g_fb_bpp    = stdcall_arg(c, 3);
                g_d3d_active = false;
                g_d3d_drew   = false;
                g_d3d_cam_captured = false;
                if (g_fb_width == 0) g_fb_width = 1024;
                if (g_fb_height == 0) g_fb_height = 768;
                if (g_fb_bpp == 0) g_fb_bpp = 32;
                printf("[win32-dx] IDirectDraw%s::SetDisplayMode(%ux%u @ %ubpp)\n",
                       is_dd1 ? "1" : "4", g_fb_width, g_fb_height, g_fb_bpp);
                win32_input_set_fb_size(g_fb_width, g_fb_height);
                if (g_primary_surf) {
                    mem_w32(c, g_primary_surf + 8, (g_fb_width & 0xFFFFu) | ((g_fb_height & 0xFFFFu) << 16));
                    mem_w32(c, g_primary_surf + 12, (g_fb_bpp & 0xFFu) | 0x100u);
                }
                if (g_back_surf) {
                    mem_w32(c, g_back_surf + 8, (g_fb_width & 0xFFFFu) | ((g_fb_height & 0xFFFFu) << 16));
                    mem_w32(c, g_back_surf + 12, (g_fb_bpp & 0xFFu) | 0x100u);
                }
                win32_ensure_sdl_window("Dungeon Keeper II (dk2-recomp)",
                                        (int)g_fb_width, (int)g_fb_height);
                stdcall_ret(c, is_dd1 ? 4 : 6, 0);
                return true;
            }
            case 22: stdcall_ret(c, 3, 0); return true; /* WaitForVerticalBlank */
            case 23: { /* GetAvailableVidMem(this, caps, total, free) */
                uint32_t tot = stdcall_arg(c, 2);
                uint32_t fre = stdcall_arg(c, 3);
                if (tot) mem_w32(c, tot, 64u * 1024u * 1024u);
                if (fre) mem_w32(c, fre, 64u * 1024u * 1024u);
                stdcall_ret(c, 4, 0);
                return true;
            }
            case 27: { /* GetDeviceIdentifier(this, lpDDDI, dwFlags) */
                uint32_t d = stdcall_arg(c, 1);
                if (d && (uint64_t)d + 1068 <= c->mem_size) {
                    memset(c->mem + d, 0, 1068);
                    snprintf((char *)(c->mem + d), 512, "dk2-recomp.dll");
                    snprintf((char *)(c->mem + d + 512), 512, "%s",
                             vk_renderer_is_enabled() ? "dk2-recomp SDL2/Vulkan" : "dk2-recomp SDL2/OpenGL");
                    mem_w32(c, d + 1032, 0x10DEu); /* VendorId */
                    mem_w32(c, d + 1036, 0x0020u); /* DeviceId */
                }
                stdcall_ret(c, 3, 0);
                return true;
            }
            default:
                fprintf(stderr, "[win32-dx] IDirectDraw::slot[%u] stub\n", slot);
                stdcall_ret(c, 1, 0);
                return true;
        }
    }

    /* IDirectDrawSurface / IDirectDrawSurface4 methods */
    if (target_va >= COM_SURFACE_BASE && target_va < COM_SURFACE_BASE + 40) {
        uint32_t slot = target_va - COM_SURFACE_BASE;
        switch (slot) {
            case 0: { /* QueryInterface */
                uint32_t surf = stdcall_arg(c, 0);
                uint32_t riid = stdcall_arg(c, 1);
                uint32_t ppv  = stdcall_arg(c, 2);
                uint32_t d1   = riid ? mem_r32(c, riid) : 0;
                uint32_t ret  = surf;
                if (d1 == 0x93281502u || d1 == 0x2CDCD9E0u) {
                    /* IID_IDirect3DTexture2 / IID_IDirect3DTexture */
                    uint32_t tex = create_com_object(c, COM_D3DTEX_BASE, 12);
                    if (!tex) {
                        if (ppv) mem_w32(c, ppv, 0);
                        stdcall_ret(c, 3, 0x8007000Eu /* E_OUTOFMEMORY */);
                        return true;
                    }
                    mem_w32(c, tex + 4, surf);
                    mem_w32(c, tex + 8, 1u); /* COM refcount */
                    if (surf && surf < c->mem_size) {
                        mem_w32(c, surf + 32, mem_r32(c, surf + 32) + 1u);
                    }
                    ret = tex;
                } else if (surf && surf < c->mem_size) {
                    mem_w32(c, surf + 32, mem_r32(c, surf + 32) + 1u);
                }
                if (ppv) mem_w32(c, ppv, ret);
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 1: { /* AddRef */
                uint32_t surf = stdcall_arg(c, 0);
                uint32_t ref = 1u;
                if (surf && surf < c->mem_size) {
                    ref = mem_r32(c, surf + 32) + 1u;
                    mem_w32(c, surf + 32, ref);
                }
                stdcall_ret(c, 1, ref);
                return true;
            }
            case 2: { /* Release */
                uint32_t surf = stdcall_arg(c, 0);
                release_ddraw_surface(c, surf);
                stdcall_ret(c, 1, 0);
                return true;
            }
            case 3: stdcall_ret(c, 2, 0); return true; /* AddAttachedSurface */
            case 8: stdcall_ret(c, 3, 0); return true; /* DeleteAttachedSurface(this, dwFlags, lpDDSAttachedSurface) */
            case 5: { /* Blt(this, lpDestRect, lpDDSrc, lpSrcRect, dwFlags, lpDDBltFx) */
                uint32_t dst_surf = stdcall_arg(c, 0);
                uint32_t dst_rc   = stdcall_arg(c, 1);
                uint32_t src_surf = stdcall_arg(c, 2);
                uint32_t src_rc   = stdcall_arg(c, 3);
                uint32_t dwFlags  = stdcall_arg(c, 4);
                uint32_t fx_va    = stdcall_arg(c, 5);
                uint32_t dst_meta = dst_surf ? mem_r32(c, dst_surf + 12) : 0;
                if ((dwFlags & 0x02000000u /* DDBLT_DEPTHFILL */) && ensure_gl_context()) {
                    uint32_t fill_z = (fx_va && fx_va + 84 <= c->mem_size) ? mem_r32(c, fx_va + 80) : 0xFFFFu;
                    glDepthMask(GL_TRUE);
                    glClearDepth(fill_z == 0 ? 0.0 : 1.0);
                    glClear(GL_DEPTH_BUFFER_BIT);
                }
                if (dst_surf && src_surf) {
                    uint32_t dp = mem_r32(c, dst_surf + 4);
                    uint32_t sp = mem_r32(c, src_surf + 4);
                    uint32_t dw = mem_r32(c, dst_surf + 8) & 0xFFFFu;
                    uint32_t dh = (mem_r32(c, dst_surf + 8) >> 16) & 0xFFFFu;
                    uint32_t sw = mem_r32(c, src_surf + 8) & 0xFFFFu;
                    uint32_t sh = (mem_r32(c, src_surf + 8) >> 16) & 0xFFFFu;
                    uint32_t dbpp = dst_meta & 0xFFu;
                    uint32_t sbpp = mem_r32(c, src_surf + 12) & 0xFFu;
                    uint32_t bpp_bytes = (dbpp + 7u) / 8u;
                    uint32_t dx0 = 0, dy0 = 0, d_w = dw, d_h = dh;
                    uint32_t sx0 = 0, sy0 = 0, s_w = sw, s_h = sh;
                    if (dst_rc && (uint64_t)dst_rc + 16 <= c->mem_size) {
                        dx0 = mem_r32(c, dst_rc + 0); dy0 = mem_r32(c, dst_rc + 4);
                        uint32_t dx1 = mem_r32(c, dst_rc + 8), dy1 = mem_r32(c, dst_rc + 12);
                        if (dx1 > dx0) d_w = dx1 - dx0;
                        if (dy1 > dy0) d_h = dy1 - dy0;
                    }
                    if (src_rc && (uint64_t)src_rc + 16 <= c->mem_size) {
                        sx0 = mem_r32(c, src_rc + 0); sy0 = mem_r32(c, src_rc + 4);
                        uint32_t sx1 = mem_r32(c, src_rc + 8), sy1 = mem_r32(c, src_rc + 12);
                        if (sx1 > sx0) s_w = sx1 - sx0;
                        if (sy1 > sy0) s_h = sy1 - sy0;
                    }
                    if (dp && sp && dp != sp && bpp_bytes && dbpp == sbpp &&
                        dx0 + d_w <= dw && dy0 + d_h <= dh && sx0 + s_w <= sw && sy0 + s_h <= sh && d_w && d_h && s_w && s_h) {
                        bool keysrc = (dwFlags & 0x00008000u /* DDBLT_KEYSRC */) != 0;
                        uint32_t src_meta = mem_r32(c, src_surf + 12);
                        uint32_t ck_lo = (src_meta & 0x200u) ? mem_r32(c, src_surf + 24) : 0u;
                        uint32_t ck_hi = (src_meta & 0x200u) ? mem_r32(c, src_surf + 28) : 0u;
                        if (d_w == s_w && d_h == s_h && !keysrc) {
                            for (uint32_t row = 0; row < d_h; row++) {
                                uint32_t doff = dp + ((dy0 + row) * dw + dx0) * bpp_bytes;
                                uint32_t soff = sp + ((sy0 + row) * sw + sx0) * bpp_bytes;
                                if ((uint64_t)doff + d_w * bpp_bytes <= c->mem_size &&
                                    (uint64_t)soff + s_w * bpp_bytes <= c->mem_size) {
                                    memcpy(c->mem + doff, c->mem + soff, d_w * bpp_bytes);
                                }
                            }
                        } else if (bpp_bytes == 2) {
                            for (uint32_t y = 0; y < d_h; y++) {
                                uint32_t sy = sy0 + (uint32_t)((uint64_t)y * s_h / d_h);
                                for (uint32_t x = 0; x < d_w; x++) {
                                    uint32_t sx = sx0 + (uint32_t)((uint64_t)x * s_w / d_w);
                                    uint16_t px = mem_r16(c, sp + (sy * sw + sx) * 2u);
                                    if (!keysrc || px < ck_lo || px > ck_hi) {
                                        mem_w16(c, dp + ((dy0 + y) * dw + dx0 + x) * 2u, px);
                                    }
                                }
                            }
                        } else if (bpp_bytes == 4) {
                            for (uint32_t y = 0; y < d_h; y++) {
                                uint32_t sy = sy0 + (uint32_t)((uint64_t)y * s_h / d_h);
                                for (uint32_t x = 0; x < d_w; x++) {
                                    uint32_t sx = sx0 + (uint32_t)((uint64_t)x * s_w / d_w);
                                    uint32_t px = mem_r32(c, sp + (sy * sw + sx) * 4u);
                                    uint32_t rgb = px & 0x00FFFFFFu;
                                    if (!keysrc || rgb < ck_lo || rgb > ck_hi) {
                                        mem_w32(c, dp + ((dy0 + y) * dw + dx0 + x) * 4u, px);
                                    }
                                }
                            }
                        }
                        mem_w32(c, dst_surf + 20, 1); /* mark texture dirty */
                    }
                } else if (dst_surf && (dwFlags & 0x00000400u /* DDBLT_COLORFILL */)) {
                    uint32_t dp = mem_r32(c, dst_surf + 4);
                    uint32_t dw = mem_r32(c, dst_surf + 8) & 0xFFFFu;
                    uint32_t dh = (mem_r32(c, dst_surf + 8) >> 16) & 0xFFFFu;
                    uint32_t bpp_bytes = ((dst_meta & 0xFFu) + 7u) / 8u;
                    uint32_t fill_col = (fx_va && (uint64_t)fx_va + 84 <= c->mem_size) ? mem_r32(c, fx_va + 80) : 0u;
                    uint32_t dx0 = 0, dy0 = 0, dx1 = dw, dy1 = dh;
                    if (dst_rc && (uint64_t)dst_rc + 16 <= c->mem_size) {
                        dx0 = mem_r32(c, dst_rc + 0); dy0 = mem_r32(c, dst_rc + 4);
                        dx1 = mem_r32(c, dst_rc + 8); dy1 = mem_r32(c, dst_rc + 12);
                        if (dx1 > dw) dx1 = dw;
                        if (dy1 > dh) dy1 = dh;
                    }
                    if (dp && bpp_bytes && dx0 < dx1 && dy0 < dy1 &&
                        (uint64_t)dp + dw * dh * bpp_bytes <= c->mem_size) {
                        if (fill_col == 0 && dx0 == 0 && dy0 == 0 && dx1 == dw && dy1 == dh) {
                            memset(c->mem + dp, 0, dw * dh * bpp_bytes);
                        } else if (bpp_bytes == 2) {
                            uint16_t fc16 = (uint16_t)fill_col;
                            for (uint32_t y = dy0; y < dy1; y++) {
                                for (uint32_t x = dx0; x < dx1; x++) {
                                    mem_w16(c, dp + (y * dw + x) * 2u, fc16);
                                }
                            }
                        } else if (bpp_bytes == 4) {
                            for (uint32_t y = dy0; y < dy1; y++) {
                                for (uint32_t x = dx0; x < dx1; x++) {
                                    mem_w32(c, dp + (y * dw + x) * 4u, fill_col);
                                }
                            }
                        }
                        mem_w32(c, dst_surf + 20, 1);
                    }
                }
                stdcall_ret(c, 6, 0);
                return true;
            }
            case 7: { /* BltFast(this, dwX, dwY, lpDDSrc, lpSrcRect, dwTrans) */
                uint32_t dst_surf = stdcall_arg(c, 0);
                uint32_t dx       = stdcall_arg(c, 1);
                uint32_t dy       = stdcall_arg(c, 2);
                uint32_t src_surf = stdcall_arg(c, 3);
                uint32_t src_rc   = stdcall_arg(c, 4);
                uint32_t dst_meta = dst_surf ? mem_r32(c, dst_surf + 12) : 0;
                if (dst_surf && src_surf) {
                    uint32_t dp = mem_r32(c, dst_surf + 4);
                    uint32_t sp = mem_r32(c, src_surf + 4);
                    uint32_t dw = mem_r32(c, dst_surf + 8) & 0xFFFFu;
                    uint32_t dh = (mem_r32(c, dst_surf + 8) >> 16) & 0xFFFFu;
                    uint32_t sw = mem_r32(c, src_surf + 8) & 0xFFFFu;
                    uint32_t sh = (mem_r32(c, src_surf + 8) >> 16) & 0xFFFFu;
                    uint32_t bpp = dst_meta & 0xFFu;
                    uint32_t bpp_bytes = (bpp + 7u) / 8u;
                    uint32_t sx0 = 0, sy0 = 0, cw = sw, ch = sh;
                    if (src_rc && (uint64_t)src_rc + 16 <= c->mem_size) {
                        sx0 = mem_r32(c, src_rc + 0);
                        sy0 = mem_r32(c, src_rc + 4);
                        uint32_t sx1 = mem_r32(c, src_rc + 8);
                        uint32_t sy1 = mem_r32(c, src_rc + 12);
                        if (sx1 > sx0) cw = sx1 - sx0;
                        if (sy1 > sy0) ch = sy1 - sy0;
                    }
                    if (dp && sp && bpp_bytes && dx + cw <= dw && dy + ch <= dh && sx0 + cw <= sw && sy0 + ch <= sh) {
                        uint32_t dwTrans = stdcall_arg(c, 5);
                        bool keysrc = (dwTrans & 0x01u /* DDBLTFAST_SRCCOLORKEY */) != 0;
                        uint32_t src_meta = mem_r32(c, src_surf + 12);
                        uint32_t ck_lo = (src_meta & 0x200u) ? mem_r32(c, src_surf + 24) : 0u;
                        uint32_t ck_hi = (src_meta & 0x200u) ? mem_r32(c, src_surf + 28) : 0u;
                        if (keysrc && bpp_bytes == 2) {
                            for (uint32_t row = 0; row < ch; row++) {
                                for (uint32_t col = 0; col < cw; col++) {
                                    uint16_t px = mem_r16(c, sp + ((sy0 + row) * sw + sx0 + col) * 2u);
                                    if (px < ck_lo || px > ck_hi) {
                                        mem_w16(c, dp + ((dy + row) * dw + dx + col) * 2u, px);
                                    }
                                }
                            }
                        } else {
                            for (uint32_t row = 0; row < ch; row++) {
                                uint32_t dst_off = dp + ((dy + row) * dw + dx) * bpp_bytes;
                                uint32_t src_off = sp + ((sy0 + row) * sw + sx0) * bpp_bytes;
                                uint32_t row_bytes = cw * bpp_bytes;
                                if ((uint64_t)dst_off + row_bytes <= c->mem_size &&
                                    (uint64_t)src_off + row_bytes <= c->mem_size) {
                                    memcpy(c->mem + dst_off, c->mem + src_off, row_bytes);
                                }
                            }
                        }
                        mem_w32(c, dst_surf + 20, 1); /* mark texture dirty */
                    }
                }
                stdcall_ret(c, 6, 0);
                return true;
            }
            case 11: /* Flip */
                present_guest_framebuffer(c);
                stdcall_ret(c, 3, 0);
                return true;
            case 12: { /* GetAttachedSurface(this, caps, out) */
                uint32_t out = stdcall_arg(c, 2);
                if (!g_back_surf) {
                    g_back_surf = create_com_object(c, COM_SURFACE_BASE, 40);
                    mem_w32(c, g_back_surf + 4, g_fb_va);
                    mem_w32(c, g_back_surf + 8, (g_fb_width & 0xFFFFu) | ((g_fb_height & 0xFFFFu) << 16));
                    mem_w32(c, g_back_surf + 12, (g_fb_bpp & 0xFFu) | 0x100u);
                }
                if (out) mem_w32(c, out, g_back_surf);
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 14: { /* GetCaps(this, lpDDSCaps) */
                uint32_t caps = stdcall_arg(c, 1);
                if (caps) mem_w32(c, caps, 0x00000200u);
                stdcall_ret(c, 2, 0);
                return true;
            }
            case 15: stdcall_ret(c, 3, 0); return true; /* GetColorKey */
            case 17: { /* GetDC(this, lphDC) */
                uint32_t out = stdcall_arg(c, 1);
                if (out) mem_w32(c, out, 0x00040001u);
                stdcall_ret(c, 2, 0);
                return true;
            }
            case 21: { /* GetPixelFormat(this, pf) */
                uint32_t surf = stdcall_arg(c, 0);
                uint32_t pf = stdcall_arg(c, 1);
                uint32_t bpp = surf ? (mem_r32(c, surf + 12) & 0xFFu) : g_fb_bpp;
                if (bpp == 0) bpp = g_fb_bpp;
                if (pf) fill_ddpixelformat(c, pf, bpp);
                stdcall_ret(c, 2, 0);
                return true;
            }
            case 22: { /* GetSurfaceDesc(this, desc) */
                uint32_t surf = stdcall_arg(c, 0);
                uint32_t d = stdcall_arg(c, 1);
                uint32_t pva = surf ? mem_r32(c, surf + 4) : g_fb_va;
                uint32_t wh  = surf ? mem_r32(c, surf + 8) : 0;
                uint32_t w   = (wh & 0xFFFFu) ? (wh & 0xFFFFu) : g_fb_width;
                uint32_t h   = ((wh >> 16) & 0xFFFFu) ? ((wh >> 16) & 0xFFFFu) : g_fb_height;
                uint32_t bpp = surf ? (mem_r32(c, surf + 12) & 0xFFu) : g_fb_bpp;
                if (bpp == 0) bpp = g_fb_bpp;
                if (d && (uint64_t)d + 108 <= c->mem_size) {
                    mem_w32(c, d + 4, 0x0000100Fu); /* DDSD_HEIGHT|WIDTH|PITCH|LPSURFACE|PIXELFORMAT */
                    mem_w32(c, d + 8, h);
                    mem_w32(c, d + 12, w);
                    mem_w32(c, d + 16, w * ((bpp + 7u) / 8u));
                    mem_w32(c, d + 36, pva ? pva : g_fb_va);
                    fill_ddpixelformat(c, d + 72, bpp);
                }
                stdcall_ret(c, 2, 0);
                return true;
            }
            case 24: stdcall_ret(c, 1, 0); return true; /* IsLost -> DD_OK */
            case 25: { /* Lock(this, rect, desc, flags, event) */
                uint32_t surf = stdcall_arg(c, 0);
                uint32_t d = stdcall_arg(c, 2);
                uint32_t pva = surf ? mem_r32(c, surf + 4) : g_fb_va;
                uint32_t wh  = surf ? mem_r32(c, surf + 8) : 0;
                uint32_t meta = surf ? mem_r32(c, surf + 12) : 0;
                uint32_t w   = (wh & 0xFFFFu) ? (wh & 0xFFFFu) : g_fb_width;
                uint32_t h   = ((wh >> 16) & 0xFFFFu) ? ((wh >> 16) & 0xFFFFu) : g_fb_height;
                uint32_t bpp = (meta & 0xFFu) ? (meta & 0xFFu) : g_fb_bpp;
                if (d && (uint64_t)d + 108 <= c->mem_size) {
                    mem_w32(c, d + 4, 0x0000100Fu); /* DDSD_HEIGHT|WIDTH|PITCH|LPSURFACE|PIXELFORMAT */
                    mem_w32(c, d + 8, h);
                    mem_w32(c, d + 12, w);
                    mem_w32(c, d + 16, w * ((bpp + 7u) / 8u));
                    mem_w32(c, d + 36, pva ? pva : g_fb_va);
                    fill_ddpixelformat(c, d + 72, bpp);
                }
                stdcall_ret(c, 5, 0);
                return true;
            }
            case 26: stdcall_ret(c, 2, 0); return true; /* ReleaseDC */
            case 27: stdcall_ret(c, 1, 0); return true; /* Restore */
            case 28: stdcall_ret(c, 2, 0); return true; /* SetClipper */
            case 29: { /* SetColorKey(this, dwFlags, lpDDColorKey) */
                uint32_t surf  = stdcall_arg(c, 0);
                uint32_t flags = stdcall_arg(c, 1);
                uint32_t ck_va = stdcall_arg(c, 2);
                if (surf && (flags & 0x00000008u /* DDCKEY_SRCBLT */)) {
                    uint32_t meta = mem_r32(c, surf + 12);
                    if (ck_va && ck_va + 8 <= c->mem_size) {
                        mem_w32(c, surf + 24, mem_r32(c, ck_va + 0));
                        mem_w32(c, surf + 28, mem_r32(c, ck_va + 4));
                        mem_w32(c, surf + 12, meta | 0x200u);
                    } else {
                        mem_w32(c, surf + 12, meta & ~0x200u);
                    }
                }
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 30: stdcall_ret(c, 2, 0); return true; /* SetOverlayPosition? (3) */
            case 31: stdcall_ret(c, 2, 0); return true; /* SetPalette */
            case 32: { /* Unlock */
                uint32_t surf = stdcall_arg(c, 0);
                if (surf) {
                    mem_w32(c, surf + 20, 1); /* mark texture dirty */
                }
                stdcall_ret(c, 2, 0);
                return true;
            }
            default:
                fprintf(stderr, "[win32-dx] IDirectDrawSurface::slot[%u] stub\n", slot);
                stdcall_ret(c, 1, 0);
                return true;
        }
    }

    /* IDirect3D3 methods (`COM_D3D_BASE`) */
    if (target_va >= COM_D3D_BASE && target_va < COM_D3D_BASE + 16) {
        uint32_t slot = target_va - COM_D3D_BASE;
        switch (slot) {
            case 0: { /* QueryInterface */
                uint32_t surf = stdcall_arg(c, 0);
                uint32_t riid = stdcall_arg(c, 1);
                uint32_t ppv  = stdcall_arg(c, 2);
                uint32_t d1   = riid ? mem_r32(c, riid) : 0;
                uint32_t ret  = surf;
                if (d1 == 0x93281502u || d1 == 0x2CDCD9E0u) {
                    /* IID_IDirect3DTexture2 / IID_IDirect3DTexture */
                    uint32_t tex = create_com_object(c, COM_D3DTEX_BASE, 12);
                    mem_w32(c, tex + 4, surf);
                    ret = tex;
                }
                if (ppv) mem_w32(c, ppv, ret);
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 1: stdcall_ret(c, 1, 1); return true; /* AddRef */
            case 2: stdcall_ret(c, 1, 0); return true; /* Release */
            case 3: /* EnumDevices (IDirect3D / IDirect3D2) */
            case 4: { /* EnumDevices (IDirect3D3: slot 3 is EnumDevices in IDirect3D3? Handle both 3 & 4!) */
                uint32_t cb_va  = stdcall_arg(c, 1);
                uint32_t ctx_va = stdcall_arg(c, 2);
                printf("[win32-dx] IDirect3D3::EnumDevices(slot=%u, cb=0x%08x, ctx=0x%08x)\n", slot, cb_va, ctx_va);
                if (cb_va) {
                    /* IID_IDirect3DHALDevice = {84E63DE0-46AA-11CF-816F-0000C020156E} */
                    uint32_t guid_va = win32_guest_alloc(c, 16, true);
                    static const uint8_t hal_guid[16] = {
                        0xE0, 0x3D, 0xE6, 0x84, 0xAA, 0x46, 0xCF, 0x11,
                        0x81, 0x6F, 0x00, 0x00, 0xC0, 0x20, 0x15, 0x6E
                    };
                    memcpy(c->mem + guid_va, hal_guid, 16);
                    const char *desc = "Direct3D HAL (dk2-recomp)";
                    const char *name = "Direct3D HAL";
                    uint32_t desc_va = win32_guest_alloc(c, (uint32_t)strlen(desc) + 1, true);
                    uint32_t name_va = win32_guest_alloc(c, (uint32_t)strlen(name) + 1, true);
                    memcpy(c->mem + desc_va, desc, strlen(desc) + 1);
                    memcpy(c->mem + name_va, name, strlen(name) + 1);
                    /* D3DDEVICEDESC (252 bytes) for HW & HEL */
                    uint32_t hw_va  = win32_guest_alloc(c, 256, true);
                    uint32_t hel_va = win32_guest_alloc(c, 256, true);
                    mem_w32(c, hw_va + 0x00, 252);           /* dwSize */
                    mem_w32(c, hw_va + 0x04, 0x000003FFu);   /* dwFlags */
                    mem_w32(c, hw_va + 0x08, 2);             /* dcmColorModel = D3DCOLOR_RGB */
                    mem_w32(c, hw_va + 0x0C, 0x0003FFFFu);   /* dwDevCaps */
                    mem_w32(c, hw_va + 0x18, 0x00000600u);   /* dwDeviceRenderBitDepth (16|32) */
                    mem_w32(c, hw_va + 0x1C, 0x00000600u);   /* dwDeviceZBufferBitDepth (16|32) */
                    /* dpcTriCaps (offset 0x6C, 56 bytes) + Render/ZBuffer bit depths at 0x9C/0xA0 */
                    mem_w32(c, hw_va + 0x6C, 56);
                    for (uint32_t off = 0x70; off <= 0x98; off += 4) {
                        mem_w32(c, hw_va + off, 0xFFFFFFFFu);
                    }
                    mem_w32(c, hw_va + 0x9C, 0x00000600u);   /* dwDeviceRenderBitDepth (16|32) */
                    mem_w32(c, hw_va + 0xA0, 0x00000600u);   /* dwDeviceZBufferBitDepth (16|32) */
                    mem_w32(c, hw_va + 0xBC, 2048);          /* dwMaxTextureWidth */
                    mem_w32(c, hw_va + 0xC0, 2048);          /* dwMaxTextureHeight */
                    mem_w32(c, hw_va + 0xE4, 8);             /* dwMaxTextureBlendStages */
                    mem_w32(c, hw_va + 0xE8, 4);             /* dwMaxSimultaneousTextures */
                    mem_w32(c, hel_va + 0, 252);
                    /* HRESULT CALLBACK D3DEnumDevicesCallback(GUID*, LPSTR desc, LPSTR name, D3DDEVICEDESC* hw, D3DDEVICEDESC* hel, LPVOID ctx) */
                    cpu_push32(c, ctx_va);
                    cpu_push32(c, hel_va);
                    cpu_push32(c, hw_va);
                    cpu_push32(c, name_va);
                    cpu_push32(c, desc_va);
                    cpu_push32(c, guid_va);
                    cpu_push32(c, 0xDEAD0003u);
                    recomp_call_indirect(c, cb_va);
                }
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 5: /* CreateLight */
            case 6: { /* CreateViewport(this, lplpVP, pUnk) (IDirect3D2: slot 6, IDirect3D3: slot 6) */
                uint32_t out = stdcall_arg(c, 1);
                if (!g_d3dvp_obj_va) g_d3dvp_obj_va = create_com_object(c, COM_D3DVP_BASE, 24);
                if (out) mem_w32(c, out, g_d3dvp_obj_va);
                printf("[win32-dx] IDirect3D2::CreateViewport -> 0x%08x\n", g_d3dvp_obj_va);
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 8: { /* CreateDevice(this, rclsid, lpDDS, lplpD3DDev, pUnk) — IDirect3D3 has 5 args! */
                uint32_t out = stdcall_arg(c, 3);
                if (!g_d3ddev_obj_va) g_d3ddev_obj_va = create_com_object(c, COM_D3DDEV_BASE, 48);
                if (out) mem_w32(c, out, g_d3ddev_obj_va);
                printf("[win32-dx] IDirect3D3::CreateDevice -> 0x%08x\n", g_d3ddev_obj_va);
                stdcall_ret(c, 5, 0);
                return true;
            }
            case 9: { /* CreateDevice (IDirect3D3 fallback, 5 args) */
                uint32_t out = stdcall_arg(c, 3);
                if (!g_d3ddev_obj_va) g_d3ddev_obj_va = create_com_object(c, COM_D3DDEV_BASE, 48);
                if (out) mem_w32(c, out, g_d3ddev_obj_va);
                printf("[win32-dx] IDirect3D3::CreateDevice -> 0x%08x\n", g_d3ddev_obj_va);
                stdcall_ret(c, 5, 0);
                return true;
            }
            default:
                fprintf(stderr, "[win32-dx] IDirect3D3::slot[%u] stub\n", slot);
                stdcall_ret(c, 1, 0);
                return true;
        }
    }

    /* IDirect3DDevice3 methods (`COM_D3DDEV_BASE`) */
    if (target_va >= COM_D3DDEV_BASE && target_va < COM_D3DDEV_BASE + 48) {
        uint32_t slot = target_va - COM_D3DDEV_BASE;
        switch (slot) {
            case 0: { uint32_t ppv = stdcall_arg(c, 2); if (ppv) mem_w32(c, ppv, stdcall_arg(c, 0)); stdcall_ret(c, 3, 0); return true; }
            case 1: stdcall_ret(c, 1, 1); return true;
            case 2: stdcall_ret(c, 1, 0); return true;
            case 3: { /* GetCaps(this, lpD3DHWDevDesc, lpD3DHELDevDesc) */
                uint32_t hw_va = stdcall_arg(c, 1);
                if (hw_va && (uint64_t)hw_va + 252 <= c->mem_size) {
                    mem_w32(c, hw_va + 0x00, 252);
                    mem_w32(c, hw_va + 0x04, 0x000003FFu);
                    mem_w32(c, hw_va + 0x08, 2);
                    mem_w32(c, hw_va + 0x0C, 0x0003FFFFu);
                    mem_w32(c, hw_va + 0x6C, 56);
                    for (uint32_t off = 0x70; off <= 0x98; off += 4) mem_w32(c, hw_va + off, 0xFFFFFFFFu);
                    mem_w32(c, hw_va + 0x9C, 0x00000600u);
                    mem_w32(c, hw_va + 0xA0, 0x00000600u);
                    mem_w32(c, hw_va + 0xBC, 2048);
                    mem_w32(c, hw_va + 0xC0, 2048);
                    mem_w32(c, hw_va + 0xE4, 8);
                    mem_w32(c, hw_va + 0xE8, 4);
                }
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 4: stdcall_ret(c, 2, 0); return true; /* GetStats */
            case 5: stdcall_ret(c, 2, 0); return true; /* AddViewport */
            case 6: stdcall_ret(c, 2, 0); return true; /* DeleteViewport */
            case 7: stdcall_ret(c, 4, 0); return true; /* NextViewport */
            case 8: { /* EnumTextureFormats(this, lpd3dEnumPixelProc, lpArg) */
                uint32_t cb_va  = stdcall_arg(c, 1);
                uint32_t ctx_va = stdcall_arg(c, 2);
                printf("[win32-dx] IDirect3DDevice3::EnumTextureFormats(cb=0x%08x, ctx=0x%08x)\n", cb_va, ctx_va);
                if (cb_va) {
                    /* Report RGB565, ARGB1555, ARGB4444, ARGB8888 */
                    static const uint32_t fmts[][6] = {
                        /* flags, bpp, rmask, gmask, bmask, amask */
                        { 0x40u, 16, 0xF800u, 0x07E0u, 0x001Fu, 0x0000u },
                        { 0x41u, 16, 0x7C00u, 0x03E0u, 0x001Fu, 0x8000u },
                        { 0x41u, 16, 0x0F00u, 0x00F0u, 0x000Fu, 0xF000u },
                        { 0x41u, 32, 0x00FF0000u, 0x0000FF00u, 0x000000FFu, 0xFF000000u },
                    };
                    uint32_t pf_va = win32_guest_alloc(c, 32, true);
                    for (size_t i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
                        memset(c->mem + pf_va, 0, 32);
                        mem_w32(c, pf_va + 0,  32);
                        mem_w32(c, pf_va + 4,  fmts[i][0]);
                        mem_w32(c, pf_va + 12, fmts[i][1]);
                        mem_w32(c, pf_va + 16, fmts[i][2]);
                        mem_w32(c, pf_va + 20, fmts[i][3]);
                        mem_w32(c, pf_va + 24, fmts[i][4]);
                        mem_w32(c, pf_va + 28, fmts[i][5]);
                        cpu_push32(c, ctx_va);
                        cpu_push32(c, pf_va);
                        cpu_push32(c, 0xDEAD0005u);
                        recomp_call_indirect(c, cb_va);
                        if (c->eax == 0) break;
                    }
                }
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 9: { /* BeginScene */
                if (!g_d3d_drew && ensure_gl_context()) {
                    if (vk_renderer_is_enabled()) {
                        vk_renderer_begin_frame(g_fb_width, g_fb_height);
                    } else {
                        glDepthMask(GL_TRUE);
                        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
                        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                    }
                }
                stdcall_ret(c, 1, 0);
                return true;
            }
            case 10: stdcall_ret(c, 1, 0); return true; /* EndScene (Flip presents!) */
            case 11: { uint32_t out = stdcall_arg(c, 1); if (out) mem_w32(c, out, g_d3d_obj_va); stdcall_ret(c, 2, 0); return true; }
            case 12: stdcall_ret(c, 2, 0); return true; /* SetCurrentViewport */
            case 13: { uint32_t out = stdcall_arg(c, 1); if (out) mem_w32(c, out, g_d3dvp_obj_va); stdcall_ret(c, 2, 0); return true; }
            case 14: { /* SetRenderTarget */
                static uint32_t s_srt_log = 0;
                if (s_srt_log < 5) { s_srt_log++; printf("[win32-d3d] SetRenderTarget(surf=0x%08x)\n", stdcall_arg(c, 1)); }
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 15: { uint32_t out = stdcall_arg(c, 1); if (out) mem_w32(c, out, g_back_surf ? g_back_surf : g_primary_surf); stdcall_ret(c, 2, 0); return true; }
            case 21: stdcall_ret(c, 3, 0); return true; /* GetRenderState */
            case 22: { /* SetRenderState(this, rs, val) */
                uint32_t rs  = stdcall_arg(c, 1);
                uint32_t val = stdcall_arg(c, 2);
                if (rs == 7)  g_d3d_z_enable    = (val != 0);
                if (rs == 14) g_d3d_z_write     = (val != 0);
                if (rs == 15) g_d3d_alpha_test  = (val != 0);
                if (rs == 19) g_d3d_src_blend   = val;
                if (rs == 20) g_d3d_dst_blend   = val;
                if (rs == 23) g_d3d_z_func      = val;
                if (rs == 24) g_d3d_alpha_ref   = val;
                if (rs == 25) g_d3d_alpha_func  = val;
                if (rs == 27) g_d3d_alpha_blend = (val != 0);
                if (rs == 28) g_d3d_fog_enable  = (val != 0);
                if (rs == 34) g_d3d_fog_color   = val;
                if (rs == 36) memcpy(&g_d3d_fog_start, &val, 4);
                if (rs == 37) memcpy(&g_d3d_fog_end,   &val, 4);
                if (rs == 60) g_d3d_tfactor     = val;
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 23: stdcall_ret(c, 3, 0); return true; /* GetLightState */
            case 24: stdcall_ret(c, 3, 0); return true; /* SetLightState */
            case 25: { /* SetTransform */
                static uint32_t s_st_log = 0;
                if (s_st_log < 3) { s_st_log++; printf("[win32-d3d] SetTransform(state=%u)\n", stdcall_arg(c, 1)); }
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 26: stdcall_ret(c, 3, 0); return true; /* GetTransform */
            case 27: stdcall_ret(c, 3, 0); return true; /* MultiplyTransform */
            case 28: { /* DrawPrimitive(this, dpt, fvf, verts, vcnt, flags) */
                d3d_draw_primitives(c, stdcall_arg(c, 1), stdcall_arg(c, 2),
                                    stdcall_arg(c, 3), stdcall_arg(c, 4), 0, 0);
                stdcall_ret(c, 6, 0);
                return true;
            }
            case 29: { /* DrawIndexedPrimitive(this, dpt, fvf, verts, vcnt, indices, icnt, flags) */
                d3d_draw_primitives(c, stdcall_arg(c, 1), stdcall_arg(c, 2),
                                    stdcall_arg(c, 3), stdcall_arg(c, 4),
                                    stdcall_arg(c, 5), stdcall_arg(c, 6));
                stdcall_ret(c, 8, 0);
                return true;
            }
            case 30: stdcall_ret(c, 2, 0); return true; /* SetClipStatus */
            case 31: stdcall_ret(c, 2, 0); return true; /* GetClipStatus */
            case 37: stdcall_ret(c, 3, 0); return true; /* GetTexture */
            case 38: { /* SetTexture(this, stage, lpTex) */
                if (stdcall_arg(c, 1) == 0) g_d3d_cur_tex = stdcall_arg(c, 2);
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 39: stdcall_ret(c, 4, 0); return true; /* GetTextureStageState */
            case 40: { /* SetTextureStageState(this, stage, type, val) */
                uint32_t stage = stdcall_arg(c, 1);
                uint32_t type  = stdcall_arg(c, 2);
                uint32_t val   = stdcall_arg(c, 3);
                if (stage == 0) {
                    if (type == 1)  g_d3d_color_op   = val;
                    if (type == 2)  g_d3d_color_arg1 = val;
                    if (type == 3)  g_d3d_color_arg2 = val;
                    if (type == 4)  g_d3d_alpha_op   = val;
                    if (type == 5)  g_d3d_alpha_arg1 = val;
                    if (type == 6)  g_d3d_alpha_arg2 = val;
                    if (type == 13) g_d3d_addr_u     = val;
                    if (type == 14) g_d3d_addr_v     = val;
                }
                stdcall_ret(c, 4, 0);
                return true;
            }
            case 41: { /* ValidateDevice(this, lpdwPasses) */
                uint32_t p = stdcall_arg(c, 1);
                if (p) mem_w32(c, p, 1);
                stdcall_ret(c, 2, 0);
                return true;
            }
            default:
                fprintf(stderr, "[win32-dx] IDirect3DDevice3::slot[%u] stub\n", slot);
                stdcall_ret(c, 1, 0);
                return true;
        }
    }

    /* IDirect3DViewport3 methods (`COM_D3DVP_BASE`) */
    if (target_va >= COM_D3DVP_BASE && target_va < COM_D3DVP_BASE + 24) {
        uint32_t slot = target_va - COM_D3DVP_BASE;
        switch (slot) {
            case 0: { uint32_t ppv = stdcall_arg(c, 2); if (ppv) mem_w32(c, ppv, stdcall_arg(c, 0)); stdcall_ret(c, 3, 0); return true; }
            case 1: stdcall_ret(c, 1, 1); return true;
            case 2: stdcall_ret(c, 1, 0); return true;
            case 3: stdcall_ret(c, 2, 0); return true; /* Initialize */
            case 4: stdcall_ret(c, 2, 0); return true; /* GetViewport */
            case 5: stdcall_ret(c, 2, 0); return true; /* SetViewport */
            case 12: { /* Clear(this, dwCount, lpRects, dwFlags) */
                uint32_t flags = stdcall_arg(c, 3);
                if (ensure_gl_context()) {
                    GLbitfield mask = 0;
                    if (flags & 1u) { glClearColor(0.0f, 0.0f, 0.0f, 1.0f); mask |= GL_COLOR_BUFFER_BIT; }
                    if (flags & 2u) { glDepthMask(GL_TRUE); glClearDepth(1.0); mask |= GL_DEPTH_BUFFER_BIT; }
                    if (mask) glClear(mask);
                }
                stdcall_ret(c, 4, 0);
                return true;
            }
            case 16: stdcall_ret(c, 2, 0); return true; /* GetViewport2 */
            case 17: stdcall_ret(c, 2, 0); return true; /* SetViewport2 */
            case 20: { /* Clear2(this, dwCount, lpRects, dwFlags, dwColor, dvZ, dwStencil) */
                uint32_t flags   = stdcall_arg(c, 3);
                static uint32_t s_clr_log = 0;
                if (s_clr_log < 6) { s_clr_log++; printf("[win32-d3d] Clear2(flags=0x%x, col=0x%08x)\n", flags, stdcall_arg(c, 4)); }
                uint32_t col     = stdcall_arg(c, 4);
                uint32_t z_bits  = stdcall_arg(c, 5);
                float dvz = 1.0f;
                memcpy(&dvz, &z_bits, 4);
                if (dvz < 0.0f) dvz = 0.0f; else if (dvz > 1.0f) dvz = 1.0f;
                if (ensure_gl_context()) {
                    GLbitfield mask = 0;
                    if (flags & 1u) {
                        glClearColor(((col >> 16) & 0xFFu) / 255.0f,
                                     ((col >> 8)  & 0xFFu) / 255.0f,
                                     (col & 0xFFu) / 255.0f,
                                     1.0f);
                        mask |= GL_COLOR_BUFFER_BIT;
                    }
                    if (flags & 2u) {
                        glDepthMask(GL_TRUE);
                        glClearDepth((GLclampd)dvz);
                        mask |= GL_DEPTH_BUFFER_BIT;
                    }
                    if (mask) glClear(mask);
                }
                stdcall_ret(c, 7, 0);
                return true;
            }
            default:
                fprintf(stderr, "[win32-dx] IDirect3DViewport3::slot[%u] stub\n", slot);
                stdcall_ret(c, 1, 0);
                return true;
        }
    }

    /* IDirect3DTexture2 methods (`COM_D3DTEX_BASE`) */
    if (target_va >= COM_D3DTEX_BASE && target_va < COM_D3DTEX_BASE + 12) {
        uint32_t slot = target_va - COM_D3DTEX_BASE;
        switch (slot) {
            case 0: { uint32_t ppv = stdcall_arg(c, 2); if (ppv) mem_w32(c, ppv, stdcall_arg(c, 0)); stdcall_ret(c, 3, 0); return true; }
            case 1: { /* AddRef */
                uint32_t tex = stdcall_arg(c, 0);
                uint32_t ref = 1u;
                if (tex && tex < c->mem_size) {
                    ref = mem_r32(c, tex + 8) + 1u;
                    mem_w32(c, tex + 8, ref);
                }
                stdcall_ret(c, 1, ref);
                return true;
            }
            case 2: { /* Release */
                uint32_t tex = stdcall_arg(c, 0);
                if (tex && tex < c->mem_size) {
                    uint32_t ref = mem_r32(c, tex + 8);
                    if (ref > 1u) {
                        mem_w32(c, tex + 8, ref - 1u);
                    } else {
                        uint32_t surf = mem_r32(c, tex + 4);
                        mem_w32(c, tex + 8, 0u);
                        if (surf) release_ddraw_surface(c, surf);
                    }
                }
                stdcall_ret(c, 1, 0);
                return true;
            }
            case 3: { /* GetHandle(this, lpD3DDev, lpHandle) */
                uint32_t out = stdcall_arg(c, 2);
                if (out) mem_w32(c, out, stdcall_arg(c, 0));
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 4: stdcall_ret(c, 3, 0); return true; /* PaletteChanged */
            case 5: { /* Load(this, lpSrcTex) */
                uint32_t dst_tex = stdcall_arg(c, 0);
                uint32_t src_tex = stdcall_arg(c, 1);
                uint32_t dst_surf = dst_tex ? mem_r32(c, dst_tex + 4) : 0;
                uint32_t src_surf = src_tex ? mem_r32(c, src_tex + 4) : 0;
                static uint32_t load_logs = 0;
                if (++load_logs <= 5) {
                    printf("[win32-tex] Texture::Load(dst=0x%08x->0x%08x, src=0x%08x->0x%08x)\n",
                           dst_tex, dst_surf, src_tex, src_surf);
                }
                if (dst_surf && src_surf) {
                    uint32_t dp = mem_r32(c, dst_surf + 4);
                    uint32_t sp = mem_r32(c, src_surf + 4);
                    uint32_t wh = mem_r32(c, src_surf + 8);
                    uint32_t sm = mem_r32(c, src_surf + 12);
                    uint32_t w = wh & 0xFFFFu, h = (wh >> 16) & 0xFFFFu;
                    uint32_t bpp = sm & 0xFFu;
                    uint32_t nbytes = w * h * ((bpp + 7u) / 8u);
                    if (dp && sp && nbytes &&
                        (uint64_t)dp + nbytes <= c->mem_size && (uint64_t)sp + nbytes <= c->mem_size) {
                        memcpy(c->mem + dp, c->mem + sp, nbytes);
                        mem_w32(c, dst_surf + 8, wh);
                        mem_w32(c, dst_surf + 12, sm & ~0x100u);
                        mem_w32(c, dst_surf + 20, 1); /* mark dirty */
                    }
                }
                stdcall_ret(c, 2, 0);
                return true;
            }
            default:
                fprintf(stderr, "[win32-dx] IDirect3DTexture2::slot[%u] stub\n", slot);
                stdcall_ret(c, 1, 0);
                return true;
        }
    }

    /* IDirectInputA methods (`COM_DINPUT_BASE`) */
    if (target_va >= COM_DINPUT_BASE && target_va < COM_DINPUT_BASE + 16) {
        uint32_t slot = target_va - COM_DINPUT_BASE;
        switch (slot) {
            case 0: { uint32_t ppv = stdcall_arg(c, 2); if (ppv) mem_w32(c, ppv, stdcall_arg(c, 0)); stdcall_ret(c, 3, 0); return true; }
            case 1: stdcall_ret(c, 1, 1); return true;
            case 2: stdcall_ret(c, 1, 0); return true;
            case 3: { /* CreateDevice(this, rguid, lplpDev, pUnk) */
                uint32_t rguid   = stdcall_arg(c, 1);
                uint32_t out_dev = stdcall_arg(c, 2);
                uint32_t g0      = rguid ? mem_r32(c, rguid) : 0;
                uint32_t is_mouse = (g0 == 0x6F1D2B60u) ? 1u : 0u; /* GUID_SysMouse vs GUID_SysKeyboard (0x6F1D2B61) */
                uint32_t dev = create_com_object(c, COM_DIDEV_BASE, 32);
                mem_w32(c, dev + 4, is_mouse);
                if (out_dev) mem_w32(c, out_dev, dev);
                printf("[win32-dx] IDirectInput::CreateDevice(%s) -> 0x%08x\n",
                       is_mouse ? "Mouse" : "Keyboard", dev);
                stdcall_ret(c, 4, 0);
                return true;
            }
            case 4: stdcall_ret(c, 5, 0); return true; /* EnumDevices */
            case 5: stdcall_ret(c, 2, 0); return true; /* GetDeviceStatus */
            case 6: stdcall_ret(c, 3, 0); return true; /* RunControlPanel */
            case 7: stdcall_ret(c, 3, 0); return true; /* Initialize */
            default:
                fprintf(stderr, "[win32-dx] IDirectInput::slot[%u] stub\n", slot);
                stdcall_ret(c, 1, 0);
                return true;
        }
    }

    /* IDirectInputDeviceA methods (`COM_DIDEV_BASE`) */
    if (target_va >= COM_DIDEV_BASE && target_va < COM_DIDEV_BASE + 32) {
        uint32_t slot = target_va - COM_DIDEV_BASE;
        switch (slot) {
            case 0: { uint32_t ppv = stdcall_arg(c, 2); if (ppv) mem_w32(c, ppv, stdcall_arg(c, 0)); stdcall_ret(c, 3, 0); return true; }
            case 1: stdcall_ret(c, 1, 1); return true;
            case 2: stdcall_ret(c, 1, 0); return true;
            case 3: stdcall_ret(c, 2, 0); return true; /* GetCapabilities */
            case 4: stdcall_ret(c, 4, 0); return true; /* EnumObjects */
            case 5: stdcall_ret(c, 3, 0); return true; /* GetProperty */
            case 6: stdcall_ret(c, 3, 0); return true; /* SetProperty */
            case 7: stdcall_ret(c, 1, 0); return true; /* Acquire */
            case 8: stdcall_ret(c, 1, 0); return true; /* Unacquire */
            case 9: { /* GetDeviceState(this, cbData, lpvData) */
                uint32_t sz = stdcall_arg(c, 1);
                uint32_t dst = stdcall_arg(c, 2);
                static uint32_t s_gds_m = 0;
                if ((sz == 16 || sz == 20) && s_gds_m < 5) { s_gds_m++; printf("[win32-di] Mouse GetDeviceState #%u (sz=%u)\n", s_gds_m, sz); }
                if (dst && (uint64_t)dst + sz <= c->mem_size) {
                    if (sz == 256) {
                        win32_input_copy_dik_state(c->mem + dst);
                    } else if (sz == 16 || sz == 20) {
                        int32_t dx = 0, dy = 0, dz = 0;
                        uint8_t btn[4] = {0};
                        win32_input_consume_mouse(&dx, &dy, &dz, btn);
                        memset(c->mem + dst, 0, sz);
                        mem_w32(c, dst + 0, (uint32_t)dx);
                        mem_w32(c, dst + 4, (uint32_t)dy);
                        mem_w32(c, dst + 8, (uint32_t)dz);
                        memcpy(c->mem + dst + 12, btn, 4);
                    } else {
                        memset(c->mem + dst, 0, sz);
                    }
                }
                stdcall_ret(c, 3, 0);
                return true;
            }
            case 10: { /* GetDeviceData(this, cbObj, rgdod, pdwInOut, dwFlags) */
                uint32_t dev    = stdcall_arg(c, 0);
                uint32_t cb_obj = stdcall_arg(c, 1);
                uint32_t rgdod  = stdcall_arg(c, 2);
                uint32_t pcnt   = stdcall_arg(c, 3);
                uint32_t flags  = stdcall_arg(c, 4);
                bool is_mouse   = dev ? (mem_r32(c, dev + 4) != 0) : false;
                static uint32_t s_gdd_log = 0;
                if (s_gdd_log < 6) { s_gdd_log++; printf("[win32-di] GetDeviceData(mouse=%d, cb=%u, req=%u)\n", is_mouse, cb_obj, pcnt ? mem_r32(c, pcnt) : 0); }
                uint32_t req    = pcnt ? mem_r32(c, pcnt) : 0;
                if (cb_obj < 16) cb_obj = 16;
                if (req > 64) req = 64;
                uint32_t ofs[64], data[64], ts[64], seq[64];
                bool peek_only = (flags & 1u /* DIGDD_PEEK */) != 0;
                uint32_t got = win32_input_pop_di_events(is_mouse, req, peek_only, ofs, data, ts, seq);
                if (rgdod && got > 0) {
                    for (uint32_t i = 0; i < got; i++) {
                        uint32_t dst = rgdod + i * cb_obj;
                        if ((uint64_t)dst + 16 <= c->mem_size) {
                            mem_w32(c, dst + 0,  ofs[i]);
                            mem_w32(c, dst + 4,  data[i]);
                            mem_w32(c, dst + 8,  ts[i]);
                            mem_w32(c, dst + 12, seq[i]);
                        }
                    }
                }
                if (pcnt) mem_w32(c, pcnt, got);
                stdcall_ret(c, 5, 0);
                return true;
            }
            case 11: stdcall_ret(c, 2, 0); return true; /* SetDataFormat */
            case 12: stdcall_ret(c, 2, 0); return true; /* SetEventNotification */
            case 13: stdcall_ret(c, 3, 0); return true; /* SetCooperativeLevel */
            case 14: stdcall_ret(c, 4, 0); return true; /* GetObjectInfo */
            case 15: stdcall_ret(c, 2, 0); return true; /* GetDeviceInfo */
            case 16: stdcall_ret(c, 3, 0); return true; /* RunControlPanel */
            case 17: stdcall_ret(c, 4, 0); return true; /* Initialize */
            case 25: stdcall_ret(c, 1, 0); return true; /* Poll */
            default:
                fprintf(stderr, "[win32-dx] IDirectInputDevice::slot[%u] stub\n", slot);
                stdcall_ret(c, 1, 0);
                return true;
        }
    }

    /* Generic COM fallback (IDirectSound / Viewport) */
    fprintf(stderr, "[win32-dx] Generic COM trampoline 0x%08x\n", target_va);
    stdcall_ret(c, 1, 0);
    return true;
}

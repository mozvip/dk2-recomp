#ifndef DK2_WIN32_HLE_H
#define DK2_WIN32_HLE_H

#include "recomp_cpu.h"
#include "recomp_dispatch.h"

/* Initializes Win32 HLE state (TEB/FS, heap, SDL2, IAT trampolines). */
bool win32_hle_init(CpuState *cpu, const char *game_dir, const char *exe_path, const char *extra_args);
void win32_hle_shutdown(void);

/* Dispatches an imported Win32 API call or synthetic COM method trampoline. */
bool win32_hle_try_dispatch(CpuState *cpu, uint32_t target_va);
bool win32_dispatch_com(CpuState *cpu, uint32_t target_va);

/* Individual DLL dispatchers */
bool win32_dispatch_kernel32(CpuState *cpu, const char *name);
bool win32_dispatch_user32_gdi(CpuState *cpu, const char *dll, const char *name);
bool win32_dispatch_directx(CpuState *cpu, const char *dll, const char *name);
bool win32_dispatch_audio(CpuState *cpu, const char *dll, const char *name);
bool win32_dispatch_weanetr(CpuState *cpu, const char *name);
bool win32_dispatch_wsock32(CpuState *cpu, const char *name, uint16_t ordinal);
void win32_net_init_iat_data(CpuState *cpu, uint32_t iat_va, const char *name);
void win32_net_pump(CpuState *cpu);
void win32_net_set_game_mgr(uint32_t mgr_va);
void win32_net_shutdown(void);
void win32_audio_pump(CpuState *cpu);
void win32_audio_shutdown(void);
void win32_audio_set_paused(bool paused);
void win32_dx_present_movie_frame(uint32_t w, uint32_t h, const uint32_t *rgba);
void win32_ui_shutdown(void);
void win32_audio_set_mgr(uint32_t mgr_va);
void win32_request_quit(void);

/* Shared SDL2 window handle & input state */
void *win32_ensure_sdl_window(const char *title, int width, int height);
void  win32_destroy_sdl_window(void);
void  win32_pump_sdl_events(void);
void  win32_input_pump_listeners(CpuState *cpu);
void  win32_input_copy_dik_state(uint8_t out_256[256]);
void  win32_input_consume_mouse(int32_t *dx, int32_t *dy, int32_t *dz, uint8_t buttons[4]);
void  win32_input_get_cursor(int32_t *x, int32_t *y);
void  win32_input_set_fb_size(uint32_t w, uint32_t h);
void  win32_input_register_camera(uint32_t cam_va);
bool  win32_input_scroll_keys_held(void);
void  win32_input_inject_key(uint8_t dik, uint8_t vk, bool down);
void  win32_input_inject_mouse_button(int button_idx, bool down);
void  win32_input_inject_mouse_move_abs(int32_t nx, int32_t ny);
void  win32_input_inject_mouse_move_rel(int32_t dx, int32_t dy);

/* Aspect-ratio-preserving centered viewport (pillarbox/letterbox) */
static inline void win32_compute_aspect_viewport(int win_w, int win_h, uint32_t fb_w, uint32_t fb_h,
                                                 int *vp_x, int *vp_y, int *vp_w, int *vp_h) {
    if (win_w <= 0) win_w = 1;
    if (win_h <= 0) win_h = 1;
    if (fb_w == 0) fb_w = 640;
    if (fb_h == 0) fb_h = 480;
    int64_t lhs = (int64_t)win_w * (int64_t)fb_h;
    int64_t rhs = (int64_t)win_h * (int64_t)fb_w;
    int w, h;
    if (lhs > rhs) {
        h = win_h;
        w = (int)((int64_t)win_h * (int64_t)fb_w / (int64_t)fb_h);
    } else {
        w = win_w;
        h = (int)((int64_t)win_w * (int64_t)fb_h / (int64_t)fb_w);
    }
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;
    *vp_w = w;
    *vp_h = h;
    *vp_x = (win_w - w) / 2;
    *vp_y = (win_h - h) / 2;
}
uint32_t win32_input_pop_di_events(bool is_mouse, uint32_t max_items, bool peek_only,
                                   uint32_t *out_ofs, uint32_t *out_data, uint32_t *out_ts, uint32_t *out_seq);

/* Guest heap allocator & path resolver */
uint32_t win32_guest_alloc(CpuState *cpu, uint32_t size, bool zero_init);
void     win32_guest_free(CpuState *cpu, uint32_t addr);
void     win32_resolve_guest_path(const char *win_path, char *out, size_t out_cap);

#endif /* DK2_WIN32_HLE_H */

#include "win32_hle.h"
#include "recomp_controller.h"
#include "recomp_log.h"
#include "recomp_overlay.h"
#include "vk_renderer.h"

#include <SDL.h>
#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define DK2_UI_MKDIR(p) _mkdir(p)
#else
#define DK2_UI_MKDIR(p) mkdir((p), 0755)
#endif

static SDL_Window *g_sdl_window = NULL;
static uint32_t    g_wndproc_va = 0;
static uint32_t    g_input_fb_w = 640;
static uint32_t    g_input_fb_h = 480;
static uint8_t     g_dik_keys[256];
static uint8_t     g_vk_keys[256];
static int32_t     g_mouse_x = 320;
static int32_t     g_mouse_y = 240;
static int32_t     g_mouse_dx = 0;
static int32_t     g_mouse_dy = 0;
static int32_t     g_mouse_dz = 0;
static uint8_t     g_mouse_btn[4];

typedef struct {
    uint32_t msg;
    uint32_t wparam;
    uint32_t lparam;
} WinMsg;

#define MSG_Q_CAP 128
static WinMsg   g_msg_q[MSG_Q_CAP];
static uint32_t g_msg_head = 0;
static uint32_t g_msg_tail = 0;

typedef struct {
    uint32_t ofs;
    uint32_t data;
    uint32_t ts;
    uint32_t seq;
} DiEvent;

#define DI_Q_CAP 1024
static DiEvent  g_di_kbd_q[DI_Q_CAP];
static uint32_t g_di_kbd_head = 0, g_di_kbd_tail = 0;
static DiEvent  g_di_mouse_q[DI_Q_CAP];
static uint32_t g_di_mouse_head = 0, g_di_mouse_tail = 0;
static uint32_t g_di_seq = 1;

static void push_di_event(bool is_mouse, uint32_t ofs, uint32_t data) {
    DiEvent *q = is_mouse ? g_di_mouse_q : g_di_kbd_q;
    uint32_t *head = is_mouse ? &g_di_mouse_head : &g_di_kbd_head;
    uint32_t *tail = is_mouse ? &g_di_mouse_tail : &g_di_kbd_tail;
    /* Coalesce consecutive mouse X/Y relative deltas so the queue never overflows or drifts */
    if (is_mouse && (ofs == 0u || ofs == 4u) && *tail != *head) {
        uint32_t prev = (*tail + DI_Q_CAP - 1u) % DI_Q_CAP;
        if (q[prev].ofs == ofs) {
            q[prev].data = (uint32_t)((int32_t)q[prev].data + (int32_t)data);
            q[prev].ts = SDL_GetTicks();
            return;
        }
    }
    uint32_t next = (*tail + 1u) % DI_Q_CAP;
    if (next == *head) return;
    q[*tail].ofs = ofs;
    q[*tail].data = data;
    q[*tail].ts = SDL_GetTicks();
    q[*tail].seq = g_di_seq++;
    *tail = next;
}

static void push_win_msg(uint32_t msg, uint32_t wp, uint32_t lp) {
    uint32_t next = (g_msg_tail + 1u) % MSG_Q_CAP;
    if (next == g_msg_head) return;
    g_msg_q[g_msg_tail].msg = msg;
    g_msg_q[g_msg_tail].wparam = wp;
    g_msg_q[g_msg_tail].lparam = lp;
    g_msg_tail = next;
}

static uint8_t sdl_scancode_to_dik(SDL_Scancode sc) {
    switch (sc) {
        case SDL_SCANCODE_ESCAPE: return 0x01;
        case SDL_SCANCODE_1: return 0x02; case SDL_SCANCODE_2: return 0x03;
        case SDL_SCANCODE_3: return 0x04; case SDL_SCANCODE_4: return 0x05;
        case SDL_SCANCODE_5: return 0x06; case SDL_SCANCODE_6: return 0x07;
        case SDL_SCANCODE_7: return 0x08; case SDL_SCANCODE_8: return 0x09;
        case SDL_SCANCODE_9: return 0x0A; case SDL_SCANCODE_0: return 0x0B;
        case SDL_SCANCODE_MINUS: return 0x0C; case SDL_SCANCODE_EQUALS: return 0x0D;
        case SDL_SCANCODE_BACKSPACE: return 0x0E; case SDL_SCANCODE_TAB: return 0x0F;
        case SDL_SCANCODE_Q: return 0x10; case SDL_SCANCODE_W: return 0x11;
        case SDL_SCANCODE_E: return 0x12; case SDL_SCANCODE_R: return 0x13;
        case SDL_SCANCODE_T: return 0x14; case SDL_SCANCODE_Y: return 0x15;
        case SDL_SCANCODE_U: return 0x16; case SDL_SCANCODE_I: return 0x17;
        case SDL_SCANCODE_O: return 0x18; case SDL_SCANCODE_P: return 0x19;
        case SDL_SCANCODE_RETURN: return 0x1C; case SDL_SCANCODE_LCTRL: return 0x1D;
        case SDL_SCANCODE_A: return 0x1E; case SDL_SCANCODE_S: return 0x1F;
        case SDL_SCANCODE_D: return 0x20; case SDL_SCANCODE_F: return 0x21;
        case SDL_SCANCODE_G: return 0x22; case SDL_SCANCODE_H: return 0x23;
        case SDL_SCANCODE_J: return 0x24; case SDL_SCANCODE_K: return 0x25;
        case SDL_SCANCODE_L: return 0x26; case SDL_SCANCODE_LSHIFT: return 0x2A;
        case SDL_SCANCODE_Z: return 0x2C; case SDL_SCANCODE_X: return 0x2D;
        case SDL_SCANCODE_C: return 0x2E; case SDL_SCANCODE_V: return 0x2F;
        case SDL_SCANCODE_B: return 0x30; case SDL_SCANCODE_N: return 0x31;
        case SDL_SCANCODE_M: return 0x32; case SDL_SCANCODE_RSHIFT: return 0x36;
        case SDL_SCANCODE_LALT: return 0x38; case SDL_SCANCODE_SPACE: return 0x39;
        case SDL_SCANCODE_F1: return 0x3B; case SDL_SCANCODE_F2: return 0x3C;
        case SDL_SCANCODE_F3: return 0x3D; case SDL_SCANCODE_F4: return 0x3E;
        case SDL_SCANCODE_F5: return 0x3F; case SDL_SCANCODE_F6: return 0x40;
        case SDL_SCANCODE_F7: return 0x41; case SDL_SCANCODE_F8: return 0x42;
        case SDL_SCANCODE_F9: return 0x43; case SDL_SCANCODE_F10: return 0x44;
        case SDL_SCANCODE_F11: return 0x57; case SDL_SCANCODE_F12: return 0x58;
        case SDL_SCANCODE_LEFTBRACKET: return 0x1A; case SDL_SCANCODE_RIGHTBRACKET: return 0x1B;
        case SDL_SCANCODE_COMMA: return 0x33; case SDL_SCANCODE_PERIOD: return 0x34;
        case SDL_SCANCODE_SLASH: return 0x35;
        case SDL_SCANCODE_KP_MINUS: return 0x4A; case SDL_SCANCODE_KP_PLUS: return 0x4E;
        case SDL_SCANCODE_RCTRL: return 0x9D; case SDL_SCANCODE_RALT: return 0xB8;
        case SDL_SCANCODE_HOME: return 0xC7; case SDL_SCANCODE_UP: return 0xC8;
        case SDL_SCANCODE_PAGEUP: return 0xC9; case SDL_SCANCODE_LEFT: return 0xCB;
        case SDL_SCANCODE_RIGHT: return 0xCD; case SDL_SCANCODE_END: return 0xCF;
        case SDL_SCANCODE_DOWN: return 0xD0; case SDL_SCANCODE_PAGEDOWN: return 0xD1;
        case SDL_SCANCODE_INSERT: return 0xD2; case SDL_SCANCODE_DELETE: return 0xD3;
        default: return 0;
    }
}

static uint8_t sdl_sym_to_vk(SDL_Keycode sym) {
    if (sym >= 'a' && sym <= 'z') return (uint8_t)(sym - 'a' + 'A');
    if (sym >= '0' && sym <= '9') return (uint8_t)sym;
    switch (sym) {
        case SDLK_ESCAPE: return 0x1B;
        case SDLK_RETURN: return 0x0D;
        case SDLK_SPACE:  return 0x20;
        case SDLK_BACKSPACE: return 0x08;
        case SDLK_TAB:    return 0x09;
        case SDLK_LEFT:   return 0x25;
        case SDLK_UP:     return 0x26;
        case SDLK_RIGHT:  return 0x27;
        case SDLK_DOWN:   return 0x28;
        case SDLK_LSHIFT: case SDLK_RSHIFT: return 0x10;
        case SDLK_LCTRL:  case SDLK_RCTRL:  return 0x11;
        case SDLK_LALT:   case SDLK_RALT:   return 0x12;
        case SDLK_PAGEUP: return 0x21; case SDLK_PAGEDOWN: return 0x22;
        case SDLK_END:    return 0x23; case SDLK_HOME:     return 0x24;
        case SDLK_INSERT: return 0x2D; case SDLK_DELETE:   return 0x2E;
        default: return 0;
    }
}

void win32_input_set_fb_size(uint32_t w, uint32_t h) {
    if (w > 0) g_input_fb_w = w;
    if (h > 0) g_input_fb_h = h;
    g_mouse_x = (int32_t)(g_input_fb_w / 2u);
    g_mouse_y = (int32_t)(g_input_fb_h / 2u);
    g_mouse_dx = 0;
    g_mouse_dy = 0;
    recomp_controller_sync_cursor(g_mouse_x, g_mouse_y);
}

static bool     g_quit_requested = false;
static uint32_t g_quit_req_ms    = 0;
static uint8_t  g_wheel_zoom_dik = 0;
static uint8_t  g_wheel_zoom_vk  = 0;
static uint32_t g_wheel_zoom_until = 0;

void win32_ui_shutdown(void) {
    recomp_controller_shutdown();
    recomp_overlay_shutdown();
    vk_renderer_shutdown();
    if (g_sdl_window) {
        SDL_DestroyWindow(g_sdl_window);
        g_sdl_window = NULL;
    }
    SDL_Quit();
}

static uint32_t g_dk2_camera_va = 0;
static bool     g_mmb_rotating = false;
static int32_t  g_mmb_saved_x = 0, g_mmb_saved_y = 0;
static int32_t  g_cam_rot_dx = 0, g_cam_rot_dy = 0;
static bool     g_rmb_down = false;
static bool     g_rmb_panning = false;
static int32_t  g_rmb_start_x = 0, g_rmb_start_y = 0;
static int32_t  g_cam_pan_dx = 0, g_cam_pan_dy = 0;
static uint32_t g_rmb_click_release_until = 0;
static bool     g_ignore_warp_motion = false;

void win32_input_register_camera(uint32_t cam_va) {
    g_dk2_camera_va = cam_va;
}

bool win32_input_scroll_keys_held(void) {
    if (!g_recomp_cfg.disable_border_scroll) return true;
    return (g_dik_keys[0xC8u] /* UP */   | g_dik_keys[0xD0u] /* DOWN */ |
            g_dik_keys[0xCBu] /* LEFT */ | g_dik_keys[0xCDu] /* RIGHT */ |
            g_dik_keys[0x11u] /* W */    | g_dik_keys[0x1Fu] /* S */ |
            g_dik_keys[0x1Eu] /* A */    | g_dik_keys[0x20u] /* D */ |
            g_dik_keys[0x48u] /* KP8 */  | g_dik_keys[0x50u] /* KP2 */ |
            g_dik_keys[0x4Bu] /* KP4 */  | g_dik_keys[0x4Du] /* KP6 */) != 0;
}

void win32_request_quit(void) {
    if (!g_quit_requested) {
        g_quit_requested = true;
        g_quit_req_ms = SDL_GetTicks();
    }
}

void win32_pump_sdl_events(void) {
    uint32_t now_ticks = SDL_GetTicks();
    if (g_quit_requested && (now_ticks - g_quit_req_ms) >= 250u) {
        LOG_INFO("win32-ui", "Clean exit after quit request");
        win32_hle_shutdown();
        exit(0);
    }
    if (g_wheel_zoom_dik && (int32_t)(now_ticks - g_wheel_zoom_until) >= 0) {
        g_dik_keys[g_wheel_zoom_dik] = 0x00u;
        g_vk_keys[g_wheel_zoom_vk]   = 0x00u;
        push_di_event(false, g_wheel_zoom_dik, 0x00u);
        push_win_msg(0x0101u /* WM_KEYUP */, g_wheel_zoom_vk, ((uint32_t)g_wheel_zoom_dik << 16) | 1u);
        g_wheel_zoom_dik = 0;
        g_wheel_zoom_vk  = 0;
    }
    if (g_rmb_click_release_until && (int32_t)(now_ticks - g_rmb_click_release_until) >= 0) {
        g_rmb_click_release_until = 0;
        g_mouse_btn[1] = 0x00u;
        push_di_event(true, 13u /* DIMOFS_BUTTON1 */, 0x00u);
        uint32_t lp = ((uint32_t)(g_mouse_y & 0xFFFF) << 16) | (uint32_t)(g_mouse_x & 0xFFFF);
        push_win_msg(0x0205u /* WM_RBUTTONUP */, 0u, lp);
    }
    SDL_Event ev;
    int win_w = (int)g_input_fb_w, win_h = (int)g_input_fb_h;
    if (g_sdl_window) SDL_GetWindowSize(g_sdl_window, &win_w, &win_h);
    if (win_w <= 0) win_w = 640;
    if (win_h <= 0) win_h = 480;
    int vp_x, vp_y, vp_w, vp_h;
    win32_compute_aspect_viewport(win_w, win_h, g_input_fb_w, g_input_fb_h, &vp_x, &vp_y, &vp_w, &vp_h);

    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_KEYDOWN && !ev.key.repeat &&
            ev.key.keysym.scancode == SDL_SCANCODE_F9) {
            g_recomp_cfg.enhancements_enabled = !g_recomp_cfg.enhancements_enabled;
            LOG_INFO("recomp", "Graphical enhancements: %s",
                     g_recomp_cfg.enhancements_enabled ? "ON" : "OFF (Classic)");
            continue;
        }
        if (ev.type == SDL_KEYDOWN && !ev.key.repeat &&
            ev.key.keysym.scancode == SDL_SCANCODE_F10) {
            if (g_mmb_rotating || g_rmb_panning || g_rmb_down) {
                g_mmb_rotating = false;
                g_rmb_panning = false;
                g_rmb_down = false;
                SDL_SetRelativeMouseMode(SDL_FALSE);
            }
            recomp_overlay_toggle();
            continue;
        }
        if (recomp_controller_handle_event(&ev)) {
            if (g_mmb_rotating || g_rmb_panning || g_rmb_down) {
                g_mmb_rotating = false;
                g_rmb_panning = false;
                g_rmb_down = false;
                SDL_SetRelativeMouseMode(SDL_FALSE);
            }
            continue;
        }
        if (recomp_overlay_process_event(&ev)) {
            continue;
        }
        switch (ev.type) {
            case SDL_QUIT:
                push_win_msg(0x0010u /* WM_CLOSE */, 0, 0);
                push_win_msg(0x0012u /* WM_QUIT */, 0, 0);
                win32_request_quit();
                break;
            case SDL_KEYDOWN:
            case SDL_KEYUP: {
                bool down = (ev.type == SDL_KEYDOWN);
                if (down && ev.key.keysym.scancode == SDL_SCANCODE_F4 &&
                    (ev.key.keysym.mod & KMOD_ALT)) {
                    push_win_msg(0x0010u /* WM_CLOSE */, 0, 0);
                    push_win_msg(0x0012u /* WM_QUIT */, 0, 0);
                    win32_request_quit();
                    break;
                }
                if (down && !ev.key.repeat &&
                    (ev.key.keysym.scancode == SDL_SCANCODE_F11 ||
                     (ev.key.keysym.scancode == SDL_SCANCODE_RETURN && (ev.key.keysym.mod & KMOD_ALT)))) {
                    if (g_sdl_window) {
                        uint32_t flags = SDL_GetWindowFlags(g_sdl_window);
                        bool is_fs = (flags & (SDL_WINDOW_FULLSCREEN | SDL_WINDOW_FULLSCREEN_DESKTOP)) != 0;
                        SDL_SetWindowFullscreen(g_sdl_window, is_fs ? 0u : SDL_WINDOW_FULLSCREEN_DESKTOP);
                        SDL_ShowCursor(SDL_DISABLE);
                    }
                    break;
                }
                uint8_t dik = sdl_scancode_to_dik(ev.key.keysym.scancode);
                uint8_t vk  = sdl_sym_to_vk(ev.key.keysym.sym);
                if (dik) {
                    g_dik_keys[dik] = down ? 0x80u : 0x00u;
                    if (!ev.key.repeat) push_di_event(false, dik, down ? 0x80u : 0x00u);
                }
                if (vk)  g_vk_keys[vk]   = down ? 0x80u : 0x00u;
                if (vk)  push_win_msg(down ? 0x0100u : 0x0101u, vk, ((uint32_t)dik << 16) | 1u);
                if (down && (vk == 0x08u || vk == 0x09u || vk == 0x0Du || vk == 0x1Bu)) {
                    push_win_msg(0x0102u /* WM_CHAR */, vk, ((uint32_t)dik << 16) | 1u);
                }
                break;
            }
            case SDL_TEXTINPUT: {
                for (const unsigned char *p = (const unsigned char *)ev.text.text; *p; p++) {
                    if (*p >= 0x20u && *p < 0x7Fu) {
                        push_win_msg(0x0102u /* WM_CHAR */, (uint32_t)*p, 1u);
                    }
                }
                break;
            }
            case SDL_WINDOWEVENT:
                if (ev.window.event == SDL_WINDOWEVENT_CLOSE) {
                    push_win_msg(0x0010u /* WM_CLOSE */, 0, 0);
                    push_win_msg(0x0012u /* WM_QUIT */, 0, 0);
                    win32_request_quit();
                } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_GAINED ||
                           ev.window.event == SDL_WINDOWEVENT_ENTER) {
                    if (!recomp_overlay_is_open()) SDL_ShowCursor(SDL_DISABLE);
                    push_win_msg(0x001Cu /* WM_ACTIVATEAPP */, 1, 0);
                    push_win_msg(0x0007u /* WM_SETFOCUS */, 0, 0);
                } else if (ev.window.event == SDL_WINDOWEVENT_FOCUS_LOST) {
                    if (g_mmb_rotating || g_rmb_panning || g_rmb_down) {
                        g_mmb_rotating = false;
                        g_rmb_panning = false;
                        g_rmb_down = false;
                        SDL_SetRelativeMouseMode(SDL_FALSE);
                    }
                }
                break;
            case SDL_MOUSEMOTION: {
                if (g_mmb_rotating) {
                    g_cam_rot_dx += ev.motion.xrel;
                    g_cam_rot_dy += ev.motion.yrel;
                    break;
                }
                if (g_rmb_panning) {
                    g_cam_pan_dx += ev.motion.xrel;
                    g_cam_pan_dy += ev.motion.yrel;
                    break;
                }
                if (g_rmb_down) {
                    int32_t dist = abs(ev.motion.x - g_rmb_start_x) + abs(ev.motion.y - g_rmb_start_y);
                    if (dist >= 6) {
                        g_rmb_panning = true;
                        g_cam_pan_dx += (ev.motion.x - g_rmb_start_x);
                        g_cam_pan_dy += (ev.motion.y - g_rmb_start_y);
                        SDL_SetRelativeMouseMode(SDL_TRUE);
                    }
                    break;
                }
                if (g_ignore_warp_motion) {
                    g_ignore_warp_motion = false;
                    break;
                }
                int32_t nx = (int32_t)(((int64_t)ev.motion.x - vp_x) * (int64_t)g_input_fb_w / vp_w);
                int32_t ny = (int32_t)(((int64_t)ev.motion.y - vp_y) * (int64_t)g_input_fb_h / vp_h);
                if (nx < 0) nx = 0; else if (nx >= (int32_t)g_input_fb_w) nx = (int32_t)g_input_fb_w - 1;
                if (ny < 0) ny = 0; else if (ny >= (int32_t)g_input_fb_h) ny = (int32_t)g_input_fb_h - 1;
                int32_t dx = nx - g_mouse_x;
                int32_t dy = ny - g_mouse_y;
                g_mouse_dx += dx;
                g_mouse_dy += dy;
                if (dx) push_di_event(true, 0u /* DIMOFS_X */, (uint32_t)dx);
                if (dy) push_di_event(true, 4u /* DIMOFS_Y */, (uint32_t)dy);
                g_mouse_x = nx;
                g_mouse_y = ny;
                recomp_controller_sync_cursor(nx, ny);
                uint32_t wp = (g_mouse_btn[0] ? 1u : 0u) | (g_mouse_btn[1] ? 2u : 0u) | (g_mouse_btn[2] ? 16u : 0u);
                uint32_t lp = ((uint32_t)(ny & 0xFFFF) << 16) | (uint32_t)(nx & 0xFFFF);
                push_win_msg(0x0200u /* WM_MOUSEMOVE */, wp, lp);
                break;
            }
            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP: {
                bool down = (ev.type == SDL_MOUSEBUTTONDOWN);
                if (ev.button.button == SDL_BUTTON_MIDDLE && g_recomp_cfg.mmb_rotate) {
                    if (down) {
                        if (!g_mmb_rotating) {
                            g_mmb_rotating = true;
                            g_mmb_saved_x = ev.button.x;
                            g_mmb_saved_y = ev.button.y;
                            g_cam_rot_dx = 0;
                            g_cam_rot_dy = 0;
                            SDL_SetRelativeMouseMode(SDL_TRUE);
                        }
                    } else if (g_mmb_rotating) {
                        g_mmb_rotating = false;
                        SDL_SetRelativeMouseMode(SDL_FALSE);
                        if (g_sdl_window) {
                            g_ignore_warp_motion = true;
                            SDL_WarpMouseInWindow(g_sdl_window, g_mmb_saved_x, g_mmb_saved_y);
                        }
                        SDL_ShowCursor(SDL_DISABLE);
                    }
                    break;
                }
                if (ev.button.button == SDL_BUTTON_RIGHT && (g_recomp_cfg.rmb_pan || g_rmb_panning || g_rmb_down)) {
                    if (down) {
                        g_rmb_down = true;
                        g_rmb_panning = false;
                        g_rmb_start_x = ev.button.x;
                        g_rmb_start_y = ev.button.y;
                        g_cam_pan_dx = 0;
                        g_cam_pan_dy = 0;
                    } else if (g_rmb_panning) {
                        g_rmb_panning = false;
                        g_rmb_down = false;
                        SDL_SetRelativeMouseMode(SDL_FALSE);
                        if (g_sdl_window) {
                            g_ignore_warp_motion = true;
                            SDL_WarpMouseInWindow(g_sdl_window, g_rmb_start_x, g_rmb_start_y);
                        }
                        SDL_ShowCursor(SDL_DISABLE);
                    } else if (g_rmb_down) {
                        g_rmb_down = false;
                        /* Short RMB click: deliver normal right-click (slap / drop / cancel) */
                        uint32_t lp = ((uint32_t)(g_mouse_y & 0xFFFF) << 16) | (uint32_t)(g_mouse_x & 0xFFFF);
                        g_mouse_btn[1] = 0x80u;
                        push_di_event(true, 13u /* DIMOFS_BUTTON1 */, 0x80u);
                        push_win_msg(0x0204u /* WM_RBUTTONDOWN */, 2u, lp);
                        g_rmb_click_release_until = SDL_GetTicks() + 40u;
                    }
                    break;
                }
                int32_t nx = (int32_t)(((int64_t)ev.button.x - vp_x) * (int64_t)g_input_fb_w / vp_w);
                int32_t ny = (int32_t)(((int64_t)ev.button.y - vp_y) * (int64_t)g_input_fb_h / vp_h);
                if (nx < 0) nx = 0; else if (nx >= (int32_t)g_input_fb_w) nx = (int32_t)g_input_fb_w - 1;
                if (ny < 0) ny = 0; else if (ny >= (int32_t)g_input_fb_h) ny = (int32_t)g_input_fb_h - 1;
                int32_t bdx = nx - g_mouse_x;
                int32_t bdy = ny - g_mouse_y;
                if (bdx) { g_mouse_dx += bdx; push_di_event(true, 0u /* DIMOFS_X */, (uint32_t)bdx); }
                if (bdy) { g_mouse_dy += bdy; push_di_event(true, 4u /* DIMOFS_Y */, (uint32_t)bdy); }
                g_mouse_x = nx;
                g_mouse_y = ny;
                recomp_controller_sync_cursor(nx, ny);
                uint32_t lp = ((uint32_t)(ny & 0xFFFF) << 16) | (uint32_t)(nx & 0xFFFF);
                if (ev.button.button == SDL_BUTTON_LEFT) {
                    g_mouse_btn[0] = down ? 0x80u : 0x00u;
                    push_di_event(true, 12u /* DIMOFS_BUTTON0 */, down ? 0x80u : 0x00u);
                    push_win_msg(down ? 0x0201u : 0x0202u, down ? 1u : 0u, lp);
                } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                    g_mouse_btn[1] = down ? 0x80u : 0x00u;
                    push_di_event(true, 13u /* DIMOFS_BUTTON1 */, down ? 0x80u : 0x00u);
                    push_win_msg(down ? 0x0204u : 0x0205u, down ? 2u : 0u, lp);
                }
                break;
            }
            case SDL_MOUSEWHEEL:
                if (ev.wheel.y) {
                    int32_t dz = ev.wheel.y * 120; /* standard WHEEL_DELTA */
                    g_mouse_dz += dz;
                    push_di_event(true, 8u /* DIMOFS_Z */, (uint32_t)dz);
                    uint32_t wp = ((uint32_t)(int16_t)dz << 16) |
                                  (g_mouse_btn[0] ? 1u : 0u) | (g_mouse_btn[1] ? 2u : 0u);
                    uint32_t lp = ((uint32_t)(g_mouse_y & 0xFFFF) << 16) | (uint32_t)(g_mouse_x & 0xFFFF);
                    push_win_msg(0x020Au /* WM_MOUSEWHEEL */, wp, lp);

                    /* Map mouse wheel to DK2 native camera zoom keys (Home = zoom in, End = zoom out) */
                    if (g_recomp_cfg.wheel_zoom) {
                        uint8_t dik = (ev.wheel.y > 0) ? 0xC7u /* DIK_HOME */ : 0xCFu /* DIK_END */;
                        uint8_t vk  = (ev.wheel.y > 0) ? 0x24u /* VK_HOME  */ : 0x23u /* VK_END  */;
                        if (g_wheel_zoom_dik && g_wheel_zoom_dik != dik) {
                            g_dik_keys[g_wheel_zoom_dik] = 0x00u;
                            g_vk_keys[g_wheel_zoom_vk]   = 0x00u;
                            push_di_event(false, g_wheel_zoom_dik, 0x00u);
                            push_win_msg(0x0101u, g_wheel_zoom_vk, ((uint32_t)g_wheel_zoom_dik << 16) | 1u);
                            g_wheel_zoom_dik = 0;
                        }
                        if (g_wheel_zoom_dik != dik) {
                            g_dik_keys[dik] = 0x80u;
                            g_vk_keys[vk]   = 0x80u;
                            push_di_event(false, dik, 0x80u);
                            push_win_msg(0x0100u, vk, ((uint32_t)dik << 16) | 1u);
                            g_wheel_zoom_dik = dik;
                            g_wheel_zoom_vk  = vk;
                        }
                        uint32_t notches = (uint32_t)(ev.wheel.y > 0 ? ev.wheel.y : -ev.wheel.y);
                        g_wheel_zoom_until = SDL_GetTicks() + notches * 120u;
                    }
                }
                break;
            default:
                break;
        }
    }
}

void win32_input_copy_dik_state(uint8_t out_256[256]) {
    win32_pump_sdl_events();
    memcpy(out_256, g_dik_keys, 256);
}

int32_t win32_cursor_ref_dim(int32_t sw, int32_t sh, bool is_height) {
    recomp_config_init();
    (void)sw;
    double sc = (double)g_recomp_cfg.cursor_scale;
    if (sc <= 0.0) {
        /* Default: cap auto-scale at 1.5x (960x720 ref) so cursors stay proportional at 1080p/1440p/4K */
        sc = (double)sh / 480.0;
        if (sc > 1.5) sc = 1.5;
        if (sc < 1.0) sc = 1.0;
    } else {
        if (sc < 0.5) sc = 0.5;
        if (sc > 4.0) sc = 4.0;
    }
    return is_height ? (int32_t)(480.0 * sc + 0.5) : (int32_t)(640.0 * sc + 0.5);
}

void win32_input_inject_key(uint8_t dik, uint8_t vk, bool down) {
    if (dik) {
        g_dik_keys[dik] = down ? 0x80u : 0x00u;
        push_di_event(false, dik, down ? 0x80u : 0x00u);
    }
    if (vk) {
        g_vk_keys[vk] = down ? 0x80u : 0x00u;
        push_win_msg(down ? 0x0100u : 0x0101u, vk, ((uint32_t)dik << 16) | 1u);
    }
}

void win32_input_inject_mouse_button(int button_idx, bool down) {
    uint32_t lp = ((uint32_t)(g_mouse_y & 0xFFFF) << 16) | (uint32_t)(g_mouse_x & 0xFFFF);
    if (button_idx == 0) {
        g_mouse_btn[0] = down ? 0x80u : 0x00u;
        push_di_event(true, 12u /* DIMOFS_BUTTON0 */, down ? 0x80u : 0x00u);
        push_win_msg(down ? 0x0201u /* WM_LBUTTONDOWN */ : 0x0202u /* WM_LBUTTONUP */, down ? 1u : 0u, lp);
    } else if (button_idx == 1) {
        g_mouse_btn[1] = down ? 0x80u : 0x00u;
        push_di_event(true, 13u /* DIMOFS_BUTTON1 */, down ? 0x80u : 0x00u);
        push_win_msg(down ? 0x0204u /* WM_RBUTTONDOWN */ : 0x0205u /* WM_RBUTTONUP */, down ? 2u : 0u, lp);
    }
}

void win32_input_inject_mouse_move_abs(int32_t nx, int32_t ny) {
    if (nx < 0) nx = 0; else if (nx >= (int32_t)g_input_fb_w) nx = (int32_t)g_input_fb_w - 1;
    if (ny < 0) ny = 0; else if (ny >= (int32_t)g_input_fb_h) ny = (int32_t)g_input_fb_h - 1;
    int32_t dx = nx - g_mouse_x;
    int32_t dy = ny - g_mouse_y;
    if (dx == 0 && dy == 0) return;
    g_mouse_dx += dx;
    g_mouse_dy += dy;
    if (dx) push_di_event(true, 0u /* DIMOFS_X */, (uint32_t)dx);
    if (dy) push_di_event(true, 4u /* DIMOFS_Y */, (uint32_t)dy);
    g_mouse_x = nx;
    g_mouse_y = ny;
    uint32_t wp = (g_mouse_btn[0] ? 1u : 0u) | (g_mouse_btn[1] ? 2u : 0u) | (g_mouse_btn[2] ? 16u : 0u);
    uint32_t lp = ((uint32_t)(ny & 0xFFFF) << 16) | (uint32_t)(nx & 0xFFFF);
    push_win_msg(0x0200u /* WM_MOUSEMOVE */, wp, lp);
}

void win32_input_inject_mouse_move_rel(int32_t dx, int32_t dy) {
    if (dx == 0 && dy == 0) return;
    g_mouse_dx += dx;
    g_mouse_dy += dy;
    if (dx) push_di_event(true, 0u /* DIMOFS_X */, (uint32_t)dx);
    if (dy) push_di_event(true, 4u /* DIMOFS_Y */, (uint32_t)dy);
    int32_t nx = g_mouse_x + dx;
    int32_t ny = g_mouse_y + dy;
    if (nx < 0) nx = 0; else if (nx >= (int32_t)g_input_fb_w) nx = (int32_t)g_input_fb_w - 1;
    if (ny < 0) ny = 0; else if (ny >= (int32_t)g_input_fb_h) ny = (int32_t)g_input_fb_h - 1;
    g_mouse_x = nx;
    g_mouse_y = ny;
    uint32_t wp = (g_mouse_btn[0] ? 1u : 0u) | (g_mouse_btn[1] ? 2u : 0u) | (g_mouse_btn[2] ? 16u : 0u);
    uint32_t lp = ((uint32_t)(ny & 0xFFFF) << 16) | (uint32_t)(nx & 0xFFFF);
    push_win_msg(0x0200u /* WM_MOUSEMOVE */, wp, lp);
}

void win32_input_consume_mouse(int32_t *dx, int32_t *dy, int32_t *dz, uint8_t buttons[4]) {
    win32_pump_sdl_events();
    *dx = g_mouse_dx; g_mouse_dx = 0;
    *dy = g_mouse_dy; g_mouse_dy = 0;
    *dz = g_mouse_dz; g_mouse_dz = 0;
    memcpy(buttons, g_mouse_btn, 4);
}

void win32_input_get_cursor(int32_t *x, int32_t *y) {
    win32_pump_sdl_events();
    *x = g_mouse_x;
    *y = g_mouse_y;
}

uint32_t win32_input_pop_di_events(bool is_mouse, uint32_t max_items, bool peek_only,
                                   uint32_t *out_ofs, uint32_t *out_data, uint32_t *out_ts, uint32_t *out_seq) {
    win32_pump_sdl_events();
    DiEvent *q = is_mouse ? g_di_mouse_q : g_di_kbd_q;
    uint32_t *head = is_mouse ? &g_di_mouse_head : &g_di_kbd_head;
    uint32_t *tail = is_mouse ? &g_di_mouse_tail : &g_di_kbd_tail;
    uint32_t idx = *head;
    uint32_t n = 0;
    while (idx != *tail && n < max_items) {
        if (out_ofs)  out_ofs[n]  = q[idx].ofs;
        if (out_data) out_data[n] = q[idx].data;
        if (out_ts)   out_ts[n]   = q[idx].ts;
        if (out_seq)  out_seq[n]  = q[idx].seq;
        idx = (idx + 1u) % DI_Q_CAP;
        n++;
    }
    if (!peek_only) *head = idx;
    return n;
}

static void apply_camera_rotation(CpuState *c, int32_t rdx, int32_t rdy, double sens) {
    if (!g_dk2_camera_va || (rdx == 0 && rdy == 0) ||
        g_dk2_camera_va + 0xe00u > c->mem_size) return;
    if (sens < 0.2) sens = 0.2;
    if (sens > 10.0) sens = 10.0;
    int16_t dyaw   = (int16_t)(-rdx * sens);
    int16_t droll  = 0;
    int16_t dpitch = (int16_t)(-rdy * sens * 0.6);
    if (dyaw != 0 || dpitch != 0) {
        uint32_t saved_esp = c->esp;
        c->esp -= 12u;
        uint32_t p_yaw   = c->esp;
        uint32_t p_roll  = c->esp + 4u;
        uint32_t p_pitch = c->esp + 8u;
        /* CCamera::addRotation (0x00449d40) expects 11-bit modular angles (0..2047) */
        mem_w16(c, p_yaw,   (uint16_t)((uint32_t)dyaw   & 0x07FFu));
        mem_w16(c, p_roll,  (uint16_t)((uint32_t)droll  & 0x07FFu));
        mem_w16(c, p_pitch, (uint16_t)((uint32_t)dpitch & 0x07FFu));
        /* Temporarily unlock pitch flag (bit 0x04) in standard overhead camera modes */
        uint8_t flags_orig = mem_r8(c, g_dk2_camera_va + 0xd92u);
        uint32_t mode = mem_r32(c, g_dk2_camera_va + 0xda8u);
        bool unlock_pitch = (mode != 2u && mode != 10u && mode != 11u);
        if (unlock_pitch) mem_w8(c, g_dk2_camera_va + 0xd92u, (uint8_t)(flags_orig & ~0x04u));
        cpu_push32(c, p_pitch);
        cpu_push32(c, p_roll);
        cpu_push32(c, p_yaw);
        c->ecx = g_dk2_camera_va;
        cpu_push32(c, 0xDEAD0009u);
        recomp_call_indirect(c, 0x00449d40u);
        if (unlock_pitch) mem_w8(c, g_dk2_camera_va + 0xd92u, flags_orig);
        c->esp = saved_esp;
    }
}

static void apply_camera_pan(CpuState *c, int32_t pdx, int32_t pdy, double sens) {
    if (!g_dk2_camera_va || (pdx == 0 && pdy == 0) ||
        g_dk2_camera_va + 0xe00u > c->mem_size) return;
    if (sens < 0.1) sens = 0.1;
    if (sens > 10.0) sens = 10.0;
    uint32_t yaw = (uint32_t)(mem_r16(c, g_dk2_camera_va + 0xd84u) & 0x07FFu);
    int32_t sin_v = (int32_t)mem_r32(c, 0x006c1488u + yaw * 4u);
    int32_t cos_v = (int32_t)mem_r32(c, 0x006c1c88u + yaw * 4u);
    int32_t zoom  = (int32_t)mem_r32(c, g_dk2_camera_va + 0xd80u);
    if (zoom < 16384) zoom = 16384;
    /* Screen-plane delta rotated by camera yaw and scaled by zoom distance */
    double scale = ((double)zoom / 8192.0) * 10.0 * sens;
    int32_t ix = (int32_t)(pdx * scale);
    int32_t iy = (int32_t)(pdy * scale);
    int32_t wx = (int32_t)(((int64_t)ix * cos_v - (int64_t)iy * sin_v) >> 16);
    int32_t wy = (int32_t)(((int64_t)iy * cos_v + (int64_t)ix * sin_v) >> 16);
    if (wx != 0 || wy != 0) {
        uint32_t saved_esp = c->esp;
        c->esp -= 12u;
        uint32_t p_vec = c->esp;
        mem_w32(c, p_vec + 0u, (uint32_t)wx);
        mem_w32(c, p_vec + 4u, (uint32_t)wy);
        mem_w32(c, p_vec + 8u, 0u);
        cpu_push32(c, p_vec);
        c->ecx = g_dk2_camera_va;
        cpu_push32(c, 0xDEAD000Au);
        recomp_call_indirect(c, 0x00449bd0u);
        c->esp = saved_esp;
    }
}

static void apply_camera_zoom(CpuState *c, int32_t zoom_thousandths) {
    if (!g_dk2_camera_va || zoom_thousandths == 0 ||
        g_dk2_camera_va + 0xe00u > c->mem_size) return;
    int32_t cur_zoom = (int32_t)mem_r32(c, g_dk2_camera_va + 0xd80u);
    if (cur_zoom < 16384) cur_zoom = 16384;
    int32_t delta = (int32_t)(((int64_t)cur_zoom * (int64_t)zoom_thousandths) / 1000);
    if (delta == 0) delta = (zoom_thousandths > 0) ? 1 : -1;
    uint32_t saved_esp = c->esp;
    cpu_push32(c, (uint32_t)delta);
    c->ecx = g_dk2_camera_va;
    cpu_push32(c, 0xDEAD000Bu);
    recomp_call_indirect(c, 0x00449ca0u);
    c->esp = saved_esp;
}

void win32_input_pump_listeners(CpuState *c) {
    static bool s_in_input_pump = false;
    if (s_in_input_pump || !c || !c->mem) return;
    const uint32_t disp = 0x0079cfa0u;
    if (disp + 0x40u > c->mem_size) return;

    s_in_input_pump = true;
    uint32_t saved_eax = c->eax, saved_ecx = c->ecx, saved_edx = c->edx;
    uint32_t saved_ebx = c->ebx, saved_esi = c->esi, saved_edi = c->edi;
    uint32_t saved_ebp = c->ebp, saved_eip = c->eip;

    /* 0. Tick SDL2 game controller before pumping DI listeners (zero-frame latency) */
    bool is_possession = false;
    bool rts_camera_free = false;
    if (g_dk2_camera_va && g_dk2_camera_va + 0xe00u <= c->mem_size) {
        uint32_t mode  = mem_r32(c, g_dk2_camera_va + 0xda8u);
        uint8_t  flags = mem_r8(c, g_dk2_camera_va + 0xd92u);
        uint32_t anim  = mem_r32(c, g_dk2_camera_va + 0xdd8u);
        is_possession = (mode == 2u || mode == 10u || mode == 11u);
        rts_camera_free = !is_possession && mode != 0u && mode != 7u && mode != 18u &&
                          ((flags & 0x40u) == 0u) && (anim == 0u);
    }
    int32_t pad_pan_dx = 0, pad_pan_dy = 0;
    int32_t pad_rot_dx = 0, pad_rot_dy = 0;
    int32_t pad_zoom_delta = 0;
    recomp_controller_tick(g_input_fb_w, g_input_fb_h, is_possession, rts_camera_free,
                           &pad_pan_dx, &pad_pan_dy, &pad_rot_dx, &pad_rot_dy, &pad_zoom_delta);

    /* 1. Process pending add/remove listener command (normally done by thread 0x005da3e0) */
    uint32_t cmd = mem_r32(c, disp + 0x04u);
    if (cmd == 1u || cmd == 2u) {
        c->ecx = disp;
        cpu_push32(c, 0xDEAD0007u);
        recomp_call_indirect(c, 0x005da3f0u);
        mem_w32(c, disp + 0x04u, 0u);
    }

    /* 2. Pump all registered DirectInput listeners (keyboard & mouse GetDeviceData) */
    uint32_t beg = mem_r32(c, disp + 0x38u);
    uint32_t end = mem_r32(c, disp + 0x3cu);
    if (beg && end > beg && end <= c->mem_size && (end - beg) <= 64u * 4u) {
        for (uint32_t p = beg; p + 4u <= end; p += 4u) {
            uint32_t obj = mem_r32(c, p);
            if (obj >= 0x00400000u && obj + 4u <= c->mem_size) {
                uint32_t vt = mem_r32(c, obj);
                if (vt >= 0x00400000u && vt + 0x10u <= c->mem_size) {
                    uint32_t fn = mem_r32(c, vt + 0x0cu);
                    if (fn >= 0x00400000u && fn < 0x00700000u) {
                        c->ecx = obj;
                        cpu_push32(c, 0xDEAD0008u);
                        recomp_call_indirect(c, fn);
                    }
                }
            }
        }
    }

    /* 3. Apply modern middle-mouse-button & controller camera rotation via CCamera::addRotation */
    if (g_cam_rot_dx != 0 || g_cam_rot_dy != 0) {
        int32_t rdx = g_cam_rot_dx, rdy = g_cam_rot_dy;
        g_cam_rot_dx = 0; g_cam_rot_dy = 0;
        apply_camera_rotation(c, rdx, rdy, (double)g_recomp_cfg.rot_sens);
    }
    if (pad_rot_dx != 0 || pad_rot_dy != 0) {
        apply_camera_rotation(c, pad_rot_dx, pad_rot_dy, 1.5);
    }

    /* 4. Apply modern right-mouse-button & controller camera panning via CCamera::addPosition */
    if (g_cam_pan_dx != 0 || g_cam_pan_dy != 0) {
        int32_t pdx = g_cam_pan_dx, pdy = g_cam_pan_dy;
        g_cam_pan_dx = 0; g_cam_pan_dy = 0;
        apply_camera_pan(c, pdx, pdy, (double)g_recomp_cfg.pan_sens);
    }
    if (pad_pan_dx != 0 || pad_pan_dy != 0) {
        apply_camera_pan(c, pad_pan_dx, pad_pan_dy, 1.0);
    }

    /* 5. Apply smooth controller camera zoom via CCamera::addZoom */
    if (pad_zoom_delta != 0) {
        apply_camera_zoom(c, pad_zoom_delta);
    }

    c->eax = saved_eax; c->ecx = saved_ecx; c->edx = saved_edx;
    c->ebx = saved_ebx; c->esi = saved_esi; c->edi = saved_edi;
    c->ebp = saved_ebp; c->eip = saved_eip;
    s_in_input_pump = false;
}

void win32_destroy_sdl_window(void) {
    if (g_sdl_window) {
        SDL_DestroyWindow(g_sdl_window);
        g_sdl_window = NULL;
    }
}

void *win32_ensure_sdl_window(const char *title, int width, int height) {
    recomp_config_init();
    if (!g_sdl_window) {
        if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER) == 0) {
            recomp_controller_init();
            bool use_vk = vk_renderer_is_enabled();
            const char *win_title = (title && title[0]) ? title : "Dungeon Keeper II (dk2-recomp)";
            int win_w = width > 0 ? width : 1024;
            int win_h = height > 0 ? height : 768;

            if (use_vk) {
                g_sdl_window = SDL_CreateWindow(
                    win_title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                    win_w, win_h, SDL_WINDOW_VULKAN | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
                if (!g_sdl_window) {
                    LOG_WARN("win32-ui", "SDL_WINDOW_VULKAN failed (%s), falling back to OpenGL",
                             SDL_GetError());
                    vk_renderer_set_enabled(false);
                    use_vk = false;
                }
            }
            if (!use_vk) {
                SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
                SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
                int req_msaa = 4;
                const char *env_msaa = getenv("DK2_MSAA");
                if (env_msaa && *env_msaa) req_msaa = atoi(env_msaa);
                if (req_msaa > 1) {
                    SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, 1);
                    SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, req_msaa);
                }
                Uint32 wflags = SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE;
                g_sdl_window = SDL_CreateWindow(
                    win_title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                    win_w, win_h, wflags);
                if (!g_sdl_window) {
                    /* Retry without MSAA if driver/visual rejected multisample buffers */
                    SDL_GL_SetAttribute(SDL_GL_MULTISAMPLEBUFFERS, 0);
                    SDL_GL_SetAttribute(SDL_GL_MULTISAMPLESAMPLES, 0);
                    g_sdl_window = SDL_CreateWindow(
                        win_title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                        win_w, win_h, wflags);
                }
            }
            if (g_sdl_window) {
                const char *fs_env = getenv("DK2_FULLSCREEN");
                if (fs_env && strcmp(fs_env, "1") == 0) {
                    SDL_SetWindowFullscreen(g_sdl_window, SDL_WINDOW_FULLSCREEN_DESKTOP);
                }
                SDL_ShowCursor(SDL_DISABLE);
                SDL_StartTextInput();
            }
        }
    } else if (width > 0 && height > 0) {
        int cur_w = 0, cur_h = 0;
        SDL_GetWindowSize(g_sdl_window, &cur_w, &cur_h);
        if (cur_w != width || cur_h != height) {
            SDL_SetWindowSize(g_sdl_window, width, height);
        }
    }
    return (void *)g_sdl_window;
}

static const char *guest_cstr(const CpuState *c, uint32_t va) {
    if (va == 0 || va >= c->mem_size) return "";
    return (const char *)(c->mem + va);
}

static inline uint32_t stdcall_arg(const CpuState *c, uint32_t idx) {
    return mem_r32(c, c->esp + 4u + idx * 4u);
}

static inline void stdcall_ret(CpuState *c, uint32_t nargs, uint32_t retval) {
    c->eip = cpu_pop32(c);
    c->esp += nargs * 4u;
    c->eax = retval;
}

/* =========================================================================
 * Persistent Win32 Registry HLE (ADVAPI32)
 * Stores DK2 campaign progress, player profile, and settings in dk2_registry.ini
 * while keeping launcher/env-controlled display & path settings synced.
 * ========================================================================= */

#define REG_HANDLE_BASE 0x00003100u
#define REG_MAX_HANDLES 256

typedef struct {
    bool used;
    char path[512];
} RegHandle;

typedef struct {
    char     *key_path;
    char     *val_name;
    uint32_t  type;
    uint8_t  *data;
    uint32_t  size;
} RegEntry;

static RegHandle g_reg_handles[REG_MAX_HANDLES];
static char    **g_reg_keys       = NULL;
static size_t    g_reg_key_count  = 0;
static size_t    g_reg_key_cap    = 0;
static RegEntry *g_reg_vals       = NULL;
static size_t    g_reg_val_count  = 0;
static size_t    g_reg_val_cap    = 0;
static bool      g_reg_loaded     = false;
static char      g_reg_file_path[1024] = {0};

static void reg_mkdir_p(const char *dir) {
    if (!dir || !dir[0]) return;
    char tmp[1024];
    size_t len = strlen(dir);
    if (len >= sizeof(tmp)) return;
    memcpy(tmp, dir, len + 1);
    while (len > 1 && (tmp[len - 1] == '/' || tmp[len - 1] == '\\')) tmp[--len] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = '\0';
            if (tmp[0] && !(strlen(tmp) == 2 && tmp[1] == ':')) DK2_UI_MKDIR(tmp);
            *p = saved;
        }
    }
    DK2_UI_MKDIR(tmp);
}

static void reg_get_file_path(char *out, size_t cap) {
    const char *env = getenv("RECOMPLAUNCHER_DATA");
    if (env && env[0]) {
        snprintf(out, cap, "%s/dk2_registry.ini", env);
        return;
    }
#ifdef _WIN32
    env = getenv("APPDATA");
    if (env && env[0]) {
        snprintf(out, cap, "%s\\dk2-recomp\\dk2_registry.ini", env);
        return;
    }
#endif
    env = getenv("XDG_CONFIG_HOME");
    if (env && env[0]) {
        snprintf(out, cap, "%s/dk2-recomp/dk2_registry.ini", env);
        return;
    }
    env = getenv("HOME");
    if (!env || !env[0]) env = getenv("USERPROFILE");
    if (env && env[0]) {
        snprintf(out, cap, "%s/.config/dk2-recomp/dk2_registry.ini", env);
        return;
    }
    snprintf(out, cap, "dk2_registry.ini");
}

static bool reg_str_ends_with_ci(const char *s, const char *suffix) {
    size_t sl = strlen(s), su = strlen(suffix);
    if (su > sl) return false;
    return strcasecmp(s + sl - su, suffix) == 0;
}

static bool reg_key_add_no_save(const char *path) {
    if (!path || !path[0]) return false;
    for (size_t i = 0; i < g_reg_key_count; i++) {
        if (strcasecmp(g_reg_keys[i], path) == 0) return false;
    }
    if (g_reg_key_count == g_reg_key_cap) {
        size_t ncap = g_reg_key_cap ? g_reg_key_cap * 2 : 32;
        char **nk = (char **)realloc(g_reg_keys, ncap * sizeof(char *));
        if (!nk) return false;
        g_reg_keys = nk;
        g_reg_key_cap = ncap;
    }
    g_reg_keys[g_reg_key_count++] = strdup(path);
    return true;
}

static RegEntry *reg_val_find(const char *key_path, const char *val_name) {
    const char *vn = val_name ? val_name : "";
    for (size_t i = 0; i < g_reg_val_count; i++) {
        if (strcasecmp(g_reg_vals[i].key_path, key_path) == 0 &&
            strcasecmp(g_reg_vals[i].val_name, vn) == 0) {
            return &g_reg_vals[i];
        }
    }
    return NULL;
}

static bool reg_val_set_no_save(const char *key_path, const char *val_name,
                                uint32_t type, const uint8_t *data, uint32_t size) {
    reg_key_add_no_save(key_path);
    const char *vn = val_name ? val_name : "";
    uint32_t store_size = size;
    if (type == 1u /* REG_SZ */) {
        /* Guarantee NUL termination for REG_SZ values */
        if (store_size == 0 || !data || data[store_size - 1] != '\0') {
            store_size = (data ? size : 0u) + 1u;
        }
    }
    uint8_t *buf = NULL;
    if (store_size > 0) {
        buf = (uint8_t *)calloc(1, store_size);
        if (!buf) return false;
        if (data && size > 0) memcpy(buf, data, size);
    }
    RegEntry *e = reg_val_find(key_path, vn);
    if (e) {
        free(e->data);
        e->type = type;
        e->data = buf;
        e->size = store_size;
        return true;
    }
    if (g_reg_val_count == g_reg_val_cap) {
        size_t ncap = g_reg_val_cap ? g_reg_val_cap * 2 : 64;
        RegEntry *nv = (RegEntry *)realloc(g_reg_vals, ncap * sizeof(RegEntry));
        if (!nv) { free(buf); return false; }
        g_reg_vals = nv;
        g_reg_val_cap = ncap;
    }
    RegEntry *ne = &g_reg_vals[g_reg_val_count++];
    ne->key_path = strdup(key_path);
    ne->val_name = strdup(vn);
    ne->type     = type;
    ne->data     = buf;
    ne->size     = store_size;
    return true;
}

static int hex_nibble(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}

static void reg_store_save(void) {
    if (!g_reg_file_path[0]) reg_get_file_path(g_reg_file_path, sizeof(g_reg_file_path));
    /* Ensure parent directory exists */
    const char *sep = strrchr(g_reg_file_path, '/');
    const char *bsep = strrchr(g_reg_file_path, '\\');
    if (bsep && (!sep || bsep > sep)) sep = bsep;
    if (sep && sep > g_reg_file_path) {
        char dir[1024];
        size_t dl = (size_t)(sep - g_reg_file_path);
        if (dl < sizeof(dir)) {
            memcpy(dir, g_reg_file_path, dl);
            dir[dl] = '\0';
            reg_mkdir_p(dir);
        }
    }

    char tmp_path[1100];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", g_reg_file_path);
    FILE *f = fopen(tmp_path, "wb");
    if (!f) return;

    for (size_t k = 0; k < g_reg_key_count; k++) {
        fprintf(f, "[%s]\n", g_reg_keys[k]);
        for (size_t i = 0; i < g_reg_val_count; i++) {
            const RegEntry *e = &g_reg_vals[i];
            if (strcasecmp(e->key_path, g_reg_keys[k]) != 0) continue;
            const char *vname = e->val_name[0] ? e->val_name : "@";
            if (e->type == 4u /* REG_DWORD */ && e->size == 4u && e->data) {
                uint32_t dw = (uint32_t)e->data[0] | ((uint32_t)e->data[1] << 8) |
                              ((uint32_t)e->data[2] << 16) | ((uint32_t)e->data[3] << 24);
                fprintf(f, "%s=dword:%08x\n", vname, dw);
            } else if (e->type == 1u /* REG_SZ */) {
                fprintf(f, "%s=sz:", vname);
                if (e->data) {
                    for (uint32_t b = 0; b < e->size && e->data[b] != '\0'; b++) {
                        uint8_t ch = e->data[b];
                        if (ch == '\\') fputs("\\\\", f);
                        else if (ch == '\n') fputs("\\n", f);
                        else if (ch == '\r') fputs("\\r", f);
                        else fputc((int)ch, f);
                    }
                }
                fputc('\n', f);
            } else {
                fprintf(f, "%s=hex(%u):", vname, e->type);
                for (uint32_t b = 0; b < e->size; b++) {
                    fprintf(f, "%02x", e->data ? e->data[b] : 0u);
                }
                fputc('\n', f);
            }
        }
        fputc('\n', f);
    }
    fflush(f);
    fclose(f);
#ifdef _WIN32
    remove(g_reg_file_path);
#endif
    rename(tmp_path, g_reg_file_path);
}

static void reg_store_init(void) {
    if (g_reg_loaded) return;
    g_reg_loaded = true;
    reg_get_file_path(g_reg_file_path, sizeof(g_reg_file_path));

    FILE *f = fopen(g_reg_file_path, "rb");
    if (!f) return;

    char cur_key[512] = {0};
    char line[8192];
    while (fgets(line, sizeof(line), f)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0 || line[0] == ';' || line[0] == '#') continue;
        if (line[0] == '[' && line[len - 1] == ']') {
            line[len - 1] = '\0';
            snprintf(cur_key, sizeof(cur_key), "%s", line + 1);
            reg_key_add_no_save(cur_key);
            continue;
        }
        if (!cur_key[0]) continue;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *vname = (strcmp(line, "@") == 0) ? "" : line;
        const char *rhs = eq + 1;

        if (strncmp(rhs, "dword:", 6) == 0) {
            uint32_t dw = (uint32_t)strtoul(rhs + 6, NULL, 16);
            uint8_t b[4] = {
                (uint8_t)(dw & 0xFFu), (uint8_t)((dw >> 8) & 0xFFu),
                (uint8_t)((dw >> 16) & 0xFFu), (uint8_t)((dw >> 24) & 0xFFu)
            };
            reg_val_set_no_save(cur_key, vname, 4u, b, 4u);
        } else if (strncmp(rhs, "sz:", 3) == 0) {
            const char *s = rhs + 3;
            char dec[4096];
            size_t di = 0;
            for (; *s && di + 1 < sizeof(dec); s++) {
                if (*s == '\\' && s[1]) {
                    s++;
                    if (*s == 'n') dec[di++] = '\n';
                    else if (*s == 'r') dec[di++] = '\r';
                    else dec[di++] = *s;
                } else {
                    dec[di++] = *s;
                }
            }
            dec[di] = '\0';
            reg_val_set_no_save(cur_key, vname, 1u, (const uint8_t *)dec, (uint32_t)(di + 1));
        } else if (strncmp(rhs, "hex(", 4) == 0) {
            char *rp = strchr(rhs + 4, ')');
            if (rp && rp[1] == ':') {
                uint32_t typ = (uint32_t)strtoul(rhs + 4, NULL, 10);
                const char *hex = rp + 2;
                size_t hlen = strlen(hex);
                uint32_t blen = (uint32_t)(hlen / 2);
                uint8_t *buf = blen ? (uint8_t *)malloc(blen) : NULL;
                if (!blen || buf) {
                    for (uint32_t i = 0; i < blen; i++) {
                        int hi = hex_nibble(hex[i * 2]);
                        int lo = hex_nibble(hex[i * 2 + 1]);
                        buf[i] = (uint8_t)(((hi >= 0 ? hi : 0) << 4) | (lo >= 0 ? lo : 0));
                    }
                    reg_val_set_no_save(cur_key, vname, typ, buf, blen);
                    free(buf);
                }
            }
        }
    }
    fclose(f);
    LOG_INFO("win32-reg", "Loaded %zu registry value(s) across %zu key(s) from '%s'",
             g_reg_val_count, g_reg_key_count, g_reg_file_path);
}

static const char *reg_resolve_handle_path(uint32_t hkey) {
    if (hkey == 0x80000000u) return "HKCR";
    if (hkey == 0x80000001u) return "HKCU";
    if (hkey == 0x80000002u) return "HKLM";
    if (hkey == 0x80000003u) return "HKU";
    if (hkey >= REG_HANDLE_BASE && hkey < REG_HANDLE_BASE + REG_MAX_HANDLES) {
        RegHandle *rh = &g_reg_handles[hkey - REG_HANDLE_BASE];
        if (rh->used) return rh->path;
    }
    return "HKCU";
}

static void reg_build_full_path(uint32_t parent_hkey, const char *subkey, char *out, size_t cap) {
    const char *base = reg_resolve_handle_path(parent_hkey);
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", base);
    if (subkey && subkey[0]) {
        const char *p = subkey;
        while (*p == '\\' || *p == '/') p++;
        if (*p) {
            size_t cur = strlen(tmp);
            if (cur + 1 < sizeof(tmp)) tmp[cur++] = '\\';
            bool prev_sep = true;
            for (; *p && cur + 1 < sizeof(tmp); p++) {
                char ch = (*p == '/') ? '\\' : *p;
                if (ch == '\\') {
                    if (!prev_sep) tmp[cur++] = '\\';
                    prev_sep = true;
                } else {
                    tmp[cur++] = ch;
                    prev_sep = false;
                }
            }
            while (cur > 0 && tmp[cur - 1] == '\\') cur--;
            tmp[cur] = '\0';
        }
    }
    snprintf(out, cap, "%s", tmp);
}

static bool reg_is_builtin_key(const char *full_path) {
    static const char *kBuiltins[] = {
        "SOFTWARE",
        "SOFTWARE\\Bullfrog Productions Ltd",
        "SOFTWARE\\Bullfrog Productions Ltd\\Dungeon Keeper II",
        "SOFTWARE\\Bullfrog Productions Ltd\\Dungeon Keeper II\\Configuration",
        "SOFTWARE\\Bullfrog Productions Ltd\\Dungeon Keeper II\\Configuration\\Video",
        "SOFTWARE\\Bullfrog Productions Ltd\\Dungeon Keeper II\\Configuration\\Game",
        "SOFTWARE\\Bullfrog Productions Ltd\\Dungeon Keeper II\\Configuration\\Player",
        "SOFTWARE\\Bullfrog Productions Ltd\\Dungeon Keeper II\\Configuration\\Sound",
        "SOFTWARE\\Bullfrog Productions Ltd\\Dungeon Keeper II\\Configuration\\Default",
    };
    const char *rel = strchr(full_path, '\\');
    if (!rel) return true; /* Root hive (HKCU / HKLM) */
    rel++;
    for (size_t i = 0; i < sizeof(kBuiltins) / sizeof(kBuiltins[0]); i++) {
        if (strcasecmp(rel, kBuiltins[i]) == 0) return true;
    }
    return false;
}

static bool reg_key_exists(const char *full_path) {
    if (reg_is_builtin_key(full_path)) return true;
    size_t flen = strlen(full_path);
    for (size_t i = 0; i < g_reg_key_count; i++) {
        if (strcasecmp(g_reg_keys[i], full_path) == 0) return true;
        /* Also treat any ancestor of an existing persisted key as existing */
        if (strncasecmp(g_reg_keys[i], full_path, flen) == 0 && g_reg_keys[i][flen] == '\\') {
            return true;
        }
    }
    return false;
}

static uint32_t reg_alloc_handle(const char *full_path) {
    for (uint32_t i = 0; i < REG_MAX_HANDLES; i++) {
        if (!g_reg_handles[i].used) {
            g_reg_handles[i].used = true;
            snprintf(g_reg_handles[i].path, sizeof(g_reg_handles[i].path), "%s", full_path);
            return REG_HANDLE_BASE + i;
        }
    }
    return 0;
}

/* Forced runtime overrides (synced with launcher / env vars like DK2_RES and Enhanced Water) */
static bool lookup_dk2_reg_forced_dword(const char *val_name, uint32_t *out) {
    static uint32_t s_res_w = 0, s_res_h = 0, s_mode_type = 3;
    if (s_res_w == 0) {
        s_res_w = 1024; s_res_h = 768; s_mode_type = 3;
        const char *env = getenv("DK2_RES");
        if (env && env[0]) {
            unsigned rw = 0, rh = 0;
            if (sscanf(env, "%ux%u", &rw, &rh) == 2 && rw >= 640 && rh >= 480 && rw <= 3840 && rh <= 2160) {
                s_res_w = rw;
                s_res_h = rh;
                if (rw <= 640) s_mode_type = 1;
                else if (rw <= 800) s_mode_type = 2;
                else if (rw <= 1024) s_mode_type = 3;
                else if (rw <= 1280 && rh <= 1024) s_mode_type = 4;
                else s_mode_type = 5;
            }
        }
    }
    if (strcasecmp(val_name, "Screen Width") == 0)                    { *out = s_res_w;     return true; }
    if (strcasecmp(val_name, "Screen Height") == 0)                   { *out = s_res_h;     return true; }
    if (strcasecmp(val_name, "Screen Mode Type") == 0)                { *out = s_mode_type; return true; }
    if (strcasecmp(val_name, "Screen Depth") == 0)                    { *out = 16;          return true; }
    if (strcasecmp(val_name, "Screen Hardware3D") == 0)               { *out = 1;           return true; }
    if (strcasecmp(val_name, "Screen Windowed") == 0)                 { *out = 0;           return true; }
    if (strcasecmp(val_name, "Screen Swap") == 0)                     { *out = 0;           return true; }
    if (strcasecmp(val_name, "Res 1024*768 Enabled") == 0)            { *out = 1;           return true; }
    if (strcasecmp(val_name, "Res 1280*1024 Enable") == 0)            { *out = 1;           return true; }
    if (strcasecmp(val_name, "Res 1600*1200 Enable") == 0)            { *out = 1;           return true; }
    if (strcasecmp(val_name, "Sine Wave Water") == 0) {
        recomp_config_init();
        bool vk_water = vk_renderer_is_enabled() &&
                        g_recomp_cfg.enhancements_enabled &&
                        g_recomp_cfg.vk_water_enabled;
        *out = vk_water ? 0 : 1;
        return true;
    }
    if (strcasecmp(val_name, "GUID Index") == 0)                      { *out = 0;           return true; }
    if (strcasecmp(val_name, "GUID Index Verified Working") == 0)     { *out = 1;           return true; }
    if (strcasecmp(val_name, "GUID Index Is Default") == 0)           { *out = 1;           return true; }
    if (strcasecmp(val_name, "Engine Id") == 0)                       { *out = 4;           return true; }
    if (strcasecmp(val_name, "ScrollSpeed") == 0) {
        const char *ss = getenv("DK2_SCROLL_SPEED");
        if (ss && atoi(ss) > 0) { *out = (uint32_t)atoi(ss); return true; }
    }
    return false;
}

/* Fallback defaults for DK2 registry values not yet saved to dk2_registry.ini */
static bool lookup_dk2_reg_default_dword(const char *key_path, const char *val_name, uint32_t *out) {
    if (strcasecmp(val_name, "Version Number") == 0) {
        if (reg_str_ends_with_ci(key_path, "\\Video"))         { *out = 4;  return true; }
        if (reg_str_ends_with_ci(key_path, "\\Game"))          { *out = 1;  return true; }
        if (reg_str_ends_with_ci(key_path, "\\Player"))        { *out = 11; return true; }
        if (reg_str_ends_with_ci(key_path, "\\Configuration")) { *out = 11; return true; }
        if (reg_str_ends_with_ci(key_path, "\\Sound"))         { *out = 2;  return true; }
        *out = 170; return true;
    }
    if (strcasecmp(val_name, "language") == 0)                        { *out = 9;           return true; }
    if (strcasecmp(val_name, "High Res Textures") == 0)               { *out = 1;           return true; }
    if (strcasecmp(val_name, "Texture Reduction Level") == 0)         { *out = 0;           return true; }
    if (strcasecmp(val_name, "PMesh Reduction Level") == 0)           { *out = 0;           return true; }
    if (strcasecmp(val_name, "HighWalls") == 0)                       { *out = 1;           return true; }
    if (strcasecmp(val_name, "Torture Details") == 0)                 { *out = 1;           return true; }
    if (strcasecmp(val_name, "Cheap Lighting") == 0)                  { *out = 0;           return true; }
    if (strcasecmp(val_name, "Translucent Water") == 0)               { *out = 1;           return true; }
    if (strcasecmp(val_name, "EnvironmentMapping") == 0)              { *out = 1;           return true; }
    if (strcasecmp(val_name, "Shadow Level") == 0)                    { *out = 4;           return true; }
    if (strcasecmp(val_name, "View Distance") == 0)                   { *out = 16;          return true; }
    if (strcasecmp(val_name, "Gamma Level") == 0)                     { *out = 4096;        return true; }
    if (strcasecmp(val_name, "Ambient Light") == 0)                   { *out = 512;         return true; }
    if (strcasecmp(val_name, "Should Draw Opt Background Alpha") == 0){ *out = 0;           return true; }
    if (strcasecmp(val_name, "Solid Blueprints") == 0)                { *out = 1;           return true; }
    if (strcasecmp(val_name, "Machine Spec Level") == 0)              { *out = 5;           return true; }
    if (strcasecmp(val_name, "MasterVolume") == 0)                    { *out = 100;         return true; }
    if (strcasecmp(val_name, "MasterBalance") == 0)                   { *out = 0;           return true; }
    if (strcasecmp(val_name, "Headphones") == 0)                      { *out = 0;           return true; }
    if (strcasecmp(val_name, "FlipSpeakers") == 0)                    { *out = 0;           return true; }
    if (strcasecmp(val_name, "MusicVolume") == 0)                     { *out = 80;          return true; }
    if (strcasecmp(val_name, "MusicSwitch") == 0)                     { *out = 1;           return true; }
    if (strcasecmp(val_name, "SpeechVolume") == 0)                    { *out = 100;         return true; }
    if (strcasecmp(val_name, "SpeechSwitch") == 0)                    { *out = 1;           return true; }
    if (strcasecmp(val_name, "SFXSwtich") == 0)                       { *out = 1;           return true; }
    if (strcasecmp(val_name, "SoundEffectVolume") == 0)               { *out = 80;          return true; }
    if (strcasecmp(val_name, "SoundQuality") == 0)                    { *out = 2;           return true; }
    if (strcasecmp(val_name, "NumberOfVoices") == 0)                  { *out = 16;          return true; }
    if (strcasecmp(val_name, "EnvironmentalEffects") == 0)            { *out = 0;           return true; }
    if (strcasecmp(val_name, "QSound") == 0)                          { *out = 1;           return true; }
    if (strcasecmp(val_name, "Sound") == 0)                           { *out = 1;           return true; }
    if (strcasecmp(val_name, "Invert Mouse") == 0)                    { *out = 0;           return true; }
    if (strcasecmp(val_name, "Mouse Sensitivity") == 0)               { *out = 2;           return true; }
    if (strcasecmp(val_name, "ScrollSpeed") == 0)                     { *out = 3;           return true; }
    if (strcasecmp(val_name, "Version Number Major") == 0)            { *out = 1;           return true; }
    if (strcasecmp(val_name, "Version Number Minor") == 0)            { *out = 7;           return true; }
    return false;
}

static uint32_t reg_write_query_result(CpuState *c, uint32_t type_va, uint32_t data_va, uint32_t len_va,
                                       uint32_t type, const uint8_t *data, uint32_t size) {
    if (type_va && (uint64_t)type_va + 4u <= c->mem_size) {
        mem_w32(c, type_va, type);
    }
    if (data_va == 0) {
        if (len_va && (uint64_t)len_va + 4u <= c->mem_size) mem_w32(c, len_va, size);
        return 0; /* ERROR_SUCCESS */
    }
    if (len_va && (uint64_t)len_va + 4u <= c->mem_size) {
        uint32_t cap = mem_r32(c, len_va);
        mem_w32(c, len_va, size);
        if (cap < size) {
            return 234; /* ERROR_MORE_DATA */
        }
    }
    if (size > 0 && data && (uint64_t)data_va + size <= c->mem_size) {
        memcpy(c->mem + data_va, data, size);
    }
    return 0; /* ERROR_SUCCESS */
}

bool win32_dispatch_user32_gdi(CpuState *c, const char *dll, const char *name) {
    /* ADVAPI32 Registry HLE */
    if (strcasecmp(dll, "ADVAPI32.dll") == 0) {
        reg_store_init();

        if (strcmp(name, "RegCreateKeyExA") == 0) {
            uint32_t parent_h = stdcall_arg(c, 0);
            const char *subkey = guest_cstr(c, stdcall_arg(c, 1));
            uint32_t out_h    = stdcall_arg(c, 7);
            uint32_t disp_va  = stdcall_arg(c, 8);
            char full_path[512];
            reg_build_full_path(parent_h, subkey, full_path, sizeof(full_path));
            bool existed = reg_key_exists(full_path);
            bool added   = reg_key_add_no_save(full_path);
            if (added) reg_store_save();
            uint32_t h = reg_alloc_handle(full_path);
            if (out_h && (uint64_t)out_h + 4u <= c->mem_size) mem_w32(c, out_h, h);
            if (disp_va && (uint64_t)disp_va + 4u <= c->mem_size) mem_w32(c, disp_va, existed ? 2u : 1u);
            stdcall_ret(c, 9, h ? 0u : 8u);
            return true;
        }
        if (strcmp(name, "RegOpenKeyExA") == 0 || strcmp(name, "RegOpenKeyA") == 0) {
            bool is_ex = (strcmp(name, "RegOpenKeyExA") == 0);
            uint32_t parent_h = stdcall_arg(c, 0);
            const char *subkey = guest_cstr(c, stdcall_arg(c, 1));
            uint32_t out_h = is_ex ? stdcall_arg(c, 4) : stdcall_arg(c, 2);
            uint32_t nargs = is_ex ? 5u : 3u;
            char full_path[512];
            reg_build_full_path(parent_h, subkey, full_path, sizeof(full_path));
            if (!reg_key_exists(full_path)) {
                if (out_h && (uint64_t)out_h + 4u <= c->mem_size) mem_w32(c, out_h, 0);
                stdcall_ret(c, nargs, 2u /* ERROR_FILE_NOT_FOUND */);
                return true;
            }
            uint32_t h = reg_alloc_handle(full_path);
            if (out_h && (uint64_t)out_h + 4u <= c->mem_size) mem_w32(c, out_h, h);
            stdcall_ret(c, nargs, h ? 0u : 8u);
            return true;
        }
        if (strcmp(name, "RegQueryValueExA") == 0) {
            uint32_t hkey     = stdcall_arg(c, 0);
            const char *vname = guest_cstr(c, stdcall_arg(c, 1));
            uint32_t type_va  = stdcall_arg(c, 3);
            uint32_t data_va  = stdcall_arg(c, 4);
            uint32_t len_va   = stdcall_arg(c, 5);
            const char *key_path = reg_resolve_handle_path(hkey);

            /* 1. Forced runtime paths & launcher-controlled display overrides */
            if (strcasecmp(vname, "Executable") == 0 || strcasecmp(vname, "CD Path") == 0 ||
                strcasecmp(vname, "Data Path") == 0 || strcasecmp(vname, "Path") == 0 ||
                strcasecmp(vname, "Installed Path") == 0) {
                const char *p = "C:\\DKII\\";
                uint32_t rc = reg_write_query_result(c, type_va, data_va, len_va,
                                                     1u /* REG_SZ */, (const uint8_t *)p,
                                                     (uint32_t)strlen(p) + 1u);
                stdcall_ret(c, 6, rc);
                return true;
            }
            uint32_t dw = 0;
            if (lookup_dk2_reg_forced_dword(vname, &dw)) {
                uint8_t b[4] = {
                    (uint8_t)(dw & 0xFFu), (uint8_t)((dw >> 8) & 0xFFu),
                    (uint8_t)((dw >> 16) & 0xFFu), (uint8_t)((dw >> 24) & 0xFFu)
                };
                uint32_t rc = reg_write_query_result(c, type_va, data_va, len_va, 4u /* REG_DWORD */, b, 4u);
                stdcall_ret(c, 6, rc);
                return true;
            }

            /* 2. Persisted registry values (campaign progress, player profile, saved settings) */
            RegEntry *saved = reg_val_find(key_path, vname);
            if (saved) {
                uint32_t rc = reg_write_query_result(c, type_va, data_va, len_va,
                                                     saved->type, saved->data, saved->size);
                stdcall_ret(c, 6, rc);
                return true;
            }

            /* 3. Built-in DK2 defaults */
            if (lookup_dk2_reg_default_dword(key_path, vname, &dw)) {
                uint8_t b[4] = {
                    (uint8_t)(dw & 0xFFu), (uint8_t)((dw >> 8) & 0xFFu),
                    (uint8_t)((dw >> 16) & 0xFFu), (uint8_t)((dw >> 24) & 0xFFu)
                };
                uint32_t rc = reg_write_query_result(c, type_va, data_va, len_va, 4u /* REG_DWORD */, b, 4u);
                stdcall_ret(c, 6, rc);
                return true;
            }

            stdcall_ret(c, 6, 2u /* ERROR_FILE_NOT_FOUND */);
            return true;
        }
        if (strcmp(name, "RegSetValueExA") == 0) {
            uint32_t hkey     = stdcall_arg(c, 0);
            const char *vname = guest_cstr(c, stdcall_arg(c, 1));
            uint32_t dw_type  = stdcall_arg(c, 3);
            uint32_t data_va  = stdcall_arg(c, 4);
            uint32_t cb_data  = stdcall_arg(c, 5);
            const char *key_path = reg_resolve_handle_path(hkey);
            const uint8_t *src = (data_va && (uint64_t)data_va + cb_data <= c->mem_size)
                                 ? (c->mem + data_va) : NULL;
            if (reg_val_set_no_save(key_path, vname, dw_type, src, src ? cb_data : 0u)) {
                reg_store_save();
                if (dw_type == 4u && src && cb_data >= 4u) {
                    uint32_t dw = (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
                                  ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
                    LOG_DEBUG("win32-reg", "Set [%s] '%s' = dword:%u", key_path, vname, dw);
                } else {
                    LOG_DEBUG("win32-reg", "Set [%s] '%s' (type=%u, %u bytes)", key_path, vname, dw_type, cb_data);
                }
            }
            stdcall_ret(c, 6, 0 /* ERROR_SUCCESS */);
            return true;
        }
        if (strcmp(name, "RegCloseKey") == 0) {
            uint32_t hkey = stdcall_arg(c, 0);
            if (hkey >= REG_HANDLE_BASE && hkey < REG_HANDLE_BASE + REG_MAX_HANDLES) {
                g_reg_handles[hkey - REG_HANDLE_BASE].used = false;
            }
            stdcall_ret(c, 1, 0);
            return true;
        }
        if (strcmp(name, "GetUserNameA") == 0) {
            uint32_t buf_va = stdcall_arg(c, 0);
            uint32_t len_va = stdcall_arg(c, 1);
            const char *user = "Keeper";
            uint32_t sz = (uint32_t)strlen(user) + 1;
            if (buf_va && buf_va + sz <= c->mem_size) {
                memcpy(c->mem + buf_va, user, sz);
            }
            if (len_va) mem_w32(c, len_va, sz);
            stdcall_ret(c, 2, 1);
            return true;
        }
    }

    /* WINMM */
    if (strcmp(name, "timeGetTime") == 0) {
        win32_net_pump(c);
        stdcall_ret(c, 0, SDL_GetTicks());
        return true;
    }
    if (strcmp(name, "timeBeginPeriod") == 0 || strcmp(name, "timeEndPeriod") == 0) {
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "mciSendCommandA") == 0) {
        stdcall_ret(c, 4, 257u /* MCIERR_INVALID_DEVICE_ID */);
        return true;
    }
    if (strcmp(name, "mmioOpenA") == 0 || strcmp(name, "mmioClose") == 0 ||
        strcmp(name, "mmioFlush") == 0 || strcmp(name, "mmioRead") == 0 ||
        strcmp(name, "mmioWrite") == 0 || strcmp(name, "mmioSeek") == 0 ||
        strcmp(name, "mmioSetBuffer") == 0) {
        static FILE *s_mmio_files[64] = {0};
        const uint32_t MMIO_BASE = 0x00050000u;
        if (strcmp(name, "mmioOpenA") == 0) {
            const char *gpath = guest_cstr(c, stdcall_arg(c, 0));
            uint32_t h = 0;
            if (gpath && gpath[0]) {
                char host_path[1024];
                win32_resolve_guest_path(gpath, host_path, sizeof(host_path));
                FILE *fp = fopen(host_path, "rb");
                if (fp) {
                    for (uint32_t i = 0; i < 64; i++) {
                        if (!s_mmio_files[i]) {
                            s_mmio_files[i] = fp;
                            h = MMIO_BASE + i;
                            break;
                        }
                    }
                    if (!h) fclose(fp);
                }
                LOG_DEBUG("win32-mmio", "mmioOpenA('%s') -> 0x%x", gpath, h);
            }
            stdcall_ret(c, 3, h);
            return true;
        }
        if (strcmp(name, "mmioClose") == 0) {
            uint32_t h = stdcall_arg(c, 0);
            if (h >= MMIO_BASE && h < MMIO_BASE + 64 && s_mmio_files[h - MMIO_BASE]) {
                fclose(s_mmio_files[h - MMIO_BASE]);
                s_mmio_files[h - MMIO_BASE] = NULL;
            }
            stdcall_ret(c, 2, 0);
            return true;
        }
        if (strcmp(name, "mmioFlush") == 0) {
            stdcall_ret(c, 2, 0);
            return true;
        }
        if (strcmp(name, "mmioRead") == 0) {
            uint32_t h   = stdcall_arg(c, 0);
            uint32_t buf = stdcall_arg(c, 1);
            uint32_t len = stdcall_arg(c, 2);
            uint32_t got = 0;
            if (h >= MMIO_BASE && h < MMIO_BASE + 64 && s_mmio_files[h - MMIO_BASE] &&
                buf && (uint64_t)buf + len <= c->mem_size) {
                got = (uint32_t)fread(c->mem + buf, 1, len, s_mmio_files[h - MMIO_BASE]);
            }
            stdcall_ret(c, 3, got);
            return true;
        }
        if (strcmp(name, "mmioWrite") == 0) {
            stdcall_ret(c, 3, 0);
            return true;
        }
        if (strcmp(name, "mmioSeek") == 0) {
            uint32_t h      = stdcall_arg(c, 0);
            int32_t  off    = (int32_t)stdcall_arg(c, 1);
            uint32_t origin = stdcall_arg(c, 2);
            uint32_t pos    = 0xFFFFFFFFu;
            if (h >= MMIO_BASE && h < MMIO_BASE + 64 && s_mmio_files[h - MMIO_BASE]) {
                int whence = (origin == 1) ? SEEK_CUR : (origin == 2) ? SEEK_END : SEEK_SET;
                if (fseek(s_mmio_files[h - MMIO_BASE], off, whence) == 0) {
                    pos = (uint32_t)ftell(s_mmio_files[h - MMIO_BASE]);
                }
            }
            stdcall_ret(c, 3, pos);
            return true;
        }
        stdcall_ret(c, 4, 0); /* mmioSetBuffer */
        return true;
    }
    if (strcmp(name, "midiOutGetNumDevs") == 0) {
        stdcall_ret(c, 0, 0);
        return true;
    }
    if (strcmp(name, "midiOutGetDevCapsA") == 0) {
        stdcall_ret(c, 3, 2);
        return true;
    }
    if (strcmp(name, "midiOutOpen") == 0) {
        stdcall_ret(c, 5, 2);
        return true;
    }
    if (strcmp(name, "midiOutClose") == 0) {
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "midiOutShortMsg") == 0) {
        stdcall_ret(c, 2, 0);
        return true;
    }
    if (strcmp(name, "midiOutPrepareHeader") == 0 || strcmp(name, "midiOutLongMsg") == 0) {
        stdcall_ret(c, 3, 0);
        return true;
    }

    /* USER32 Windowing & Input */
    if (strcmp(name, "RegisterClassA") == 0) {
        uint32_t wc = stdcall_arg(c, 0);
        if (wc) g_wndproc_va = mem_r32(c, wc + 4);
        stdcall_ret(c, 1, 0x0000C001u);
        return true;
    }
    if (strcmp(name, "RegisterClassExA") == 0) {
        uint32_t wc = stdcall_arg(c, 0);
        if (wc) g_wndproc_va = mem_r32(c, wc + 8);
        stdcall_ret(c, 1, 0x0000C001u);
        return true;
    }
    if (strcmp(name, "CreateWindowExA") == 0) {
        const char *title = guest_cstr(c, stdcall_arg(c, 2));
        win32_ensure_sdl_window(title, 1024, 768);
        push_win_msg(0x001Cu /* WM_ACTIVATEAPP */, 1, 0);
        push_win_msg(0x0007u /* WM_SETFOCUS */, 0, 0);
        LOG_DEBUG("win32-ui", "CreateWindowExA('%s') -> SDL_Window=%p", title, (void *)g_sdl_window);
        stdcall_ret(c, 12, 0x00010001u); /* Fake HWND */
        return true;
    }
    if (strcmp(name, "ShowWindow") == 0 || strcmp(name, "UpdateWindow") == 0 ||
        strcmp(name, "SetFocus") == 0 || strcmp(name, "SetForegroundWindow") == 0) {
        stdcall_ret(c, (strcmp(name, "ShowWindow") == 0) ? 2 : 1, 1);
        return true;
    }
    if (strcmp(name, "PeekMessageA") == 0) {
        win32_pump_sdl_events();
        win32_input_pump_listeners(c);
        win32_audio_pump(c);
        win32_net_pump(c);
        if (g_msg_head != g_msg_tail) {
            uint32_t msg_va = stdcall_arg(c, 0);
            uint32_t flags  = stdcall_arg(c, 4);
            WinMsg m = g_msg_q[g_msg_head];
            if (flags & 1u /* PM_REMOVE */) {
                g_msg_head = (g_msg_head + 1u) % MSG_Q_CAP;
            }
            if (msg_va && (uint64_t)msg_va + 28 <= c->mem_size) {
                mem_w32(c, msg_va + 0,  0x00010001u); /* hwnd */
                mem_w32(c, msg_va + 4,  m.msg);
                mem_w32(c, msg_va + 8,  m.wparam);
                mem_w32(c, msg_va + 12, m.lparam);
                mem_w32(c, msg_va + 16, SDL_GetTicks());
                mem_w32(c, msg_va + 20, (uint32_t)g_mouse_x);
                mem_w32(c, msg_va + 24, (uint32_t)g_mouse_y);
            }
            stdcall_ret(c, 5, 1);
            return true;
        }
        stdcall_ret(c, 5, 0);
        return true;
    }
    if (strcmp(name, "TranslateMessage") == 0) {
        uint32_t msg_va = stdcall_arg(c, 0);
        uint32_t msg = msg_va ? mem_r32(c, msg_va + 4) : 0;
        stdcall_ret(c, 1, (msg == 0x0100u || msg == 0x0101u) ? 1u : 0u);
        return true;
    }
    if (strcmp(name, "DispatchMessageA") == 0) {
        uint32_t msg_va = stdcall_arg(c, 0);
        uint32_t res = 0;
        if (msg_va && g_wndproc_va) {
            uint32_t hwnd = mem_r32(c, msg_va + 0);
            uint32_t msg  = mem_r32(c, msg_va + 4);
            uint32_t wp   = mem_r32(c, msg_va + 8);
            uint32_t lp   = mem_r32(c, msg_va + 12);
            cpu_push32(c, lp);
            cpu_push32(c, wp);
            cpu_push32(c, msg);
            cpu_push32(c, hwnd);
            cpu_push32(c, 0xDEAD0004u);
            recomp_call_indirect(c, g_wndproc_va);
            res = c->eax;
        }
        stdcall_ret(c, 1, res);
        return true;
    }
    if (strcmp(name, "GetCursorPos") == 0) {
        uint32_t pt = stdcall_arg(c, 0);
        int32_t mx, my;
        win32_input_get_cursor(&mx, &my);
        if (pt) { mem_w32(c, pt + 0, (uint32_t)mx); mem_w32(c, pt + 4, (uint32_t)my); }
        stdcall_ret(c, 1, 1);
        return true;
    }
    if (strcmp(name, "SetCursorPos") == 0) {
        g_mouse_x = (int32_t)stdcall_arg(c, 0);
        g_mouse_y = (int32_t)stdcall_arg(c, 1);
        recomp_controller_sync_cursor(g_mouse_x, g_mouse_y);
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "ScreenToClient") == 0 || strcmp(name, "ClientToScreen") == 0) {
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "GetAsyncKeyState") == 0 || strcmp(name, "GetKeyState") == 0) {
        uint32_t vk = stdcall_arg(c, 0) & 0xFFu;
        win32_pump_sdl_events();
        uint32_t val = g_vk_keys[vk] ? 0x8001u : 0u;
        stdcall_ret(c, 1, val);
        return true;
    }
    if (strcmp(name, "SetWindowLongA") == 0) {
        int32_t  idx = (int32_t)stdcall_arg(c, 1);
        uint32_t val = stdcall_arg(c, 2);
        uint32_t prev = 0;
        if (idx == -4 /* GWL_WNDPROC */) {
            prev = g_wndproc_va;
            g_wndproc_va = val;
        }
        stdcall_ret(c, 3, prev);
        return true;
    }
    if (strcmp(name, "PostQuitMessage") == 0) {
        push_win_msg(0x0012u /* WM_QUIT */, stdcall_arg(c, 0), 0);
        win32_request_quit();
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "DefWindowProcA") == 0) {
        stdcall_ret(c, 4, 0);
        return true;
    }
    if (strcmp(name, "GetClientRect") == 0 || strcmp(name, "GetWindowRect") == 0) {
        uint32_t rc = stdcall_arg(c, 1);
        if (rc) {
            mem_w32(c, rc + 0, 0);
            mem_w32(c, rc + 4, 0);
            mem_w32(c, rc + 8, g_input_fb_w);
            mem_w32(c, rc + 12, g_input_fb_h);
        }
        stdcall_ret(c, 2, 1);
        return true;
    }
    if (strcmp(name, "GetSystemMetrics") == 0) {
        uint32_t idx = stdcall_arg(c, 0);
        uint32_t val = (idx == 0) ? g_input_fb_w : (idx == 1) ? g_input_fb_h : 0u;
        stdcall_ret(c, 1, val);
        return true;
    }
    if (strcmp(name, "GetKeyboardType") == 0) {
        uint32_t t = stdcall_arg(c, 0);
        uint32_t val = (t == 0) ? 4u : (t == 2) ? 12u : 0u;
        stdcall_ret(c, 1, val);
        return true;
    }
    if (strcmp(name, "SystemParametersInfoA") == 0) {
        stdcall_ret(c, 4, 1);
        return true;
    }
    if (strcmp(name, "GetDoubleClickTime") == 0) {
        stdcall_ret(c, 0, 500u);
        return true;
    }
    if (strcmp(name, "SwapMouseButton") == 0) {
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "ShowCursor") == 0) {
        uint32_t show = stdcall_arg(c, 0);
        SDL_ShowCursor(SDL_DISABLE);
        stdcall_ret(c, 1, show ? 0u : 0xFFFFFFFFu);
        return true;
    }
    if (strcmp(name, "SetCursor") == 0) {
        SDL_ShowCursor(SDL_DISABLE);
        stdcall_ret(c, 1, 0);
        return true;
    }
    if (strcmp(name, "LoadCursorA") == 0 || strcmp(name, "LoadIconA") == 0) {
        stdcall_ret(c, 2, 0x00020001u);
        return true;
    }
    if (strcmp(name, "MessageBoxA") == 0) {
        const char *text = guest_cstr(c, stdcall_arg(c, 1));
        const char *cap  = guest_cstr(c, stdcall_arg(c, 2));
        LOG_INFO("win32", "MessageBoxA [%s]: %s", cap, text);
        stdcall_ret(c, 4, 1);
        return true;
    }
    if (strcmp(name, "MessageBoxW") == 0) {
        uint32_t text_va = stdcall_arg(c, 1);
        uint32_t cap_va  = stdcall_arg(c, 2);
        char text[512] = {0}, cap[256] = {0};
        for (int i = 0; text_va && i < 511; i++) {
            uint16_t ch = mem_r16(c, text_va + (uint32_t)i * 2u);
            if (!ch) break;
            text[i] = (ch < 128) ? (char)ch : '?';
        }
        for (int i = 0; cap_va && i < 255; i++) {
            uint16_t ch = mem_r16(c, cap_va + (uint32_t)i * 2u);
            if (!ch) break;
            cap[i] = (ch < 128) ? (char)ch : '?';
        }
        LOG_INFO("win32", "MessageBoxW [%s]: %s", cap, text);
        stdcall_ret(c, 4, 1);
        return true;
    }
    if (strcmp(name, "CoInitialize") == 0) {
        stdcall_ret(c, 1, 0 /* S_OK */);
        return true;
    }
    if (strcmp(name, "CoUninitialize") == 0) {
        stdcall_ret(c, 0, 0);
        return true;
    }
    if (strcmp(name, "CoCreateInstance") == 0) {
        uint32_t ppv = stdcall_arg(c, 4);
        if (ppv) mem_w32(c, ppv, 0);
        stdcall_ret(c, 5, 0x80004002u /* E_NOINTERFACE */);
        return true;
    }
    if (strcmp(name, "GetStockObject") == 0) {
        stdcall_ret(c, 1, 0x00050001u);
        return true;
    }
    if (strcmp(name, "ImmAssociateContext") == 0) {
        stdcall_ret(c, 2, 0);
        return true;
    }
    if (strcmp(name, "DestroyWindow") == 0) {
        stdcall_ret(c, 1, 1);
        return true;
    }

    LOG_WARN("win32", "Stub %s!%s", dll, name);
    stdcall_ret(c, 0, 0);
    return true;
}

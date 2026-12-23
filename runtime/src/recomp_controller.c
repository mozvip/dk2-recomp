#include "recomp_controller.h"
#include "recomp_log.h"
#include "recomp_overlay.h"
#include "win32_hle.h"

#include <SDL.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#define MAX_CONTROLLERS 8
#define MAX_KEY_PULSES  12

/* DirectInput scancodes & Win32 VK codes used by DK2 */
#define DIK_ESCAPE 0x01u
#define DIK_1      0x02u
#define DIK_2      0x03u
#define DIK_3      0x04u
#define DIK_4      0x05u
#define DIK_5      0x06u
#define DIK_W      0x11u
#define DIK_P      0x19u
#define DIK_A      0x1Eu
#define DIK_S      0x1Fu
#define DIK_D      0x20u
#define DIK_F      0x21u
#define DIK_H      0x23u
#define DIK_M      0x32u
#define DIK_SPACE  0x39u

#define VK_ESCAPE_CODE 0x1Bu
#define VK_SPACE_CODE  0x20u

typedef struct {
    SDL_GameController *ctrl;
    SDL_JoystickID      instance_id;
} PadSlot;

typedef struct {
    bool     active;
    uint8_t  dik;
    uint8_t  vk;
    uint32_t release_at_ms;
} KeyPulse;

static PadSlot  g_pads[MAX_CONTROLLERS];
static int      g_active_slot = -1;
static bool     g_initialized = false;

/* Edge-tracked virtual inputs owned exclusively by the controller */
static bool     g_pad_lmb_held = false;
static bool     g_pad_rmb_held = false;
static bool     g_pad_key_held[256];
static uint8_t  g_pad_key_vk[256];
static KeyPulse g_pulses[MAX_KEY_PULSES];

/* Back+Start chord tracking so toggling F10 doesn't also trigger Map/Esc */
static bool     g_back_down = false;
static bool     g_start_down = false;
static bool     g_chord_consumed = false;

/* Sub-pixel accumulators for frame-rate-independent cursor / camera motion */
static double   g_cursor_fx = 320.0;
static double   g_cursor_fy = 240.0;
static bool     g_cursor_synced = false;
static double   g_pan_rem_x = 0.0;
static double   g_pan_rem_y = 0.0;
static double   g_rot_rem_x = 0.0;
static double   g_rot_rem_y = 0.0;
static double   g_zoom_rem  = 0.0;
static double   g_look_rem_x = 0.0;
static double   g_look_rem_y = 0.0;

static uint64_t g_last_perf_counter = 0;
static bool     g_prev_possession = false;
static int      g_active_hud_tab = 0; /* 0..4 => Keys 1..5 */

static const uint8_t kHudTabDik[5] = { DIK_1, DIK_2, DIK_3, DIK_4, DIK_5 };
static const uint8_t kHudTabVk[5]  = { '1',   '2',   '3',   '4',   '5'   };

static SDL_GameController *active_pad(void) {
    if (g_active_slot >= 0 && g_active_slot < MAX_CONTROLLERS && g_pads[g_active_slot].ctrl) {
        return g_pads[g_active_slot].ctrl;
    }
    return NULL;
}

static const char *controller_type_string(SDL_GameController *ctrl) {
    if (!ctrl) return "None";
#if SDL_VERSION_ATLEAST(2, 0, 12)
    switch (SDL_GameControllerGetType(ctrl)) {
        case SDL_CONTROLLER_TYPE_XBOX360:
            return "Xbox 360";
        case SDL_CONTROLLER_TYPE_XBOXONE:
            return "Xbox";
        case SDL_CONTROLLER_TYPE_PS3:
            return "PlayStation 3";
        case SDL_CONTROLLER_TYPE_PS4:
            return "DualShock 4";
        case SDL_CONTROLLER_TYPE_PS5:
            return "DualSense";
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO:
            return "Switch Pro";
#if SDL_VERSION_ATLEAST(2, 24, 0)
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
        case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
            return "Joy-Con";
#endif
        default:
            return "Gamepad";
    }
#else
    return "Gamepad";
#endif
}

static void pad_rumble(uint16_t low_freq, uint16_t high_freq, uint32_t duration_ms) {
    if (!g_recomp_cfg.controller_enabled || !g_recomp_cfg.controller_rumble) return;
    SDL_GameController *pad = active_pad();
    if (!pad) return;
#if SDL_VERSION_ATLEAST(2, 0, 18)
    if (!SDL_GameControllerHasRumble(pad)) return;
#endif
#if SDL_VERSION_ATLEAST(2, 0, 9)
    SDL_GameControllerRumble(pad, low_freq, high_freq, duration_ms);
#else
    (void)low_freq; (void)high_freq; (void)duration_ms;
#endif
}

static void pad_set_key(uint8_t dik, uint8_t vk, bool down) {
    if (!dik) return;
    if (down) {
        if (!g_pad_key_held[dik]) {
            g_pad_key_held[dik] = true;
            g_pad_key_vk[dik] = vk;
            win32_input_inject_key(dik, vk, true);
        }
    } else {
        if (g_pad_key_held[dik]) {
            g_pad_key_held[dik] = false;
            win32_input_inject_key(dik, g_pad_key_vk[dik], false);
            g_pad_key_vk[dik] = 0;
        }
    }
}

static void pad_pulse_key(uint8_t dik, uint8_t vk, uint32_t duration_ms) {
    if (!dik) return;
    uint32_t now = SDL_GetTicks();
    uint32_t until = now + duration_ms;

    /* Extend existing pulse for the same key if active */
    for (int i = 0; i < MAX_KEY_PULSES; i++) {
        if (g_pulses[i].active && g_pulses[i].dik == dik) {
            g_pulses[i].release_at_ms = until;
            pad_set_key(dik, vk, true);
            return;
        }
    }
    for (int i = 0; i < MAX_KEY_PULSES; i++) {
        if (!g_pulses[i].active) {
            g_pulses[i].active = true;
            g_pulses[i].dik = dik;
            g_pulses[i].vk = vk;
            g_pulses[i].release_at_ms = until;
            pad_set_key(dik, vk, true);
            return;
        }
    }
}

static void pad_set_lmb(bool down) {
    if (down == g_pad_lmb_held) return;
    g_pad_lmb_held = down;
    win32_input_inject_mouse_button(0, down);
}

static void pad_set_rmb(bool down) {
    if (down == g_pad_rmb_held) return;
    g_pad_rmb_held = down;
    win32_input_inject_mouse_button(1, down);
}

static void release_all_virtual_inputs(void) {
    pad_set_lmb(false);
    pad_set_rmb(false);
    for (int i = 0; i < MAX_KEY_PULSES; i++) {
        g_pulses[i].active = false;
    }
    for (int k = 0; k < 256; k++) {
        if (g_pad_key_held[k]) {
            g_pad_key_held[k] = false;
            win32_input_inject_key((uint8_t)k, g_pad_key_vk[k], false);
            g_pad_key_vk[k] = 0;
        }
    }
    g_pan_rem_x = 0.0;
    g_pan_rem_y = 0.0;
    g_rot_rem_x = 0.0;
    g_rot_rem_y = 0.0;
    g_zoom_rem  = 0.0;
    g_look_rem_x = 0.0;
    g_look_rem_y = 0.0;
}

static void open_controller_device(int joy_index) {
    if (!SDL_IsGameController(joy_index)) return;

    SDL_JoystickID jid = SDL_JoystickGetDeviceInstanceID(joy_index);
    for (int i = 0; i < MAX_CONTROLLERS; i++) {
        if (g_pads[i].ctrl && g_pads[i].instance_id == jid) {
            return; /* Already open */
        }
    }

    int free_slot = -1;
    for (int i = 0; i < MAX_CONTROLLERS; i++) {
        if (!g_pads[i].ctrl) {
            free_slot = i;
            break;
        }
    }
    if (free_slot < 0) return;

    SDL_GameController *ctrl = SDL_GameControllerOpen(joy_index);
    if (!ctrl) {
        LOG_WARN("controller", "Failed to open gamepad #%d: %s", joy_index, SDL_GetError());
        return;
    }

    SDL_Joystick *joy = SDL_GameControllerGetJoystick(ctrl);
    SDL_JoystickID id = joy ? SDL_JoystickInstanceID(joy) : jid;

    g_pads[free_slot].ctrl = ctrl;
    g_pads[free_slot].instance_id = id;
    if (g_active_slot < 0) {
        g_active_slot = free_slot;
    }

    const char *name = SDL_GameControllerName(ctrl);
    LOG_INFO("controller", "Connected [%s]: %s (id=%d)",
             controller_type_string(ctrl), name ? name : "Unknown Controller", (int)id);
}

static void close_controller_by_id(SDL_JoystickID id) {
    for (int i = 0; i < MAX_CONTROLLERS; i++) {
        if (g_pads[i].ctrl && g_pads[i].instance_id == id) {
            const char *name = SDL_GameControllerName(g_pads[i].ctrl);
            LOG_INFO("controller", "Disconnected: %s (id=%d)",
                     name ? name : "Unknown Controller", (int)id);
            if (g_active_slot == i) {
                release_all_virtual_inputs();
                g_back_down = false;
                g_start_down = false;
                g_chord_consumed = false;
            }
            SDL_GameControllerClose(g_pads[i].ctrl);
            g_pads[i].ctrl = NULL;
            g_pads[i].instance_id = -1;

            if (g_active_slot == i) {
                g_active_slot = -1;
                for (int j = 0; j < MAX_CONTROLLERS; j++) {
                    if (g_pads[j].ctrl) {
                        g_active_slot = j;
                        break;
                    }
                }
            }
            return;
        }
    }
}

static int find_slot_by_id(SDL_JoystickID id) {
    for (int i = 0; i < MAX_CONTROLLERS; i++) {
        if (g_pads[i].ctrl && g_pads[i].instance_id == id) return i;
    }
    return -1;
}

static void apply_radial_deadzone(float raw_x, float raw_y, float deadzone, float curve,
                                  float *out_x, float *out_y) {
    float mag = sqrtf(raw_x * raw_x + raw_y * raw_y);
    if (mag <= deadzone || mag < 1e-5f) {
        *out_x = 0.0f;
        *out_y = 0.0f;
        return;
    }
    float norm = (mag - deadzone) / (1.0f - deadzone);
    if (norm > 1.0f) norm = 1.0f;
    float scaled = powf(norm, curve);
    *out_x = (raw_x / mag) * scaled;
    *out_y = (raw_y / mag) * scaled;
}

static float read_axis_norm(SDL_GameController *pad, SDL_GameControllerAxis axis) {
    int16_t v = SDL_GameControllerGetAxis(pad, axis);
    if (v == -32768) return -1.0f;
    return (float)v / 32767.0f;
}

void recomp_controller_init(void) {
    if (g_initialized) return;
    g_initialized = true;

    for (int i = 0; i < MAX_CONTROLLERS; i++) {
        g_pads[i].ctrl = NULL;
        g_pads[i].instance_id = -1;
    }
    g_active_slot = -1;

    if ((SDL_WasInit(SDL_INIT_GAMECONTROLLER) & SDL_INIT_GAMECONTROLLER) == 0) {
        if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
            LOG_WARN("controller", "SDL_InitSubSystem(GAMECONTROLLER) failed: %s", SDL_GetError());
            return;
        }
    }

    SDL_GameControllerEventState(SDL_ENABLE);

    int num_joy = SDL_NumJoysticks();
    for (int i = 0; i < num_joy; i++) {
        open_controller_device(i);
    }
    g_last_perf_counter = SDL_GetPerformanceCounter();
}

void recomp_controller_shutdown(void) {
    if (!g_initialized) return;
    release_all_virtual_inputs();
    for (int i = 0; i < MAX_CONTROLLERS; i++) {
        if (g_pads[i].ctrl) {
            SDL_GameControllerClose(g_pads[i].ctrl);
            g_pads[i].ctrl = NULL;
            g_pads[i].instance_id = -1;
        }
    }
    g_active_slot = -1;
    g_initialized = false;
}

void recomp_controller_on_overlay_toggled(bool open) {
    if (open) {
        release_all_virtual_inputs();
    }
    g_last_perf_counter = SDL_GetPerformanceCounter();
}

void recomp_controller_sync_cursor(int32_t x, int32_t y) {
    g_cursor_fx = (double)x;
    g_cursor_fy = (double)y;
    g_cursor_synced = true;
}

bool recomp_controller_handle_event(const void *sdl_event) {
    if (!sdl_event) return false;
    const SDL_Event *ev = (const SDL_Event *)sdl_event;

    switch (ev->type) {
        case SDL_CONTROLLERDEVICEADDED:
            open_controller_device(ev->cdevice.which);
            return false;

        case SDL_CONTROLLERDEVICEREMOVED:
            close_controller_by_id(ev->cdevice.which);
            return false;

        case SDL_CONTROLLERDEVICEREMAPPED:
            return false;

        case SDL_CONTROLLERAXISMOTION: {
            if (!g_recomp_cfg.controller_enabled) return false;
            int slot = find_slot_by_id(ev->caxis.which);
            if (slot >= 0 && slot != g_active_slot) {
                if (ev->caxis.value > 12000 || ev->caxis.value < -12000) {
                    g_active_slot = slot;
                }
            }
            return false;
        }

        case SDL_CONTROLLERBUTTONDOWN:
        case SDL_CONTROLLERBUTTONUP: {
            bool down = (ev->type == SDL_CONTROLLERBUTTONDOWN);
            int slot = find_slot_by_id(ev->cbutton.which);
            if (slot >= 0 && down) {
                g_active_slot = slot;
            }
            if (!g_recomp_cfg.controller_enabled) return false;

            SDL_GameControllerButton btn = (SDL_GameControllerButton)ev->cbutton.button;

            /* Guide button or Back+Start chord toggles F10 overlay at any time */
            if (btn == SDL_CONTROLLER_BUTTON_GUIDE) {
                if (down) {
                    recomp_overlay_toggle();
                    return true;
                }
                return false;
            }
            if (btn == SDL_CONTROLLER_BUTTON_BACK) {
                if (down) {
                    g_back_down = true;
                    if (g_start_down) {
                        g_chord_consumed = true;
                        recomp_overlay_toggle();
                        return true;
                    }
                } else {
                    bool was_chord = g_chord_consumed;
                    g_back_down = false;
                    if (!g_start_down) g_chord_consumed = false;
                    if (was_chord) return true;
                    if (!recomp_overlay_is_open()) {
                        if (g_prev_possession) {
                            pad_pulse_key(DIK_ESCAPE, VK_ESCAPE_CODE, 50u);
                        } else {
                            pad_pulse_key(DIK_M, 'M', 50u);
                        }
                    }
                }
                return false;
            }
            if (btn == SDL_CONTROLLER_BUTTON_START) {
                if (down) {
                    g_start_down = true;
                    if (g_back_down) {
                        g_chord_consumed = true;
                        recomp_overlay_toggle();
                        return true;
                    }
                } else {
                    bool was_chord = g_chord_consumed;
                    g_start_down = false;
                    if (!g_back_down) g_chord_consumed = false;
                    if (was_chord) return true;
                    if (!recomp_overlay_is_open()) {
                        pad_pulse_key(DIK_ESCAPE, VK_ESCAPE_CODE, 50u);
                    }
                }
                return false;
            }

            /* Do not emit gameplay actions while the F10 ImGui menu is open */
            if (recomp_overlay_is_open()) return false;

            if (down) {
                if (g_prev_possession) {
                    /* First-Person Possession edge actions */
                    switch (btn) {
                        case SDL_CONTROLLER_BUTTON_A:
                            pad_rumble(0x2800, 0x3800, 45);
                            break;
                        case SDL_CONTROLLER_BUTTON_B:
                            pad_rumble(0x3800, 0x4800, 55);
                            break;
                        case SDL_CONTROLLER_BUTTON_X:
                        case SDL_CONTROLLER_BUTTON_Y:
                        case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
                        case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
                            pad_pulse_key(DIK_SPACE, VK_SPACE_CODE, 60u);
                            break;
                        default:
                            break;
                    }
                } else {
                    /* RTS / Menu edge actions */
                    switch (btn) {
                        case SDL_CONTROLLER_BUTTON_B:
                            /* Subtle slap / drop feedback */
                            pad_rumble(0x2200, 0x3200, 40);
                            break;
                        case SDL_CONTROLLER_BUTTON_X:
                            pad_pulse_key(DIK_P, 'P', 50u);
                            break;
                        case SDL_CONTROLLER_BUTTON_Y:
                            pad_pulse_key(DIK_SPACE, VK_SPACE_CODE, 50u);
                            break;
                        case SDL_CONTROLLER_BUTTON_DPAD_UP:
                            pad_pulse_key(DIK_H, 'H', 50u);
                            break;
                        case SDL_CONTROLLER_BUTTON_DPAD_DOWN:
                            pad_pulse_key(DIK_F, 'F', 50u);
                            break;
                        case SDL_CONTROLLER_BUTTON_DPAD_LEFT:
                            g_active_hud_tab = (g_active_hud_tab + 4) % 5;
                            pad_pulse_key(kHudTabDik[g_active_hud_tab], kHudTabVk[g_active_hud_tab], 50u);
                            break;
                        case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:
                            g_active_hud_tab = (g_active_hud_tab + 1) % 5;
                            pad_pulse_key(kHudTabDik[g_active_hud_tab], kHudTabVk[g_active_hud_tab], 50u);
                            break;
                        case SDL_CONTROLLER_BUTTON_LEFTSTICK:
                            /* Centering happens cleanly on tick via cursor sync */
                            g_cursor_synced = false;
                            break;
#if SDL_VERSION_ATLEAST(2, 0, 14)
                        case SDL_CONTROLLER_BUTTON_TOUCHPAD:
                            pad_pulse_key(DIK_M, 'M', 50u);
                            break;
#endif
                        default:
                            break;
                    }
                }
            }
            return false;
        }

        default:
            return false;
    }
}

void recomp_controller_tick(uint32_t fb_w, uint32_t fb_h,
                            bool is_possession, bool rts_camera_free,
                            int32_t *out_cam_pan_dx, int32_t *out_cam_pan_dy,
                            int32_t *out_cam_rot_dx, int32_t *out_cam_rot_dy,
                            int32_t *out_cam_zoom_delta) {
    if (out_cam_pan_dx) *out_cam_pan_dx = 0;
    if (out_cam_pan_dy) *out_cam_pan_dy = 0;
    if (out_cam_rot_dx) *out_cam_rot_dx = 0;
    if (out_cam_rot_dy) *out_cam_rot_dy = 0;
    if (out_cam_zoom_delta) *out_cam_zoom_delta = 0;

    /* Compute frame-rate-independent dt in seconds (never clamp minimum up) */
    uint64_t now_perf = SDL_GetPerformanceCounter();
    uint64_t freq = SDL_GetPerformanceFrequency();
    double dt = 0.0;
    if (g_last_perf_counter != 0 && freq > 0 && now_perf > g_last_perf_counter) {
        dt = (double)(now_perf - g_last_perf_counter) / (double)freq;
        if (dt > 0.05) dt = 0.05;
    }
    g_last_perf_counter = now_perf;

    /* Expire timed key pulses even if controller was just disabled */
    uint32_t now_ms = SDL_GetTicks();
    for (int i = 0; i < MAX_KEY_PULSES; i++) {
        if (g_pulses[i].active && (int32_t)(now_ms - g_pulses[i].release_at_ms) >= 0) {
            uint8_t dik = g_pulses[i].dik;
            g_pulses[i].active = false;
            pad_set_key(dik, 0, false);
        }
    }

    SDL_GameController *pad = active_pad();
    if (!pad || !g_recomp_cfg.controller_enabled || recomp_overlay_is_open()) {
        if (g_pad_lmb_held || g_pad_rmb_held) {
            pad_set_lmb(false);
            pad_set_rmb(false);
        }
        /* Release held WASD movement keys if any */
        pad_set_key(DIK_W, 'W', false);
        pad_set_key(DIK_S, 'S', false);
        pad_set_key(DIK_A, 'A', false);
        pad_set_key(DIK_D, 'D', false);
        return;
    }

    if (fb_w == 0) fb_w = 640;
    if (fb_h == 0) fb_h = 480;

    /* Handle L3 cursor re-center request */
    if (!g_cursor_synced) {
        g_cursor_fx = (double)fb_w * 0.5;
        g_cursor_fy = (double)fb_h * 0.5;
        g_cursor_synced = true;
        if (!is_possession) {
            win32_input_inject_mouse_move_abs((int32_t)g_cursor_fx, (int32_t)g_cursor_fy);
        }
    }

    /* Cleanly release continuous state on mode switch between RTS and Possession */
    if (is_possession != g_prev_possession) {
        pad_set_lmb(false);
        pad_set_rmb(false);
        pad_set_key(DIK_W, 'W', false);
        pad_set_key(DIK_S, 'S', false);
        pad_set_key(DIK_A, 'A', false);
        pad_set_key(DIK_D, 'D', false);
        g_pan_rem_x = g_pan_rem_y = 0.0;
        g_rot_rem_x = g_rot_rem_y = 0.0;
        g_zoom_rem  = 0.0;
        g_look_rem_x = g_look_rem_y = 0.0;
        g_prev_possession = is_possession;
    }

    float deadzone = g_recomp_cfg.controller_deadzone;
    if (deadzone < 0.05f) deadzone = 0.05f;
    if (deadzone > 0.45f) deadzone = 0.45f;

    float raw_lx = read_axis_norm(pad, SDL_CONTROLLER_AXIS_LEFTX);
    float raw_ly = read_axis_norm(pad, SDL_CONTROLLER_AXIS_LEFTY);
    float raw_rx = read_axis_norm(pad, SDL_CONTROLLER_AXIS_RIGHTX);
    float raw_ry = read_axis_norm(pad, SDL_CONTROLLER_AXIS_RIGHTY);
    float lt     = read_axis_norm(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT);
    float rt     = read_axis_norm(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
    if (lt < 0.0f) lt = 0.0f;
    if (rt < 0.0f) rt = 0.0f;

    bool btn_a  = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_A) != 0;
    bool btn_b  = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_B) != 0;
    bool btn_lb = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_LEFTSHOULDER) != 0;
    bool btn_rb = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) != 0;
    bool btn_rs = SDL_GameControllerGetButton(pad, SDL_CONTROLLER_BUTTON_RIGHTSTICK) != 0;

    if (is_possession) {
        /* ==================== POSSESSION (FIRST-PERSON) MODE ==================== */
        /* Left Stick -> WASD movement */
        float mx = 0.0f, my = 0.0f;
        apply_radial_deadzone(raw_lx, raw_ly, deadzone, 1.0f, &mx, &my);
        const float move_thresh = 0.25f;
        pad_set_key(DIK_W, 'W', my < -move_thresh);
        pad_set_key(DIK_S, 'S', my >  move_thresh);
        pad_set_key(DIK_A, 'A', mx < -move_thresh);
        pad_set_key(DIK_D, 'D', mx >  move_thresh);

        /* Right Stick -> Smooth 360-degree relative First-Person Look */
        float lx = 0.0f, ly = 0.0f;
        apply_radial_deadzone(raw_rx, raw_ry, deadzone, 1.65f, &lx, &ly);
        if (lx != 0.0f || ly != 0.0f) {
            double look_speed = 650.0 * (double)g_recomp_cfg.controller_rot_speed;
            double y_sign = g_recomp_cfg.controller_invert_y ? -1.0 : 1.0;
            g_look_rem_x += (double)lx * look_speed * dt;
            g_look_rem_y += (double)ly * look_speed * y_sign * dt;
            int32_t dx = (int32_t)trunc(g_look_rem_x);
            int32_t dy = (int32_t)trunc(g_look_rem_y);
            if (dx != 0 || dy != 0) {
                g_look_rem_x -= (double)dx;
                g_look_rem_y -= (double)dy;
                win32_input_inject_mouse_move_rel(dx, dy);
            }
        } else {
            g_look_rem_x = 0.0;
            g_look_rem_y = 0.0;
        }

        /* RT / A = Primary Attack (LMB), LT / B = Secondary Attack (RMB) */
        bool want_lmb = btn_a || (rt > 0.35f);
        bool want_rmb = btn_b || (lt > 0.35f);
        if (want_lmb && !g_pad_lmb_held && rt > 0.35f) pad_rumble(0x2800, 0x3800, 45);
        if (want_rmb && !g_pad_rmb_held && lt > 0.35f) pad_rumble(0x3800, 0x4800, 55);
        pad_set_lmb(want_lmb);
        pad_set_rmb(want_rmb);
        return;
    }

    /* ==================== RTS DUNGEON & MENU MODE ==================== */
    /* Release possession movement keys if left over */
    pad_set_key(DIK_W, 'W', false);
    pad_set_key(DIK_S, 'S', false);
    pad_set_key(DIK_A, 'A', false);
    pad_set_key(DIK_D, 'D', false);

    /* Choose which stick drives cursor vs camera (in 2D menus, LS always works as cursor) */
    bool swap = g_recomp_cfg.controller_swap_sticks && rts_camera_free;
    float cur_raw_x = swap ? raw_rx : raw_lx;
    float cur_raw_y = swap ? raw_ry : raw_ly;
    float cam_raw_x = swap ? raw_lx : raw_rx;
    float cam_raw_y = swap ? raw_ly : raw_ry;

    /* When in a 2D menu with swap enabled, allow either stick to move the cursor */
    if (g_recomp_cfg.controller_swap_sticks && !rts_camera_free) {
        float lmag = raw_lx * raw_lx + raw_ly * raw_ly;
        float rmag = raw_rx * raw_rx + raw_ry * raw_ry;
        if (rmag > lmag) {
            cur_raw_x = raw_rx;
            cur_raw_y = raw_ry;
        }
    }

    bool lt_held = (lt > 0.25f);
    bool rt_held = (rt > 0.35f);

    /* 1. Virtual Keeper Hand Cursor */
    float cx = 0.0f, cy = 0.0f;
    apply_radial_deadzone(cur_raw_x, cur_raw_y, deadzone, 1.75f, &cx, &cy);
    if (cx != 0.0f || cy != 0.0f) {
        double speed = (double)fb_h * 0.90 * (double)g_recomp_cfg.controller_cursor_speed;
        if (lt_held) speed *= 0.38; /* Precision slow-down for HUD buttons / minimap */
        g_cursor_fx += (double)cx * speed * dt;
        g_cursor_fy += (double)cy * speed * dt;
        if (g_cursor_fx < 0.0) g_cursor_fx = 0.0;
        if (g_cursor_fy < 0.0) g_cursor_fy = 0.0;
        if (g_cursor_fx > (double)(fb_w - 1u)) g_cursor_fx = (double)(fb_w - 1u);
        if (g_cursor_fy > (double)(fb_h - 1u)) g_cursor_fy = (double)(fb_h - 1u);
        win32_input_inject_mouse_move_abs((int32_t)llround(g_cursor_fx), (int32_t)llround(g_cursor_fy));
    }

    /* 2. Mouse buttons: A / RT = Left Click (Dig / Pick Up / Select), B = Right Click (Slap / Drop / Cancel) */
    pad_set_lmb(btn_a || rt_held);
    pad_set_rmb(btn_b);

    /* 3. Camera Pan / Orbit Rotate / Zoom (only when overhead RTS camera is active & unlocked) */
    if (rts_camera_free) {
        float ax = 0.0f, ay = 0.0f;
        apply_radial_deadzone(cam_raw_x, cam_raw_y, deadzone, 1.50f, &ax, &ay);

        bool rotate_mode = lt_held || btn_rs;
        if (rotate_mode) {
            g_pan_rem_x = 0.0;
            g_pan_rem_y = 0.0;
            if (ax != 0.0f || ay != 0.0f) {
                /* Equivalent to MMB pixel deltas fed into CCamera::addRotation */
                double rot_rate = 340.0 * (double)g_recomp_cfg.controller_rot_speed;
                double y_sign = g_recomp_cfg.controller_invert_y ? -1.0 : 1.0;
                g_rot_rem_x += (double)ax * rot_rate * dt;
                g_rot_rem_y += (double)ay * rot_rate * y_sign * dt;
                int32_t rdx = (int32_t)trunc(g_rot_rem_x);
                int32_t rdy = (int32_t)trunc(g_rot_rem_y);
                g_rot_rem_x -= (double)rdx;
                g_rot_rem_y -= (double)rdy;
                if (out_cam_rot_dx) *out_cam_rot_dx = rdx;
                if (out_cam_rot_dy) *out_cam_rot_dy = rdy;
            }
        } else {
            g_rot_rem_x = 0.0;
            g_rot_rem_y = 0.0;
            if (ax != 0.0f || ay != 0.0f) {
                /* Equivalent to RMB pan pixel deltas fed into CCamera::addPosition */
                double pan_rate = 520.0 * (double)g_recomp_cfg.controller_pan_speed;
                g_pan_rem_x += (double)ax * pan_rate * dt;
                g_pan_rem_y += (double)ay * pan_rate * dt;
                int32_t pdx = (int32_t)trunc(g_pan_rem_x);
                int32_t pdy = (int32_t)trunc(g_pan_rem_y);
                g_pan_rem_x -= (double)pdx;
                g_pan_rem_y -= (double)pdy;
                if (out_cam_pan_dx) *out_cam_pan_dx = pdx;
                if (out_cam_pan_dy) *out_cam_pan_dy = pdy;
            }
        }

        /* LB = Zoom Out (+), RB = Zoom In (-) -> proportional zoom units (scaled by zoom distance) */
        int zoom_dir = (btn_lb ? 1 : 0) - (btn_rb ? 1 : 0);
        if (zoom_dir != 0) {
            /* Units are 1/1000ths of current zoom distance (applied multiplicatively in CCamera::addZoom) */
            double zoom_rate = 1200.0 * (double)g_recomp_cfg.controller_zoom_speed;
            g_zoom_rem += (double)zoom_dir * zoom_rate * dt;
            int32_t dz = (int32_t)trunc(g_zoom_rem);
            g_zoom_rem -= (double)dz;
            if (out_cam_zoom_delta) *out_cam_zoom_delta = dz;
        } else {
            g_zoom_rem = 0.0;
        }
    } else {
        g_pan_rem_x = g_pan_rem_y = 0.0;
        g_rot_rem_x = g_rot_rem_y = 0.0;
        g_zoom_rem  = 0.0;
    }
}

bool recomp_controller_is_skip_event(const void *sdl_event) {
    if (!sdl_event || !g_recomp_cfg.controller_enabled) return false;
    const SDL_Event *ev = (const SDL_Event *)sdl_event;
    if (ev->type == SDL_CONTROLLERDEVICEADDED || ev->type == SDL_CONTROLLERDEVICEREMOVED) {
        recomp_controller_handle_event(sdl_event);
        return false;
    }
    if (ev->type == SDL_CONTROLLERBUTTONDOWN) {
        switch (ev->cbutton.button) {
            case SDL_CONTROLLER_BUTTON_A:
            case SDL_CONTROLLER_BUTTON_B:
            case SDL_CONTROLLER_BUTTON_X:
            case SDL_CONTROLLER_BUTTON_Y:
            case SDL_CONTROLLER_BUTTON_START:
            case SDL_CONTROLLER_BUTTON_BACK:
                return true;
            default:
                break;
        }
    }
    return false;
}

void recomp_controller_get_status(RecompControllerStatus *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    int count = 0;
    for (int i = 0; i < MAX_CONTROLLERS; i++) {
        if (g_pads[i].ctrl) count++;
    }
    out->connected_count = count;
    out->possession_mode = g_prev_possession;
    out->active_hud_tab  = g_active_hud_tab;

    SDL_GameController *pad = active_pad();
    if (pad) {
        out->connected = true;
        const char *name = SDL_GameControllerName(pad);
        snprintf(out->name, sizeof(out->name), "%s", name ? name : "Unknown Controller");
        snprintf(out->type_label, sizeof(out->type_label), "%s", controller_type_string(pad));
#if SDL_VERSION_ATLEAST(2, 0, 18)
        out->has_rumble = (SDL_GameControllerHasRumble(pad) == SDL_TRUE);
#elif SDL_VERSION_ATLEAST(2, 0, 9)
        out->has_rumble = true;
#else
        out->has_rumble = false;
#endif
    } else {
        snprintf(out->name, sizeof(out->name), "No controller detected");
        snprintf(out->type_label, sizeof(out->type_label), "None");
    }
}

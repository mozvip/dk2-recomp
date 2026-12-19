#ifndef DK2_RECOMP_CONTROLLER_H
#define DK2_RECOMP_CONTROLLER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RecompControllerStatus {
    bool connected;
    int  connected_count;
    char name[128];
    char type_label[32];
    bool has_rumble;
    bool possession_mode;
    int  active_hud_tab;
} RecompControllerStatus;

/* Lifecycle */
void recomp_controller_init(void);
void recomp_controller_shutdown(void);

/* Process an SDL_Event for controller hot-plug, overlay toggle, and edge actions.
 * Returns true if the event was consumed as a special host hotkey (e.g. toggle F10 menu). */
bool recomp_controller_handle_event(const void *sdl_event);

/* Called when the F10 overlay opens/closes so held virtual inputs are cleanly released. */
void recomp_controller_on_overlay_toggled(bool open);

/* Keep the sub-pixel virtual cursor accumulator aligned whenever the physical mouse or
 * guest SetCursorPos moves the cursor. */
void recomp_controller_sync_cursor(int32_t x, int32_t y);

/* Per-frame/per-pump update for analog sticks, triggers, and continuous camera controls.
 * Produces deltas to be applied directly to DK2's CCamera (in RTS mode). */
void recomp_controller_tick(uint32_t fb_w, uint32_t fb_h,
                            bool is_possession, bool rts_camera_free,
                            int32_t *out_cam_pan_dx, int32_t *out_cam_pan_dy,
                            int32_t *out_cam_rot_dx, int32_t *out_cam_rot_dy,
                            int32_t *out_cam_zoom_delta);

/* Returns true if an SDL_Event is a controller button press that should skip cinematics. */
bool recomp_controller_is_skip_event(const void *sdl_event);

/* Snapshot current controller connection & mode status for the F10 overlay. */
void recomp_controller_get_status(RecompControllerStatus *out);

#ifdef __cplusplus
}
#endif

#endif /* DK2_RECOMP_CONTROLLER_H */

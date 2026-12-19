#ifndef DK2_RECOMP_OVERLAY_H
#define DK2_RECOMP_OVERLAY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RecompConfig {
    /* Display & Widescreen */
    bool  hor_plus_fov;          /* True Hor+ widescreen/ultrawide 3D FOV (vs original Vert-) */
    bool  fps_limit_enabled;     /* Frame rate cap */
    int   fps_limit;             /* Target FPS when fps_limit_enabled is true */
    float cursor_scale;          /* 0.0 = auto (capped 1.5x), or explicit 0.5..4.0 */

    /* Modern Camera & Controls */
    bool  mmb_rotate;            /* Middle-mouse-button drag yaw+pitch rotation */
    float rot_sens;              /* Rotation sensitivity */
    bool  rmb_pan;               /* Right-mouse-button drag panning */
    float pan_sens;              /* Pan sensitivity */
    bool  wheel_zoom;            /* Mouse wheel camera zoom */
    bool  disable_border_scroll; /* Disable screen-edge mouse scrolling */
    float key_pan_speed;         /* Keyboard camera pan speed multiplier (default 0.45) */

    /* Controller / Gamepad */
    bool  controller_enabled;      /* Master enable for SDL_GameController input */
    bool  controller_swap_sticks;  /* Swap LS/RS in RTS mode (Off: LS=Cursor/RS=Pan, On: LS=Pan/RS=Cursor) */
    bool  controller_invert_y;     /* Invert Y axis for camera pitch & Possession look */
    bool  controller_rumble;       /* Subtle haptic feedback on actions */
    float controller_deadzone;     /* Radial analog stick deadzone (0.05..0.40) */
    float controller_cursor_speed; /* Virtual Keeper hand cursor speed multiplier (0.25..3.0) */
    float controller_pan_speed;    /* Analog camera pan speed multiplier (0.25..3.0) */
    float controller_rot_speed;    /* Analog camera rotation & Possession look multiplier (0.25..3.0) */
    float controller_zoom_speed;   /* Camera zoom speed multiplier (0.25..3.0) */

    /* Audio */
    bool  mute_audio;            /* Mute all audio output */
    float master_volume;         /* 0.0..1.0 master volume multiplier */

    /* Global Graphical Enhancements Master Switch */
    bool  enhancements_enabled;  /* Master toggle for PBR, Water, SSAO, Bloom, RT/PT & HD textures */

    /* Texture Replacements */
    bool  replace_textures;      /* Replace 3D textures from <tex_dir>/replace/<hash>*.png */
    bool  dump_textures;         /* Dump unique 3D textures to <tex_dir>/dump/<hash>_WxH.png */

    /* Vulkan Post-Processing & PBR */
    bool  vk_ssao_enabled;       /* Screen-space ambient occlusion (Vulkan only) */
    float vk_ssao_strength;      /* 0.0..1.0 AO darkening intensity */
    float vk_ssao_radius;        /* 8.0..64.0 pixel sample radius */
    bool  vk_bloom_enabled;      /* Selective HDR bloom for torches/lava/spells (Vulkan only) */
    float vk_bloom_strength;     /* 0.0..2.0 bloom intensity */
    float vk_bloom_threshold;    /* 0.15..0.95 bright-pass threshold */
    bool  vk_pbr_enabled;        /* Companion normal+roughness map lighting (Vulkan only) */
    float vk_pbr_bump;           /* 0.0..2.5 bump relief depth */
    float vk_pbr_spec;           /* 0.0..2.0 specular highlight intensity */
    bool  vk_water_enabled;      /* Procedural animated water ripples/Fresnel/caustics (Vulkan only) */
    float vk_water_strength;     /* 0.0..2.0 water effect intensity */

    /* Vulkan Hardware Ray Tracing (VK_KHR_ray_query) */
    bool  vk_rt_enabled;         /* Hardware ray-traced lighting & reflections */
    bool  vk_rt_full_pt;         /* Full Path Tracing mode (replaces baked vertex lighting) */
    bool  vk_rt_temporal;        /* Temporal SVGF reprojection & accumulation */
    float vk_rt_ao_strength;     /* 0.0..1.0 RTAO contact shadow intensity */
    float vk_rt_gi_strength;     /* 0.0..2.0 multi-bounce diffuse GI intensity */
    float vk_rt_refl_strength;   /* 0.0..1.5 glossy/water reflection intensity */
    float vk_rt_direct_strength; /* 0.0..2.0 NEE dynamic point light & soft shadow intensity */
    int   vk_rt_spp;             /* 1..8 rays per pixel (half-res) */
    int   vk_rt_bounces;         /* 1..4 path tracing bounce depth */

    /* Overlay */
    bool  show_fps_hud;          /* Show compact FPS/frametime HUD when F10 menu is closed */
} RecompConfig;

typedef struct RecompFrameStats {
    uint32_t frame_num;
    uint32_t fb_w;
    uint32_t fb_h;
    uint32_t fb_bpp;
    int      win_w;
    int      win_h;
    bool     d3d_active;
    uint32_t draw_calls;
    uint32_t triangles;
    uint32_t vertices;
    uint32_t tex_uploads;
    uint32_t tex_binds;
    double   frame_ms;
    double   work_ms;
    double   game_cpu_ms;
    double   d3d_draw_ms;
    double   fb_convert_ms;
    double   fb_upload_ms;
    double   fb_clear_ms;
    double   swap_ms;
} RecompFrameStats;

extern RecompConfig g_recomp_cfg;

/* Initialize default config from environment variables (safe to call multiple times). */
void recomp_config_init(void);

/* ImGui lifecycle & per-frame hooks */
void recomp_overlay_init(void *sdl_window, void *sdl_gl_context);
void recomp_overlay_init_vulkan(void *sdl_window);
void recomp_overlay_shutdown(void);
void recomp_overlay_toggle(void);
void recomp_overlay_set_open(bool open);
bool recomp_overlay_is_open(void);

/* Forward an SDL_Event to ImGui. Returns true if ImGui consumed the event (block game input). */
bool recomp_overlay_process_event(const void *sdl_event);

/* Render the F10 ImGui menu and/or compact FPS HUD right before swap/present. */
void recomp_overlay_render(const RecompFrameStats *stats);
void recomp_overlay_render_vulkan(void *vk_cmd_buffer, const RecompFrameStats *stats);

/* Query live config toggles & frame-rate-independent helpers (callable from lifted C chunks). */
bool recomp_cfg_hor_plus_fov(void);
bool recomp_cfg_disable_border_scroll(void);
void recomp_set_frame_dt_ms(double dt_ms);
int32_t recomp_scale_key_pan_vel(int32_t vel);
uint32_t recomp_scale_key_pan_dt(uint32_t dt_ms);

#ifdef __cplusplus
}
#endif

#endif /* DK2_RECOMP_OVERLAY_H */

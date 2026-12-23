#ifndef DK2_VK_RENDERER_H
#define DK2_VK_RENDERER_H

#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VkDk2Camera {
    float pos[3];        /* World-space camera position (0x00760ab8) */
    float rot[9];        /* 3x3 column-major camera rotation matrix R (0x00760ac4) */
    float proj_scale;    /* Focal length / projection scale (0x00760ae8) */
    float cx, cy;        /* Viewport center in DK2 fb pixels (0x00760afc, 0x00760b00) */
    bool  valid;
} VkDk2Camera;

typedef struct VkDk2Vertex {
    float x, y, z, rhw;
    float r, g, b, a;
    float u, v;
} VkDk2Vertex;

typedef struct VkDk2DrawState {
    uint32_t fb_w;
    uint32_t fb_h;
    uint32_t ptype;       /* 1=points, 2=lines, 3=line_strip, 4=tri_list, 5=tri_strip, 6=tri_fan */
    bool     z_enable;
    bool     z_write;
    uint32_t z_func;
    bool     alpha_blend;
    uint32_t src_blend;
    uint32_t dst_blend;
    bool     alpha_test;
    uint32_t alpha_func;
    uint32_t alpha_ref;
    bool     use_tex;
    uint32_t tex_id;      /* 1-based handle returned by vk_renderer_upload_texture */
    uint32_t addr_u;
    uint32_t addr_v;
    uint32_t color_op;
    uint32_t color_arg1;
    uint32_t color_arg2;
    uint32_t alpha_op;
    uint32_t alpha_arg1;
    uint32_t alpha_arg2;
    uint32_t tfactor;
    bool     fog_enable;
    uint32_t fog_color;
    float    fog_start;
    float    fog_end;
} VkDk2DrawState;

typedef struct VkHudBand {
    uint32_t y0;
    uint32_t y1;
} VkHudBand;

typedef struct VkImGuiInitInfo {
    VkInstance       instance;
    VkPhysicalDevice physical_device;
    VkDevice         device;
    uint32_t         queue_family;
    VkQueue          queue;
    VkDescriptorPool descriptor_pool;
    VkRenderPass     render_pass;
    uint32_t         min_image_count;
    uint32_t         image_count;
    const char      *gpu_name;
    const char      *api_version;
} VkImGuiInitInfo;

/* Renderer selection: true = Vulkan (default), false = OpenGL 2.x */
bool vk_renderer_is_enabled(void);
void vk_renderer_set_enabled(bool enable);

/* Lifecycle */
bool vk_renderer_init(void *sdl_window, uint32_t fb_w, uint32_t fb_h);
void vk_renderer_shutdown(void);
void vk_renderer_get_imgui_info(VkImGuiInitInfo *out);

/* Texture management (returns 1-based handle, 0 on failure) */
uint32_t vk_renderer_upload_texture(uint32_t existing_id, uint32_t w, uint32_t h,
                                    const uint32_t *rgba, bool gen_mipmaps);

/* Attach or clear an optional companion Normal+Roughness map on an existing texture slot */
void vk_renderer_upload_normal_map(uint32_t tex_id, uint32_t w, uint32_t h,
                                   const uint32_t *rgba, bool gen_mipmaps);

/* Per-frame rendering */
void vk_renderer_set_camera(const VkDk2Camera *cam);
void vk_renderer_begin_frame(uint32_t fb_w, uint32_t fb_h);
void vk_renderer_draw_primitives(const VkDk2DrawState *st, const VkDk2Vertex *verts, uint32_t vcnt);
void vk_renderer_composite_hud(uint32_t fb_w, uint32_t fb_h, const uint32_t *rgba,
                               const VkHudBand *bands, uint32_t band_count, bool overlay);

/* Hardware Ray Tracing status (VK_KHR_acceleration_structure + VK_KHR_ray_query) */
bool     vk_renderer_rt_is_supported(void);
uint32_t vk_renderer_rt_get_tri_count(void);
uint32_t vk_renderer_rt_get_light_count(void);

typedef struct VkProfileStats {
    bool     valid;
    uint32_t swap_w;
    uint32_t swap_h;
    uint32_t msaa;
    uint32_t rt_w;
    uint32_t rt_h;
    uint32_t rt_tris;
    uint32_t rt_lights;
    uint32_t rp3d_splits;
    uint32_t tex_sync_uploads;
    uint32_t hud_upload_kb;
    /* GPU pass durations (ms) from Vulkan timestamp queries */
    double   gpu_total_ms;
    double   gpu_pass1_ms;
    double   gpu_hud_copy_ms;
    double   gpu_rt_as_ms;
    double   gpu_rt_trace_ms;
    double   gpu_rt_temporal_ms;
    double   gpu_rt_denoise0_ms;
    double   gpu_rt_denoise1_ms;
    double   gpu_ssao_ms;
    double   gpu_bloom_ms;
    double   gpu_pass2_ms;
    /* CPU sub-stage durations (ms) inside vk_renderer / vk_raytrace */
    double   cpu_fence_wait_ms;
    double   cpu_acquire_ms;
    double   cpu_water_det_ms;
    double   cpu_rt_push_ms;
    double   cpu_rt_lights_ms;
} VkProfileStats;

void vk_renderer_get_profile_stats(VkProfileStats *out);

/* Present the frame, optionally invoking an ImGui render callback inside the active render pass
 * and optionally saving a PPM screenshot. */
typedef void (*VkOverlayRenderFn)(VkCommandBuffer cmd, void *user_data);
void vk_renderer_end_and_present(bool vsync, VkOverlayRenderFn overlay_cb, void *overlay_user,
                                 const char *screenshot_ppm_path);

#ifdef __cplusplus
}
#endif

#endif /* DK2_VK_RENDERER_H */

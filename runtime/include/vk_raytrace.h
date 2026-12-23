#ifndef DK2_VK_RAYTRACE_H
#define DK2_VK_RAYTRACE_H

#include "vk_renderer.h"
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

#define VK_RT_MAX_FRAMES 2

typedef struct VkRtInitInfo {
    VkPhysicalDevice phys;
    VkDevice         dev;
    uint32_t         qfam;
    VkQueue          queue;
    VkCommandPool    cmd_pool;
} VkRtInitInfo;

typedef struct VkRtTraceParams {
    float ao_strength;
    float direct_strength;
    float gi_strength;
    float refl_strength;
    int   spp;
    int   max_bounces;
    bool  full_pt;
    bool  temporal;
    float time_sec;
} VkRtTraceParams;

/* Returns true if the physical device supports VK_KHR_acceleration_structure,
 * VK_KHR_ray_query, VK_KHR_deferred_host_operations, and Vulkan 1.2 BDA. */
bool vk_rt_check_device_support(VkPhysicalDevice phys);

/* Initialize RT pipelines, buffers, and half-res output targets. */
bool vk_rt_init(const VkRtInitInfo *info, uint32_t swap_w, uint32_t swap_h);
void vk_rt_resize(uint32_t swap_w, uint32_t swap_h);
void vk_rt_set_scene_view(VkImageView scene_view, VkSampler sampler);
void vk_rt_shutdown(void);
bool vk_rt_is_ready(void);

/* Per-frame scene ingestion */
void vk_rt_set_camera(uint32_t frame_idx, const VkDk2Camera *cam);
void vk_rt_begin_frame(uint32_t frame_idx, const VkDk2Camera *cam,
                       uint32_t fb_w, uint32_t fb_h,
                       float vp_x0, float vp_y0, float vp_w, float vp_h);

void vk_rt_push_triangles(uint32_t frame_idx, const VkDk2Vertex *tris, uint32_t vert_count,
                          const float tex_avg_rgb[3], bool is_water, bool is_emissive);

/* Push a dynamic point light extracted from an additive 3D emitter (torches, fireballs, spells) */
void vk_rt_push_emitter(uint32_t frame_idx, const VkDk2Vertex *tris, uint32_t vert_count,
                        const float tex_avg_rgb[3]);

/* Build per-frame BLAS + TLAS and dispatch multi-bounce path tracing + temporal SVGF + denoise.
 * Optional ts_pool/ts_base records 6 GPU timestamps:
 *   +0=start, +1=AS done, +2=trace done, +3=temporal done, +4=denoise0 done, +5=denoise1 done.
 * Returns true if RT output was updated this frame. */
bool vk_rt_build_and_trace(VkCommandBuffer cmd, uint32_t frame_idx, const VkRtTraceParams *params,
                           VkQueryPool ts_pool, uint32_t ts_base);

/* Output image view (R16G16B16A16_SFLOAT) in SHADER_READ_ONLY_OPTIMAL. */
VkImageView vk_rt_get_output_view(void);
uint32_t    vk_rt_get_last_tri_count(void);
uint32_t    vk_rt_get_last_light_count(void);
void        vk_rt_get_resolution(uint32_t *out_w, uint32_t *out_h);
double      vk_rt_get_last_lights_cpu_ms(void);

#ifdef __cplusplus
}
#endif

#endif /* DK2_VK_RAYTRACE_H */

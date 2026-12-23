#include "vk_renderer.h"
#include "vk_raytrace.h"
#include "recomp_overlay.h"
#include "win32_hle.h"

#include <SDL.h>
#include <SDL_vulkan.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Embedded SPIR-V shaders compiled at build time by glslc -mfmt=c (includes outer braces) */
static const uint32_t kDk2VertSpv[] =
#include "dk2_vert_spv.inc"
;
static const uint32_t kDk2FragSpv[] =
#include "dk2_frag_spv.inc"
;
static const uint32_t kPostVertSpv[] =
#include "post_fullscreen_vert_spv.inc"
;
static const uint32_t kPostDepthDownSpv[] =
#include "post_depth_down_frag_spv.inc"
;
static const uint32_t kPostDepthDownMsSpv[] =
#include "post_depth_down_ms_frag_spv.inc"
;
static const uint32_t kPostSsaoSpv[] =
#include "post_ssao_frag_spv.inc"
;
static const uint32_t kPostSsaoBlurSpv[] =
#include "post_ssao_blur_frag_spv.inc"
;
static const uint32_t kPostBloomSpv[] =
#include "post_bloom_frag_spv.inc"
;
static const uint32_t kPostCompositeSpv[] =
#include "post_composite_frag_spv.inc"
;

typedef struct {
    float params0[4];
    float params1[4];
} VkPostPushConstants;

typedef struct {
    VkImage        image;
    VkDeviceMemory memory;
    VkImageView    view;
    VkFramebuffer  fb;
    uint32_t       w, h;
} VkOffscreenTarget;

#define VK_MAX_FRAMES         2
#define VK_MAX_TEXTURES       4096
#define VK_MAX_PIPELINES      256
#define VK_VB_CAPACITY        (8u * 1024u * 1024u)  /* 8 MB per frame (~220k vertices) */
#define VK_TEX_STAGE_CAPACITY (16u * 1024u * 1024u) /* 16 MB per-frame async texture upload ring */
#define VK_TS_COUNT           16u

enum {
    VK_TS_FRAME_START  = 0,
    VK_TS_PASS1_END    = 1,
    VK_TS_HUD_END      = 2,
    VK_TS_RT_BASE      = 3, /* 3..8: start, AS, trace, temporal, den0, den1 */
    VK_TS_SSAO_START   = 9,
    VK_TS_SSAO_END     = 10,
    VK_TS_BLOOM_START  = 11,
    VK_TS_BLOOM_END    = 12,
    VK_TS_PASS2_START  = 13,
    VK_TS_FRAME_END    = 14,
};

typedef struct {
    float    inv_fb_and_fog[4];
    float    tfactor[4];
    float    fog_color[4];
    uint32_t state_bits[4];
    float    pbr_params[4];   /* x=bump, y=spec, z=has_nrm, w=fb_aspect */
    float    water_params[4]; /* x=strength (0=off), y=time_sec, z=inv_k, w=has_world_basis */
    float    water_wx[4];     /* xyz=world X covector in v_vpos space, w=cam_pos.x */
    float    water_wy[4];     /* xyz=world Y covector in v_vpos space, w=cam_pos.y */
} VkPushConstants;

typedef struct {
    VkImage         image;
    VkDeviceMemory  memory;
    VkImageView     view;
    uint32_t        w, h, mips;
    /* Optional companion Normal+Roughness map (<hash>_nrm.png) */
    VkImage         nrm_image;
    VkDeviceMemory  nrm_memory;
    VkImageView     nrm_view;
    uint32_t        nrm_w, nrm_h, nrm_mips;
    float           avg_rgb[3]; /* Average albedo for RT bounce/reflection shading */
    bool            is_emissive;/* Heuristic emissive flag (lava/fire) for RT GI */
    bool            has_alpha;  /* Texture has transparent cutout regions (sprites/icons/flowers) */
    bool            has_color;  /* Texture has non-black RGB pixels (excludes pure-black shadow decals) */
    uint8_t         opaque_color_mask[128]; /* 32x32 UV grid: bit=1 iff opaque (a>215) & non-black (rgb>10) */
    VkDescriptorSet sets[4]; /* [wrap_u * 2 + wrap_v] */
} VkTexSlot;

typedef struct {
    uint64_t   key;
    VkPipeline pipeline;
} VkPipeEntry;

typedef struct {
    VkCommandBuffer cmd;
    VkCommandBuffer upload_cmd;
    bool            has_uploads;
    VkSemaphore     img_avail;
    VkSemaphore     render_done;
    VkFence         in_flight;
    VkBuffer        vb;
    VkDeviceMemory  vb_mem;
    uint8_t        *vb_mapped;
    uint32_t        vb_used;
    VkBuffer        hud_stage;
    VkDeviceMemory  hud_stage_mem;
    uint8_t        *hud_stage_mapped;
    size_t          hud_stage_cap;
    VkBuffer        tex_stage;
    VkDeviceMemory  tex_stage_mem;
    uint8_t        *tex_stage_mapped;
    uint32_t        tex_stage_used;
    VkQueryPool     ts_pool;
    uint32_t        ts_mask;
    bool            ts_submitted;
} VkFrameData;

static bool             g_vk_prof_enabled = false;
static float            g_vk_ts_period_ns = 0.0f;
static VkProfileStats   g_vk_prof_stats   = {0};
static uint32_t         g_prof_rp3d_splits     = 0;
static uint32_t         g_prof_tex_sync_ups    = 0;
static uint32_t         g_prof_hud_bytes       = 0;
static uint64_t         g_prof_water_det_ticks = 0;
static uint64_t         g_prof_rt_push_ticks   = 0;
static double           g_prof_fence_wait_ms   = 0.0;
static double           g_prof_acquire_ms      = 0.0;

static bool             g_vk_enabled      = true;
static bool             g_vk_ready        = false;
static bool             g_rt_supported    = false;
static VkDk2Camera      g_cur_cam         = {0};
static SDL_Window      *g_vk_win          = NULL;
static VkInstance       g_inst            = VK_NULL_HANDLE;
static VkSurfaceKHR     g_surface         = VK_NULL_HANDLE;
static VkPhysicalDevice g_phys            = VK_NULL_HANDLE;
static VkDevice         g_dev             = VK_NULL_HANDLE;
static uint32_t         g_qfam            = 0;
static VkQueue          g_queue           = VK_NULL_HANDLE;
static VkCommandPool    g_cmd_pool        = VK_NULL_HANDLE;
static VkDescriptorPool g_desc_pool       = VK_NULL_HANDLE;
static VkDescriptorPool g_imgui_desc_pool = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_set_layout = VK_NULL_HANDLE;
static VkPipelineLayout g_pipe_layout     = VK_NULL_HANDLE;
static VkShaderModule   g_vert_mod        = VK_NULL_HANDLE;
static VkShaderModule   g_frag_mod        = VK_NULL_HANDLE;
static VkSampler        g_samplers[4]     = {0};

static VkSwapchainKHR   g_swapchain       = VK_NULL_HANDLE;
static VkFormat         g_swap_fmt        = VK_FORMAT_B8G8R8A8_UNORM;
static VkFormat         g_depth_fmt       = VK_FORMAT_D32_SFLOAT;
static VkExtent2D       g_swap_ext        = {0, 0};
static uint32_t         g_swap_img_count  = 0;
static VkImage          g_swap_imgs[8]    = {0};
static VkImageView      g_swap_views[8]   = {0};
static VkImage          g_depth_img       = VK_NULL_HANDLE;
static VkDeviceMemory   g_depth_mem       = VK_NULL_HANDLE;
static VkImageView      g_depth_view      = VK_NULL_HANDLE;
static VkImage          g_msaa_color_img  = VK_NULL_HANDLE;
static VkDeviceMemory   g_msaa_color_mem  = VK_NULL_HANDLE;
static VkImageView      g_msaa_color_view = VK_NULL_HANDLE;
static VkSampleCountFlagBits g_msaa_samples = VK_SAMPLE_COUNT_1_BIT;
static float            g_max_aniso       = 1.0f;
static VkRenderPass     g_rp_3d           = VK_NULL_HANDLE;
static VkRenderPass     g_rp_hud          = VK_NULL_HANDLE;
static VkRenderPass     g_rp_post_r8      = VK_NULL_HANDLE;
static VkRenderPass     g_rp_post_r32f    = VK_NULL_HANDLE;
static VkRenderPass     g_rp_post_hdr     = VK_NULL_HANDLE;
static VkFramebuffer    g_fb_3d           = VK_NULL_HANDLE;
static VkFramebuffer    g_fbs_hud[8]      = {0};
static bool             g_cur_vsync       = true;

/* Post-processing offscreen targets & pipelines (Depth Downsample + SSAO + Bloom + Composite) */
static VkOffscreenTarget g_scene_color    = {0};
static VkOffscreenTarget g_half_depth     = {0};
static VkOffscreenTarget g_ssao_raw       = {0};
static VkOffscreenTarget g_ssao_tmp       = {0};
static VkOffscreenTarget g_ssao_blur      = {0};
static VkOffscreenTarget g_bloom_a        = {0};
static VkOffscreenTarget g_bloom_b        = {0};
static VkSampler         g_post_sampler   = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_post_dsl_1 = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_post_dsl_2 = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_post_dsl_3 = VK_NULL_HANDLE;
static VkPipelineLayout  g_post_pl_1      = VK_NULL_HANDLE;
static VkPipelineLayout  g_post_pl_2      = VK_NULL_HANDLE;
static VkPipelineLayout  g_post_pl_3      = VK_NULL_HANDLE;
static VkPipeline        g_pipe_depth_down = VK_NULL_HANDLE;
static VkPipeline        g_pipe_ssao      = VK_NULL_HANDLE;
static VkPipeline        g_pipe_ssao_blur = VK_NULL_HANDLE;
static VkPipeline        g_pipe_bloom     = VK_NULL_HANDLE;
static VkPipeline        g_pipe_composite = VK_NULL_HANDLE;
static VkDescriptorSet   g_ds_depth_down  = VK_NULL_HANDLE;
static VkDescriptorSet   g_ds_ssao        = VK_NULL_HANDLE;
static VkDescriptorSet   g_ds_ssao_blur_h = VK_NULL_HANDLE;
static VkDescriptorSet   g_ds_ssao_blur_v = VK_NULL_HANDLE;
static VkDescriptorSet   g_ds_bloom_ext   = VK_NULL_HANDLE;
static VkDescriptorSet   g_ds_bloom_h     = VK_NULL_HANDLE;
static VkDescriptorSet   g_ds_bloom_v     = VK_NULL_HANDLE;
static VkDescriptorSet   g_ds_composite   = VK_NULL_HANDLE;
static bool              g_has_3d_draws   = false;
static float             g_frame_time_sec = 0.0f;

static VkFrameData      g_frames[VK_MAX_FRAMES];
static uint32_t         g_frame_idx       = 0;
static uint32_t         g_cur_img_idx     = 0;
static bool             g_frame_active    = false;
static bool             g_in_3d_pass      = false;
static VkPipeline       g_bound_pipe      = VK_NULL_HANDLE;
static VkDescriptorSet  g_bound_set       = VK_NULL_HANDLE;
static uint32_t         g_cur_fb_w        = 1024;
static uint32_t         g_cur_fb_h        = 768;

static VkTexSlot        g_textures[VK_MAX_TEXTURES];
static uint32_t         g_next_tex_id     = 1; /* 0 = 1x1 white, 1.. = game textures */
static VkTexSlot        g_hud_tex         = {0};
static VkTexSlot        g_flat_nrm        = {0}; /* 1x1 flat normal (128,128,255,220) fallback */
static VkPipeEntry      g_pipes[VK_MAX_PIPELINES];
static uint32_t         g_pipe_count      = 0;

static char             g_gpu_name[128]   = "Vulkan GPU";
static char             g_api_ver[64]     = "Vulkan 1.1";

bool vk_renderer_is_enabled(void) {
    return g_vk_enabled;
}

void vk_renderer_set_enabled(bool enable) {
    g_vk_enabled = enable;
}

void vk_renderer_set_camera(const VkDk2Camera *cam) {
    if (cam) g_cur_cam = *cam;
    else     memset(&g_cur_cam, 0, sizeof(g_cur_cam));
    if (vk_rt_is_ready()) {
        vk_rt_set_camera(g_frame_idx, &g_cur_cam);
    }
}

bool vk_renderer_rt_is_supported(void) {
    return g_rt_supported && vk_rt_is_ready();
}

uint32_t vk_renderer_rt_get_tri_count(void) {
    return vk_rt_get_last_tri_count();
}

uint32_t vk_renderer_rt_get_light_count(void) {
    return vk_rt_get_last_light_count();
}

void vk_renderer_get_profile_stats(VkProfileStats *out) {
    if (!out) return;
    *out = g_vk_prof_stats;
    out->swap_w = g_swap_ext.width;
    out->swap_h = g_swap_ext.height;
    out->msaa   = (uint32_t)g_msaa_samples;
    vk_rt_get_resolution(&out->rt_w, &out->rt_h);
    out->rt_tris   = vk_rt_get_last_tri_count();
    out->rt_lights = vk_rt_get_last_light_count();
    out->rp3d_splits      = g_prof_rp3d_splits;
    out->tex_sync_uploads = g_prof_tex_sync_ups;
    out->hud_upload_kb    = g_prof_hud_bytes / 1024u;
    uint64_t freq = SDL_GetPerformanceFrequency();
    double to_ms = freq ? (1000.0 / (double)freq) : 0.0;
    out->cpu_fence_wait_ms = g_prof_fence_wait_ms;
    out->cpu_acquire_ms    = g_prof_acquire_ms;
    out->cpu_water_det_ms  = (double)g_prof_water_det_ticks * to_ms;
    out->cpu_rt_push_ms    = (double)g_prof_rt_push_ticks * to_ms;
    out->cpu_rt_lights_ms  = vk_rt_get_last_lights_cpu_ms();
}

static inline void prof_write_ts(VkFrameData *fr, VkPipelineStageFlagBits stage, uint32_t idx) {
    if (g_vk_prof_enabled && fr->ts_pool != VK_NULL_HANDLE) {
        vkCmdWriteTimestamp(fr->cmd, stage, fr->ts_pool, idx);
        fr->ts_mask |= (1u << idx);
    }
}

static uint32_t find_mem_type(uint32_t type_bits, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) {
            return i;
        }
    }
    return 0;
}

static bool create_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
                          VkBuffer *out_buf, VkDeviceMemory *out_mem) {
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(g_dev, &bi, NULL, out_buf) != VK_SUCCESS) return false;

    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g_dev, *out_buf, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits, props);
    if (vkAllocateMemory(g_dev, &ai, NULL, out_mem) != VK_SUCCESS) {
        vkDestroyBuffer(g_dev, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        return false;
    }
    vkBindBufferMemory(g_dev, *out_buf, *out_mem, 0);
    return true;
}

static VkCommandBuffer begin_oneshot(void) {
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    ai.commandPool = g_cmd_pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(g_dev, &ai, &cmd);
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    return cmd;
}

static void end_oneshot(VkCommandBuffer cmd) {
    vkEndCommandBuffer(cmd);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkQueueSubmit(g_queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(g_queue);
    vkFreeCommandBuffers(g_dev, g_cmd_pool, 1, &cmd);
}

static void cmd_image_barrier(VkCommandBuffer cmd, VkImage img,
                              VkImageLayout old_lay, VkImageLayout new_lay,
                              VkAccessFlags src_acc, VkAccessFlags dst_acc,
                              VkPipelineStageFlags src_stg, VkPipelineStageFlags dst_stg,
                              uint32_t base_mip, uint32_t mip_count) {
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.oldLayout = old_lay;
    b.newLayout = new_lay;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.baseMipLevel = base_mip;
    b.subresourceRange.levelCount = mip_count;
    b.subresourceRange.baseArrayLayer = 0;
    b.subresourceRange.layerCount = 1;
    b.srcAccessMask = src_acc;
    b.dstAccessMask = dst_acc;
    vkCmdPipelineBarrier(cmd, src_stg, dst_stg, 0, 0, NULL, 0, NULL, 1, &b);
}

static void write_tex_desc_set(VkDescriptorSet set, VkTexSlot *slot, uint32_t sidx) {
    VkDescriptorImageInfo ii0 = {};
    ii0.sampler     = g_samplers[sidx];
    ii0.imageView   = slot->view;
    ii0.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkDescriptorImageInfo ii1 = {};
    ii1.sampler     = g_samplers[sidx];
    ii1.imageView   = slot->nrm_view ? slot->nrm_view : (g_flat_nrm.view ? g_flat_nrm.view : slot->view);
    ii1.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

    VkWriteDescriptorSet w[2] = {};
    w[0].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[0].dstSet          = set;
    w[0].dstBinding      = 0;
    w[0].descriptorCount = 1;
    w[0].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w[0].pImageInfo      = &ii0;

    w[1].sType           = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    w[1].dstSet          = set;
    w[1].dstBinding      = 1;
    w[1].descriptorCount = 1;
    w[1].descriptorType  = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w[1].pImageInfo      = &ii1;

    vkUpdateDescriptorSets(g_dev, 2, w, 0, NULL);
}

static VkDescriptorSet get_tex_desc_set(VkTexSlot *slot, uint32_t sidx) {
    if (sidx > 3u) sidx = 0u;
    if (slot->sets[sidx] != VK_NULL_HANDLE) return slot->sets[sidx];

    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = g_desc_pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_set_layout;
    if (vkAllocateDescriptorSets(g_dev, &ai, &slot->sets[sidx]) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    write_tex_desc_set(slot->sets[sidx], slot, sidx);
    return slot->sets[sidx];
}

static void destroy_tex_nrm(VkTexSlot *slot) {
    if (slot->nrm_view)   vkDestroyImageView(g_dev, slot->nrm_view, NULL);
    if (slot->nrm_image)  vkDestroyImage(g_dev, slot->nrm_image, NULL);
    if (slot->nrm_memory) vkFreeMemory(g_dev, slot->nrm_memory, NULL);
    slot->nrm_view   = VK_NULL_HANDLE;
    slot->nrm_image  = VK_NULL_HANDLE;
    slot->nrm_memory = VK_NULL_HANDLE;
    slot->nrm_w = slot->nrm_h = slot->nrm_mips = 0;
}

static void destroy_tex_slot(VkTexSlot *slot) {
    if (slot->view)   vkDestroyImageView(g_dev, slot->view, NULL);
    if (slot->image)  vkDestroyImage(g_dev, slot->image, NULL);
    if (slot->memory) vkFreeMemory(g_dev, slot->memory, NULL);
    slot->view = VK_NULL_HANDLE;
    slot->image = VK_NULL_HANDLE;
    slot->memory = VK_NULL_HANDLE;
    slot->w = slot->h = slot->mips = 0;
    destroy_tex_nrm(slot);
    for (int i = 0; i < 4; i++) slot->sets[i] = VK_NULL_HANDLE;
}

static bool create_tex_image(VkTexSlot *slot, uint32_t w, uint32_t h, uint32_t mips,
                             VkImageUsageFlags extra_usage) {
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent.width = w;
    ici.extent.height = h;
    ici.extent.depth = 1;
    ici.mipLevels = mips;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | extra_usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(g_dev, &ici, NULL, &slot->image) != VK_SUCCESS) return false;

    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g_dev, slot->image, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(g_dev, &ai, NULL, &slot->memory) != VK_SUCCESS) return false;
    vkBindImageMemory(g_dev, slot->image, slot->memory, 0);

    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = slot->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.baseMipLevel = 0;
    vi.subresourceRange.levelCount = mips;
    vi.subresourceRange.baseArrayLayer = 0;
    vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(g_dev, &vi, NULL, &slot->view) != VK_SUCCESS) return false;

    slot->w = w;
    slot->h = h;
    slot->mips = mips;
    return true;
}

static void set_aspect_viewport(VkCommandBuffer cmd, uint32_t fb_w, uint32_t fb_h);

static void record_image_upload(VkCommandBuffer cmd, VkImage img, VkBuffer src_buf,
                                VkDeviceSize buf_off, uint32_t w, uint32_t h, uint32_t mips,
                                bool is_reuse) {
    cmd_image_barrier(cmd, img,
                      is_reuse ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      is_reuse ? VK_ACCESS_SHADER_READ_BIT : 0,
                      VK_ACCESS_TRANSFER_WRITE_BIT,
                      is_reuse ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                      VK_PIPELINE_STAGE_TRANSFER_BIT,
                      0, mips);

    VkBufferImageCopy region = {};
    region.bufferOffset = buf_off;
    region.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.imageSubresource.mipLevel = 0;
    region.imageSubresource.layerCount = 1;
    region.imageExtent.width = w;
    region.imageExtent.height = h;
    region.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(cmd, src_buf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    if (mips > 1u) {
        int32_t mw = (int32_t)w, mh = (int32_t)h;
        for (uint32_t lvl = 1; lvl < mips; lvl++) {
            cmd_image_barrier(cmd, img,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              lvl - 1, 1);
            int32_t nw = mw > 1 ? mw / 2 : 1;
            int32_t nh = mh > 1 ? mh / 2 : 1;
            VkImageBlit blit = {};
            blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            blit.srcSubresource.mipLevel = lvl - 1;
            blit.srcSubresource.layerCount = 1;
            blit.srcOffsets[1].x = mw;
            blit.srcOffsets[1].y = mh;
            blit.srcOffsets[1].z = 1;
            blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            blit.dstSubresource.mipLevel = lvl;
            blit.dstSubresource.layerCount = 1;
            blit.dstOffsets[1].x = nw;
            blit.dstOffsets[1].y = nh;
            blit.dstOffsets[1].z = 1;
            vkCmdBlitImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &blit, VK_FILTER_LINEAR);
            cmd_image_barrier(cmd, img,
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                              lvl - 1, 1);
            mw = nw;
            mh = nh;
        }
        cmd_image_barrier(cmd, img,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                          mips - 1, 1);
    } else {
        cmd_image_barrier(cmd, img,
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                          VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                          0, 1);
    }
}

static void upload_image_rgba(VkImage img, uint32_t w, uint32_t h, uint32_t mips,
                              const uint32_t *rgba, bool is_reuse) {
    VkDeviceSize sz = (VkDeviceSize)w * (VkDeviceSize)h * 4u;
    VkFrameData *fr = &g_frames[g_frame_idx];
    uint32_t off = (fr->tex_stage_used + 15u) & ~15u;

    /* Fast path: zero-stall async upload recorded into the frame's pre-pass upload_cmd
     * (submitted strictly before fr->cmd so Pass 1 never splits/reloads MSAA attachments). */
    if (g_frame_active && fr->tex_stage_mapped && (VkDeviceSize)off + sz <= VK_TEX_STAGE_CAPACITY) {
        memcpy(fr->tex_stage_mapped + off, rgba, (size_t)sz);
        fr->tex_stage_used = off + (uint32_t)sz;

        if (!fr->has_uploads) {
            VkCommandBufferBeginInfo ubi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            ubi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkBeginCommandBuffer(fr->upload_cmd, &ubi);
            fr->has_uploads = true;
        }
        record_image_upload(fr->upload_cmd, img, fr->tex_stage, (VkDeviceSize)off, w, h, mips, is_reuse);
        return;
    }

    /* Fallback path (before first frame or >16 MB uploaded in one frame): synchronous oneshot */
    g_prof_tex_sync_ups++;
    VkBuffer stg = VK_NULL_HANDLE;
    VkDeviceMemory stg_mem = VK_NULL_HANDLE;
    if (!create_buffer(sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                       VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                       &stg, &stg_mem)) {
        return;
    }
    void *mapped = NULL;
    vkMapMemory(g_dev, stg_mem, 0, sz, 0, &mapped);
    memcpy(mapped, rgba, (size_t)sz);
    vkUnmapMemory(g_dev, stg_mem);

    VkCommandBuffer cmd = begin_oneshot();
    record_image_upload(cmd, img, stg, 0, w, h, mips, false);
    end_oneshot(cmd);
    vkDestroyBuffer(g_dev, stg, NULL);
    vkFreeMemory(g_dev, stg_mem, NULL);
}

uint32_t vk_renderer_upload_texture(uint32_t existing_id, uint32_t w, uint32_t h,
                                    const uint32_t *rgba, bool gen_mipmaps) {
    if (!g_vk_ready || !rgba || w == 0 || h == 0) return 0;

    uint32_t id = existing_id;
    if (id == 0 || id >= VK_MAX_TEXTURES) {
        if (g_next_tex_id >= VK_MAX_TEXTURES) return 0;
        id = g_next_tex_id++;
    }
    VkTexSlot *slot = &g_textures[id];

    bool pot = ((w & (w - 1u)) == 0) && ((h & (h - 1u)) == 0);
    uint32_t mips = 1;
    if (gen_mipmaps && pot && (w > 1u || h > 1u)) {
        uint32_t mx = w > h ? w : h;
        while (mx > 1u) { mx >>= 1; mips++; }
    }

    bool is_reuse = true;
    if (slot->image == VK_NULL_HANDLE || slot->w != w || slot->h != h || slot->mips != mips) {
        if (slot->image != VK_NULL_HANDLE) {
            vkQueueWaitIdle(g_queue);
            destroy_tex_slot(slot);
        }
        VkImageUsageFlags extra = (mips > 1u) ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u;
        if (!create_tex_image(slot, w, h, mips, extra)) return 0;
        is_reuse = false;
    }

    upload_image_rgba(slot->image, w, h, mips, rgba, is_reuse);

    /* Compute 2D grid-sampled average RGB, non-black presence, transparency, emissive hint,
     * and a 32x32 UV opaque-color bitmap (for exact water-vs-shadow classification even inside
     * mixed sprite/water atlases). Sampling a 32x32 2D grid avoids 1D stride column-0 aliasing
     * and covers every sub-tile cleanly in <1 microsecond. */
    {
        double sr = 0.0, sg = 0.0, sb = 0.0;
        uint32_t cnt = 0;
        uint32_t sampled = 0;
        uint32_t trans_cnt = 0;
        uint32_t max_ch = 0;
        memset(slot->opaque_color_mask, 0, sizeof(slot->opaque_color_mask));
        for (uint32_t sy = 0; sy < 32u; sy++) {
            uint32_t py = (uint32_t)(((uint64_t)(sy * 2u + 1u) * h) / 64u);
            if (py >= h) py = h - 1u;
            const uint32_t *row = rgba + (size_t)py * w;
            for (uint32_t sx = 0; sx < 32u; sx++) {
                uint32_t px_x = (uint32_t)(((uint64_t)(sx * 2u + 1u) * w) / 64u);
                if (px_x >= w) px_x = w - 1u;
                uint32_t px = row[px_x];
                uint32_t a = (px >> 24) & 0xFFu;
                sampled++;
                if (a < 128u) trans_cnt++;
                if (a < 32u) continue;
                uint32_t r = px & 0xFFu;
                uint32_t g = (px >> 8) & 0xFFu;
                uint32_t b = (px >> 16) & 0xFFu;
                uint32_t m = r > g ? (r > b ? r : b) : (g > b ? g : b);
                if (m > max_ch) max_ch = m;
                if (a > 215u && m > 10u) {
                    uint32_t bit = sy * 32u + sx;
                    slot->opaque_color_mask[bit >> 3] |= (uint8_t)(1u << (bit & 7u));
                }
                sr += (double)r;
                sg += (double)g;
                sb += (double)b;
                cnt++;
            }
        }
        if (cnt > 0u) {
            double inv = 1.0 / ((double)cnt * 255.0);
            slot->avg_rgb[0] = (float)(sr * inv);
            slot->avg_rgb[1] = (float)(sg * inv);
            slot->avg_rgb[2] = (float)(sb * inv);
        } else {
            slot->avg_rgb[0] = slot->avg_rgb[1] = slot->avg_rgb[2] = 0.5f;
        }
        slot->has_color = (max_ch > 10u);
        slot->has_alpha = (sampled > 0u && trans_cnt * 20u > sampled);
        slot->is_emissive = (slot->avg_rgb[0] > 0.52f &&
                             slot->avg_rgb[0] > slot->avg_rgb[2] * 2.1f &&
                             slot->avg_rgb[1] > 0.14f);
    }
    return id;
}

void vk_renderer_upload_normal_map(uint32_t tex_id, uint32_t w, uint32_t h,
                                   const uint32_t *rgba, bool gen_mipmaps) {
    if (!g_vk_ready || tex_id == 0 || tex_id >= g_next_tex_id) return;
    VkTexSlot *slot = &g_textures[tex_id];

    if (!rgba || w == 0 || h == 0) {
        if (slot->nrm_image != VK_NULL_HANDLE) {
            vkQueueWaitIdle(g_queue);
            destroy_tex_nrm(slot);
            for (uint32_t s = 0; s < 4; s++) {
                if (slot->sets[s] != VK_NULL_HANDLE) write_tex_desc_set(slot->sets[s], slot, s);
            }
        }
        return;
    }

    bool pot = ((w & (w - 1u)) == 0) && ((h & (h - 1u)) == 0);
    uint32_t mips = 1;
    if (gen_mipmaps && pot && (w > 1u || h > 1u)) {
        uint32_t mx = w > h ? w : h;
        while (mx > 1u) { mx >>= 1; mips++; }
    }

    bool recreated = false;
    if (slot->nrm_image == VK_NULL_HANDLE || slot->nrm_w != w || slot->nrm_h != h || slot->nrm_mips != mips) {
        if (slot->nrm_image != VK_NULL_HANDLE) {
            vkQueueWaitIdle(g_queue);
            destroy_tex_nrm(slot);
        }
        VkTexSlot tmp = {0};
        VkImageUsageFlags extra = (mips > 1u) ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u;
        if (!create_tex_image(&tmp, w, h, mips, extra)) return;
        slot->nrm_image  = tmp.image;
        slot->nrm_memory = tmp.memory;
        slot->nrm_view   = tmp.view;
        slot->nrm_w      = tmp.w;
        slot->nrm_h      = tmp.h;
        slot->nrm_mips   = tmp.mips;
        recreated = true;
    }

    upload_image_rgba(slot->nrm_image, w, h, mips, rgba, !recreated);

    if (recreated) {
        for (uint32_t s = 0; s < 4; s++) {
            if (slot->sets[s] != VK_NULL_HANDLE) write_tex_desc_set(slot->sets[s], slot, s);
        }
    }
}

static VkCompareOp d3d_cmp_to_vk(uint32_t fn) {
    switch (fn) {
        case 1: return VK_COMPARE_OP_NEVER;
        case 2: return VK_COMPARE_OP_LESS;
        case 3: return VK_COMPARE_OP_EQUAL;
        case 4: return VK_COMPARE_OP_LESS_OR_EQUAL;
        case 5: return VK_COMPARE_OP_GREATER;
        case 6: return VK_COMPARE_OP_NOT_EQUAL;
        case 7: return VK_COMPARE_OP_GREATER_OR_EQUAL;
        default: return VK_COMPARE_OP_ALWAYS;
    }
}

static VkBlendFactor d3d_blend_to_vk(uint32_t b) {
    switch (b) {
        case 1:  return VK_BLEND_FACTOR_ZERO;
        case 2:  return VK_BLEND_FACTOR_ONE;
        case 3:  return VK_BLEND_FACTOR_SRC_COLOR;
        case 4:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case 5:  return VK_BLEND_FACTOR_SRC_ALPHA;
        case 6:  return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case 7:  return VK_BLEND_FACTOR_DST_ALPHA;
        case 8:  return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case 9:  return VK_BLEND_FACTOR_DST_COLOR;
        case 10: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        default: return VK_BLEND_FACTOR_ONE;
    }
}

/* alpha_mode for g_rp_3d blended draws:
 *   0 = keep destination alpha unchanged (water in TLAS, additive flames, black creature shadows)
 *   1 = 2D HUD/tooltips in 3D pass: accumulate positive hud_mask in (0, +1] (bypasses SSAO/RT/PT/Bloom)
 *   2 = translucent 3D meshes (portal crystals, chasm walls, wings, banners):
 *       accumulate negative trans_mask in [-1, 0) (bypasses background SSAO/RT/PT, keeps Bloom) */
static VkPipeline get_or_create_pipeline(VkRenderPass rp, uint32_t topo_idx,
                                         bool z_en, bool z_wr, uint32_t z_fn,
                                         bool blend, uint32_t src_b, uint32_t dst_b,
                                         uint32_t alpha_mode) {
    uint64_t key = ((uint64_t)(alpha_mode & 3u) << 33) |
                   ((uint64_t)(rp == g_rp_hud ? 1u : 0u) << 32) |
                   ((uint64_t)(topo_idx & 3u) << 28) |
                   ((uint64_t)(z_en ? 1u : 0u) << 24) |
                   ((uint64_t)(z_wr ? 1u : 0u) << 23) |
                   ((uint64_t)(z_fn & 0xFu) << 16) |
                   ((uint64_t)(blend ? 1u : 0u) << 15) |
                   ((uint64_t)(src_b & 0xFu) << 8) |
                   ((uint64_t)(dst_b & 0xFu));

    for (uint32_t i = 0; i < g_pipe_count; i++) {
        if (g_pipes[i].key == key) return g_pipes[i].pipeline;
    }
    if (g_pipe_count >= VK_MAX_PIPELINES) return g_pipes[0].pipeline;

    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = g_vert_mod;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = g_frag_mod;
    stages[1].pName = "main";

    VkVertexInputBindingDescription bind = {};
    bind.binding = 0;
    bind.stride = sizeof(VkDk2Vertex);
    bind.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;

    VkVertexInputAttributeDescription attrs[3] = {};
    attrs[0].location = 0; attrs[0].binding = 0; attrs[0].format = VK_FORMAT_R32G32B32A32_SFLOAT; attrs[0].offset = 0;
    attrs[1].location = 1; attrs[1].binding = 0; attrs[1].format = VK_FORMAT_R32G32B32A32_SFLOAT; attrs[1].offset = 16;
    attrs[2].location = 2; attrs[2].binding = 0; attrs[2].format = VK_FORMAT_R32G32_SFLOAT;       attrs[2].offset = 32;

    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &bind;
    vi.vertexAttributeDescriptionCount = 3;
    vi.pVertexAttributeDescriptions = attrs;

    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    if (topo_idx == 1)      ia.topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    else if (topo_idx == 2) ia.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    else                    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1;
    vp.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = (rp == g_rp_3d) ? g_msaa_samples : VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = z_en ? VK_TRUE : VK_FALSE;
    ds.depthWriteEnable = z_wr ? VK_TRUE : VK_FALSE;
    ds.depthCompareOp = d3d_cmp_to_vk(z_fn);

    VkPipelineColorBlendAttachmentState cba = {};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    cba.blendEnable = blend ? VK_TRUE : VK_FALSE;
    cba.srcColorBlendFactor = d3d_blend_to_vk(src_b);
    cba.dstColorBlendFactor = d3d_blend_to_vk(dst_b);
    cba.colorBlendOp = VK_BLEND_OP_ADD;
    if (rp == g_rp_3d && blend) {
        if (alpha_mode == 1u) {
            /* 2D HUD/tooltips: max(src.a, dst.a) preserves positive mask even over negative trans_mask */
            cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            cba.alphaBlendOp        = VK_BLEND_OP_MAX;
        } else if (alpha_mode == 2u) {
            /* Translucent 3D: dst.a = (1 - src.a) * dst.a - src.a -> accumulates coverage in [-1, 0) */
            cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            cba.alphaBlendOp        = VK_BLEND_OP_REVERSE_SUBTRACT;
        } else {
            /* Water, additive effects, black creature shadows: leave destination alpha untouched */
            cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
            cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            cba.alphaBlendOp        = VK_BLEND_OP_ADD;
        }
    } else {
        cba.srcAlphaBlendFactor = d3d_blend_to_vk(src_b);
        cba.dstAlphaBlendFactor = d3d_blend_to_vk(dst_b);
        cba.alphaBlendOp        = VK_BLEND_OP_ADD;
    }

    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;

    VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;

    VkGraphicsPipelineCreateInfo pi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    pi.stageCount = 2;
    pi.pStages = stages;
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp;
    pi.pRasterizationState = &rs;
    pi.pMultisampleState = &ms;
    pi.pDepthStencilState = (rp == g_rp_3d) ? &ds : NULL;
    pi.pColorBlendState = &cb;
    pi.pDynamicState = &dyn;
    pi.layout = g_pipe_layout;
    pi.renderPass = rp;
    pi.subpass = 0;

    VkPipeline pipe = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &pi, NULL, &pipe) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    g_pipes[g_pipe_count].key = key;
    g_pipes[g_pipe_count].pipeline = pipe;
    g_pipe_count++;
    return pipe;
}

static void destroy_offscreen_target(VkOffscreenTarget *t) {
    if (t->fb)     vkDestroyFramebuffer(g_dev, t->fb, NULL);
    if (t->view)   vkDestroyImageView(g_dev, t->view, NULL);
    if (t->image)  vkDestroyImage(g_dev, t->image, NULL);
    if (t->memory) vkFreeMemory(g_dev, t->memory, NULL);
    memset(t, 0, sizeof(*t));
}

static bool create_offscreen_target(VkOffscreenTarget *t, uint32_t w, uint32_t h,
                                    VkFormat fmt, VkRenderPass rp) {
    if (w == 0) w = 1;
    if (h == 0) h = 1;
    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = fmt;
    ici.extent.width = w;
    ici.extent.height = h;
    ici.extent.depth = 1;
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(g_dev, &ici, NULL, &t->image) != VK_SUCCESS) return false;

    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g_dev, t->image, &mr);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(g_dev, &mai, NULL, &t->memory) != VK_SUCCESS) return false;
    vkBindImageMemory(g_dev, t->image, t->memory, 0);

    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = t->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vi.subresourceRange.levelCount = 1;
    vi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(g_dev, &vi, NULL, &t->view) != VK_SUCCESS) return false;

    if (rp != VK_NULL_HANDLE) {
        VkFramebufferCreateInfo fbi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fbi.renderPass = rp;
        fbi.attachmentCount = 1;
        fbi.pAttachments = &t->view;
        fbi.width = w;
        fbi.height = h;
        fbi.layers = 1;
        if (vkCreateFramebuffer(g_dev, &fbi, NULL, &t->fb) != VK_SUCCESS) return false;
    }
    t->w = w;
    t->h = h;
    return true;
}

static VkPipeline create_post_pipeline(const uint32_t *frag_spv, size_t frag_sz,
                                       VkPipelineLayout layout, VkRenderPass rp) {
    VkShaderModule vm = VK_NULL_HANDLE, fm = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    vci.codeSize = sizeof(kPostVertSpv);
    vci.pCode = kPostVertSpv;
    vkCreateShaderModule(g_dev, &vci, NULL, &vm);

    VkShaderModuleCreateInfo fci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    fci.codeSize = frag_sz;
    fci.pCode = frag_spv;
    vkCreateShaderModule(g_dev, &fci, NULL, &fm);

    VkPipelineShaderStageCreateInfo stages[2] = {};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vm;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fm;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba = {};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                         VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    VkDynamicState dyn_states[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dyn = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dyn.dynamicStateCount = 2;
    dyn.pDynamicStates = dyn_states;

    VkGraphicsPipelineCreateInfo pi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    pi.stageCount = 2;
    pi.pStages = stages;
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp;
    pi.pRasterizationState = &rs;
    pi.pMultisampleState = &ms;
    pi.pColorBlendState = &cb;
    pi.pDynamicState = &dyn;
    pi.layout = layout;
    pi.renderPass = rp;
    pi.subpass = 0;

    VkPipeline pipe = VK_NULL_HANDLE;
    vkCreateGraphicsPipelines(g_dev, VK_NULL_HANDLE, 1, &pi, NULL, &pipe);
    vkDestroyShaderModule(g_dev, vm, NULL);
    vkDestroyShaderModule(g_dev, fm, NULL);
    return pipe;
}

static void write_post_ds(VkDescriptorSet ds, uint32_t binding, VkImageView view, VkImageLayout layout) {
    VkDescriptorImageInfo ii = {};
    ii.sampler = g_post_sampler;
    ii.imageView = view;
    ii.imageLayout = layout;
    VkWriteDescriptorSet w = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
    w.dstSet = ds;
    w.dstBinding = binding;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkUpdateDescriptorSets(g_dev, 1, &w, 0, NULL);
}

static void init_post_pipelines_once(void) {
    if (g_pipe_composite != VK_NULL_HANDLE) return;

    VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    vkCreateSampler(g_dev, &sci, NULL, &g_post_sampler);

    VkDescriptorSetLayoutBinding bnds[4] = {};
    for (uint32_t i = 0; i < 4; i++) {
        bnds[i].binding = i;
        bnds[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bnds[i].descriptorCount = 1;
        bnds[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dci.pBindings = bnds;
    dci.bindingCount = 1; vkCreateDescriptorSetLayout(g_dev, &dci, NULL, &g_post_dsl_1);
    dci.bindingCount = 2; vkCreateDescriptorSetLayout(g_dev, &dci, NULL, &g_post_dsl_2);
    dci.bindingCount = 4; vkCreateDescriptorSetLayout(g_dev, &dci, NULL, &g_post_dsl_3);

    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(VkPostPushConstants) };
    VkPipelineLayoutCreateInfo pci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pci.setLayoutCount = 1;
    pci.pushConstantRangeCount = 1;
    pci.pPushConstantRanges = &pcr;
    pci.pSetLayouts = &g_post_dsl_1; vkCreatePipelineLayout(g_dev, &pci, NULL, &g_post_pl_1);
    pci.pSetLayouts = &g_post_dsl_2; vkCreatePipelineLayout(g_dev, &pci, NULL, &g_post_pl_2);
    pci.pSetLayouts = &g_post_dsl_3; vkCreatePipelineLayout(g_dev, &pci, NULL, &g_post_pl_3);

    bool msaa = (g_msaa_samples > VK_SAMPLE_COUNT_1_BIT);
    g_pipe_depth_down = create_post_pipeline(
        msaa ? kPostDepthDownMsSpv : kPostDepthDownSpv,
        msaa ? sizeof(kPostDepthDownMsSpv) : sizeof(kPostDepthDownSpv),
        g_post_pl_1, g_rp_post_r32f);
    g_pipe_ssao = create_post_pipeline(
        kPostSsaoSpv, sizeof(kPostSsaoSpv), g_post_pl_1, g_rp_post_r8);
    g_pipe_ssao_blur = create_post_pipeline(
        kPostSsaoBlurSpv, sizeof(kPostSsaoBlurSpv), g_post_pl_2, g_rp_post_r8);
    g_pipe_bloom = create_post_pipeline(
        kPostBloomSpv, sizeof(kPostBloomSpv), g_post_pl_1, g_rp_post_hdr);
    g_pipe_composite = create_post_pipeline(
        kPostCompositeSpv, sizeof(kPostCompositeSpv), g_post_pl_3, g_rp_hud);

    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = g_desc_pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &g_post_dsl_1;
    vkAllocateDescriptorSets(g_dev, &ai, &g_ds_depth_down);
    vkAllocateDescriptorSets(g_dev, &ai, &g_ds_ssao);
    vkAllocateDescriptorSets(g_dev, &ai, &g_ds_bloom_ext);
    vkAllocateDescriptorSets(g_dev, &ai, &g_ds_bloom_h);
    vkAllocateDescriptorSets(g_dev, &ai, &g_ds_bloom_v);
    ai.pSetLayouts = &g_post_dsl_2;
    vkAllocateDescriptorSets(g_dev, &ai, &g_ds_ssao_blur_h);
    vkAllocateDescriptorSets(g_dev, &ai, &g_ds_ssao_blur_v);
    ai.pSetLayouts = &g_post_dsl_3;
    vkAllocateDescriptorSets(g_dev, &ai, &g_ds_composite);
}

static void update_post_descriptors(void) {
    write_post_ds(g_ds_depth_down,  0, g_depth_view,       VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
    write_post_ds(g_ds_ssao,        0, g_half_depth.view,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    write_post_ds(g_ds_ssao_blur_h, 0, g_ssao_raw.view,    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    write_post_ds(g_ds_ssao_blur_h, 1, g_half_depth.view,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    write_post_ds(g_ds_ssao_blur_v, 0, g_ssao_tmp.view,    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    write_post_ds(g_ds_ssao_blur_v, 1, g_half_depth.view,  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    write_post_ds(g_ds_bloom_ext,   0, g_scene_color.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    write_post_ds(g_ds_bloom_h,     0, g_bloom_a.view,     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    write_post_ds(g_ds_bloom_v,     0, g_bloom_b.view,     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    write_post_ds(g_ds_composite,   0, g_scene_color.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    write_post_ds(g_ds_composite,   1, g_ssao_blur.view,   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    write_post_ds(g_ds_composite,   2, g_bloom_a.view,     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    VkImageView rt_view = vk_rt_get_output_view();
    write_post_ds(g_ds_composite,   3, rt_view ? rt_view : g_scene_color.view,
                  VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (vk_rt_is_ready()) {
        vk_rt_set_scene_view(g_scene_color.view, g_post_sampler);
    }
}

static void destroy_swapchain_objects(void) {
    if (g_fb_3d) vkDestroyFramebuffer(g_dev, g_fb_3d, NULL);
    g_fb_3d = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < g_swap_img_count; i++) {
        if (g_fbs_hud[i]) vkDestroyFramebuffer(g_dev, g_fbs_hud[i], NULL);
        g_fbs_hud[i] = VK_NULL_HANDLE;
        if (g_swap_views[i]) vkDestroyImageView(g_dev, g_swap_views[i], NULL);
        g_swap_views[i] = VK_NULL_HANDLE;
    }
    destroy_offscreen_target(&g_scene_color);
    destroy_offscreen_target(&g_half_depth);
    destroy_offscreen_target(&g_ssao_raw);
    destroy_offscreen_target(&g_ssao_tmp);
    destroy_offscreen_target(&g_ssao_blur);
    destroy_offscreen_target(&g_bloom_a);
    destroy_offscreen_target(&g_bloom_b);
    if (g_msaa_color_view) vkDestroyImageView(g_dev, g_msaa_color_view, NULL);
    if (g_msaa_color_img)  vkDestroyImage(g_dev, g_msaa_color_img, NULL);
    if (g_msaa_color_mem)  vkFreeMemory(g_dev, g_msaa_color_mem, NULL);
    g_msaa_color_view = VK_NULL_HANDLE;
    g_msaa_color_img  = VK_NULL_HANDLE;
    g_msaa_color_mem  = VK_NULL_HANDLE;
    if (g_depth_view) vkDestroyImageView(g_dev, g_depth_view, NULL);
    if (g_depth_img)  vkDestroyImage(g_dev, g_depth_img, NULL);
    if (g_depth_mem)  vkFreeMemory(g_dev, g_depth_mem, NULL);
    g_depth_view = VK_NULL_HANDLE;
    g_depth_img  = VK_NULL_HANDLE;
    g_depth_mem  = VK_NULL_HANDLE;
    if (g_swapchain) vkDestroySwapchainKHR(g_dev, g_swapchain, NULL);
    g_swapchain = VK_NULL_HANDLE;
    g_swap_img_count = 0;
}

static bool create_swapchain_objects(bool vsync) {
    VkSurfaceCapabilitiesKHR caps;
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_phys, g_surface, &caps);

    int dw = 0, dh = 0;
    SDL_Vulkan_GetDrawableSize(g_vk_win, &dw, &dh);
    if (dw <= 0 || dh <= 0) {
        dw = (int)g_cur_fb_w;
        dh = (int)g_cur_fb_h;
    }
    if (caps.currentExtent.width != 0xFFFFFFFFu && caps.currentExtent.width > 0) {
        g_swap_ext = caps.currentExtent;
    } else {
        g_swap_ext.width  = (uint32_t)dw;
        g_swap_ext.height = (uint32_t)dh;
        if (g_swap_ext.width  < caps.minImageExtent.width)  g_swap_ext.width  = caps.minImageExtent.width;
        if (g_swap_ext.width  > caps.maxImageExtent.width)  g_swap_ext.width  = caps.maxImageExtent.width;
        if (g_swap_ext.height < caps.minImageExtent.height) g_swap_ext.height = caps.minImageExtent.height;
        if (g_swap_ext.height > caps.maxImageExtent.height) g_swap_ext.height = caps.maxImageExtent.height;
    }

    uint32_t fmt_cnt = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, g_surface, &fmt_cnt, NULL);
    VkSurfaceFormatKHR fmts[64];
    if (fmt_cnt > 64) fmt_cnt = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, g_surface, &fmt_cnt, fmts);
    VkSurfaceFormatKHR chosen = fmts[0];
    for (uint32_t i = 0; i < fmt_cnt; i++) {
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM &&
            fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
            chosen = fmts[i];
            break;
        }
    }
    g_swap_fmt = chosen.format;

    uint32_t pm_cnt = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, g_surface, &pm_cnt, NULL);
    VkPresentModeKHR pms[16];
    if (pm_cnt > 16) pm_cnt = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, g_surface, &pm_cnt, pms);
    VkPresentModeKHR chosen_pm = VK_PRESENT_MODE_FIFO_KHR;
    if (!vsync) {
        for (uint32_t i = 0; i < pm_cnt; i++) {
            if (pms[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) { chosen_pm = pms[i]; break; }
            if (pms[i] == VK_PRESENT_MODE_MAILBOX_KHR)   { chosen_pm = pms[i]; }
        }
    }
    g_cur_vsync = vsync;

    uint32_t img_cnt = caps.minImageCount + 1u;
    if (caps.maxImageCount > 0 && img_cnt > caps.maxImageCount) img_cnt = caps.maxImageCount;
    if (img_cnt > 8u) img_cnt = 8u;

    VkSwapchainCreateInfoKHR sci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    sci.surface = g_surface;
    sci.minImageCount = img_cnt;
    sci.imageFormat = chosen.format;
    sci.imageColorSpace = chosen.colorSpace;
    sci.imageExtent = g_swap_ext;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = chosen_pm;
    sci.clipped = VK_TRUE;

    if (vkCreateSwapchainKHR(g_dev, &sci, NULL, &g_swapchain) != VK_SUCCESS) return false;

    vkGetSwapchainImagesKHR(g_dev, g_swapchain, &g_swap_img_count, NULL);
    if (g_swap_img_count > 8u) g_swap_img_count = 8u;
    vkGetSwapchainImagesKHR(g_dev, g_swapchain, &g_swap_img_count, g_swap_imgs);

    for (uint32_t i = 0; i < g_swap_img_count; i++) {
        VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        vi.image = g_swap_imgs[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = g_swap_fmt;
        vi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        vi.subresourceRange.levelCount = 1;
        vi.subresourceRange.layerCount = 1;
        if (vkCreateImageView(g_dev, &vi, NULL, &g_swap_views[i]) != VK_SUCCESS) return false;
    }

    /* Optional MSAA HDR color image for Pass 1 (3D) */
    const VkFormat kHdrFmt = VK_FORMAT_R16G16B16A16_SFLOAT;
    if (g_msaa_samples > VK_SAMPLE_COUNT_1_BIT) {
        VkImageCreateInfo mci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        mci.imageType = VK_IMAGE_TYPE_2D;
        mci.format = kHdrFmt;
        mci.extent.width = g_swap_ext.width;
        mci.extent.height = g_swap_ext.height;
        mci.extent.depth = 1;
        mci.mipLevels = 1;
        mci.arrayLayers = 1;
        mci.samples = g_msaa_samples;
        mci.tiling = VK_IMAGE_TILING_OPTIMAL;
        mci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
        mci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        if (vkCreateImage(g_dev, &mci, NULL, &g_msaa_color_img) != VK_SUCCESS) return false;

        VkMemoryRequirements cmr;
        vkGetImageMemoryRequirements(g_dev, g_msaa_color_img, &cmr);
        VkMemoryAllocateInfo cmai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        cmai.allocationSize = cmr.size;
        cmai.memoryTypeIndex = find_mem_type(cmr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (vkAllocateMemory(g_dev, &cmai, NULL, &g_msaa_color_mem) != VK_SUCCESS) return false;
        vkBindImageMemory(g_dev, g_msaa_color_img, g_msaa_color_mem, 0);

        VkImageViewCreateInfo mvi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        mvi.image = g_msaa_color_img;
        mvi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        mvi.format = kHdrFmt;
        mvi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        mvi.subresourceRange.levelCount = 1;
        mvi.subresourceRange.layerCount = 1;
        if (vkCreateImageView(g_dev, &mvi, NULL, &g_msaa_color_view) != VK_SUCCESS) return false;
    }

    /* Depth image (matches 3D MSAA sample count, sampleable by SSAO shader) */
    VkImageCreateInfo di = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    di.imageType = VK_IMAGE_TYPE_2D;
    di.format = g_depth_fmt;
    di.extent.width = g_swap_ext.width;
    di.extent.height = g_swap_ext.height;
    di.extent.depth = 1;
    di.mipLevels = 1;
    di.arrayLayers = 1;
    di.samples = g_msaa_samples;
    di.tiling = VK_IMAGE_TILING_OPTIMAL;
    di.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    di.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(g_dev, &di, NULL, &g_depth_img) != VK_SUCCESS) return false;

    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g_dev, g_depth_img, &mr);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(g_dev, &mai, NULL, &g_depth_mem) != VK_SUCCESS) return false;
    vkBindImageMemory(g_dev, g_depth_img, g_depth_mem, 0);

    VkImageViewCreateInfo dvi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    dvi.image = g_depth_img;
    dvi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    dvi.format = g_depth_fmt;
    dvi.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
    dvi.subresourceRange.levelCount = 1;
    dvi.subresourceRange.layerCount = 1;
    if (vkCreateImageView(g_dev, &dvi, NULL, &g_depth_view) != VK_SUCCESS) return false;

    /* Render passes (created once on first swapchain) */
    if (g_rp_3d == VK_NULL_HANDLE) {
        bool msaa = (g_msaa_samples > VK_SAMPLE_COUNT_1_BIT);
        VkAttachmentDescription atts[3] = {};
        /* [0] 3D Color (MSAA HDR if enabled, else 1x HDR scene color) */
        atts[0].format = kHdrFmt;
        atts[0].samples = g_msaa_samples;
        atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        /* When MSAA is active, we resolve directly into g_scene_color and never resume Pass 1,
         * so DONT_CARE avoids writing 265..531 MB/frame of transient MSAA color to VRAM. */
        atts[0].storeOp = msaa ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
        atts[0].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[0].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[0].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        atts[0].finalLayout = msaa ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        /* [1] 3D Depth (stored & transitioned to DEPTH_STENCIL_READ_ONLY for SSAO) */
        atts[1].format = g_depth_fmt;
        atts[1].samples = g_msaa_samples;
        atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        atts[1].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[1].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        atts[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;

        /* [2] Resolve target (1x HDR scene color, only used when msaa == true) */
        atts[2].format = kHdrFmt;
        atts[2].samples = VK_SAMPLE_COUNT_1_BIT;
        atts[2].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[2].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        atts[2].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        atts[2].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        atts[2].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        atts[2].finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkAttachmentReference dref = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
        VkAttachmentReference rref = { 2, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkSubpassDescription sub = {};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &cref;
        sub.pDepthStencilAttachment = &dref;
        sub.pResolveAttachments = msaa ? &rref : NULL;

        VkSubpassDependency deps[2] = {};
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                               VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                               VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                               VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                               VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        deps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

        deps[1].srcSubpass = 0;
        deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        deps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        deps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

        VkRenderPassCreateInfo rpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
        rpi.attachmentCount = msaa ? 3u : 2u;
        rpi.pAttachments = atts;
        rpi.subpassCount = 1;
        rpi.pSubpasses = &sub;
        rpi.dependencyCount = 2;
        rpi.pDependencies = deps;
        if (vkCreateRenderPass(g_dev, &rpi, NULL, &g_rp_3d) != VK_SUCCESS) return false;

        /* Post-processing render passes: R8 (SSAO), R32F (Half-res linear depth), & R16F (Bloom) */
        VkAttachmentDescription patt = {};
        patt.samples = VK_SAMPLE_COUNT_1_BIT;
        patt.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        patt.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        patt.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        patt.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        patt.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        patt.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

        VkAttachmentReference pcref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkSubpassDescription psub = {};
        psub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        psub.colorAttachmentCount = 1;
        psub.pColorAttachments = &pcref;

        VkSubpassDependency pdeps[2] = {};
        pdeps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        pdeps[0].dstSubpass = 0;
        pdeps[0].srcStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        pdeps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        pdeps[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        pdeps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

        pdeps[1].srcSubpass = 0;
        pdeps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        pdeps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        pdeps[1].dstStageMask = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        pdeps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        pdeps[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;

        VkRenderPassCreateInfo prpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
        prpi.attachmentCount = 1;
        prpi.pAttachments = &patt;
        prpi.subpassCount = 1;
        prpi.pSubpasses = &psub;
        prpi.dependencyCount = 2;
        prpi.pDependencies = pdeps;

        patt.format = VK_FORMAT_R8_UNORM;
        if (vkCreateRenderPass(g_dev, &prpi, NULL, &g_rp_post_r8) != VK_SUCCESS) return false;
        patt.format = VK_FORMAT_R32_SFLOAT;
        if (vkCreateRenderPass(g_dev, &prpi, NULL, &g_rp_post_r32f) != VK_SUCCESS) return false;
        patt.format = kHdrFmt;
        if (vkCreateRenderPass(g_dev, &prpi, NULL, &g_rp_post_hdr) != VK_SUCCESS) return false;

        /* Pass 2: Composite + HUD + ImGui (1x swapchain color, transitions to PRESENT_SRC_KHR) */
        VkAttachmentDescription hud_att = {};
        hud_att.format = g_swap_fmt;
        hud_att.samples = VK_SAMPLE_COUNT_1_BIT;
        hud_att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        hud_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        hud_att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        hud_att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        hud_att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        hud_att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

        VkAttachmentReference hcref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkSubpassDescription hsub = {};
        hsub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        hsub.colorAttachmentCount = 1;
        hsub.pColorAttachments = &hcref;

        VkSubpassDependency hdep = {};
        hdep.srcSubpass = VK_SUBPASS_EXTERNAL;
        hdep.dstSubpass = 0;
        hdep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        hdep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        hdep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        hdep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;

        VkRenderPassCreateInfo hrpi = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
        hrpi.attachmentCount = 1;
        hrpi.pAttachments = &hud_att;
        hrpi.subpassCount = 1;
        hrpi.pSubpasses = &hsub;
        hrpi.dependencyCount = 1;
        hrpi.pDependencies = &hdep;
        if (vkCreateRenderPass(g_dev, &hrpi, NULL, &g_rp_hud) != VK_SUCCESS) return false;

        init_post_pipelines_once();
    }

    /* Offscreen targets for 3D scene resolve, half-res SSAO, and quarter-res Bloom */
    uint32_t sw = g_swap_ext.width, sh = g_swap_ext.height;
    uint32_t hw = sw > 1u ? sw / 2u : 1u, hh = sh > 1u ? sh / 2u : 1u;
    uint32_t qw = sw > 3u ? sw / 4u : 1u, qh = sh > 3u ? sh / 4u : 1u;
    if (!create_offscreen_target(&g_scene_color, sw, sh, kHdrFmt, VK_NULL_HANDLE)) return false;
    if (!create_offscreen_target(&g_half_depth, hw, hh, VK_FORMAT_R32_SFLOAT, g_rp_post_r32f)) return false;
    if (!create_offscreen_target(&g_ssao_raw,  hw, hh, VK_FORMAT_R8_UNORM, g_rp_post_r8)) return false;
    if (!create_offscreen_target(&g_ssao_tmp,  hw, hh, VK_FORMAT_R8_UNORM, g_rp_post_r8)) return false;
    if (!create_offscreen_target(&g_ssao_blur, hw, hh, VK_FORMAT_R8_UNORM, g_rp_post_r8)) return false;
    if (!create_offscreen_target(&g_bloom_a,   qw, qh, kHdrFmt, g_rp_post_hdr)) return false;
    if (!create_offscreen_target(&g_bloom_b,   qw, qh, kHdrFmt, g_rp_post_hdr)) return false;

    /* Transition g_ssao_blur and g_bloom_a to SHADER_READ_ONLY_OPTIMAL initially so composite
     * is valid even on frames where SSAO or Bloom is toggled off. */
    {
        VkCommandBuffer tcmd = begin_oneshot();
        cmd_image_barrier(tcmd, g_ssao_blur.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          0, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1);
        cmd_image_barrier(tcmd, g_bloom_a.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          0, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1);
        end_oneshot(tcmd);
    }

    /* Single 3D framebuffer targeting g_scene_color (+ MSAA color & depth) */
    {
        VkFramebufferCreateInfo fbi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fbi.renderPass = g_rp_3d;
        VkImageView views_msaa[3] = { g_msaa_color_view, g_depth_view, g_scene_color.view };
        VkImageView views_1x[2]   = { g_scene_color.view, g_depth_view };
        if (g_msaa_samples > VK_SAMPLE_COUNT_1_BIT) {
            fbi.attachmentCount = 3;
            fbi.pAttachments = views_msaa;
        } else {
            fbi.attachmentCount = 2;
            fbi.pAttachments = views_1x;
        }
        fbi.width = sw;
        fbi.height = sh;
        fbi.layers = 1;
        if (vkCreateFramebuffer(g_dev, &fbi, NULL, &g_fb_3d) != VK_SUCCESS) return false;
    }

    for (uint32_t i = 0; i < g_swap_img_count; i++) {
        VkFramebufferCreateInfo hfbi = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        hfbi.renderPass = g_rp_hud;
        hfbi.attachmentCount = 1;
        hfbi.pAttachments = &g_swap_views[i];
        hfbi.width = sw;
        hfbi.height = sh;
        hfbi.layers = 1;
        if (vkCreateFramebuffer(g_dev, &hfbi, NULL, &g_fbs_hud[i]) != VK_SUCCESS) return false;
    }

    if (vk_rt_is_ready()) {
        vk_rt_resize(g_swap_ext.width, g_swap_ext.height);
    }
    update_post_descriptors();
    return true;
}

static void recreate_swapchain(bool vsync) {
    vkDeviceWaitIdle(g_dev);
    destroy_swapchain_objects();
    create_swapchain_objects(vsync);
}

bool vk_renderer_init(void *sdl_window, uint32_t fb_w, uint32_t fb_h) {
    if (g_vk_ready) return true;
    g_vk_win = (SDL_Window *)sdl_window;
    g_cur_fb_w = fb_w ? fb_w : 1024;
    g_cur_fb_h = fb_h ? fb_h : 768;

    unsigned int ext_cnt = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(g_vk_win, &ext_cnt, NULL) || ext_cnt == 0) {
        fprintf(stderr, "[vk] SDL_Vulkan_GetInstanceExtensions failed: %s\n", SDL_GetError());
        return false;
    }
    const char **exts = (const char **)malloc(sizeof(const char *) * ext_cnt);
    SDL_Vulkan_GetInstanceExtensions(g_vk_win, &ext_cnt, exts);

    uint32_t inst_ver = VK_API_VERSION_1_1;
    PFN_vkEnumerateInstanceVersion pfn_eiv = (PFN_vkEnumerateInstanceVersion)
        vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    if (pfn_eiv) {
        uint32_t v = 0;
        if (pfn_eiv(&v) == VK_SUCCESS && v >= VK_API_VERSION_1_2) {
            inst_ver = VK_API_VERSION_1_2;
        }
    }

    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.pApplicationName = "Dungeon Keeper II (dk2-recomp)";
    app.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    app.pEngineName = "dk2-recomp-vk";
    app.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    app.apiVersion = inst_ver;

    VkInstanceCreateInfo ici = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = ext_cnt;
    ici.ppEnabledExtensionNames = exts;
    VkResult res = vkCreateInstance(&ici, NULL, &g_inst);
    free(exts);
    if (res != VK_SUCCESS) {
        fprintf(stderr, "[vk] vkCreateInstance failed (%d)\n", res);
        return false;
    }

    if (!SDL_Vulkan_CreateSurface(g_vk_win, g_inst, &g_surface)) {
        fprintf(stderr, "[vk] SDL_Vulkan_CreateSurface failed: %s\n", SDL_GetError());
        return false;
    }

    uint32_t dev_cnt = 0;
    vkEnumeratePhysicalDevices(g_inst, &dev_cnt, NULL);
    if (dev_cnt == 0) {
        fprintf(stderr, "[vk] No Vulkan physical devices found\n");
        return false;
    }
    VkPhysicalDevice devs[16];
    if (dev_cnt > 16) dev_cnt = 16;
    vkEnumeratePhysicalDevices(g_inst, &dev_cnt, devs);

    g_phys = VK_NULL_HANDLE;
    for (uint32_t i = 0; i < dev_cnt; i++) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(devs[i], &props);
        uint32_t qcnt = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcnt, NULL);
        VkQueueFamilyProperties qps[32];
        if (qcnt > 32) qcnt = 32;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &qcnt, qps);
        for (uint32_t q = 0; q < qcnt; q++) {
            VkBool32 present = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(devs[i], q, g_surface, &present);
            if ((qps[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) {
                if (g_phys == VK_NULL_HANDLE || props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
                    g_phys = devs[i];
                    g_qfam = q;
                    snprintf(g_gpu_name, sizeof(g_gpu_name), "%s", props.deviceName);
                    snprintf(g_api_ver, sizeof(g_api_ver), "Vulkan %u.%u.%u",
                             VK_VERSION_MAJOR(props.apiVersion),
                             VK_VERSION_MINOR(props.apiVersion),
                             VK_VERSION_PATCH(props.apiVersion));
                }
                break;
            }
        }
    }
    if (g_phys == VK_NULL_HANDLE) {
        fprintf(stderr, "[vk] No suitable graphics+present GPU found\n");
        return false;
    }

    /* Query anisotropy & MSAA capabilities */
    VkPhysicalDeviceFeatures phys_feats = {};
    vkGetPhysicalDeviceFeatures(g_phys, &phys_feats);
    VkPhysicalDeviceProperties phys_props = {};
    vkGetPhysicalDeviceProperties(g_phys, &phys_props);

    const char *prof_env = getenv("DK2_PROFILE");
    if (prof_env && prof_env[0] && atoi(prof_env) != 0 && phys_props.limits.timestampPeriod > 0.0f) {
        g_vk_prof_enabled = true;
        g_vk_ts_period_ns = phys_props.limits.timestampPeriod;
    }

    VkPhysicalDeviceFeatures enabled_feats = {};
    float req_aniso = 16.0f;
    const char *env_aniso = getenv("DK2_ANISO");
    if (env_aniso && *env_aniso) {
        req_aniso = (float)atof(env_aniso);
        if (req_aniso < 1.0f) req_aniso = 1.0f;
    }
    if (phys_feats.samplerAnisotropy && req_aniso > 1.0f) {
        enabled_feats.samplerAnisotropy = VK_TRUE;
        g_max_aniso = phys_props.limits.maxSamplerAnisotropy;
        if (g_max_aniso > req_aniso) g_max_aniso = req_aniso;
    } else {
        g_max_aniso = 1.0f;
    }

    VkSampleCountFlags sc = phys_props.limits.framebufferColorSampleCounts &
                            phys_props.limits.framebufferDepthSampleCounts;
    int req_msaa = 4;
    const char *env_msaa = getenv("DK2_MSAA");
    if (env_msaa && *env_msaa) req_msaa = atoi(env_msaa);
    if (req_msaa >= 8 && (sc & VK_SAMPLE_COUNT_8_BIT))      g_msaa_samples = VK_SAMPLE_COUNT_8_BIT;
    else if (req_msaa >= 4 && (sc & VK_SAMPLE_COUNT_4_BIT)) g_msaa_samples = VK_SAMPLE_COUNT_4_BIT;
    else if (req_msaa >= 2 && (sc & VK_SAMPLE_COUNT_2_BIT)) g_msaa_samples = VK_SAMPLE_COUNT_2_BIT;
    else                                                     g_msaa_samples = VK_SAMPLE_COUNT_1_BIT;

    printf("[vk] Quality: %ux MSAA, %.0fx Anisotropic Filtering\n",
           (unsigned)g_msaa_samples, g_max_aniso);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = g_qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;

    g_rt_supported = (inst_ver >= VK_API_VERSION_1_2) && vk_rt_check_device_support(g_phys);

    const char *dev_exts[4] = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
        VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_QUERY_EXTENSION_NAME,
        VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME,
    };
    VkPhysicalDeviceRayQueryFeaturesKHR rq_feats = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR
    };
    rq_feats.rayQuery = VK_TRUE;

    VkPhysicalDeviceAccelerationStructureFeaturesKHR as_feats = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR
    };
    as_feats.accelerationStructure = VK_TRUE;
    as_feats.pNext = &rq_feats;

    VkPhysicalDeviceVulkan12Features v12_feats = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES
    };
    v12_feats.bufferDeviceAddress = VK_TRUE;
    v12_feats.pNext = &as_feats;

    VkDeviceCreateInfo dci = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = g_rt_supported ? 4u : 1u;
    dci.ppEnabledExtensionNames = dev_exts;
    dci.pEnabledFeatures = &enabled_feats;
    if (g_rt_supported) {
        dci.pNext = &v12_feats;
    }
    if (vkCreateDevice(g_phys, &dci, NULL, &g_dev) != VK_SUCCESS) {
        fprintf(stderr, "[vk] vkCreateDevice failed\n");
        return false;
    }
    vkGetDeviceQueue(g_dev, g_qfam, 0, &g_queue);

    VkCommandPoolCreateInfo cpci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = g_qfam;
    vkCreateCommandPool(g_dev, &cpci, NULL, &g_cmd_pool);

    /* Descriptor pools (2 samplers per set: albedo + normal/roughness) */
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, (VK_MAX_TEXTURES * 4u + 16u) * 2u };
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpci.maxSets = VK_MAX_TEXTURES * 4u + 16u;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &ps;
    vkCreateDescriptorPool(g_dev, &dpci, NULL, &g_desc_pool);

    VkDescriptorPoolSize ips = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 64 };
    VkDescriptorPoolCreateInfo idpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    idpci.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    idpci.maxSets = 64;
    idpci.poolSizeCount = 1;
    idpci.pPoolSizes = &ips;
    vkCreateDescriptorPool(g_dev, &idpci, NULL, &g_imgui_desc_pool);

    /* Descriptor set layout & pipeline layout (binding 0 = albedo, binding 1 = normal+roughness) */
    VkDescriptorSetLayoutBinding bnd[2] = {};
    bnd[0].binding = 0;
    bnd[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bnd[0].descriptorCount = 1;
    bnd[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    bnd[1].binding = 1;
    bnd[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bnd[1].descriptorCount = 1;
    bnd[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dslci = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dslci.bindingCount = 2;
    dslci.pBindings = bnd;
    vkCreateDescriptorSetLayout(g_dev, &dslci, NULL, &g_set_layout);

    VkPushConstantRange pcr = {};
    pcr.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(VkPushConstants);
    VkPipelineLayoutCreateInfo plci = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &g_set_layout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    vkCreatePipelineLayout(g_dev, &plci, NULL, &g_pipe_layout);

    /* Shader modules */
    VkShaderModuleCreateInfo vsm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    vsm.codeSize = sizeof(kDk2VertSpv);
    vsm.pCode = kDk2VertSpv;
    vkCreateShaderModule(g_dev, &vsm, NULL, &g_vert_mod);

    VkShaderModuleCreateInfo fsm = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    fsm.codeSize = sizeof(kDk2FragSpv);
    fsm.pCode = kDk2FragSpv;
    vkCreateShaderModule(g_dev, &fsm, NULL, &g_frag_mod);

    /* 4 samplers: [wrap_u * 2 + wrap_v] */
    for (int i = 0; i < 4; i++) {
        VkSamplerCreateInfo sci = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        sci.magFilter = VK_FILTER_LINEAR;
        sci.minFilter = VK_FILTER_LINEAR;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        sci.addressModeU = (i & 2) ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sci.addressModeV = (i & 1) ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sci.anisotropyEnable = (g_max_aniso > 1.0f) ? VK_TRUE : VK_FALSE;
        sci.maxAnisotropy = g_max_aniso;
        sci.maxLod = 16.0f;
        vkCreateSampler(g_dev, &sci, NULL, &g_samplers[i]);
    }

    if (g_rt_supported) {
        VkRtInitInfo rti = { g_phys, g_dev, g_qfam, g_queue, g_cmd_pool };
        if (!vk_rt_init(&rti, g_cur_fb_w, g_cur_fb_h)) {
            fprintf(stderr, "[vk] Hardware RT init failed; continuing without RT\n");
            g_rt_supported = false;
        }
    }

    if (!create_swapchain_objects(true)) {
        fprintf(stderr, "[vk] Failed to create swapchain\n");
        return false;
    }

    /* Per-frame sync, command buffers, and persistently mapped vertex buffers */
    for (int i = 0; i < VK_MAX_FRAMES; i++) {
        VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        cbai.commandPool = g_cmd_pool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        vkAllocateCommandBuffers(g_dev, &cbai, &g_frames[i].cmd);
        vkAllocateCommandBuffers(g_dev, &cbai, &g_frames[i].upload_cmd);
        g_frames[i].has_uploads = false;

        VkSemaphoreCreateInfo sci = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
        vkCreateSemaphore(g_dev, &sci, NULL, &g_frames[i].img_avail);
        vkCreateSemaphore(g_dev, &sci, NULL, &g_frames[i].render_done);

        VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        fci.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(g_dev, &fci, NULL, &g_frames[i].in_flight);

        create_buffer(VK_VB_CAPACITY, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &g_frames[i].vb, &g_frames[i].vb_mem);
        vkMapMemory(g_dev, g_frames[i].vb_mem, 0, VK_VB_CAPACITY, 0, (void **)&g_frames[i].vb_mapped);
        g_frames[i].vb_used = 0;

        create_buffer(VK_TEX_STAGE_CAPACITY, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &g_frames[i].tex_stage, &g_frames[i].tex_stage_mem);
        vkMapMemory(g_dev, g_frames[i].tex_stage_mem, 0, VK_TEX_STAGE_CAPACITY, 0, (void **)&g_frames[i].tex_stage_mapped);
        g_frames[i].tex_stage_used = 0;

        if (g_vk_prof_enabled) {
            VkQueryPoolCreateInfo qpci = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
            qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qpci.queryCount = VK_TS_COUNT;
            if (vkCreateQueryPool(g_dev, &qpci, NULL, &g_frames[i].ts_pool) != VK_SUCCESS) {
                g_frames[i].ts_pool = VK_NULL_HANDLE;
            }
            g_frames[i].ts_mask = 0;
            g_frames[i].ts_submitted = false;
        }
    }

    g_vk_ready = true;

    /* Upload 1x1 flat normal+roughness fallback (128, 128, 255, 220) */
    if (create_tex_image(&g_flat_nrm, 1, 1, 1, 0)) {
        uint32_t flat_px = 0xDCFF8080u;
        VkBuffer stg = VK_NULL_HANDLE;
        VkDeviceMemory stg_mem = VK_NULL_HANDLE;
        if (create_buffer(4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          &stg, &stg_mem)) {
            void *mp = NULL;
            vkMapMemory(g_dev, stg_mem, 0, 4, 0, &mp);
            memcpy(mp, &flat_px, 4);
            vkUnmapMemory(g_dev, stg_mem);
            VkCommandBuffer cmd = begin_oneshot();
            cmd_image_barrier(cmd, g_flat_nrm.image,
                              VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              0, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1);
            VkBufferImageCopy rg = {};
            rg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            rg.imageSubresource.layerCount = 1;
            rg.imageExtent.width = 1; rg.imageExtent.height = 1; rg.imageExtent.depth = 1;
            vkCmdCopyBufferToImage(cmd, stg, g_flat_nrm.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &rg);
            cmd_image_barrier(cmd, g_flat_nrm.image,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1);
            end_oneshot(cmd);
            vkDestroyBuffer(g_dev, stg, NULL);
            vkFreeMemory(g_dev, stg_mem, NULL);
        }
    }

    /* Upload 1x1 white fallback texture into slot 0 */
    uint32_t white = 0xFFFFFFFFu;
    g_next_tex_id = 0;
    vk_renderer_upload_texture(0, 1, 1, &white, false);
    g_next_tex_id = 1;

    printf("[vk] Initialized Vulkan renderer on %s (%s, %ux%u)\n",
           g_gpu_name, g_api_ver, g_swap_ext.width, g_swap_ext.height);
    return true;
}

void vk_renderer_get_imgui_info(VkImGuiInitInfo *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->instance        = g_inst;
    out->physical_device = g_phys;
    out->device          = g_dev;
    out->queue_family    = g_qfam;
    out->queue           = g_queue;
    out->descriptor_pool = g_imgui_desc_pool;
    out->render_pass     = g_rp_hud;
    out->min_image_count = g_swap_img_count > 2 ? g_swap_img_count : 2;
    out->image_count     = g_swap_img_count;
    out->gpu_name        = g_gpu_name;
    out->api_version     = g_api_ver;
}

void vk_renderer_shutdown(void) {
    if (!g_vk_ready) return;
    vkDeviceWaitIdle(g_dev);
    vk_rt_shutdown();

    for (uint32_t i = 0; i < g_next_tex_id; i++) destroy_tex_slot(&g_textures[i]);
    destroy_tex_slot(&g_hud_tex);
    destroy_tex_slot(&g_flat_nrm);

    for (uint32_t i = 0; i < g_pipe_count; i++) {
        if (g_pipes[i].pipeline) vkDestroyPipeline(g_dev, g_pipes[i].pipeline, NULL);
    }
    g_pipe_count = 0;

    for (int i = 0; i < VK_MAX_FRAMES; i++) {
        if (g_frames[i].vb_mapped) vkUnmapMemory(g_dev, g_frames[i].vb_mem);
        if (g_frames[i].vb) vkDestroyBuffer(g_dev, g_frames[i].vb, NULL);
        if (g_frames[i].vb_mem) vkFreeMemory(g_dev, g_frames[i].vb_mem, NULL);
        if (g_frames[i].hud_stage_mapped) vkUnmapMemory(g_dev, g_frames[i].hud_stage_mem);
        if (g_frames[i].hud_stage) vkDestroyBuffer(g_dev, g_frames[i].hud_stage, NULL);
        if (g_frames[i].hud_stage_mem) vkFreeMemory(g_dev, g_frames[i].hud_stage_mem, NULL);
        if (g_frames[i].tex_stage_mapped) vkUnmapMemory(g_dev, g_frames[i].tex_stage_mem);
        if (g_frames[i].tex_stage) vkDestroyBuffer(g_dev, g_frames[i].tex_stage, NULL);
        if (g_frames[i].tex_stage_mem) vkFreeMemory(g_dev, g_frames[i].tex_stage_mem, NULL);
        if (g_frames[i].img_avail) vkDestroySemaphore(g_dev, g_frames[i].img_avail, NULL);
        if (g_frames[i].render_done) vkDestroySemaphore(g_dev, g_frames[i].render_done, NULL);
        if (g_frames[i].in_flight) vkDestroyFence(g_dev, g_frames[i].in_flight, NULL);
        if (g_frames[i].ts_pool) vkDestroyQueryPool(g_dev, g_frames[i].ts_pool, NULL);
    }

    destroy_swapchain_objects();
    if (g_pipe_depth_down) vkDestroyPipeline(g_dev, g_pipe_depth_down, NULL);
    if (g_pipe_ssao)       vkDestroyPipeline(g_dev, g_pipe_ssao, NULL);
    if (g_pipe_ssao_blur)  vkDestroyPipeline(g_dev, g_pipe_ssao_blur, NULL);
    if (g_pipe_bloom)      vkDestroyPipeline(g_dev, g_pipe_bloom, NULL);
    if (g_pipe_composite)  vkDestroyPipeline(g_dev, g_pipe_composite, NULL);
    if (g_post_pl_1)       vkDestroyPipelineLayout(g_dev, g_post_pl_1, NULL);
    if (g_post_pl_2)       vkDestroyPipelineLayout(g_dev, g_post_pl_2, NULL);
    if (g_post_pl_3)       vkDestroyPipelineLayout(g_dev, g_post_pl_3, NULL);
    if (g_post_dsl_1)      vkDestroyDescriptorSetLayout(g_dev, g_post_dsl_1, NULL);
    if (g_post_dsl_2)      vkDestroyDescriptorSetLayout(g_dev, g_post_dsl_2, NULL);
    if (g_post_dsl_3)      vkDestroyDescriptorSetLayout(g_dev, g_post_dsl_3, NULL);
    if (g_post_sampler)    vkDestroySampler(g_dev, g_post_sampler, NULL);
    if (g_rp_post_r8)      vkDestroyRenderPass(g_dev, g_rp_post_r8, NULL);
    if (g_rp_post_r32f)    vkDestroyRenderPass(g_dev, g_rp_post_r32f, NULL);
    if (g_rp_post_hdr)     vkDestroyRenderPass(g_dev, g_rp_post_hdr, NULL);
    if (g_rp_3d)           vkDestroyRenderPass(g_dev, g_rp_3d, NULL);
    if (g_rp_hud)          vkDestroyRenderPass(g_dev, g_rp_hud, NULL);
    for (int i = 0; i < 4; i++) {
        if (g_samplers[i]) vkDestroySampler(g_dev, g_samplers[i], NULL);
    }
    if (g_vert_mod) vkDestroyShaderModule(g_dev, g_vert_mod, NULL);
    if (g_frag_mod) vkDestroyShaderModule(g_dev, g_frag_mod, NULL);
    if (g_pipe_layout) vkDestroyPipelineLayout(g_dev, g_pipe_layout, NULL);
    if (g_set_layout) vkDestroyDescriptorSetLayout(g_dev, g_set_layout, NULL);
    if (g_desc_pool) vkDestroyDescriptorPool(g_dev, g_desc_pool, NULL);
    if (g_imgui_desc_pool) vkDestroyDescriptorPool(g_dev, g_imgui_desc_pool, NULL);
    if (g_cmd_pool) vkDestroyCommandPool(g_dev, g_cmd_pool, NULL);
    if (g_dev) vkDestroyDevice(g_dev, NULL);
    if (g_surface) vkDestroySurfaceKHR(g_inst, g_surface, NULL);
    if (g_inst) vkDestroyInstance(g_inst, NULL);

    g_vk_ready = false;
    g_frame_active = false;
}

static void set_aspect_viewport(VkCommandBuffer cmd, uint32_t fb_w, uint32_t fb_h) {
    int vp_x, vp_y, vp_w, vp_h;
    win32_compute_aspect_viewport((int)g_swap_ext.width, (int)g_swap_ext.height,
                                  fb_w, fb_h, &vp_x, &vp_y, &vp_w, &vp_h);
    VkViewport vp = {};
    vp.x = (float)vp_x;
    vp.y = (float)vp_y;
    vp.width = (float)vp_w;
    vp.height = (float)vp_h;
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    vkCmdSetViewport(cmd, 0, 1, &vp);

    VkRect2D sc = {};
    sc.offset.x = vp_x;
    sc.offset.y = vp_y;
    sc.extent.width = (uint32_t)vp_w;
    sc.extent.height = (uint32_t)vp_h;
    vkCmdSetScissor(cmd, 0, 1, &sc);
}

void vk_renderer_begin_frame(uint32_t fb_w, uint32_t fb_h) {
    if (!g_vk_ready || g_frame_active) return;
    g_cur_fb_w = fb_w ? fb_w : 1024;
    g_cur_fb_h = fb_h ? fb_h : 768;

    VkFrameData *fr = &g_frames[g_frame_idx];
    uint64_t t_fw0 = g_vk_prof_enabled ? SDL_GetPerformanceCounter() : 0;
    vkWaitForFences(g_dev, 1, &fr->in_flight, VK_TRUE, UINT64_MAX);
    uint64_t t_fw1 = g_vk_prof_enabled ? SDL_GetPerformanceCounter() : 0;

    if (g_vk_prof_enabled && fr->ts_pool != VK_NULL_HANDLE && fr->ts_submitted) {
        uint64_t ts[VK_TS_COUNT] = {0};
        VkResult qr = vkGetQueryPoolResults(g_dev, fr->ts_pool, 0, VK_TS_COUNT,
                                            sizeof(ts), ts, sizeof(uint64_t),
                                            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_PARTIAL_BIT);
        if (qr == VK_SUCCESS || qr == VK_NOT_READY) {
            double to_ms = (double)g_vk_ts_period_ns * 1e-6;
            uint32_t m = fr->ts_mask;
            #define TS_DIFF(a, b) (((m & (1u << (a))) && (m & (1u << (b))) && ts[b] >= ts[a]) ? ((double)(ts[b] - ts[a]) * to_ms) : 0.0)
            g_vk_prof_stats.valid              = true;
            g_vk_prof_stats.gpu_total_ms       = TS_DIFF(VK_TS_FRAME_START, VK_TS_FRAME_END);
            g_vk_prof_stats.gpu_pass1_ms       = TS_DIFF(VK_TS_FRAME_START, VK_TS_PASS1_END);
            g_vk_prof_stats.gpu_hud_copy_ms    = TS_DIFF(VK_TS_PASS1_END,   VK_TS_HUD_END);
            g_vk_prof_stats.gpu_rt_as_ms       = TS_DIFF(VK_TS_RT_BASE + 0, VK_TS_RT_BASE + 1);
            g_vk_prof_stats.gpu_rt_trace_ms    = TS_DIFF(VK_TS_RT_BASE + 1, VK_TS_RT_BASE + 2);
            g_vk_prof_stats.gpu_rt_temporal_ms = TS_DIFF(VK_TS_RT_BASE + 2, VK_TS_RT_BASE + 3);
            g_vk_prof_stats.gpu_rt_denoise0_ms = TS_DIFF(VK_TS_RT_BASE + 3, VK_TS_RT_BASE + 4);
            g_vk_prof_stats.gpu_rt_denoise1_ms = TS_DIFF(VK_TS_RT_BASE + 4, VK_TS_RT_BASE + 5);
            g_vk_prof_stats.gpu_ssao_ms        = TS_DIFF(VK_TS_SSAO_START,  VK_TS_SSAO_END);
            g_vk_prof_stats.gpu_bloom_ms       = TS_DIFF(VK_TS_BLOOM_START, VK_TS_BLOOM_END);
            g_vk_prof_stats.gpu_pass2_ms       = TS_DIFF(VK_TS_PASS2_START, VK_TS_FRAME_END);
            #undef TS_DIFF
        }
        fr->ts_submitted = false;
    }

    VkResult ar = vkAcquireNextImageKHR(g_dev, g_swapchain, UINT64_MAX,
                                        fr->img_avail, VK_NULL_HANDLE, &g_cur_img_idx);
    if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
        recreate_swapchain(g_cur_vsync);
        ar = vkAcquireNextImageKHR(g_dev, g_swapchain, UINT64_MAX,
                                   fr->img_avail, VK_NULL_HANDLE, &g_cur_img_idx);
    }
    if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) return;

    if (g_vk_prof_enabled) {
        uint64_t t_acq = SDL_GetPerformanceCounter();
        uint64_t freq  = SDL_GetPerformanceFrequency();
        double to_ms   = freq ? (1000.0 / (double)freq) : 0.0;
        g_prof_fence_wait_ms   = (double)(t_fw1 - t_fw0) * to_ms;
        g_prof_acquire_ms      = (double)(t_acq - t_fw1) * to_ms;
        g_prof_rp3d_splits     = 0;
        g_prof_tex_sync_ups    = 0;
        g_prof_hud_bytes       = 0;
        g_prof_water_det_ticks = 0;
        g_prof_rt_push_ticks   = 0;
    }

    vkResetFences(g_dev, 1, &fr->in_flight);
    vkResetCommandBuffer(fr->cmd, 0);
    vkResetCommandBuffer(fr->upload_cmd, 0);
    fr->has_uploads = false;
    fr->vb_used = 0;
    fr->tex_stage_used = 0;
    g_frame_time_sec = (float)(SDL_GetTicks() % 600000u) * 0.001f;

    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(fr->cmd, &bi);

    if (g_vk_prof_enabled && fr->ts_pool != VK_NULL_HANDLE) {
        vkCmdResetQueryPool(fr->cmd, fr->ts_pool, 0, VK_TS_COUNT);
        fr->ts_mask = 0;
        prof_write_ts(fr, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_TS_FRAME_START);
    }

    VkClearValue clears[2] = {};
    clears[0].color.float32[3] = 0.0f; /* alpha = HUD mask (0.0 = 3D scene) */
    clears[1].depthStencil.depth = 1.0f;

    VkRenderPassBeginInfo rpbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rpbi.renderPass = g_rp_3d;
    rpbi.framebuffer = g_fb_3d;
    rpbi.renderArea.extent = g_swap_ext;
    rpbi.clearValueCount = 2;
    rpbi.pClearValues = clears;
    vkCmdBeginRenderPass(fr->cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

    set_aspect_viewport(fr->cmd, g_cur_fb_w, g_cur_fb_h);
    VkDeviceSize zero_off = 0;
    vkCmdBindVertexBuffers(fr->cmd, 0, 1, &fr->vb, &zero_off);

    if (vk_rt_is_ready()) {
        int vp_x = 0, vp_y = 0, vp_w = (int)g_swap_ext.width, vp_h = (int)g_swap_ext.height;
        win32_compute_aspect_viewport((int)g_swap_ext.width, (int)g_swap_ext.height,
                                      g_cur_fb_w, g_cur_fb_h, &vp_x, &vp_y, &vp_w, &vp_h);
        float inv_sw = (g_swap_ext.width  > 0u) ? (1.0f / (float)g_swap_ext.width)  : 1.0f;
        float inv_sh = (g_swap_ext.height > 0u) ? (1.0f / (float)g_swap_ext.height) : 1.0f;
        vk_rt_begin_frame(g_frame_idx, &g_cur_cam, g_cur_fb_w, g_cur_fb_h,
                          (float)vp_x * inv_sw, (float)vp_y * inv_sh,
                          (float)vp_w * inv_sw, (float)vp_h * inv_sh);
    }

    g_bound_pipe   = VK_NULL_HANDLE;
    g_bound_set    = VK_NULL_HANDLE;
    g_frame_active = true;
    g_in_3d_pass   = true;
    g_has_3d_draws = false;
}

void vk_renderer_draw_primitives(const VkDk2DrawState *st, const VkDk2Vertex *verts, uint32_t vcnt) {
    if (!g_vk_ready || !st || !verts || vcnt == 0) return;
    if (!g_frame_active) vk_renderer_begin_frame(st->fb_w, st->fb_h);
    if (!g_frame_active || !g_in_3d_pass) return;
    g_has_3d_draws = true;

    VkFrameData *fr = &g_frames[g_frame_idx];

    /* Expand strip/fan into triangle list or line list so pipeline count stays minimal */
    uint32_t topo_idx = 0; /* 0=tri_list, 1=point_list, 2=line_list */
    uint32_t out_cnt = vcnt;
    if (st->ptype == 1u) {
        topo_idx = 1;
    } else if (st->ptype == 2u) {
        topo_idx = 2;
    } else if (st->ptype == 3u) {
        topo_idx = 2;
        if (vcnt < 2u) return;
        out_cnt = (vcnt - 1u) * 2u;
    } else if (st->ptype == 5u || st->ptype == 6u) {
        topo_idx = 0;
        if (vcnt < 3u) return;
        out_cnt = (vcnt - 2u) * 3u;
    }

    uint32_t byte_sz = out_cnt * (uint32_t)sizeof(VkDk2Vertex);
    if (fr->vb_used + byte_sz > VK_VB_CAPACITY) return;

    /* Expand strip/fan in cached CPU RAM, then copy sequentially to WC fr->vb_mapped.
     * Never read back from fr->vb_mapped (uncached Write-Combined GPU staging memory)! */
    const VkDk2Vertex *cpu_verts = verts;
    if (st->ptype == 3u || st->ptype == 5u || st->ptype == 6u) {
        static VkDk2Vertex *s_exp_buf = NULL;
        static uint32_t     s_exp_cap = 0;
        if (out_cnt > s_exp_cap) {
            s_exp_cap = out_cnt < 4096u ? 4096u : out_cnt * 2u;
            s_exp_buf = (VkDk2Vertex *)realloc(s_exp_buf, (size_t)s_exp_cap * sizeof(VkDk2Vertex));
        }
        VkDk2Vertex *edst = s_exp_buf;
        if (st->ptype == 3u) {
            for (uint32_t i = 0; i + 1u < vcnt; i++) {
                *edst++ = verts[i];
                *edst++ = verts[i + 1u];
            }
        } else if (st->ptype == 5u) {
            for (uint32_t i = 0; i + 2u < vcnt; i++) {
                if ((i & 1u) == 0u) {
                    *edst++ = verts[i];
                    *edst++ = verts[i + 1u];
                    *edst++ = verts[i + 2u];
                } else {
                    *edst++ = verts[i + 1u];
                    *edst++ = verts[i];
                    *edst++ = verts[i + 2u];
                }
            }
        } else {
            for (uint32_t i = 1; i + 1u < vcnt; i++) {
                *edst++ = verts[0];
                *edst++ = verts[i];
                *edst++ = verts[i + 1u];
            }
        }
        cpu_verts = s_exp_buf;
    }

    uint32_t first_vert = fr->vb_used / (uint32_t)sizeof(VkDk2Vertex);
    memcpy(fr->vb_mapped + fr->vb_used, cpu_verts, byte_sz);
    fr->vb_used += byte_sz;

    bool is_2d_hud = (!st->z_enable) || (st->z_func == 8u /* D3DCMP_ALWAYS */);
    if (!is_2d_hud && out_cnt >= 3u) {
        if ((cpu_verts[0].z <= 0.001f && cpu_verts[1].z <= 0.001f && cpu_verts[2].z <= 0.001f) ||
            (fabsf(cpu_verts[0].rhw - 1.0f) < 1e-4f && fabsf(cpu_verts[1].rhw - 1.0f) < 1e-4f && fabsf(cpu_verts[2].rhw - 1.0f) < 1e-4f)) {
            is_2d_hud = true;
        }
    }

    uint32_t tid = (st->use_tex && st->tex_id < g_next_tex_id && g_textures[st->tex_id].image) ? st->tex_id : 0u;
    bool is_std_alpha_blend = st->alpha_blend && st->src_blend == 5u && st->dst_blend == 6u;
    bool enh = g_recomp_cfg.enhancements_enabled;
    bool is_additive = st->alpha_blend && (st->dst_blend == 2u /* D3DBLEND_ONE */);
    bool tex_non_black = g_textures[tid].has_color;
    bool is_water_cand = enh && !is_2d_hud && g_recomp_cfg.vk_water_enabled &&
                         (g_recomp_cfg.vk_water_strength > 0.001f) &&
                         st->use_tex && st->z_enable && !st->z_write &&
                         is_std_alpha_blend && vcnt >= 3u &&
                         tex_non_black;
    bool is_water_batch = false;

    VkPushConstants pc = {};
    pc.inv_fb_and_fog[0] = 2.0f / (float)st->fb_w;
    pc.inv_fb_and_fog[1] = 2.0f / (float)st->fb_h;
    pc.inv_fb_and_fog[2] = st->fog_start;
    pc.inv_fb_and_fog[3] = st->fog_end;
    pc.tfactor[0] = ((st->tfactor >> 16) & 0xFFu) / 255.0f;
    pc.tfactor[1] = ((st->tfactor >> 8)  & 0xFFu) / 255.0f;
    pc.tfactor[2] = (st->tfactor & 0xFFu) / 255.0f;
    pc.tfactor[3] = ((st->tfactor >> 24) & 0xFFu) / 255.0f;
    pc.fog_color[0] = ((st->fog_color >> 16) & 0xFFu) / 255.0f;
    pc.fog_color[1] = ((st->fog_color >> 8)  & 0xFFu) / 255.0f;
    pc.fog_color[2] = (st->fog_color & 0xFFu) / 255.0f;
    pc.fog_color[3] = st->fog_enable ? 1.0f : 0.0f;
    pc.state_bits[0] = (st->use_tex ? 1u : 0u) |
                       ((st->color_op   & 0xFu) << 4)  |
                       ((st->color_arg1 & 0xFu) << 8)  |
                       ((st->color_arg2 & 0xFu) << 12) |
                       ((st->alpha_op   & 0xFu) << 16) |
                       ((st->alpha_arg1 & 0xFu) << 20) |
                       ((st->alpha_arg2 & 0xFu) << 24);
    pc.state_bits[1] = (st->alpha_test ? 1u : 0u) |
                       ((st->alpha_func & 0xFu) << 4) |
                       ((st->alpha_ref  & 0xFFu) << 8);
    pc.state_bits[2] = is_2d_hud ? 1u : 0u;
    pc.state_bits[3] = (st->alpha_blend ? 1u : 0u) | (is_std_alpha_blend ? 2u : 0u);

    /* Identify genuine horizontal DK2 water planes geometrically + by UV texel mask:
     * DK2's world-up axis is strictly +Z (normal ~ (0, 0, +-1)). Checking the 32x32 UV
     * opaque-color bitmap excludes pure-black / semi-transparent creature shadow decals
     * even when packed in a shared sprite atlas, while billboard rejection is guarded so
     * horizontal water is never dropped at steep/top-down RTS camera pitches. */
    if (is_water_cand && topo_idx == 0u && out_cnt >= 3u && g_cur_cam.valid && st->fb_h > 0u) {
        uint64_t tw0 = g_vk_prof_enabled ? SDL_GetPerformanceCounter() : 0;
        const VkDk2Vertex *wtris = cpu_verts;
        const VkTexSlot *tslot = &g_textures[tid];
        const float *m = g_cur_cam.rot;
        const float inv_ps = 1.0f / g_cur_cam.proj_scale;
        const bool check_billboard = (fabsf(m[8]) < 0.85f);
        uint32_t num_tris = out_cnt / 3u;
        for (uint32_t t = 0; t < num_tris; t++) {
            const VkDk2Vertex *v0 = &wtris[t * 3u + 0u];
            const VkDk2Vertex *v1 = &wtris[t * 3u + 1u];
            const VkDk2Vertex *v2 = &wtris[t * 3u + 2u];
            if (!(v0->a > 0.58f && v0->a < 0.82f &&
                  v1->a > 0.58f && v1->a < 0.82f &&
                  v2->a > 0.58f && v2->a < 0.82f)) continue;
            if (v0->rhw <= 1e-5f || v1->rhw <= 1e-5f || v2->rhw <= 1e-5f) continue;
            if (v0->rhw > 1e5f   || v1->rhw > 1e5f   || v2->rhw > 1e5f)   continue;

            /* Reject triangles whose UV centroid falls on black/transparent shadow texels */
            float uc = (v0->u + v1->u + v2->u) * (1.0f / 3.0f);
            float vc = (v0->v + v1->v + v2->v) * (1.0f / 3.0f);
            uc -= floorf(uc);
            vc -= floorf(vc);
            uint32_t sx = (uint32_t)(uc * 32.0f) & 31u;
            uint32_t sy = (uint32_t)(vc * 32.0f) & 31u;
            uint32_t bit = sy * 32u + sx;
            if ((tslot->opaque_color_mask[bit >> 3] & (uint8_t)(1u << (bit & 7u))) == 0u) continue;

            float vp[3][3], wp[3][3];
            const VkDk2Vertex *vv[3] = { v0, v1, v2 };
            for (int k = 0; k < 3; k++) {
                float vz = 1.0f / vv[k]->rhw;
                float vx = (vv[k]->x - g_cur_cam.cx) * (vz * inv_ps);
                float vy = (vv[k]->y - g_cur_cam.cy) * (vz * inv_ps);
                vp[k][0] = vx; vp[k][1] = vy; vp[k][2] = vz;
                wp[k][0] = m[0] * vx + m[1] * vy + m[2] * vz;
                wp[k][1] = m[3] * vx + m[4] * vy + m[5] * vz;
                wp[k][2] = m[6] * vx + m[7] * vy + m[8] * vz;
            }

            float e1x = wp[1][0] - wp[0][0], e1y = wp[1][1] - wp[0][1], e1z = wp[1][2] - wp[0][2];
            float e2x = wp[2][0] - wp[0][0], e2y = wp[2][1] - wp[0][1], e2z = wp[2][2] - wp[0][2];
            float nx = e1y * e2z - e1z * e2y;
            float ny = e1z * e2x - e1x * e2z;
            float nz = e1x * e2y - e1y * e2x;
            float nlen = sqrtf(nx * nx + ny * ny + nz * nz);
            if (nlen < 1e-6f) continue;

            /* Reject camera-facing billboards only at angled pitches and non-flat world normals */
            if (check_billboard && fabsf(nz) < 0.985f * nlen) {
                float ve1x = vp[1][0] - vp[0][0], ve1y = vp[1][1] - vp[0][1], ve1z = vp[1][2] - vp[0][2];
                float ve2x = vp[2][0] - vp[0][0], ve2y = vp[2][1] - vp[0][1], ve2z = vp[2][2] - vp[0][2];
                float nvx = ve1y * ve2z - ve1z * ve2y;
                float nvy = ve1z * ve2x - ve1x * ve2z;
                float nvz = ve1x * ve2y - ve1y * ve2x;
                float nvlen = sqrtf(nvx * nvx + nvy * nvy + nvz * nvz);
                if (nvlen < 1e-6f || fabsf(nvz) > 0.992f * nvlen) continue;
            }

            /* DK2 world-up is strictly Z; horizontal water (even with sine waves) has |nz| > 0.75 */
            if (fabsf(nz) > 0.75f * nlen) {
                is_water_batch = true;
                float inv_k = (0.5f * (float)st->fb_h) * inv_ps;
                pc.water_params[2] = inv_k;
                pc.water_params[3] = 1.0f;
                pc.water_wx[0] =  m[0] * inv_k;
                pc.water_wx[1] = -m[1] * inv_k;
                pc.water_wx[2] = -m[2];
                pc.water_wx[3] = g_cur_cam.pos[0];
                pc.water_wy[0] =  m[3] * inv_k;
                pc.water_wy[1] = -m[4] * inv_k;
                pc.water_wy[2] = -m[5];
                pc.water_wy[3] = g_cur_cam.pos[1];
                break;
            }
        }
        if (g_vk_prof_enabled) g_prof_water_det_ticks += (SDL_GetPerformanceCounter() - tw0);
    }

    bool is_translucent_3d = !is_2d_hud && !is_water_batch && is_std_alpha_blend &&
                             st->use_tex && tex_non_black;
    uint32_t alpha_mode = is_2d_hud ? 1u : (is_translucent_3d ? 2u : 0u);

    VkPipeline pipe = get_or_create_pipeline(g_rp_3d, topo_idx,
                                             st->z_enable, st->z_write, st->z_func,
                                             st->alpha_blend, st->src_blend, st->dst_blend,
                                             alpha_mode);
    if (!pipe) return;
    if (pipe != g_bound_pipe) {
        vkCmdBindPipeline(fr->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        g_bound_pipe = pipe;
    }

    uint32_t wu = (st->addr_u == 3u) ? 1u : 0u;
    uint32_t wv = (st->addr_v == 3u) ? 1u : 0u;
    VkDescriptorSet set = get_tex_desc_set(&g_textures[tid], wu * 2u + wv);
    if (set != g_bound_set) {
        vkCmdBindDescriptorSets(fr->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipe_layout,
                                0, 1, &set, 0, NULL);
        g_bound_set = set;
    }

    bool use_pbr = enh && !is_2d_hud && g_recomp_cfg.vk_pbr_enabled && !is_additive && !is_water_batch &&
                   tid > 0u && g_textures[tid].nrm_view != VK_NULL_HANDLE;
    pc.pbr_params[0] = use_pbr ? g_recomp_cfg.vk_pbr_bump : 0.0f;
    pc.pbr_params[1] = use_pbr ? g_recomp_cfg.vk_pbr_spec : 0.0f;
    pc.pbr_params[2] = use_pbr ? 1.0f : 0.0f;
    pc.pbr_params[3] = (st->fb_h > 0u) ? ((float)st->fb_w / (float)st->fb_h) : (4.0f / 3.0f);
    pc.water_params[0] = is_water_batch ? g_recomp_cfg.vk_water_strength : 0.0f;
    pc.water_params[1] = g_frame_time_sec;

    vkCmdPushConstants(fr->cmd, g_pipe_layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(pc), &pc);

    vkCmdDraw(fr->cmd, out_cnt, 1, first_vert, 0);

    /* Feed opaque 3D geometry, water surfaces, and additive light emitters into the RT scene
     * using cached CPU vertices (never reading back from WC fr->vb_mapped!). */
    if (enh && vk_rt_is_ready() && g_recomp_cfg.vk_rt_enabled && topo_idx == 0u && out_cnt >= 3u) {
        uint64_t tr0 = g_vk_prof_enabled ? SDL_GetPerformanceCounter() : 0;
        const VkDk2Vertex *tri_ptr = cpu_verts;
        bool is_opaque_3d = st->z_enable && st->z_write && !st->alpha_blend &&
                            !st->alpha_test && (st->z_func != 8u /* D3DCMP_ALWAYS */);
        if (is_opaque_3d || is_water_batch) {
            bool is_emissive = (tid > 0u) ? g_textures[tid].is_emissive : false;
            vk_rt_push_triangles(g_frame_idx, tri_ptr, out_cnt,
                                 g_textures[tid].avg_rgb, !is_opaque_3d && is_water_batch, is_emissive);
        } else if (is_additive && st->z_enable && (st->z_func != 8u)) {
            vk_rt_push_emitter(g_frame_idx, tri_ptr, out_cnt, g_textures[tid].avg_rgb);
        }
        if (g_vk_prof_enabled) g_prof_rt_push_ticks += (SDL_GetPerformanceCounter() - tr0);
    }
}

static void ensure_hud_staging(VkFrameData *fr, size_t need_bytes) {
    if (fr->hud_stage_cap >= need_bytes) return;
    if (fr->hud_stage_mapped) vkUnmapMemory(g_dev, fr->hud_stage_mem);
    if (fr->hud_stage) vkDestroyBuffer(g_dev, fr->hud_stage, NULL);
    if (fr->hud_stage_mem) vkFreeMemory(g_dev, fr->hud_stage_mem, NULL);
    fr->hud_stage_mapped = NULL;
    fr->hud_stage = VK_NULL_HANDLE;
    fr->hud_stage_mem = VK_NULL_HANDLE;
    fr->hud_stage_cap = 0;

    if (create_buffer(need_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                      &fr->hud_stage, &fr->hud_stage_mem)) {
        vkMapMemory(g_dev, fr->hud_stage_mem, 0, need_bytes, 0, (void **)&fr->hud_stage_mapped);
        fr->hud_stage_cap = need_bytes;
    }
}

static void run_fullscreen_post_pass(VkCommandBuffer cmd, VkRenderPass rp, VkFramebuffer fb,
                                     uint32_t w, uint32_t h, VkPipeline pipe,
                                     VkPipelineLayout pl, VkDescriptorSet ds,
                                     const VkPostPushConstants *pc) {
    VkRenderPassBeginInfo rpbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rpbi.renderPass = rp;
    rpbi.framebuffer = fb;
    rpbi.renderArea.extent.width = w;
    rpbi.renderArea.extent.height = h;
    vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

    VkViewport vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { w, h } };
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds, 0, NULL);
    vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(*pc), pc);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
}

static void run_post_passes_and_begin_hud(VkCommandBuffer cmd) {
    VkFrameData *fr = &g_frames[g_frame_idx];
    bool enh = g_recomp_cfg.enhancements_enabled;
    bool do_rt = enh && g_has_3d_draws && vk_rt_is_ready() && g_recomp_cfg.vk_rt_enabled &&
                 (g_recomp_cfg.vk_rt_full_pt ||
                  g_recomp_cfg.vk_rt_ao_strength > 0.001f ||
                  g_recomp_cfg.vk_rt_direct_strength > 0.001f ||
                  g_recomp_cfg.vk_rt_gi_strength > 0.001f ||
                  g_recomp_cfg.vk_rt_refl_strength > 0.001f);
    if (do_rt) {
        VkRtTraceParams rtp = {};
        rtp.ao_strength     = g_recomp_cfg.vk_rt_ao_strength;
        rtp.direct_strength = g_recomp_cfg.vk_rt_direct_strength;
        rtp.gi_strength     = g_recomp_cfg.vk_rt_gi_strength;
        rtp.refl_strength   = g_recomp_cfg.vk_rt_refl_strength;
        rtp.spp             = g_recomp_cfg.vk_rt_spp;
        rtp.max_bounces     = g_recomp_cfg.vk_rt_bounces;
        rtp.full_pt         = g_recomp_cfg.vk_rt_full_pt;
        rtp.temporal        = g_recomp_cfg.vk_rt_temporal;
        rtp.time_sec        = (float)(SDL_GetTicks() % 600000u) * 0.001f;
        VkQueryPool qpool   = g_vk_prof_enabled ? fr->ts_pool : VK_NULL_HANDLE;
        do_rt = vk_rt_build_and_trace(cmd, g_frame_idx, &rtp, qpool, VK_TS_RT_BASE);
        if (do_rt && qpool != VK_NULL_HANDLE) {
            fr->ts_mask |= (0x3Fu << VK_TS_RT_BASE);
        }
    }

    bool do_ssao  = enh && g_has_3d_draws && g_recomp_cfg.vk_ssao_enabled  && (g_recomp_cfg.vk_ssao_strength > 0.001f);
    bool do_bloom = enh && g_has_3d_draws && g_recomp_cfg.vk_bloom_enabled && (g_recomp_cfg.vk_bloom_strength > 0.001f);

    if (do_ssao) {
        prof_write_ts(fr, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_TS_SSAO_START);
        VkPostPushConstants pc = {};
        /* Pre-pass: downsample & linearize MSAA depth once into 1x half-res R32F */
        pc.params0[0] = (float)g_swap_ext.width;
        pc.params0[1] = (float)g_swap_ext.height;
        run_fullscreen_post_pass(cmd, g_rp_post_r32f, g_half_depth.fb,
                                 g_half_depth.w, g_half_depth.h, g_pipe_depth_down,
                                 g_post_pl_1, g_ds_depth_down, &pc);

        pc.params0[0] = (float)g_ssao_raw.w;
        pc.params0[1] = (float)g_ssao_raw.h;
        pc.params0[2] = g_recomp_cfg.vk_ssao_radius;
        pc.params0[3] = 0.015f; /* depth bias */
        pc.params1[0] = (float)g_swap_ext.height;
        run_fullscreen_post_pass(cmd, g_rp_post_r8, g_ssao_raw.fb,
                                 g_ssao_raw.w, g_ssao_raw.h, g_pipe_ssao,
                                 g_post_pl_1, g_ds_ssao, &pc);

        pc.params0[0] = (float)g_ssao_raw.w;
        pc.params0[1] = (float)g_ssao_raw.h;
        pc.params1[0] = 1.0f; pc.params1[1] = 0.0f;
        run_fullscreen_post_pass(cmd, g_rp_post_r8, g_ssao_tmp.fb,
                                 g_ssao_tmp.w, g_ssao_tmp.h, g_pipe_ssao_blur,
                                 g_post_pl_2, g_ds_ssao_blur_h, &pc);

        pc.params1[0] = 0.0f; pc.params1[1] = 1.0f;
        run_fullscreen_post_pass(cmd, g_rp_post_r8, g_ssao_blur.fb,
                                 g_ssao_blur.w, g_ssao_blur.h, g_pipe_ssao_blur,
                                 g_post_pl_2, g_ds_ssao_blur_v, &pc);
        prof_write_ts(fr, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_TS_SSAO_END);
    }

    if (do_bloom) {
        prof_write_ts(fr, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_TS_BLOOM_START);
        VkPostPushConstants pc = {};
        /* Extract bright pixels (quarter-res) */
        pc.params0[0] = 1.0f / (float)g_scene_color.w;
        pc.params0[1] = 1.0f / (float)g_scene_color.h;
        pc.params0[2] = g_recomp_cfg.vk_bloom_threshold;
        pc.params0[3] = 0.0f; /* extract */
        run_fullscreen_post_pass(cmd, g_rp_post_hdr, g_bloom_a.fb,
                                 g_bloom_a.w, g_bloom_a.h, g_pipe_bloom,
                                 g_post_pl_1, g_ds_bloom_ext, &pc);

        /* Pass 1: tight Gaussian H+V */
        pc.params0[0] = 1.0f / (float)g_bloom_a.w;
        pc.params0[1] = 1.0f / (float)g_bloom_a.h;
        pc.params1[0] = 1.0f;
        pc.params0[3] = 1.0f; /* blur H */
        run_fullscreen_post_pass(cmd, g_rp_post_hdr, g_bloom_b.fb,
                                 g_bloom_b.w, g_bloom_b.h, g_pipe_bloom,
                                 g_post_pl_1, g_ds_bloom_h, &pc);
        pc.params0[3] = 2.0f; /* blur V */
        run_fullscreen_post_pass(cmd, g_rp_post_hdr, g_bloom_a.fb,
                                 g_bloom_a.w, g_bloom_a.h, g_pipe_bloom,
                                 g_post_pl_1, g_ds_bloom_v, &pc);

        /* Pass 2: wider soft halo H+V */
        pc.params1[0] = 2.2f;
        pc.params0[3] = 1.0f;
        run_fullscreen_post_pass(cmd, g_rp_post_hdr, g_bloom_b.fb,
                                 g_bloom_b.w, g_bloom_b.h, g_pipe_bloom,
                                 g_post_pl_1, g_ds_bloom_h, &pc);
        pc.params0[3] = 2.0f;
        run_fullscreen_post_pass(cmd, g_rp_post_hdr, g_bloom_a.fb,
                                 g_bloom_a.w, g_bloom_a.h, g_pipe_bloom,
                                 g_post_pl_1, g_ds_bloom_v, &pc);
        prof_write_ts(fr, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_TS_BLOOM_END);
    }

    prof_write_ts(fr, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_TS_PASS2_START);
    /* Begin Pass 2 (Composite + HUD + ImGui, transitions to PRESENT_SRC_KHR) */
    VkRenderPassBeginInfo rpbi = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rpbi.renderPass = g_rp_hud;
    rpbi.framebuffer = g_fbs_hud[g_cur_img_idx];
    rpbi.renderArea.extent = g_swap_ext;
    vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);

    /* Composite 3D scene + SSAO + Bloom onto the swapchain image */
    VkViewport vp = { 0.0f, 0.0f, (float)g_swap_ext.width, (float)g_swap_ext.height, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, g_swap_ext };
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipe_composite);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_post_pl_3, 0, 1, &g_ds_composite, 0, NULL);
    VkPostPushConstants cpc = {};
    cpc.params0[0] = do_ssao  ? g_recomp_cfg.vk_ssao_strength  : 0.0f;
    cpc.params0[1] = do_bloom ? g_recomp_cfg.vk_bloom_strength : 0.0f;
    cpc.params0[2] = do_rt    ? g_recomp_cfg.vk_rt_ao_strength : 0.0f;
    cpc.params0[3] = !do_rt ? 0.0f
                     : (g_recomp_cfg.vk_rt_full_pt ? 2.0f
                        : ((g_recomp_cfg.vk_rt_direct_strength > 0.001f ||
                            g_recomp_cfg.vk_rt_gi_strength > 0.001f ||
                            g_recomp_cfg.vk_rt_refl_strength > 0.001f) ? 1.0f : 0.0f));
    vkCmdPushConstants(cmd, g_post_pl_3, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(cpc), &cpc);
    vkCmdDraw(cmd, 3, 1, 0, 0);
}

void vk_renderer_composite_hud(uint32_t fb_w, uint32_t fb_h, const uint32_t *rgba,
                               const VkHudBand *bands, uint32_t band_count, bool overlay) {
    if (!g_vk_ready) return;
    if (!g_frame_active) vk_renderer_begin_frame(fb_w, fb_h);
    if (!g_frame_active) return;

    VkFrameData *fr = &g_frames[g_frame_idx];

    /* End 3D render pass so we can copy dirty HUD bands into g_hud_tex */
    if (g_in_3d_pass) {
        vkCmdEndRenderPass(fr->cmd);
        g_in_3d_pass = false;
        prof_write_ts(fr, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_TS_PASS1_END);
    }

    bool draw_hud = (rgba && bands && band_count > 0 && fb_w > 0 && fb_h > 0);
    if (draw_hud) {
        if (g_hud_tex.image == VK_NULL_HANDLE || g_hud_tex.w != fb_w || g_hud_tex.h != fb_h) {
            if (g_hud_tex.image != VK_NULL_HANDLE) {
                vkQueueWaitIdle(g_queue);
                destroy_tex_slot(&g_hud_tex);
            }
            create_tex_image(&g_hud_tex, fb_w, fb_h, 1, 0);
        }

        size_t total_band_bytes = 0;
        for (uint32_t b = 0; b < band_count; b++) {
            total_band_bytes += (size_t)(bands[b].y1 - bands[b].y0) * (size_t)fb_w * 4u;
        }
        g_prof_hud_bytes = (uint32_t)total_band_bytes;
        ensure_hud_staging(fr, total_band_bytes);
        if (fr->hud_stage_mapped && g_hud_tex.image) {
            cmd_image_barrier(fr->cmd, g_hud_tex.image,
                              VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 1);
            size_t off = 0;
            for (uint32_t b = 0; b < band_count; b++) {
                uint32_t y0 = bands[b].y0;
                uint32_t bh = bands[b].y1 - y0;
                size_t bsz = (size_t)bh * (size_t)fb_w * 4u;
                memcpy(fr->hud_stage_mapped + off, rgba + (size_t)y0 * fb_w, bsz);

                VkBufferImageCopy reg = {};
                reg.bufferOffset = off;
                reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                reg.imageSubresource.layerCount = 1;
                reg.imageOffset.y = (int32_t)y0;
                reg.imageExtent.width = fb_w;
                reg.imageExtent.height = bh;
                reg.imageExtent.depth = 1;
                vkCmdCopyBufferToImage(fr->cmd, fr->hud_stage, g_hud_tex.image,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
                off += bsz;
            }
            cmd_image_barrier(fr->cmd, g_hud_tex.image,
                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                              0, 1);
            prof_write_ts(fr, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_TS_HUD_END);
        } else {
            draw_hud = false;
        }
    }

    /* Run SSAO + Bloom post-processing and begin Pass 2 (Composite + HUD + ImGui) */
    run_post_passes_and_begin_hud(fr->cmd);

    if (draw_hud) {
        set_aspect_viewport(fr->cmd, fb_w, fb_h);
        VkDeviceSize zero_off = 0;
        vkCmdBindVertexBuffers(fr->cmd, 0, 1, &fr->vb, &zero_off);

        VkPipeline pipe = get_or_create_pipeline(g_rp_hud, 0,
                                                 false, false, 8,
                                                 overlay, 5 /* SRC_ALPHA */, 6 /* INV_SRC_ALPHA */,
                                                 1u);
        vkCmdBindPipeline(fr->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        VkDescriptorSet set = get_tex_desc_set(&g_hud_tex, 3 /* CLAMP_U | CLAMP_V */);
        vkCmdBindDescriptorSets(fr->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pipe_layout,
                                0, 1, &set, 0, NULL);

        VkPushConstants pc = {};
        pc.inv_fb_and_fog[0] = 2.0f / (float)fb_w;
        pc.inv_fb_and_fog[1] = 2.0f / (float)fb_h;
        /* use_tex=1, color_op=4 (MODULATE), arg1=2 (TEX), arg2=0 (DIFFUSE), alpha_op=4, arg1=2, arg2=0 */
        pc.state_bits[0] = 1u | (4u << 4) | (2u << 8) | (4u << 16) | (2u << 20);
        pc.state_bits[2] = 1u;
        pc.state_bits[3] = 1u; /* preserve texture alpha for HUD overlay blending */
        vkCmdPushConstants(fr->cmd, g_pipe_layout,
                           VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(pc), &pc);

        uint32_t qverts = band_count * 6u;
        uint32_t byte_sz = qverts * (uint32_t)sizeof(VkDk2Vertex);
        if (fr->vb_used + byte_sz <= VK_VB_CAPACITY) {
            uint32_t first_vert = fr->vb_used / (uint32_t)sizeof(VkDk2Vertex);
            VkDk2Vertex *dst = (VkDk2Vertex *)(fr->vb_mapped + fr->vb_used);
            float inv_h = 1.0f / (float)fb_h;
            float fw = (float)fb_w;
            for (uint32_t b = 0; b < band_count; b++) {
                float y0 = (float)bands[b].y0;
                float y1 = (float)bands[b].y1;
                float v0 = y0 * inv_h;
                float v1 = y1 * inv_h;
                VkDk2Vertex tl = { 0.0f, y0, 0.0f, 1.0f, 1, 1, 1, 1, 0.0f, v0 };
                VkDk2Vertex tr = { fw,   y0, 0.0f, 1.0f, 1, 1, 1, 1, 1.0f, v0 };
                VkDk2Vertex br = { fw,   y1, 0.0f, 1.0f, 1, 1, 1, 1, 1.0f, v1 };
                VkDk2Vertex bl = { 0.0f, y1, 0.0f, 1.0f, 1, 1, 1, 1, 0.0f, v1 };
                *dst++ = tl; *dst++ = tr; *dst++ = br;
                *dst++ = tl; *dst++ = br; *dst++ = bl;
            }
            fr->vb_used += byte_sz;
            vkCmdDraw(fr->cmd, qverts, 1, first_vert, 0);
        }
    }
}

void vk_renderer_end_and_present(bool vsync, VkOverlayRenderFn overlay_cb, void *overlay_user,
                                 const char *screenshot_ppm_path) {
    if (!g_vk_ready || !g_frame_active) return;

    VkFrameData *fr = &g_frames[g_frame_idx];

    /* If composite_hud wasn't called yet, run post-passes and transition to Pass 2 now */
    if (g_in_3d_pass) {
        vkCmdEndRenderPass(fr->cmd);
        g_in_3d_pass = false;
        prof_write_ts(fr, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_TS_PASS1_END);
        run_post_passes_and_begin_hud(fr->cmd);
    }

    if (overlay_cb) {
        overlay_cb(fr->cmd, overlay_user);
    }

    vkCmdEndRenderPass(fr->cmd);
    prof_write_ts(fr, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_TS_FRAME_END);
    if (g_vk_prof_enabled && fr->ts_pool != VK_NULL_HANDLE) {
        fr->ts_submitted = true;
    }

    /* Optional screenshot readback */
    VkBuffer shot_buf = VK_NULL_HANDLE;
    VkDeviceMemory shot_mem = VK_NULL_HANDLE;
    VkDeviceSize shot_sz = (VkDeviceSize)g_swap_ext.width * (VkDeviceSize)g_swap_ext.height * 4u;
    bool do_shot = (screenshot_ppm_path && screenshot_ppm_path[0] && shot_sz > 0);
    if (do_shot) {
        if (create_buffer(shot_sz, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                          &shot_buf, &shot_mem)) {
            cmd_image_barrier(fr->cmd, g_swap_imgs[g_cur_img_idx],
                              VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 1);
            VkBufferImageCopy reg = {};
            reg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            reg.imageSubresource.layerCount = 1;
            reg.imageExtent.width = g_swap_ext.width;
            reg.imageExtent.height = g_swap_ext.height;
            reg.imageExtent.depth = 1;
            vkCmdCopyImageToBuffer(fr->cmd, g_swap_imgs[g_cur_img_idx],
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot_buf, 1, &reg);
            cmd_image_barrier(fr->cmd, g_swap_imgs[g_cur_img_idx],
                              VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                              VK_ACCESS_TRANSFER_READ_BIT, 0,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                              0, 1);
        } else {
            do_shot = false;
        }
    }

    vkEndCommandBuffer(fr->cmd);

    VkCommandBuffer submit_cmds[2];
    uint32_t submit_cnt = 0;
    if (fr->has_uploads) {
        vkEndCommandBuffer(fr->upload_cmd);
        submit_cmds[submit_cnt++] = fr->upload_cmd;
    }
    submit_cmds[submit_cnt++] = fr->cmd;

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &fr->img_avail;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = submit_cnt;
    si.pCommandBuffers = submit_cmds;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &fr->render_done;
    vkQueueSubmit(g_queue, 1, &si, fr->in_flight);

    if (do_shot) {
        vkWaitForFences(g_dev, 1, &fr->in_flight, VK_TRUE, UINT64_MAX);
        uint8_t *px = NULL;
        vkMapMemory(g_dev, shot_mem, 0, shot_sz, 0, (void **)&px);
        FILE *fp = fopen(screenshot_ppm_path, "wb");
        if (fp && px) {
            uint32_t w = g_swap_ext.width, h = g_swap_ext.height;
            fprintf(fp, "P6\n%u %u\n255\n", w, h);
            bool is_bgra = (g_swap_fmt == VK_FORMAT_B8G8R8A8_UNORM || g_swap_fmt == VK_FORMAT_B8G8R8A8_SRGB);
            uint8_t *row = (uint8_t *)malloc((size_t)w * 3u);
            if (row) {
                for (uint32_t y = 0; y < h; y++) {
                    const uint8_t *s = px + (size_t)y * w * 4u;
                    for (uint32_t x = 0; x < w; x++) {
                        if (is_bgra) {
                            row[x * 3 + 0] = s[x * 4 + 2];
                            row[x * 3 + 1] = s[x * 4 + 1];
                            row[x * 3 + 2] = s[x * 4 + 0];
                        } else {
                            row[x * 3 + 0] = s[x * 4 + 0];
                            row[x * 3 + 1] = s[x * 4 + 1];
                            row[x * 3 + 2] = s[x * 4 + 2];
                        }
                    }
                    fwrite(row, 1, (size_t)w * 3u, fp);
                }
                free(row);
            }
            fclose(fp);
            printf("[vk] Saved screenshot to %s (%ux%u)\n", screenshot_ppm_path, w, h);
        }
        vkUnmapMemory(g_dev, shot_mem);
        vkDestroyBuffer(g_dev, shot_buf, NULL);
        vkFreeMemory(g_dev, shot_mem, NULL);
    }

    VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &fr->render_done;
    pi.swapchainCount = 1;
    pi.pSwapchains = &g_swapchain;
    pi.pImageIndices = &g_cur_img_idx;
    VkResult pr = vkQueuePresentKHR(g_queue, &pi);

    g_frame_active = false;
    g_frame_idx = (g_frame_idx + 1u) % VK_MAX_FRAMES;

    if (pr == VK_ERROR_OUT_OF_DATE_KHR || pr == VK_SUBOPTIMAL_KHR || vsync != g_cur_vsync) {
        recreate_swapchain(vsync);
    }
}

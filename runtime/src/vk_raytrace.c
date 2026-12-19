#include "vk_raytrace.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Embedded SPIR-V compute shaders compiled by glslc --target-env=vulkan1.2 -mfmt=c */
static const uint32_t kRtTraceCompSpv[] =
#include "rt_trace_comp_spv.inc"
;
static const uint32_t kRtTemporalCompSpv[] =
#include "rt_temporal_comp_spv.inc"
;
static const uint32_t kRtDenoiseCompSpv[] =
#include "rt_denoise_comp_spv.inc"
;

#define VK_RT_MAX_TRIS   65536u
#define VK_RT_MAX_LIGHTS 256u

typedef struct {
    float nrm_flags[4]; /* xyz = unit geometric normal, w = uint flags (bit0=water, bit1=emissive) */
    float col0[4];      /* rgb = v0 lit * tex_avg, a = tex_avg.r */
    float col1[4];      /* rgb = v1 lit * tex_avg, a = tex_avg.g */
    float col2[4];      /* rgb = v2 lit * tex_avg, a = tex_avg.b */
} RtTriMeta;

typedef struct {
    float pos_radius[4]; /* xyz = camera-relative world pos, w = area radius */
    float col_power[4];  /* rgb = color, w = power */
} RtLight;

typedef struct {
    float    cam_r0[4];
    float    cam_r1[4];
    float    cam_r2[4];
    float    vp_rect[4];
    float    fb_and_rt[4];
    float    params0[4];
    uint32_t params1[4];
} RtTracePC;

typedef struct {
    float cur_pos[4];
    float cur_r0[4];
    float cur_r1[4];
    float cur_r2[4];
    float prev_pos[4];
    float prev_r0[4];
    float prev_r1[4];
    float prev_r2[4];
    float vp_rect[4];
    float fb_and_rt[4];
} RtCamUBO;

typedef struct {
    uint32_t dims[4];
} RtDenoisePC;

typedef struct {
    VkImage        image;
    VkDeviceMemory memory;
    VkImageView    view;
    uint32_t       w, h;
} RtImage;

typedef struct {
    /* Host-visible per-frame geometry, metadata, lights, and camera UBO */
    VkBuffer        pos_buf;
    VkDeviceMemory  pos_mem;
    float          *pos_mapped;
    VkDeviceAddress pos_addr;

    VkBuffer        meta_buf;
    VkDeviceMemory  meta_mem;
    RtTriMeta      *meta_mapped;

    VkBuffer        light_buf;
    VkDeviceMemory  light_mem;
    RtLight        *light_mapped;

    VkBuffer        cam_ubo_buf;
    VkDeviceMemory  cam_ubo_mem;
    RtCamUBO       *cam_ubo_mapped;

    VkBuffer        inst_buf;
    VkDeviceMemory  inst_mem;
    VkAccelerationStructureInstanceKHR *inst_mapped;
    VkDeviceAddress inst_addr;

    /* Pre-allocated per-frame BLAS, TLAS, and scratch */
    VkBuffer        blas_buf;
    VkDeviceMemory  blas_mem;
    VkAccelerationStructureKHR blas;
    VkDeviceAddress blas_addr;

    VkBuffer        tlas_buf;
    VkDeviceMemory  tlas_mem;
    VkAccelerationStructureKHR tlas;

    VkBuffer        scratch_buf;
    VkDeviceMemory  scratch_mem;
    VkDeviceAddress scratch_addr;

    VkDescriptorSet ds_trace;
    VkDescriptorSet ds_temporal[2]; /* [hist_ping_pong] */

    /* Per-frame ingestion state */
    VkDk2Camera     cam;
    uint32_t        fb_w, fb_h;
    float           vp_x0, vp_y0, vp_w, vp_h;
    uint32_t        tri_count;
    uint32_t        light_count;
} RtFrame;

static bool             g_rt_ready        = false;
static VkRtInitInfo     g_info            = {0};
static VkDeviceSize     g_scratch_align   = 256;
static uint32_t         g_last_tri_count  = 0;
static uint32_t         g_last_light_cnt  = 0;
static uint32_t         g_frame_counter   = 0;
static uint32_t         g_hist_idx        = 0;
static bool             g_has_prev_cam    = false;
static VkDk2Camera      g_prev_cam        = {0};
static bool             g_prev_full_pt    = false;

static VkImageView      g_scene_view      = VK_NULL_HANDLE;
static VkSampler        g_scene_sampler   = VK_NULL_HANDLE;

/* Extension function pointers */
static PFN_vkGetAccelerationStructureBuildSizesKHR pfn_GetASBuildSizes = NULL;
static PFN_vkCreateAccelerationStructureKHR        pfn_CreateAS        = NULL;
static PFN_vkDestroyAccelerationStructureKHR       pfn_DestroyAS       = NULL;
static PFN_vkCmdBuildAccelerationStructuresKHR     pfn_CmdBuildAS      = NULL;
static PFN_vkGetAccelerationStructureDeviceAddressKHR pfn_GetASAddr    = NULL;
static PFN_vkGetBufferDeviceAddress                pfn_GetBufAddr      = NULL;

static VkDescriptorPool      g_rt_desc_pool    = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_dsl_trace       = VK_NULL_HANDLE;
static VkPipelineLayout      g_pl_trace        = VK_NULL_HANDLE;
static VkPipeline            g_pipe_trace      = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_dsl_temporal    = VK_NULL_HANDLE;
static VkPipelineLayout      g_pl_temporal     = VK_NULL_HANDLE;
static VkPipeline            g_pipe_temporal   = VK_NULL_HANDLE;
static VkDescriptorSetLayout g_dsl_denoise     = VK_NULL_HANDLE;
static VkPipelineLayout      g_pl_denoise      = VK_NULL_HANDLE;
static VkPipeline            g_pipe_denoise    = VK_NULL_HANDLE;
static VkDescriptorSet       g_ds_denoise_hist[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
static VkDescriptorSet       g_ds_denoise_out  = VK_NULL_HANDLE;

static RtImage               g_rt_raw          = {0};
static RtImage               g_rt_gbuf         = {0};
static RtImage               g_rt_hist[2]      = {{0}, {0}};
static RtImage               g_rt_hist_gbuf[2] = {{0}, {0}};
static RtImage               g_rt_tmp          = {0};
static RtImage               g_rt_out          = {0};
static RtFrame               g_rt_frames[VK_RT_MAX_FRAMES];

static uint32_t rt_find_mem_type(uint32_t type_bits, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_info.phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) {
            return i;
        }
    }
    return 0;
}

static bool rt_create_buffer(VkDeviceSize size, VkBufferUsageFlags usage,
                             VkMemoryPropertyFlags props, bool need_bda,
                             VkBuffer *out_buf, VkDeviceMemory *out_mem,
                             VkDeviceAddress *out_addr) {
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(g_info.dev, &bi, NULL, out_buf) != VK_SUCCESS) return false;

    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(g_info.dev, *out_buf, &mr);

    VkMemoryAllocateFlagsInfo afi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO };
    afi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;

    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = rt_find_mem_type(mr.memoryTypeBits, props);
    if (need_bda) ai.pNext = &afi;

    if (vkAllocateMemory(g_info.dev, &ai, NULL, out_mem) != VK_SUCCESS) {
        vkDestroyBuffer(g_info.dev, *out_buf, NULL);
        *out_buf = VK_NULL_HANDLE;
        return false;
    }
    vkBindBufferMemory(g_info.dev, *out_buf, *out_mem, 0);

    if (out_addr && need_bda && pfn_GetBufAddr) {
        VkBufferDeviceAddressInfo bdai = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        bdai.buffer = *out_buf;
        *out_addr = pfn_GetBufAddr(g_info.dev, &bdai);
    }
    return true;
}

static void rt_cmd_barrier_img(VkCommandBuffer cmd, VkImage img,
                               VkImageLayout old_l, VkImageLayout new_l,
                               VkAccessFlags src_a, VkAccessFlags dst_a,
                               VkPipelineStageFlags src_s, VkPipelineStageFlags dst_s) {
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.oldLayout = old_l;
    b.newLayout = new_l;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.baseMipLevel = 0;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.baseArrayLayer = 0;
    b.subresourceRange.layerCount = 1;
    b.srcAccessMask = src_a;
    b.dstAccessMask = dst_a;
    vkCmdPipelineBarrier(cmd, src_s, dst_s, 0, 0, NULL, 0, NULL, 1, &b);
}

static bool rt_create_image(RtImage *img, uint32_t w, uint32_t h, VkImageUsageFlags usage,
                            VkImageLayout init_layout, bool clear_zero) {
    if (w < 1u) w = 1u;
    if (h < 1u) h = 1u;
    img->w = w;
    img->h = h;

    VkImageCreateInfo ici = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    ici.extent.width = w;
    ici.extent.height = h;
    ici.extent.depth = 1;
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(g_info.dev, &ici, NULL, &img->image) != VK_SUCCESS) return false;

    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g_info.dev, img->image, &mr);
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = rt_find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(g_info.dev, &ai, NULL, &img->memory) != VK_SUCCESS) {
        vkDestroyImage(g_info.dev, img->image, NULL);
        img->image = VK_NULL_HANDLE;
        return false;
    }
    vkBindImageMemory(g_info.dev, img->image, img->memory, 0);

    VkImageViewCreateInfo ivci = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    ivci.image = img->image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.levelCount = 1;
    ivci.subresourceRange.layerCount = 1;
    if (vkCreateImageView(g_info.dev, &ivci, NULL, &img->view) != VK_SUCCESS) return false;

    VkCommandBufferAllocateInfo cbai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbai.commandPool = g_info.cmd_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    vkAllocateCommandBuffers(g_info.dev, &cbai, &cmd);
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);

    rt_cmd_barrier_img(cmd, img->image,
                       VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       0, VK_ACCESS_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkClearColorValue ccv = { .float32 = { 0.0f, 0.0f, 0.0f, clear_zero ? 0.0f : 1.0f } };
    VkImageSubresourceRange srr = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    vkCmdClearColorImage(cmd, img->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &ccv, 1, &srr);
    rt_cmd_barrier_img(cmd, img->image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, init_layout,
                       VK_ACCESS_TRANSFER_WRITE_BIT,
                       (init_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                           ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT,
                       (init_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                           ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    vkEndCommandBuffer(cmd);
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkQueueSubmit(g_info.queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(g_info.queue);
    vkFreeCommandBuffers(g_info.dev, g_info.cmd_pool, 1, &cmd);
    return true;
}

static void rt_destroy_image(RtImage *img) {
    if (img->view)   vkDestroyImageView(g_info.dev, img->view, NULL);
    if (img->image)  vkDestroyImage(g_info.dev, img->image, NULL);
    if (img->memory) vkFreeMemory(g_info.dev, img->memory, NULL);
    memset(img, 0, sizeof(*img));
}

static void rt_update_descriptors(void) {
    for (int i = 0; i < VK_RT_MAX_FRAMES; i++) {
        RtFrame *rf = &g_rt_frames[i];
        VkWriteDescriptorSetAccelerationStructureKHR asw = {
            VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR
        };
        asw.accelerationStructureCount = 1;
        asw.pAccelerationStructures = &rf->tlas;

        VkDescriptorBufferInfo bi_meta  = { rf->meta_buf,  0, VK_WHOLE_SIZE };
        VkDescriptorBufferInfo bi_light = { rf->light_buf, 0, VK_WHOLE_SIZE };
        VkDescriptorImageInfo  ii_raw   = { VK_NULL_HANDLE, g_rt_raw.view,  VK_IMAGE_LAYOUT_GENERAL };
        VkDescriptorImageInfo  ii_gbuf  = { VK_NULL_HANDLE, g_rt_gbuf.view, VK_IMAGE_LAYOUT_GENERAL };
        VkDescriptorImageInfo  ii_scene = {
            g_scene_sampler,
            g_scene_view ? g_scene_view : g_rt_out.view,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
        };

        uint32_t wcnt = (g_scene_sampler != VK_NULL_HANDLE && g_scene_view != VK_NULL_HANDLE) ? 6u : 5u;
        VkWriteDescriptorSet w[6] = {};
        w[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[0].pNext = &asw;
        w[0].dstSet = rf->ds_trace;
        w[0].dstBinding = 0;
        w[0].descriptorCount = 1;
        w[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;

        w[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[1].dstSet = rf->ds_trace;
        w[1].dstBinding = 1;
        w[1].descriptorCount = 1;
        w[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[1].pBufferInfo = &bi_meta;

        w[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[2].dstSet = rf->ds_trace;
        w[2].dstBinding = 2;
        w[2].descriptorCount = 1;
        w[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[2].pBufferInfo = &bi_light;

        w[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[3].dstSet = rf->ds_trace;
        w[3].dstBinding = 3;
        w[3].descriptorCount = 1;
        w[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[3].pImageInfo = &ii_raw;

        w[4].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[4].dstSet = rf->ds_trace;
        w[4].dstBinding = 4;
        w[4].descriptorCount = 1;
        w[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[4].pImageInfo = &ii_gbuf;

        w[5].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[5].dstSet = rf->ds_trace;
        w[5].dstBinding = 5;
        w[5].descriptorCount = 1;
        w[5].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[5].pImageInfo = &ii_scene;

        vkUpdateDescriptorSets(g_info.dev, wcnt, w, 0, NULL);

        /* Temporal descriptor sets: ping-pong hist_cur = 0 or 1 */
        for (int h = 0; h < 2; h++) {
            int prev_h = 1 - h;
            VkDescriptorImageInfo ti[6] = {
                { VK_NULL_HANDLE, g_rt_raw.view,              VK_IMAGE_LAYOUT_GENERAL },
                { VK_NULL_HANDLE, g_rt_gbuf.view,             VK_IMAGE_LAYOUT_GENERAL },
                { VK_NULL_HANDLE, g_rt_hist[prev_h].view,     VK_IMAGE_LAYOUT_GENERAL },
                { VK_NULL_HANDLE, g_rt_hist_gbuf[prev_h].view,VK_IMAGE_LAYOUT_GENERAL },
                { VK_NULL_HANDLE, g_rt_hist[h].view,          VK_IMAGE_LAYOUT_GENERAL },
                { VK_NULL_HANDLE, g_rt_hist_gbuf[h].view,     VK_IMAGE_LAYOUT_GENERAL },
            };
            VkDescriptorBufferInfo bi_cam = { rf->cam_ubo_buf, 0, sizeof(RtCamUBO) };
            VkWriteDescriptorSet tw[7] = {};
            for (int k = 0; k < 6; k++) {
                tw[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                tw[k].dstSet = rf->ds_temporal[h];
                tw[k].dstBinding = (uint32_t)k;
                tw[k].descriptorCount = 1;
                tw[k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                tw[k].pImageInfo = &ti[k];
            }
            tw[6].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            tw[6].dstSet = rf->ds_temporal[h];
            tw[6].dstBinding = 6;
            tw[6].descriptorCount = 1;
            tw[6].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            tw[6].pBufferInfo = &bi_cam;
            vkUpdateDescriptorSets(g_info.dev, 7, tw, 0, NULL);
        }
    }

    /* Denoise pass 0: rt_hist[h] + rt_gbuf -> rt_tmp */
    for (int h = 0; h < 2; h++) {
        VkDescriptorImageInfo ii0 = { VK_NULL_HANDLE, g_rt_hist[h].view, VK_IMAGE_LAYOUT_GENERAL };
        VkDescriptorImageInfo ii1 = { VK_NULL_HANDLE, g_rt_gbuf.view,    VK_IMAGE_LAYOUT_GENERAL };
        VkDescriptorImageInfo ii2 = { VK_NULL_HANDLE, g_rt_tmp.view,     VK_IMAGE_LAYOUT_GENERAL };
        VkWriteDescriptorSet w[3] = {};
        for (int k = 0; k < 3; k++) {
            w[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[k].dstSet = g_ds_denoise_hist[h];
            w[k].dstBinding = (uint32_t)k;
            w[k].descriptorCount = 1;
            w[k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        }
        w[0].pImageInfo = &ii0;
        w[1].pImageInfo = &ii1;
        w[2].pImageInfo = &ii2;
        vkUpdateDescriptorSets(g_info.dev, 3, w, 0, NULL);
    }

    /* Denoise pass 1: rt_tmp + rt_gbuf -> rt_out */
    {
        VkDescriptorImageInfo ii0 = { VK_NULL_HANDLE, g_rt_tmp.view,  VK_IMAGE_LAYOUT_GENERAL };
        VkDescriptorImageInfo ii1 = { VK_NULL_HANDLE, g_rt_gbuf.view, VK_IMAGE_LAYOUT_GENERAL };
        VkDescriptorImageInfo ii2 = { VK_NULL_HANDLE, g_rt_out.view,  VK_IMAGE_LAYOUT_GENERAL };
        VkWriteDescriptorSet w[3] = {};
        for (int k = 0; k < 3; k++) {
            w[k].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[k].dstSet = g_ds_denoise_out;
            w[k].dstBinding = (uint32_t)k;
            w[k].descriptorCount = 1;
            w[k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        }
        w[0].pImageInfo = &ii0;
        w[1].pImageInfo = &ii1;
        w[2].pImageInfo = &ii2;
        vkUpdateDescriptorSets(g_info.dev, 3, w, 0, NULL);
    }
}

bool vk_rt_check_device_support(VkPhysicalDevice phys) {
    if (phys == VK_NULL_HANDLE) return false;

    VkPhysicalDeviceProperties props = {};
    vkGetPhysicalDeviceProperties(phys, &props);
    if (props.apiVersion < VK_API_VERSION_1_2) return false;

    uint32_t ext_cnt = 0;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &ext_cnt, NULL);
    if (ext_cnt == 0) return false;

    VkExtensionProperties *exts = (VkExtensionProperties *)malloc(sizeof(VkExtensionProperties) * ext_cnt);
    if (!exts) return false;
    vkEnumerateDeviceExtensionProperties(phys, NULL, &ext_cnt, exts);

    bool has_as = false, has_rq = false, has_dho = false;
    for (uint32_t i = 0; i < ext_cnt; i++) {
        if (strcmp(exts[i].extensionName, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) == 0) has_as = true;
        if (strcmp(exts[i].extensionName, VK_KHR_RAY_QUERY_EXTENSION_NAME) == 0) has_rq = true;
        if (strcmp(exts[i].extensionName, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME) == 0) has_dho = true;
    }
    free(exts);
    if (!has_as || !has_rq || !has_dho) return false;

    VkPhysicalDeviceRayQueryFeaturesKHR rq_f = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR };
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as_f = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR
    };
    VkPhysicalDeviceVulkan12Features v12_f = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    f2.pNext = &v12_f;
    v12_f.pNext = &as_f;
    as_f.pNext = &rq_f;
    vkGetPhysicalDeviceFeatures2(phys, &f2);

    return (v12_f.bufferDeviceAddress == VK_TRUE &&
            as_f.accelerationStructure == VK_TRUE &&
            rq_f.rayQuery == VK_TRUE);
}

bool vk_rt_init(const VkRtInitInfo *info, uint32_t swap_w, uint32_t swap_h) {
    if (!info || info->dev == VK_NULL_HANDLE) return false;
    g_info = *info;

    pfn_GetASBuildSizes = (PFN_vkGetAccelerationStructureBuildSizesKHR)
        vkGetDeviceProcAddr(g_info.dev, "vkGetAccelerationStructureBuildSizesKHR");
    pfn_CreateAS = (PFN_vkCreateAccelerationStructureKHR)
        vkGetDeviceProcAddr(g_info.dev, "vkCreateAccelerationStructureKHR");
    pfn_DestroyAS = (PFN_vkDestroyAccelerationStructureKHR)
        vkGetDeviceProcAddr(g_info.dev, "vkDestroyAccelerationStructureKHR");
    pfn_CmdBuildAS = (PFN_vkCmdBuildAccelerationStructuresKHR)
        vkGetDeviceProcAddr(g_info.dev, "vkCmdBuildAccelerationStructuresKHR");
    pfn_GetASAddr = (PFN_vkGetAccelerationStructureDeviceAddressKHR)
        vkGetDeviceProcAddr(g_info.dev, "vkGetAccelerationStructureDeviceAddressKHR");
    pfn_GetBufAddr = (PFN_vkGetBufferDeviceAddress)
        vkGetDeviceProcAddr(g_info.dev, "vkGetBufferDeviceAddress");

    if (!pfn_GetASBuildSizes || !pfn_CreateAS || !pfn_DestroyAS ||
        !pfn_CmdBuildAS || !pfn_GetASAddr || !pfn_GetBufAddr) {
        fprintf(stderr, "[vk-rt] Missing RT device function pointers\n");
        return false;
    }

    VkPhysicalDeviceAccelerationStructurePropertiesKHR as_props = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR
    };
    VkPhysicalDeviceProperties2 props2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2 };
    props2.pNext = &as_props;
    vkGetPhysicalDeviceProperties2(g_info.phys, &props2);
    g_scratch_align = as_props.minAccelerationStructureScratchOffsetAlignment;
    if (g_scratch_align < 256) g_scratch_align = 256;

    /* Descriptor pool */
    VkDescriptorPoolSize pool_sizes[5] = {
        { VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, VK_RT_MAX_FRAMES },
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,             VK_RT_MAX_FRAMES * 2u },
        { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,              VK_RT_MAX_FRAMES * 14u + 12u },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,     VK_RT_MAX_FRAMES },
        { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,             VK_RT_MAX_FRAMES * 2u },
    };
    VkDescriptorPoolCreateInfo dpci = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpci.maxSets = VK_RT_MAX_FRAMES * 3u + 4u;
    dpci.poolSizeCount = 5;
    dpci.pPoolSizes = pool_sizes;
    if (vkCreateDescriptorPool(g_info.dev, &dpci, NULL, &g_rt_desc_pool) != VK_SUCCESS) return false;

    /* Trace DSL: 0=TLAS, 1=TriMeta, 2=Lights, 3=rt_raw, 4=rt_gbuf, 5=u_scene */
    VkDescriptorSetLayoutBinding tb[6] = {};
    tb[0].binding = 0; tb[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    tb[1].binding = 1; tb[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    tb[2].binding = 2; tb[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    tb[3].binding = 3; tb[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    tb[4].binding = 4; tb[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    tb[5].binding = 5; tb[5].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    for (int k = 0; k < 6; k++) {
        tb[k].descriptorCount = 1;
        tb[k].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }

    VkDescriptorSetLayoutCreateInfo dsl_t = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dsl_t.bindingCount = 6;
    dsl_t.pBindings = tb;
    if (vkCreateDescriptorSetLayout(g_info.dev, &dsl_t, NULL, &g_dsl_trace) != VK_SUCCESS) return false;

    VkPushConstantRange pcr_t = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(RtTracePC) };
    VkPipelineLayoutCreateInfo pl_t = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pl_t.setLayoutCount = 1;
    pl_t.pSetLayouts = &g_dsl_trace;
    pl_t.pushConstantRangeCount = 1;
    pl_t.pPushConstantRanges = &pcr_t;
    if (vkCreatePipelineLayout(g_info.dev, &pl_t, NULL, &g_pl_trace) != VK_SUCCESS) return false;

    /* Temporal DSL: 0..5 = storage images, 6 = RtCamUBO */
    VkDescriptorSetLayoutBinding tmpb[7] = {};
    for (int k = 0; k < 6; k++) {
        tmpb[k].binding = (uint32_t)k;
        tmpb[k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        tmpb[k].descriptorCount = 1;
        tmpb[k].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    tmpb[6].binding = 6;
    tmpb[6].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    tmpb[6].descriptorCount = 1;
    tmpb[6].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;

    VkDescriptorSetLayoutCreateInfo dsl_tmp = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dsl_tmp.bindingCount = 7;
    dsl_tmp.pBindings = tmpb;
    if (vkCreateDescriptorSetLayout(g_info.dev, &dsl_tmp, NULL, &g_dsl_temporal) != VK_SUCCESS) return false;

    VkPipelineLayoutCreateInfo pl_tmp = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pl_tmp.setLayoutCount = 1;
    pl_tmp.pSetLayouts = &g_dsl_temporal;
    if (vkCreatePipelineLayout(g_info.dev, &pl_tmp, NULL, &g_pl_temporal) != VK_SUCCESS) return false;

    /* Denoise DSL: 0=in, 1=gbuf, 2=out */
    VkDescriptorSetLayoutBinding db[3] = {};
    for (int k = 0; k < 3; k++) {
        db[k].binding = (uint32_t)k;
        db[k].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        db[k].descriptorCount = 1;
        db[k].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dsl_d = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    dsl_d.bindingCount = 3;
    dsl_d.pBindings = db;
    if (vkCreateDescriptorSetLayout(g_info.dev, &dsl_d, NULL, &g_dsl_denoise) != VK_SUCCESS) return false;

    VkPushConstantRange pcr_d = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(RtDenoisePC) };
    VkPipelineLayoutCreateInfo pl_d = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pl_d.setLayoutCount = 1;
    pl_d.pSetLayouts = &g_dsl_denoise;
    pl_d.pushConstantRangeCount = 1;
    pl_d.pPushConstantRanges = &pcr_d;
    if (vkCreatePipelineLayout(g_info.dev, &pl_d, NULL, &g_pl_denoise) != VK_SUCCESS) return false;

    /* Compute pipelines */
    VkShaderModule sm_trace = VK_NULL_HANDLE, sm_temp = VK_NULL_HANDLE, sm_denoise = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smci.codeSize = sizeof(kRtTraceCompSpv);
    smci.pCode = kRtTraceCompSpv;
    if (vkCreateShaderModule(g_info.dev, &smci, NULL, &sm_trace) != VK_SUCCESS) return false;

    smci.codeSize = sizeof(kRtTemporalCompSpv);
    smci.pCode = kRtTemporalCompSpv;
    if (vkCreateShaderModule(g_info.dev, &smci, NULL, &sm_temp) != VK_SUCCESS) {
        vkDestroyShaderModule(g_info.dev, sm_trace, NULL);
        return false;
    }

    smci.codeSize = sizeof(kRtDenoiseCompSpv);
    smci.pCode = kRtDenoiseCompSpv;
    if (vkCreateShaderModule(g_info.dev, &smci, NULL, &sm_denoise) != VK_SUCCESS) {
        vkDestroyShaderModule(g_info.dev, sm_trace, NULL);
        vkDestroyShaderModule(g_info.dev, sm_temp, NULL);
        return false;
    }

    VkComputePipelineCreateInfo cpci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.pName = "main";

    cpci.stage.module = sm_trace;   cpci.layout = g_pl_trace;
    VkResult r1 = vkCreateComputePipelines(g_info.dev, VK_NULL_HANDLE, 1, &cpci, NULL, &g_pipe_trace);
    cpci.stage.module = sm_temp;    cpci.layout = g_pl_temporal;
    VkResult r2 = vkCreateComputePipelines(g_info.dev, VK_NULL_HANDLE, 1, &cpci, NULL, &g_pipe_temporal);
    cpci.stage.module = sm_denoise; cpci.layout = g_pl_denoise;
    VkResult r3 = vkCreateComputePipelines(g_info.dev, VK_NULL_HANDLE, 1, &cpci, NULL, &g_pipe_denoise);

    vkDestroyShaderModule(g_info.dev, sm_trace, NULL);
    vkDestroyShaderModule(g_info.dev, sm_temp, NULL);
    vkDestroyShaderModule(g_info.dev, sm_denoise, NULL);
    if (r1 != VK_SUCCESS || r2 != VK_SUCCESS || r3 != VK_SUCCESS) return false;

    /* Query worst-case BLAS & TLAS build sizes once */
    VkAccelerationStructureGeometryKHR blas_geom = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR
    };
    blas_geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    blas_geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    blas_geom.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    blas_geom.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    blas_geom.geometry.triangles.vertexStride = 3u * sizeof(float);
    blas_geom.geometry.triangles.maxVertex = VK_RT_MAX_TRIS * 3u;
    blas_geom.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;

    VkAccelerationStructureBuildGeometryInfoKHR blas_bgi = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR
    };
    blas_bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    blas_bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    blas_bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    blas_bgi.geometryCount = 1;
    blas_bgi.pGeometries = &blas_geom;

    uint32_t max_prims = VK_RT_MAX_TRIS;
    VkAccelerationStructureBuildSizesInfoKHR blas_sz = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR
    };
    pfn_GetASBuildSizes(g_info.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                        &blas_bgi, &max_prims, &blas_sz);

    VkAccelerationStructureGeometryKHR tlas_geom = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR
    };
    tlas_geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlas_geom.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;

    VkAccelerationStructureBuildGeometryInfoKHR tlas_bgi = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR
    };
    tlas_bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlas_bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    tlas_bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlas_bgi.geometryCount = 1;
    tlas_bgi.pGeometries = &tlas_geom;

    uint32_t one_inst = 1u;
    VkAccelerationStructureBuildSizesInfoKHR tlas_sz = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR
    };
    pfn_GetASBuildSizes(g_info.dev, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                        &tlas_bgi, &one_inst, &tlas_sz);

    VkDeviceSize scratch_sz = (blas_sz.buildScratchSize > tlas_sz.buildScratchSize)
                                ? blas_sz.buildScratchSize : tlas_sz.buildScratchSize;
    scratch_sz += g_scratch_align;

    /* Allocate per-frame RT buffers, BLAS, TLAS, and descriptor sets */
    for (int i = 0; i < VK_RT_MAX_FRAMES; i++) {
        RtFrame *rf = &g_rt_frames[i];
        memset(rf, 0, sizeof(*rf));

        VkDeviceSize pos_bytes   = (VkDeviceSize)VK_RT_MAX_TRIS * 3u * 3u * sizeof(float);
        VkDeviceSize meta_bytes  = (VkDeviceSize)VK_RT_MAX_TRIS * sizeof(RtTriMeta);
        VkDeviceSize light_bytes = (VkDeviceSize)VK_RT_MAX_LIGHTS * sizeof(RtLight);

        if (!rt_create_buffer(pos_bytes,
                              VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              true, &rf->pos_buf, &rf->pos_mem, &rf->pos_addr)) return false;
        vkMapMemory(g_info.dev, rf->pos_mem, 0, pos_bytes, 0, (void **)&rf->pos_mapped);

        if (!rt_create_buffer(meta_bytes,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              false, &rf->meta_buf, &rf->meta_mem, NULL)) return false;
        vkMapMemory(g_info.dev, rf->meta_mem, 0, meta_bytes, 0, (void **)&rf->meta_mapped);

        if (!rt_create_buffer(light_bytes,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              false, &rf->light_buf, &rf->light_mem, NULL)) return false;
        vkMapMemory(g_info.dev, rf->light_mem, 0, light_bytes, 0, (void **)&rf->light_mapped);

        if (!rt_create_buffer(sizeof(RtCamUBO),
                              VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              false, &rf->cam_ubo_buf, &rf->cam_ubo_mem, NULL)) return false;
        vkMapMemory(g_info.dev, rf->cam_ubo_mem, 0, sizeof(RtCamUBO), 0, (void **)&rf->cam_ubo_mapped);

        if (!rt_create_buffer(sizeof(VkAccelerationStructureInstanceKHR),
                              VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                              true, &rf->inst_buf, &rf->inst_mem, &rf->inst_addr)) return false;
        vkMapMemory(g_info.dev, rf->inst_mem, 0, sizeof(VkAccelerationStructureInstanceKHR),
                    0, (void **)&rf->inst_mapped);

        if (!rt_create_buffer(blas_sz.accelerationStructureSize,
                              VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                              true, &rf->blas_buf, &rf->blas_mem, NULL)) return false;

        VkAccelerationStructureCreateInfoKHR asci = {
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR
        };
        asci.buffer = rf->blas_buf;
        asci.size = blas_sz.accelerationStructureSize;
        asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        if (pfn_CreateAS(g_info.dev, &asci, NULL, &rf->blas) != VK_SUCCESS) return false;

        VkAccelerationStructureDeviceAddressInfoKHR asdai = {
            VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR
        };
        asdai.accelerationStructure = rf->blas;
        rf->blas_addr = pfn_GetASAddr(g_info.dev, &asdai);

        memset(rf->inst_mapped, 0, sizeof(*rf->inst_mapped));
        rf->inst_mapped->transform.matrix[0][0] = 1.0f;
        rf->inst_mapped->transform.matrix[1][1] = 1.0f;
        rf->inst_mapped->transform.matrix[2][2] = 1.0f;
        rf->inst_mapped->mask = 0xFFu;
        rf->inst_mapped->flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        rf->inst_mapped->accelerationStructureReference = rf->blas_addr;

        if (!rt_create_buffer(tlas_sz.accelerationStructureSize,
                              VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR |
                              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                              true, &rf->tlas_buf, &rf->tlas_mem, NULL)) return false;

        asci.buffer = rf->tlas_buf;
        asci.size = tlas_sz.accelerationStructureSize;
        asci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        if (pfn_CreateAS(g_info.dev, &asci, NULL, &rf->tlas) != VK_SUCCESS) return false;

        if (!rt_create_buffer(scratch_sz,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                              VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                              true, &rf->scratch_buf, &rf->scratch_mem, &rf->scratch_addr)) return false;

        rf->scratch_addr = (rf->scratch_addr + g_scratch_align - 1u) & ~(g_scratch_align - 1u);

        VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        dsai.descriptorPool = g_rt_desc_pool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &g_dsl_trace;
        if (vkAllocateDescriptorSets(g_info.dev, &dsai, &rf->ds_trace) != VK_SUCCESS) return false;

        dsai.pSetLayouts = &g_dsl_temporal;
        if (vkAllocateDescriptorSets(g_info.dev, &dsai, &rf->ds_temporal[0]) != VK_SUCCESS) return false;
        if (vkAllocateDescriptorSets(g_info.dev, &dsai, &rf->ds_temporal[1]) != VK_SUCCESS) return false;
    }

    VkDescriptorSetAllocateInfo dsai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    dsai.descriptorPool = g_rt_desc_pool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &g_dsl_denoise;
    if (vkAllocateDescriptorSets(g_info.dev, &dsai, &g_ds_denoise_hist[0]) != VK_SUCCESS) return false;
    if (vkAllocateDescriptorSets(g_info.dev, &dsai, &g_ds_denoise_hist[1]) != VK_SUCCESS) return false;
    if (vkAllocateDescriptorSets(g_info.dev, &dsai, &g_ds_denoise_out) != VK_SUCCESS) return false;

    uint32_t rw = (swap_w > 1u) ? (swap_w / 2u) : 1u;
    uint32_t rh = (swap_h > 1u) ? (swap_h / 2u) : 1u;
    if (!rt_create_image(&g_rt_raw,          rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, false) ||
        !rt_create_image(&g_rt_gbuf,         rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, true)  ||
        !rt_create_image(&g_rt_hist[0],      rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, false) ||
        !rt_create_image(&g_rt_hist[1],      rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, false) ||
        !rt_create_image(&g_rt_hist_gbuf[0], rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, true)  ||
        !rt_create_image(&g_rt_hist_gbuf[1], rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, true)  ||
        !rt_create_image(&g_rt_tmp,          rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, false) ||
        !rt_create_image(&g_rt_out,          rw, rh, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false)) {
        return false;
    }

    rt_update_descriptors();
    g_rt_ready = true;
    printf("[vk-rt] Phase 2 Path Tracing initialized (BLAS: %u tris, %u lights, SVGF half-res %ux%u)\n",
           VK_RT_MAX_TRIS, VK_RT_MAX_LIGHTS, rw, rh);
    return true;
}

void vk_rt_set_scene_view(VkImageView scene_view, VkSampler sampler) {
    g_scene_view = scene_view;
    g_scene_sampler = sampler;
    if (g_rt_ready) {
        rt_update_descriptors();
    }
}

void vk_rt_resize(uint32_t swap_w, uint32_t swap_h) {
    if (!g_rt_ready) return;
    uint32_t rw = (swap_w > 1u) ? (swap_w / 2u) : 1u;
    uint32_t rh = (swap_h > 1u) ? (swap_h / 2u) : 1u;
    if (g_rt_out.w == rw && g_rt_out.h == rh) return;

    rt_destroy_image(&g_rt_raw);
    rt_destroy_image(&g_rt_gbuf);
    rt_destroy_image(&g_rt_hist[0]);
    rt_destroy_image(&g_rt_hist[1]);
    rt_destroy_image(&g_rt_hist_gbuf[0]);
    rt_destroy_image(&g_rt_hist_gbuf[1]);
    rt_destroy_image(&g_rt_tmp);
    rt_destroy_image(&g_rt_out);

    rt_create_image(&g_rt_raw,          rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, false);
    rt_create_image(&g_rt_gbuf,         rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, true);
    rt_create_image(&g_rt_hist[0],      rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, false);
    rt_create_image(&g_rt_hist[1],      rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, false);
    rt_create_image(&g_rt_hist_gbuf[0], rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, true);
    rt_create_image(&g_rt_hist_gbuf[1], rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, true);
    rt_create_image(&g_rt_tmp,          rw, rh, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_LAYOUT_GENERAL, false);
    rt_create_image(&g_rt_out,          rw, rh, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, false);
    g_has_prev_cam = false;
    rt_update_descriptors();
}

void vk_rt_shutdown(void) {
    if (!g_rt_ready) return;
    vkDeviceWaitIdle(g_info.dev);

    rt_destroy_image(&g_rt_raw);
    rt_destroy_image(&g_rt_gbuf);
    rt_destroy_image(&g_rt_hist[0]);
    rt_destroy_image(&g_rt_hist[1]);
    rt_destroy_image(&g_rt_hist_gbuf[0]);
    rt_destroy_image(&g_rt_hist_gbuf[1]);
    rt_destroy_image(&g_rt_tmp);
    rt_destroy_image(&g_rt_out);

    for (int i = 0; i < VK_RT_MAX_FRAMES; i++) {
        RtFrame *rf = &g_rt_frames[i];
        if (rf->tlas)           pfn_DestroyAS(g_info.dev, rf->tlas, NULL);
        if (rf->blas)           pfn_DestroyAS(g_info.dev, rf->blas, NULL);
        if (rf->tlas_buf)       vkDestroyBuffer(g_info.dev, rf->tlas_buf, NULL);
        if (rf->tlas_mem)       vkFreeMemory(g_info.dev, rf->tlas_mem, NULL);
        if (rf->blas_buf)       vkDestroyBuffer(g_info.dev, rf->blas_buf, NULL);
        if (rf->blas_mem)       vkFreeMemory(g_info.dev, rf->blas_mem, NULL);
        if (rf->scratch_buf)    vkDestroyBuffer(g_info.dev, rf->scratch_buf, NULL);
        if (rf->scratch_mem)    vkFreeMemory(g_info.dev, rf->scratch_mem, NULL);
        if (rf->pos_mapped)     vkUnmapMemory(g_info.dev, rf->pos_mem);
        if (rf->pos_buf)        vkDestroyBuffer(g_info.dev, rf->pos_buf, NULL);
        if (rf->pos_mem)        vkFreeMemory(g_info.dev, rf->pos_mem, NULL);
        if (rf->meta_mapped)    vkUnmapMemory(g_info.dev, rf->meta_mem);
        if (rf->meta_buf)       vkDestroyBuffer(g_info.dev, rf->meta_buf, NULL);
        if (rf->meta_mem)       vkFreeMemory(g_info.dev, rf->meta_mem, NULL);
        if (rf->light_mapped)   vkUnmapMemory(g_info.dev, rf->light_mem);
        if (rf->light_buf)      vkDestroyBuffer(g_info.dev, rf->light_buf, NULL);
        if (rf->light_mem)      vkFreeMemory(g_info.dev, rf->light_mem, NULL);
        if (rf->cam_ubo_mapped) vkUnmapMemory(g_info.dev, rf->cam_ubo_mem);
        if (rf->cam_ubo_buf)    vkDestroyBuffer(g_info.dev, rf->cam_ubo_buf, NULL);
        if (rf->cam_ubo_mem)    vkFreeMemory(g_info.dev, rf->cam_ubo_mem, NULL);
        if (rf->inst_mapped)    vkUnmapMemory(g_info.dev, rf->inst_mem);
        if (rf->inst_buf)       vkDestroyBuffer(g_info.dev, rf->inst_buf, NULL);
        if (rf->inst_mem)       vkFreeMemory(g_info.dev, rf->inst_mem, NULL);
        memset(rf, 0, sizeof(*rf));
    }

    if (g_pipe_trace)    vkDestroyPipeline(g_info.dev, g_pipe_trace, NULL);
    if (g_pl_trace)      vkDestroyPipelineLayout(g_info.dev, g_pl_trace, NULL);
    if (g_dsl_trace)     vkDestroyDescriptorSetLayout(g_info.dev, g_dsl_trace, NULL);
    if (g_pipe_temporal) vkDestroyPipeline(g_info.dev, g_pipe_temporal, NULL);
    if (g_pl_temporal)   vkDestroyPipelineLayout(g_info.dev, g_pl_temporal, NULL);
    if (g_dsl_temporal)  vkDestroyDescriptorSetLayout(g_info.dev, g_dsl_temporal, NULL);
    if (g_pipe_denoise)  vkDestroyPipeline(g_info.dev, g_pipe_denoise, NULL);
    if (g_pl_denoise)    vkDestroyPipelineLayout(g_info.dev, g_pl_denoise, NULL);
    if (g_dsl_denoise)   vkDestroyDescriptorSetLayout(g_info.dev, g_dsl_denoise, NULL);
    if (g_rt_desc_pool)  vkDestroyDescriptorPool(g_info.dev, g_rt_desc_pool, NULL);

    g_pipe_trace = g_pipe_temporal = g_pipe_denoise = VK_NULL_HANDLE;
    g_pl_trace = g_pl_temporal = g_pl_denoise = VK_NULL_HANDLE;
    g_dsl_trace = g_dsl_temporal = g_dsl_denoise = VK_NULL_HANDLE;
    g_rt_desc_pool = VK_NULL_HANDLE;
    g_rt_ready = false;
    g_has_prev_cam = false;
}

bool vk_rt_is_ready(void) {
    return g_rt_ready;
}

void vk_rt_set_camera(uint32_t frame_idx, const VkDk2Camera *cam) {
    if (!g_rt_ready) return;
    RtFrame *rf = &g_rt_frames[frame_idx % VK_RT_MAX_FRAMES];
    if (cam) rf->cam = *cam;
    else     memset(&rf->cam, 0, sizeof(rf->cam));
}

void vk_rt_begin_frame(uint32_t frame_idx, const VkDk2Camera *cam,
                       uint32_t fb_w, uint32_t fb_h,
                       float vp_x0, float vp_y0, float vp_w, float vp_h) {
    if (!g_rt_ready) return;
    RtFrame *rf = &g_rt_frames[frame_idx % VK_RT_MAX_FRAMES];
    rf->tri_count = 0;
    rf->light_count = 0;
    rf->fb_w = fb_w ? fb_w : 1024u;
    rf->fb_h = fb_h ? fb_h : 768u;
    rf->vp_x0 = vp_x0;
    rf->vp_y0 = vp_y0;
    rf->vp_w  = vp_w;
    rf->vp_h  = vp_h;
    if (cam) rf->cam = *cam;
    else     memset(&rf->cam, 0, sizeof(rf->cam));
}

static void rt_add_clustered_light(RtFrame *rf, float px, float py, float pz,
                                   float r, float g, float b, float radius, float power) {
    float luma = r * 0.299f + g * 0.587f + b * 0.114f;
    if (luma < 0.12f) return;

    /* Merge with an existing nearby light to avoid duplicate lights on multi-quad flames */
    const float merge_dist2 = 0.55f * 0.55f;
    for (uint32_t i = 0; i < rf->light_count; i++) {
        RtLight *L = &rf->light_mapped[i];
        float dx = L->pos_radius[0] - px;
        float dy = L->pos_radius[1] - py;
        float dz = L->pos_radius[2] - pz;
        if (dx * dx + dy * dy + dz * dz < merge_dist2) {
            L->col_power[0] = (L->col_power[0] + r) * 0.5f;
            L->col_power[1] = (L->col_power[1] + g) * 0.5f;
            L->col_power[2] = (L->col_power[2] + b) * 0.5f;
            if (power > L->col_power[3]) L->col_power[3] = power;
            return;
        }
    }

    if (rf->light_count >= VK_RT_MAX_LIGHTS) return;
    RtLight *L = &rf->light_mapped[rf->light_count++];
    L->pos_radius[0] = px;
    L->pos_radius[1] = py;
    L->pos_radius[2] = pz;
    L->pos_radius[3] = radius;
    L->col_power[0]  = r;
    L->col_power[1]  = g;
    L->col_power[2]  = b;
    L->col_power[3]  = power;
}

void vk_rt_push_emitter(uint32_t frame_idx, const VkDk2Vertex *tris, uint32_t vert_count,
                        const float tex_avg_rgb[3]) {
    if (!g_rt_ready || !tris || vert_count < 3u) return;
    RtFrame *rf = &g_rt_frames[frame_idx % VK_RT_MAX_FRAMES];
    if (!rf->cam.valid || rf->light_count >= VK_RT_MAX_LIGHTS) return;

    const float *m = rf->cam.rot;
    const float inv_ps = 1.0f / rf->cam.proj_scale;
    const float cx = rf->cam.cx;
    const float cy = rf->cam.cy;
    const float tr = tex_avg_rgb ? tex_avg_rgb[0] : 1.0f;
    const float tg = tex_avg_rgb ? tex_avg_rgb[1] : 1.0f;
    const float tb = tex_avg_rgb ? tex_avg_rgb[2] : 1.0f;

    float sx = 0.0f, sy = 0.0f, sz = 0.0f;
    float cr = 0.0f, cg = 0.0f, cb = 0.0f;
    uint32_t valid_v = 0;
    for (uint32_t i = 0; i < vert_count; i++) {
        float rhw = tris[i].rhw;
        if (rhw <= 1e-5f || rhw > 1e5f) continue;
        float vz = 1.0f / rhw;
        float vx = (tris[i].x - cx) * (vz * inv_ps);
        float vy = (tris[i].y - cy) * (vz * inv_ps);
        sx += m[0] * vx + m[1] * vy + m[2] * vz;
        sy += m[3] * vx + m[4] * vy + m[5] * vz;
        sz += m[6] * vx + m[7] * vy + m[8] * vz;
        cr += tris[i].r * tr;
        cg += tris[i].g * tg;
        cb += tris[i].b * tb;
        valid_v++;
    }
    if (valid_v == 0u) return;
    float inv_v = 1.0f / (float)valid_v;
    rt_add_clustered_light(rf, sx * inv_v, sy * inv_v, sz * inv_v,
                           cr * inv_v, cg * inv_v, cb * inv_v,
                           0.22f, 2.2f);
}

void vk_rt_push_triangles(uint32_t frame_idx, const VkDk2Vertex *tris, uint32_t vert_count,
                          const float tex_avg_rgb[3], bool is_water, bool is_emissive) {
    if (!g_rt_ready || !tris || vert_count < 3u) return;
    RtFrame *rf = &g_rt_frames[frame_idx % VK_RT_MAX_FRAMES];
    if (!rf->cam.valid) return;

    const float *m = rf->cam.rot;
    const float inv_ps = 1.0f / rf->cam.proj_scale;
    const float cx = rf->cam.cx;
    const float cy = rf->cam.cy;
    const float tr = tex_avg_rgb ? tex_avg_rgb[0] : 1.0f;
    const float tg = tex_avg_rgb ? tex_avg_rgb[1] : 1.0f;
    const float tb = tex_avg_rgb ? tex_avg_rgb[2] : 1.0f;
    const uint32_t flags = (is_water ? 1u : 0u) | (is_emissive ? 2u : 0u);
    float flags_f;
    memcpy(&flags_f, &flags, sizeof(flags_f));

    uint32_t num_tris = vert_count / 3u;
    for (uint32_t t = 0; t < num_tris && rf->tri_count < VK_RT_MAX_TRIS; t++) {
        const VkDk2Vertex *v0 = &tris[t * 3u + 0u];
        const VkDk2Vertex *v1 = &tris[t * 3u + 1u];
        const VkDk2Vertex *v2 = &tris[t * 3u + 2u];

        if (v0->rhw <= 1e-5f || v1->rhw <= 1e-5f || v2->rhw <= 1e-5f) continue;
        if (v0->rhw > 1e5f   || v1->rhw > 1e5f   || v2->rhw > 1e5f)   continue;
        /* Skip 2D screen-space UI/tooltip quads (flat z near 0 or constant rhw == 1.0) */
        if (v0->z <= 0.001f && v1->z <= 0.001f && v2->z <= 0.001f) continue;
        if (fabsf(v0->rhw - 1.0f) < 1e-4f &&
            fabsf(v1->rhw - 1.0f) < 1e-4f &&
            fabsf(v2->rhw - 1.0f) < 1e-4f) continue;
        /* For translucent water batches, only accept genuine DK2 water triangles (v.a ~ 0.70) */
        if (is_water && !(v0->a > 0.62f && v0->a < 0.78f &&
                          v1->a > 0.62f && v1->a < 0.78f &&
                          v2->a > 0.62f && v2->a < 0.78f)) continue;

        float p[3][3];
        const VkDk2Vertex *vv[3] = { v0, v1, v2 };
        for (int k = 0; k < 3; k++) {
            float vz = 1.0f / vv[k]->rhw;
            float vx = (vv[k]->x - cx) * (vz * inv_ps);
            float vy = (vv[k]->y - cy) * (vz * inv_ps);
            p[k][0] = m[0] * vx + m[1] * vy + m[2] * vz;
            p[k][1] = m[3] * vx + m[4] * vy + m[5] * vz;
            p[k][2] = m[6] * vx + m[7] * vy + m[8] * vz;
        }

        float e1x = p[1][0] - p[0][0], e1y = p[1][1] - p[0][1], e1z = p[1][2] - p[0][2];
        float e2x = p[2][0] - p[0][0], e2y = p[2][1] - p[0][1], e2z = p[2][2] - p[0][2];
        float nx = e1y * e2z - e1z * e2y;
        float ny = e1z * e2x - e1x * e2z;
        float nz = e1x * e2y - e1y * e2x;
        float nlen2 = nx * nx + ny * ny + nz * nz;
        if (nlen2 < 1e-12f) continue;
        float inv_n = 1.0f / sqrtf(nlen2);
        nx *= inv_n; ny *= inv_n; nz *= inv_n;

        uint32_t idx = rf->tri_count++;
        float *pdst = rf->pos_mapped + (size_t)idx * 9u;
        memcpy(pdst, p, 9u * sizeof(float));

        RtTriMeta *md = &rf->meta_mapped[idx];
        md->nrm_flags[0] = nx;
        md->nrm_flags[1] = ny;
        md->nrm_flags[2] = nz;
        md->nrm_flags[3] = flags_f;

        /* Pack lit vertex color into rgb, and unlit texture albedo into a channels */
        md->col0[0] = v0->r * tr; md->col0[1] = v0->g * tg; md->col0[2] = v0->b * tb; md->col0[3] = tr;
        md->col1[0] = v1->r * tr; md->col1[1] = v1->g * tg; md->col1[2] = v1->b * tb; md->col1[3] = tg;
        md->col2[0] = v2->r * tr; md->col2[1] = v2->g * tg; md->col2[2] = v2->b * tb; md->col2[3] = tb;

        /* Also spawn clustered area lights slightly above emissive lava surfaces */
        if (is_emissive && (t & 3u) == 0u && rf->light_count < VK_RT_MAX_LIGHTS) {
            float cx_w = (p[0][0] + p[1][0] + p[2][0]) * (1.0f / 3.0f);
            float cy_w = (p[0][1] + p[1][1] + p[2][1]) * (1.0f / 3.0f);
            float cz_w = (p[0][2] + p[1][2] + p[2][2]) * (1.0f / 3.0f);
            /* Offset slightly toward camera/normal so the light doesn't self-intersect the lava plane */
            float sign = (nx * cx_w + ny * cy_w + nz * cz_w > 0.0f) ? -1.0f : 1.0f;
            rt_add_clustered_light(rf,
                                   cx_w + nx * sign * 0.25f,
                                   cy_w + ny * sign * 0.25f,
                                   cz_w + nz * sign * 0.25f,
                                   tr * 1.1f, tg * 0.85f, tb * 0.5f,
                                   0.35f, 1.85f);
        }
    }
}

bool vk_rt_build_and_trace(VkCommandBuffer cmd, uint32_t frame_idx, const VkRtTraceParams *params) {
    if (!g_rt_ready || !params) return false;
    RtFrame *rf = &g_rt_frames[frame_idx % VK_RT_MAX_FRAMES];
    g_last_tri_count = rf->tri_count;
    g_last_light_cnt = rf->light_count;
    if (!rf->cam.valid || rf->tri_count == 0u) {
        g_has_prev_cam = false;
        return false;
    }

    /* 1. Build per-frame BLAS */
    VkAccelerationStructureGeometryKHR blas_geom = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR
    };
    blas_geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    blas_geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    blas_geom.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
    blas_geom.geometry.triangles.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    blas_geom.geometry.triangles.vertexData.deviceAddress = rf->pos_addr;
    blas_geom.geometry.triangles.vertexStride = 3u * sizeof(float);
    blas_geom.geometry.triangles.maxVertex = rf->tri_count * 3u;
    blas_geom.geometry.triangles.indexType = VK_INDEX_TYPE_NONE_KHR;

    VkAccelerationStructureBuildGeometryInfoKHR blas_bgi = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR
    };
    blas_bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    blas_bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    blas_bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    blas_bgi.dstAccelerationStructure = rf->blas;
    blas_bgi.geometryCount = 1;
    blas_bgi.pGeometries = &blas_geom;
    blas_bgi.scratchData.deviceAddress = rf->scratch_addr;

    VkAccelerationStructureBuildRangeInfoKHR blas_range = {};
    blas_range.primitiveCount = rf->tri_count;
    const VkAccelerationStructureBuildRangeInfoKHR *p_blas_range = &blas_range;
    pfn_CmdBuildAS(cmd, 1, &blas_bgi, &p_blas_range);

    VkMemoryBarrier mb_blas = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb_blas.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR |
                            VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    mb_blas.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR |
                            VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         0, 1, &mb_blas, 0, NULL, 0, NULL);

    /* 2. Build per-frame TLAS */
    VkAccelerationStructureGeometryKHR tlas_geom = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR
    };
    tlas_geom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tlas_geom.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    tlas_geom.geometry.instances.data.deviceAddress = rf->inst_addr;

    VkAccelerationStructureBuildGeometryInfoKHR tlas_bgi = {
        VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR
    };
    tlas_bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tlas_bgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    tlas_bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tlas_bgi.dstAccelerationStructure = rf->tlas;
    tlas_bgi.geometryCount = 1;
    tlas_bgi.pGeometries = &tlas_geom;
    tlas_bgi.scratchData.deviceAddress = rf->scratch_addr;

    VkAccelerationStructureBuildRangeInfoKHR tlas_range = {};
    tlas_range.primitiveCount = 1u;
    const VkAccelerationStructureBuildRangeInfoKHR *p_tlas_range = &tlas_range;
    pfn_CmdBuildAS(cmd, 1, &tlas_bgi, &p_tlas_range);

    VkMemoryBarrier mb_tlas = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb_tlas.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    mb_tlas.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 1, &mb_tlas, 0, NULL, 0, NULL);

    /* Ensure previous in-flight frame's temporal/denoise passes finished reading
     * shared g_rt_raw and g_rt_gbuf before this frame's rt_trace overwrites them. */
    rt_cmd_barrier_img(cmd, g_rt_raw.image,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    rt_cmd_barrier_img(cmd, g_rt_gbuf.image,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    /* 3. Dispatch Multi-Bounce Path Tracer (rt_trace.comp) */
    uint32_t gx = (g_rt_raw.w + 7u) / 8u;
    uint32_t gy = (g_rt_raw.h + 7u) / 8u;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipe_trace);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pl_trace,
                            0, 1, &rf->ds_trace, 0, NULL);

    uint32_t spp_c = (uint32_t)(params->spp < 1 ? 1 : (params->spp > 8 ? 8 : params->spp));
    uint32_t bnc_c = (uint32_t)(params->max_bounces < 1 ? 1 : (params->max_bounces > 4 ? 4 : params->max_bounces));
    uint32_t t_cs  = (uint32_t)(params->time_sec * 100.0f) & 0xFFFFu;

    RtTracePC pc = {};
    pc.cam_r0[0] = rf->cam.rot[0]; pc.cam_r0[1] = rf->cam.rot[1]; pc.cam_r0[2] = rf->cam.rot[2];
    pc.cam_r0[3] = rf->cam.proj_scale;
    pc.cam_r1[0] = rf->cam.rot[3]; pc.cam_r1[1] = rf->cam.rot[4]; pc.cam_r1[2] = rf->cam.rot[5];
    pc.cam_r1[3] = rf->cam.cx;
    pc.cam_r2[0] = rf->cam.rot[6]; pc.cam_r2[1] = rf->cam.rot[7]; pc.cam_r2[2] = rf->cam.rot[8];
    pc.cam_r2[3] = rf->cam.cy;
    pc.vp_rect[0] = rf->vp_x0;
    pc.vp_rect[1] = rf->vp_y0;
    pc.vp_rect[2] = rf->vp_w;
    pc.vp_rect[3] = rf->vp_h;
    pc.fb_and_rt[0] = (float)rf->fb_w;
    pc.fb_and_rt[1] = (float)rf->fb_h;
    pc.fb_and_rt[2] = (float)g_rt_raw.w;
    pc.fb_and_rt[3] = (float)g_rt_raw.h;
    pc.params0[0] = params->ao_strength;
    pc.params0[1] = params->gi_strength;
    pc.params0[2] = params->refl_strength;
    pc.params0[3] = params->direct_strength;
    pc.params1[0] = spp_c | (bnc_c << 8) | ((params->full_pt ? 1u : 0u) << 16);
    pc.params1[1] = ++g_frame_counter;
    pc.params1[2] = rf->tri_count;
    pc.params1[3] = (rf->light_count & 0xFFFFu) | (t_cs << 16);
    vkCmdPushConstants(cmd, g_pl_trace, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
    vkCmdDispatch(cmd, gx, gy, 1);

    rt_cmd_barrier_img(cmd, g_rt_raw.image,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    rt_cmd_barrier_img(cmd, g_rt_gbuf.image,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    /* 4. Temporal SVGF Reprojection & Accumulation (rt_temporal.comp) */
    uint32_t cur_h = g_hist_idx & 1u;
    bool temporal_ok = params->temporal && g_has_prev_cam && (g_prev_full_pt == params->full_pt);

    /* Ensure previous frame finished reading g_rt_hist[cur_h] / g_rt_hist_gbuf[cur_h] before overwrite */
    rt_cmd_barrier_img(cmd, g_rt_hist[cur_h].image,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    rt_cmd_barrier_img(cmd, g_rt_hist_gbuf[cur_h].image,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    RtCamUBO *ubo = rf->cam_ubo_mapped;
    ubo->cur_pos[0] = rf->cam.pos[0]; ubo->cur_pos[1] = rf->cam.pos[1]; ubo->cur_pos[2] = rf->cam.pos[2];
    ubo->cur_pos[3] = rf->cam.proj_scale;
    ubo->cur_r0[0]  = rf->cam.rot[0]; ubo->cur_r0[1]  = rf->cam.rot[1]; ubo->cur_r0[2]  = rf->cam.rot[2];
    ubo->cur_r0[3]  = rf->cam.cx;
    ubo->cur_r1[0]  = rf->cam.rot[3]; ubo->cur_r1[1]  = rf->cam.rot[4]; ubo->cur_r1[2]  = rf->cam.rot[5];
    ubo->cur_r1[3]  = rf->cam.cy;
    ubo->cur_r2[0]  = rf->cam.rot[6]; ubo->cur_r2[1]  = rf->cam.rot[7]; ubo->cur_r2[2]  = rf->cam.rot[8];
    ubo->cur_r2[3]  = temporal_ok ? 1.0f : 0.0f;

    ubo->prev_pos[0] = g_prev_cam.pos[0]; ubo->prev_pos[1] = g_prev_cam.pos[1]; ubo->prev_pos[2] = g_prev_cam.pos[2];
    ubo->prev_pos[3] = g_prev_cam.proj_scale;
    ubo->prev_r0[0]  = g_prev_cam.rot[0]; ubo->prev_r0[1]  = g_prev_cam.rot[1]; ubo->prev_r0[2]  = g_prev_cam.rot[2];
    ubo->prev_r0[3]  = g_prev_cam.cx;
    ubo->prev_r1[0]  = g_prev_cam.rot[3]; ubo->prev_r1[1]  = g_prev_cam.rot[4]; ubo->prev_r1[2]  = g_prev_cam.rot[5];
    ubo->prev_r1[3]  = g_prev_cam.cy;
    ubo->prev_r2[0]  = g_prev_cam.rot[6]; ubo->prev_r2[1]  = g_prev_cam.rot[7]; ubo->prev_r2[2]  = g_prev_cam.rot[8];
    ubo->prev_r2[3]  = 0.16f; /* temporal EMA alpha (~6-10 effective accumulated frames) */

    ubo->vp_rect[0] = rf->vp_x0;
    ubo->vp_rect[1] = rf->vp_y0;
    ubo->vp_rect[2] = rf->vp_w;
    ubo->vp_rect[3] = rf->vp_h;
    ubo->fb_and_rt[0] = (float)rf->fb_w;
    ubo->fb_and_rt[1] = (float)rf->fb_h;
    ubo->fb_and_rt[2] = (float)g_rt_raw.w;
    ubo->fb_and_rt[3] = (float)g_rt_raw.h;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipe_temporal);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pl_temporal,
                            0, 1, &rf->ds_temporal[cur_h], 0, NULL);
    vkCmdDispatch(cmd, gx, gy, 1);

    rt_cmd_barrier_img(cmd, g_rt_hist[cur_h].image,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    rt_cmd_barrier_img(cmd, g_rt_hist_gbuf[cur_h].image,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    /* 5. Edge-aware bilateral denoise pass 0 (step = 1: rt_hist[cur] -> rt_tmp) */
    rt_cmd_barrier_img(cmd, g_rt_tmp.image,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
                       VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipe_denoise);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pl_denoise,
                            0, 1, &g_ds_denoise_hist[cur_h], 0, NULL);
    RtDenoisePC dpc = {};
    dpc.dims[0] = g_rt_raw.w;
    dpc.dims[1] = g_rt_raw.h;
    dpc.dims[2] = 1u;
    vkCmdPushConstants(cmd, g_pl_denoise, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(dpc), &dpc);
    vkCmdDispatch(cmd, gx, gy, 1);

    rt_cmd_barrier_img(cmd, g_rt_tmp.image,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
    rt_cmd_barrier_img(cmd, g_rt_out.image,
                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                       VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);

    /* 6. Edge-aware bilateral denoise pass 1 (step = 2: rt_tmp -> rt_out) */
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pl_denoise,
                            0, 1, &g_ds_denoise_out, 0, NULL);
    dpc.dims[2] = 2u;
    vkCmdPushConstants(cmd, g_pl_denoise, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(dpc), &dpc);
    vkCmdDispatch(cmd, gx, gy, 1);

    rt_cmd_barrier_img(cmd, g_rt_out.image,
                       VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);

    g_prev_cam     = rf->cam;
    g_prev_full_pt = params->full_pt;
    g_has_prev_cam = true;
    g_hist_idx    ^= 1u;
    return true;
}

VkImageView vk_rt_get_output_view(void) {
    return g_rt_ready ? g_rt_out.view : VK_NULL_HANDLE;
}

uint32_t vk_rt_get_last_tri_count(void) {
    return g_last_tri_count;
}

uint32_t vk_rt_get_last_light_count(void) {
    return g_last_light_cnt;
}

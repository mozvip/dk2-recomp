#include "recomp_overlay.h"
#include "recomp_controller.h"
#include "tex_replace.h"
#include "vk_renderer.h"

#include <SDL.h>
#include <SDL_opengl.h>

#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_opengl2.h"
#include "imgui_impl_vulkan.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

RecompConfig g_recomp_cfg = {
    /* hor_plus_fov          */ true,
    /* fps_limit_enabled     */ true,
    /* fps_limit             */ 60,
    /* cursor_scale          */ 0.0f,
    /* mmb_rotate            */ true,
    /* rot_sens              */ 1.5f,
    /* rmb_pan               */ true,
    /* pan_sens              */ 1.0f,
    /* wheel_zoom            */ true,
    /* disable_border_scroll */ true,
    /* key_pan_speed         */ 0.45f,
    /* controller_enabled    */ true,
    /* controller_swap_sticks*/ false,
    /* controller_invert_y   */ false,
    /* controller_rumble     */ true,
    /* controller_deadzone   */ 0.15f,
    /* controller_cursor_spd */ 1.0f,
    /* controller_pan_speed  */ 1.0f,
    /* controller_rot_speed  */ 1.0f,
    /* controller_zoom_speed */ 1.0f,
    /* mute_audio            */ false,
    /* master_volume         */ 1.0f,
    /* enhancements_enabled  */ true,
    /* replace_textures      */ true,
    /* dump_textures         */ false,
    /* vk_ssao_enabled       */ true,
    /* vk_ssao_strength      */ 0.75f,
    /* vk_ssao_radius        */ 24.0f,
    /* vk_bloom_enabled      */ true,
    /* vk_bloom_strength     */ 0.40f,
    /* vk_bloom_threshold    */ 0.50f,
    /* vk_pbr_enabled        */ true,
    /* vk_pbr_bump           */ 1.15f,
    /* vk_pbr_spec           */ 0.65f,
    /* vk_water_enabled      */ true,
    /* vk_water_strength     */ 1.0f,
    /* vk_rt_enabled         */ true,
    /* vk_rt_full_pt         */ false,
    /* vk_rt_temporal        */ true,
    /* vk_rt_ao_strength     */ 0.70f,
    /* vk_rt_gi_strength     */ 0.65f,
    /* vk_rt_refl_strength   */ 0.55f,
    /* vk_rt_direct_strength */ 0.85f,
    /* vk_rt_spp             */ 2,
    /* vk_rt_bounces         */ 2,
    /* show_fps_hud          */ false,
};

static bool         g_cfg_initialized  = false;
static bool         g_imgui_ready      = false;
static bool         g_imgui_is_vulkan  = false;
static bool         g_overlay_open     = false;
static SDL_Window  *g_overlay_window   = nullptr;
static char         g_gl_renderer[128] = "Unknown";
static char         g_gl_version[128]  = "Unknown";
static bool         g_gl_info_queried  = false;

/* Frame history ring buffer for FPS / frame-time telemetry */
static constexpr int kHistoryLen = 120;
static float g_frame_ms_hist[kHistoryLen] = {};
static float g_work_ms_hist[kHistoryLen]  = {};
static int   g_hist_pos   = 0;
static int   g_hist_count = 0;

static void apply_dk2_theme(void) {
    ImGuiStyle &s = ImGui::GetStyle();
    s.WindowRounding    = 6.0f;
    s.ChildRounding     = 4.0f;
    s.FrameRounding     = 4.0f;
    s.GrabRounding      = 3.0f;
    s.TabRounding       = 4.0f;
    s.WindowBorderSize  = 1.0f;
    s.FrameBorderSize   = 1.0f;
    s.WindowPadding     = ImVec2(12.0f, 10.0f);
    s.FramePadding      = ImVec2(8.0f, 4.0f);
    s.ItemSpacing       = ImVec2(8.0f, 6.0f);

    ImVec4 *c = s.Colors;
    c[ImGuiCol_Text]                 = ImVec4(0.94f, 0.91f, 0.85f, 1.00f);
    c[ImGuiCol_TextDisabled]         = ImVec4(0.55f, 0.52f, 0.48f, 1.00f);
    c[ImGuiCol_WindowBg]             = ImVec4(0.08f, 0.07f, 0.07f, 0.92f);
    c[ImGuiCol_ChildBg]              = ImVec4(0.11f, 0.09f, 0.09f, 0.80f);
    c[ImGuiCol_PopupBg]              = ImVec4(0.10f, 0.08f, 0.08f, 0.95f);
    c[ImGuiCol_Border]               = ImVec4(0.48f, 0.16f, 0.12f, 0.70f);
    c[ImGuiCol_BorderShadow]         = ImVec4(0.00f, 0.00f, 0.00f, 0.00f);
    c[ImGuiCol_FrameBg]              = ImVec4(0.18f, 0.14f, 0.13f, 0.90f);
    c[ImGuiCol_FrameBgHovered]       = ImVec4(0.28f, 0.18f, 0.15f, 0.95f);
    c[ImGuiCol_FrameBgActive]        = ImVec4(0.42f, 0.18f, 0.14f, 1.00f);
    c[ImGuiCol_TitleBg]              = ImVec4(0.20f, 0.07f, 0.06f, 0.96f);
    c[ImGuiCol_TitleBgActive]        = ImVec4(0.38f, 0.11f, 0.08f, 0.98f);
    c[ImGuiCol_TitleBgCollapsed]     = ImVec4(0.14f, 0.06f, 0.05f, 0.80f);
    c[ImGuiCol_MenuBarBg]            = ImVec4(0.15f, 0.08f, 0.07f, 1.00f);
    c[ImGuiCol_ScrollbarBg]          = ImVec4(0.08f, 0.07f, 0.07f, 0.60f);
    c[ImGuiCol_ScrollbarGrab]        = ImVec4(0.38f, 0.16f, 0.13f, 0.85f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.52f, 0.21f, 0.16f, 0.95f);
    c[ImGuiCol_ScrollbarGrabActive]  = ImVec4(0.68f, 0.26f, 0.18f, 1.00f);
    c[ImGuiCol_CheckMark]            = ImVec4(0.95f, 0.68f, 0.24f, 1.00f);
    c[ImGuiCol_SliderGrab]           = ImVec4(0.76f, 0.26f, 0.16f, 1.00f);
    c[ImGuiCol_SliderGrabActive]     = ImVec4(0.95f, 0.64f, 0.22f, 1.00f);
    c[ImGuiCol_Button]               = ImVec4(0.38f, 0.14f, 0.11f, 0.90f);
    c[ImGuiCol_ButtonHovered]        = ImVec4(0.54f, 0.19f, 0.14f, 1.00f);
    c[ImGuiCol_ButtonActive]         = ImVec4(0.70f, 0.24f, 0.16f, 1.00f);
    c[ImGuiCol_Header]               = ImVec4(0.34f, 0.13f, 0.10f, 0.80f);
    c[ImGuiCol_HeaderHovered]        = ImVec4(0.48f, 0.18f, 0.13f, 0.92f);
    c[ImGuiCol_HeaderActive]         = ImVec4(0.60f, 0.22f, 0.15f, 1.00f);
    c[ImGuiCol_Separator]            = ImVec4(0.42f, 0.16f, 0.12f, 0.65f);
    c[ImGuiCol_Tab]                  = ImVec4(0.24f, 0.10f, 0.08f, 0.90f);
    c[ImGuiCol_TabHovered]           = ImVec4(0.52f, 0.19f, 0.14f, 0.95f);
    c[ImGuiCol_TabSelected]          = ImVec4(0.44f, 0.16f, 0.11f, 1.00f);
    c[ImGuiCol_PlotLines]            = ImVec4(0.95f, 0.68f, 0.24f, 1.00f);
    c[ImGuiCol_PlotLinesHovered]     = ImVec4(1.00f, 0.35f, 0.20f, 1.00f);
    c[ImGuiCol_PlotHistogram]        = ImVec4(0.84f, 0.34f, 0.18f, 1.00f);
}

static void reset_defaults(void) {
    g_recomp_cfg.hor_plus_fov          = true;
    g_recomp_cfg.fps_limit_enabled     = true;
    g_recomp_cfg.fps_limit             = 60;
    g_recomp_cfg.cursor_scale          = 0.0f;
    g_recomp_cfg.mmb_rotate            = true;
    g_recomp_cfg.rot_sens              = 1.5f;
    g_recomp_cfg.rmb_pan               = true;
    g_recomp_cfg.pan_sens              = 1.0f;
    g_recomp_cfg.wheel_zoom            = true;
    g_recomp_cfg.disable_border_scroll = true;
    g_recomp_cfg.key_pan_speed         = 0.45f;
    g_recomp_cfg.controller_enabled      = true;
    g_recomp_cfg.controller_swap_sticks  = false;
    g_recomp_cfg.controller_invert_y     = false;
    g_recomp_cfg.controller_rumble       = true;
    g_recomp_cfg.controller_deadzone     = 0.15f;
    g_recomp_cfg.controller_cursor_speed = 1.0f;
    g_recomp_cfg.controller_pan_speed    = 1.0f;
    g_recomp_cfg.controller_rot_speed    = 1.0f;
    g_recomp_cfg.controller_zoom_speed   = 1.0f;
    g_recomp_cfg.mute_audio            = false;
    g_recomp_cfg.master_volume         = 1.0f;
    g_recomp_cfg.enhancements_enabled  = true;
    g_recomp_cfg.replace_textures      = true;
    g_recomp_cfg.dump_textures         = false;
    g_recomp_cfg.vk_ssao_enabled       = true;
    g_recomp_cfg.vk_ssao_strength      = 0.75f;
    g_recomp_cfg.vk_ssao_radius        = 24.0f;
    g_recomp_cfg.vk_bloom_enabled      = true;
    g_recomp_cfg.vk_bloom_strength     = 0.40f;
    g_recomp_cfg.vk_bloom_threshold    = 0.50f;
    g_recomp_cfg.vk_pbr_enabled        = true;
    g_recomp_cfg.vk_pbr_bump           = 1.15f;
    g_recomp_cfg.vk_pbr_spec           = 0.65f;
    g_recomp_cfg.vk_water_enabled      = true;
    g_recomp_cfg.vk_water_strength     = 1.0f;
    g_recomp_cfg.vk_rt_enabled         = true;
    g_recomp_cfg.vk_rt_full_pt         = false;
    g_recomp_cfg.vk_rt_temporal        = true;
    g_recomp_cfg.vk_rt_ao_strength     = 0.70f;
    g_recomp_cfg.vk_rt_gi_strength     = 0.65f;
    g_recomp_cfg.vk_rt_refl_strength   = 0.55f;
    g_recomp_cfg.vk_rt_direct_strength = 0.85f;
    g_recomp_cfg.vk_rt_spp             = 2;
    g_recomp_cfg.vk_rt_bounces         = 2;
}

extern "C" void recomp_config_init(void) {
    if (g_cfg_initialized) return;
    g_cfg_initialized = true;

    const char *v;
    if ((v = std::getenv("DK2_ROT_SENS")) && *v) {
        float f = std::strtof(v, nullptr);
        if (f >= 0.1f && f <= 10.0f) g_recomp_cfg.rot_sens = f;
    }
    if ((v = std::getenv("DK2_PAN_SENS")) && *v) {
        float f = std::strtof(v, nullptr);
        if (f >= 0.1f && f <= 10.0f) g_recomp_cfg.pan_sens = f;
    }
    if ((v = std::getenv("DK2_KEY_PAN_SPEED")) && *v) {
        float f = std::strtof(v, nullptr);
        if (f >= 0.05f && f <= 3.0f) g_recomp_cfg.key_pan_speed = f;
    }
    if ((v = std::getenv("DK2_CONTROLLER")) && *v) {
        g_recomp_cfg.controller_enabled = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_CONTROLLER_SWAP_STICKS")) && *v) {
        g_recomp_cfg.controller_swap_sticks = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_CONTROLLER_INVERT_Y")) && *v) {
        g_recomp_cfg.controller_invert_y = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_CONTROLLER_RUMBLE")) && *v) {
        g_recomp_cfg.controller_rumble = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_CONTROLLER_DEADZONE")) && *v) {
        float f = std::strtof(v, nullptr);
        if (f >= 0.05f && f <= 0.40f) g_recomp_cfg.controller_deadzone = f;
    }
    if ((v = std::getenv("DK2_CONTROLLER_CURSOR_SPEED")) && *v) {
        float f = std::strtof(v, nullptr);
        if (f >= 0.25f && f <= 3.0f) g_recomp_cfg.controller_cursor_speed = f;
    }
    if ((v = std::getenv("DK2_CONTROLLER_PAN_SPEED")) && *v) {
        float f = std::strtof(v, nullptr);
        if (f >= 0.25f && f <= 3.0f) g_recomp_cfg.controller_pan_speed = f;
    }
    if ((v = std::getenv("DK2_CONTROLLER_ROT_SPEED")) && *v) {
        float f = std::strtof(v, nullptr);
        if (f >= 0.25f && f <= 3.0f) g_recomp_cfg.controller_rot_speed = f;
    }
    if ((v = std::getenv("DK2_CONTROLLER_ZOOM_SPEED")) && *v) {
        float f = std::strtof(v, nullptr);
        if (f >= 0.25f && f <= 3.0f) g_recomp_cfg.controller_zoom_speed = f;
    }
    if ((v = std::getenv("DK2_ENHANCEMENTS")) && *v) {
        g_recomp_cfg.enhancements_enabled = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_DUMP_TEXTURES")) && *v) {
        g_recomp_cfg.dump_textures = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_REPLACE_TEXTURES")) && *v) {
        g_recomp_cfg.replace_textures = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_SSAO")) && *v) {
        g_recomp_cfg.vk_ssao_enabled = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_RT")) && *v) {
        g_recomp_cfg.vk_rt_enabled = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_PT")) && *v) {
        g_recomp_cfg.vk_rt_full_pt = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_RT_SPP")) && *v) {
        int s = std::atoi(v);
        if (s < 1) s = 1;
        if (s > 8) s = 8;
        g_recomp_cfg.vk_rt_spp = s;
    }
    if ((v = std::getenv("DK2_RT_BOUNCES")) && *v) {
        int b = std::atoi(v);
        if (b < 1) b = 1;
        if (b > 4) b = 4;
        g_recomp_cfg.vk_rt_bounces = b;
    }
    if ((v = std::getenv("DK2_RT_TEMPORAL")) && *v) {
        g_recomp_cfg.vk_rt_temporal = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_BLOOM")) && *v) {
        g_recomp_cfg.vk_bloom_enabled = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_PBR")) && *v) {
        g_recomp_cfg.vk_pbr_enabled = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_WATER")) && *v) {
        g_recomp_cfg.vk_water_enabled = (std::atoi(v) != 0);
    }
    if ((v = std::getenv("DK2_CURSOR_SCALE")) && *v) {
        float f = std::strtof(v, nullptr);
        if (f >= 0.5f && f <= 4.0f) g_recomp_cfg.cursor_scale = f;
    }
    if ((v = std::getenv("DK2_NO_AUDIO")) && *v && std::atoi(v) != 0) {
        g_recomp_cfg.mute_audio = true;
    }
    if ((v = std::getenv("DK2_FPS_HUD")) && *v && std::atoi(v) != 0) {
        g_recomp_cfg.show_fps_hud = true;
    }
    if ((v = std::getenv("DK2_FPS_LIMIT")) && *v) {
        int lim = std::atoi(v);
        if (lim <= 0) {
            g_recomp_cfg.fps_limit_enabled = false;
        } else {
            g_recomp_cfg.fps_limit_enabled = true;
            if (lim < 30) lim = 30;
            if (lim > 240) lim = 240;
            g_recomp_cfg.fps_limit = lim;
        }
    }
    if ((v = std::getenv("DK2_OPEN_OVERLAY")) && *v && std::atoi(v) != 0) {
        g_overlay_open = true;
    }
}

extern "C" void recomp_overlay_init(void *sdl_window, void *sdl_gl_context) {
    recomp_config_init();
    if (g_imgui_ready || !sdl_window || !sdl_gl_context) return;

    g_overlay_window = static_cast<SDL_Window *>(sdl_window);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr; /* Keep game directory clean */
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;

    apply_dk2_theme();

    ImGui_ImplSDL2_InitForOpenGL(g_overlay_window, sdl_gl_context);
    ImGui_ImplOpenGL2_Init();
    g_imgui_is_vulkan = false;
    g_imgui_ready = true;

    if (g_overlay_open) {
        SDL_ShowCursor(SDL_ENABLE);
    }
}

extern "C" void recomp_overlay_init_vulkan(void *sdl_window) {
    recomp_config_init();
    if (g_imgui_ready || !sdl_window) return;

    VkImGuiInitInfo vkinfo = {};
    vk_renderer_get_imgui_info(&vkinfo);
    if (!vkinfo.device || !vkinfo.render_pass) return;

    g_overlay_window = static_cast<SDL_Window *>(sdl_window);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;

    apply_dk2_theme();

    ImGui_ImplSDL2_InitForVulkan(g_overlay_window);
    ImGui_ImplVulkan_InitInfo init_info = {};
    init_info.Instance        = vkinfo.instance;
    init_info.PhysicalDevice  = vkinfo.physical_device;
    init_info.Device          = vkinfo.device;
    init_info.QueueFamily     = vkinfo.queue_family;
    init_info.Queue           = vkinfo.queue;
    init_info.DescriptorPool  = vkinfo.descriptor_pool;
    init_info.RenderPass      = vkinfo.render_pass;
    init_info.MinImageCount   = vkinfo.min_image_count;
    init_info.ImageCount      = vkinfo.image_count;
    init_info.MSAASamples     = VK_SAMPLE_COUNT_1_BIT;
    ImGui_ImplVulkan_Init(&init_info);

    if (vkinfo.gpu_name)    std::snprintf(g_gl_renderer, sizeof(g_gl_renderer), "%s", vkinfo.gpu_name);
    if (vkinfo.api_version) std::snprintf(g_gl_version,  sizeof(g_gl_version),  "%s", vkinfo.api_version);
    g_gl_info_queried = true;
    g_imgui_is_vulkan = true;
    g_imgui_ready     = true;

    if (g_overlay_open) {
        SDL_ShowCursor(SDL_ENABLE);
    }
}

extern "C" void recomp_overlay_shutdown(void) {
    if (!g_imgui_ready) return;
    if (g_imgui_is_vulkan) {
        VkImGuiInitInfo vkinfo = {};
        vk_renderer_get_imgui_info(&vkinfo);
        if (vkinfo.device) vkDeviceWaitIdle(vkinfo.device);
        ImGui_ImplVulkan_Shutdown();
    } else {
        ImGui_ImplOpenGL2_Shutdown();
    }
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();
    g_imgui_ready     = false;
    g_imgui_is_vulkan = false;
    g_overlay_window  = nullptr;
}

extern "C" void recomp_overlay_set_open(bool open) {
    if (g_overlay_open == open) return;
    g_overlay_open = open;
    recomp_controller_on_overlay_toggled(open);
    if (open) {
        SDL_SetRelativeMouseMode(SDL_FALSE);
        SDL_ShowCursor(SDL_ENABLE);
    } else {
        SDL_ShowCursor(SDL_DISABLE);
    }
}

extern "C" void recomp_overlay_toggle(void) {
    recomp_overlay_set_open(!g_overlay_open);
}

extern "C" bool recomp_overlay_is_open(void) {
    return g_overlay_open;
}

extern "C" bool recomp_overlay_process_event(const void *sdl_event) {
    if (!g_imgui_ready || !sdl_event) return false;
    const SDL_Event *ev = static_cast<const SDL_Event *>(sdl_event);

    ImGui_ImplSDL2_ProcessEvent(ev);

    if (!g_overlay_open) return false;

    /* While the F10 menu is open, swallow mouse and keyboard input so the game
     * underneath doesn't pan, click, or cast spells. Window/quit events still
     * pass through to the host loop. */
    switch (ev->type) {
    case SDL_MOUSEMOTION:
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP:
    case SDL_MOUSEWHEEL:
    case SDL_KEYDOWN:
    case SDL_KEYUP:
    case SDL_TEXTINPUT:
    case SDL_CONTROLLERAXISMOTION:
    case SDL_CONTROLLERBUTTONDOWN:
    case SDL_CONTROLLERBUTTONUP:
        return true;
    default:
        return false;
    }
}

extern "C" bool recomp_cfg_hor_plus_fov(void) {
    return g_recomp_cfg.hor_plus_fov;
}

static double g_cur_frame_dt_ms = 16.6667;

extern "C" bool recomp_cfg_disable_border_scroll(void) {
    return g_recomp_cfg.disable_border_scroll;
}

extern "C" void recomp_set_frame_dt_ms(double dt_ms) {
    if (dt_ms < 0.5) dt_ms = 0.5;
    if (dt_ms > 50.0) dt_ms = 50.0;
    g_cur_frame_dt_ms = dt_ms;
}

extern "C" int32_t recomp_scale_key_pan_vel(int32_t vel) {
    if (vel == 0) return 0;
    /* Normalize DK2's per-frame momentum scroll (action 0x03) to its original 30 FPS rate,
     * then apply the user-configurable key_pan_speed multiplier (still respects native Scroll Speed). */
    double scale = (g_cur_frame_dt_ms / 33.3333) * (double)g_recomp_cfg.key_pan_speed;
    int32_t out = (int32_t)std::llround((double)vel * scale);
    if (out == 0) out = (vel > 0) ? 1 : -1;
    return out;
}

extern "C" uint32_t recomp_scale_key_pan_dt(uint32_t dt_ms) {
    if (dt_ms == 0) return 0;
    double scaled = (double)dt_ms * (double)g_recomp_cfg.key_pan_speed;
    uint32_t out = (uint32_t)std::llround(scaled);
    return out;
}

struct PerfSummary {
    float cur_fps;
    float avg_fps;
    float avg_ms;
    float min_ms;
    float max_ms;
    float p99_ms;     /* 1% low frametime (99th percentile ms) */
    float p99_fps;    /* 1% low FPS */
    float avg_work_ms;
};

static PerfSummary compute_perf_summary(void) {
    PerfSummary p = {};
    if (g_hist_count <= 0) return p;

    float sorted[kHistoryLen];
    float sum_ms   = 0.0f;
    float sum_work = 0.0f;
    float min_ms   = 1e9f;
    float max_ms   = 0.0f;

    for (int i = 0; i < g_hist_count; ++i) {
        float fm = g_frame_ms_hist[i];
        float wm = g_work_ms_hist[i];
        sorted[i] = fm;
        sum_ms   += fm;
        sum_work += wm;
        if (fm < min_ms) min_ms = fm;
        if (fm > max_ms) max_ms = fm;
    }

    int last_idx = (g_hist_pos + kHistoryLen - 1) % kHistoryLen;
    float last_ms = g_frame_ms_hist[last_idx];

    std::sort(sorted, sorted + g_hist_count);
    int idx99 = (int)std::floor(0.99f * (float)(g_hist_count - 1));
    if (idx99 < 0) idx99 = 0;
    if (idx99 >= g_hist_count) idx99 = g_hist_count - 1;

    p.avg_ms      = sum_ms / (float)g_hist_count;
    p.avg_work_ms = sum_work / (float)g_hist_count;
    p.min_ms      = min_ms;
    p.max_ms      = max_ms;
    p.p99_ms      = sorted[idx99];
    p.cur_fps     = (last_ms > 0.001f) ? (1000.0f / last_ms) : 0.0f;
    p.avg_fps     = (p.avg_ms > 0.001f) ? (1000.0f / p.avg_ms) : 0.0f;
    p.p99_fps     = (p.p99_ms > 0.001f) ? (1000.0f / p.p99_ms) : 0.0f;
    return p;
}

static void draw_compact_fps_hud(const RecompFrameStats *stats, const PerfSummary &p) {
    ImGuiWindowFlags flags =
        ImGuiWindowFlags_NoDecoration |
        ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing |
        ImGuiWindowFlags_NoNav |
        ImGuiWindowFlags_NoInputs;

    ImGui::SetNextWindowPos(ImVec2(12.0f, 12.0f), ImGuiCond_Always);
    ImGui::SetNextWindowBgAlpha(0.72f);
    if (ImGui::Begin("##dk2_fps_hud", nullptr, flags)) {
        ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.25f, 1.0f),
                           "%.1f FPS", p.avg_fps);
        ImGui::SameLine();
        ImGui::Text("| %.2f ms (1%% low: %.1f) | %u draws, %u tris",
                    p.avg_ms, p.p99_fps, stats->draw_calls, stats->triangles);
    }
    ImGui::End();
}

static void draw_main_menu(const RecompFrameStats *stats, const PerfSummary &p, int win_w, int win_h) {
    float ui_scale = ImGui::GetIO().FontGlobalScale;
    ImVec2 init_size(580.0f * ui_scale, 660.0f * ui_scale);
    if (win_w > 0 && win_h > 0) {
        if (init_size.x > win_w - 40.0f) init_size.x = (float)(win_w - 40);
        if (init_size.y > win_h - 40.0f) init_size.y = (float)(win_h - 40);
        ImGui::SetNextWindowPos(ImVec2(win_w * 0.5f, win_h * 0.5f),
                                ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
    }
    ImGui::SetNextWindowSize(init_size, ImGuiCond_FirstUseEver);

    bool open = g_overlay_open;
    if (ImGui::Begin("DK2 Recomp Menu  [F10]", &open, ImGuiWindowFlags_NoCollapse)) {
        /* Quick top status strip */
        ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.25f, 1.0f), "%.1f FPS", p.avg_fps);
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::Text("%.2f ms (CPU %.2f ms)", p.avg_ms, p.avg_work_ms);
        ImGui::SameLine();
        ImGui::TextDisabled("|");
        ImGui::SameLine();
        ImGui::Text("%ux%u @ %ubpp", stats->fb_w, stats->fb_h, stats->fb_bpp);

        ImGui::Separator();

        if (ImGui::BeginTabBar("##dk2_tabs")) {
            /* ===================== TAB 1: ENHANCEMENTS ===================== */
            if (ImGui::BeginTabItem("Enhancements")) {
                if (ImGui::CollapsingHeader("Display & Widescreen", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::Checkbox("True Hor+ Widescreen FOV", &g_recomp_cfg.hor_plus_fov);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Preserves vertical FOV and expands horizontal FOV on 16:9 / 21:9.\nUncheck to compare with original 4:3 Vert- cropping.");
                    }

                    ImGui::Checkbox("Frame Rate Limiter", &g_recomp_cfg.fps_limit_enabled);
                    if (g_recomp_cfg.fps_limit_enabled) {
                        ImGui::SameLine();
                        ImGui::SetNextItemWidth(160.0f);
                        ImGui::SliderInt("Target FPS", &g_recomp_cfg.fps_limit, 30, 240);
                    }

                    bool auto_cursor = (g_recomp_cfg.cursor_scale <= 0.0f);
                    if (ImGui::Checkbox("Auto Cursor Size (capped 1.5x)", &auto_cursor)) {
                        g_recomp_cfg.cursor_scale = auto_cursor ? 0.0f : 1.5f;
                    }
                    if (!auto_cursor) {
                        ImGui::SetNextItemWidth(200.0f);
                        ImGui::SliderFloat("Cursor Scale", &g_recomp_cfg.cursor_scale, 0.5f, 4.0f, "%.2fx");
                    }
                    ImGui::TextDisabled("Note: Cursor sprite resize applies on cursor/level reload.");

                    if (g_overlay_window) {
                        if (ImGui::Button("Toggle Fullscreen (F11)")) {
                            Uint32 fl = SDL_GetWindowFlags(g_overlay_window);
                            SDL_SetWindowFullscreen(g_overlay_window,
                                (fl & SDL_WINDOW_FULLSCREEN_DESKTOP) ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                        }
                    }
                }

                if (ImGui::CollapsingHeader("Camera & Controls", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::Checkbox("MMB Drag Camera Rotation (Yaw + Pitch)", &g_recomp_cfg.mmb_rotate);
                    if (g_recomp_cfg.mmb_rotate) {
                        ImGui::Indent(16.0f);
                        ImGui::SetNextItemWidth(200.0f);
                        ImGui::SliderFloat("Rotation Sensitivity", &g_recomp_cfg.rot_sens, 0.2f, 5.0f, "%.2f");
                        ImGui::Unindent(16.0f);
                    }

                    ImGui::Checkbox("RMB Drag Camera Panning", &g_recomp_cfg.rmb_pan);
                    if (g_recomp_cfg.rmb_pan) {
                        ImGui::Indent(16.0f);
                        ImGui::SetNextItemWidth(200.0f);
                        ImGui::SliderFloat("Pan Sensitivity", &g_recomp_cfg.pan_sens, 0.2f, 5.0f, "%.2f");
                        ImGui::Unindent(16.0f);
                    }

                    ImGui::Checkbox("Mouse Wheel Camera Zoom", &g_recomp_cfg.wheel_zoom);
                    ImGui::Checkbox("Disable Screen-Edge Border Scrolling", &g_recomp_cfg.disable_border_scroll);
                    ImGui::SetNextItemWidth(200.0f);
                    ImGui::SliderFloat("Key Pan Speed", &g_recomp_cfg.key_pan_speed, 0.10f, 2.00f, "%.2fx");
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Scales WASD/Arrow camera panning (frame-rate independent;\nstill respects the in-game Options -> Scroll Speed slider).");
                    }
                    ImGui::TextDisabled("Default keys: WASD pan, Q/E rotate, Y toggle ally window.");
                }

                if (ImGui::CollapsingHeader("Controller / Gamepad")) {
                    RecompControllerStatus cstat;
                    recomp_controller_get_status(&cstat);
                    if (cstat.connected) {
                        ImGui::TextColored(ImVec4(0.45f, 0.90f, 0.45f, 1.0f),
                                           "Connected (%s): %s", cstat.type_label, cstat.name);
                        ImGui::TextDisabled("Mode: %s  |  Devices: %d  |  Rumble: %s",
                                            cstat.possession_mode ? "First-Person Possession" : "RTS / Dungeon",
                                            cstat.connected_count,
                                            cstat.has_rumble ? "Supported" : "Unavailable");
                    } else {
                        ImGui::TextDisabled("Status: No controller detected (plug in any SDL2 gamepad anytime).");
                    }

                    ImGui::Checkbox("Enable Controller Support", &g_recomp_cfg.controller_enabled);
                    ImGui::BeginDisabled(!g_recomp_cfg.controller_enabled);
                    ImGui::Checkbox("Swap Sticks in RTS Mode (LS=Pan / RS=Cursor)", &g_recomp_cfg.controller_swap_sticks);
                    ImGui::Checkbox("Invert Y-Axis (Camera Pitch & Possession Look)", &g_recomp_cfg.controller_invert_y);
                    ImGui::Checkbox("Haptic Rumble Feedback", &g_recomp_cfg.controller_rumble);
                    ImGui::SetNextItemWidth(200.0f);
                    ImGui::SliderFloat("Stick Deadzone", &g_recomp_cfg.controller_deadzone, 0.05f, 0.40f, "%.2f");
                    ImGui::SetNextItemWidth(200.0f);
                    ImGui::SliderFloat("Cursor Speed", &g_recomp_cfg.controller_cursor_speed, 0.25f, 3.00f, "%.2fx");
                    ImGui::SetNextItemWidth(200.0f);
                    ImGui::SliderFloat("Camera Pan Speed", &g_recomp_cfg.controller_pan_speed, 0.25f, 3.00f, "%.2fx");
                    ImGui::SetNextItemWidth(200.0f);
                    ImGui::SliderFloat("Rotate / Look Speed", &g_recomp_cfg.controller_rot_speed, 0.25f, 3.00f, "%.2fx");
                    ImGui::SetNextItemWidth(200.0f);
                    ImGui::SliderFloat("Zoom Speed", &g_recomp_cfg.controller_zoom_speed, 0.25f, 3.00f, "%.2fx");
                    ImGui::EndDisabled();

                    if (ImGui::TreeNode("Controller Layout Reference")) {
                        if (ImGui::BeginTable("##pad_layout", 2, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg)) {
                            ImGui::TableSetupColumn("Input", ImGuiTableColumnFlags_WidthFixed, 170.0f);
                            ImGui::TableSetupColumn("Action (RTS / Possession)", ImGuiTableColumnFlags_WidthStretch);
                            auto pad_row = [](const char *in, const char *act) {
                                ImGui::TableNextRow();
                                ImGui::TableNextColumn(); ImGui::TextUnformatted(in);
                                ImGui::TableNextColumn(); ImGui::TextUnformatted(act);
                            };
                            pad_row("Left Stick",        g_recomp_cfg.controller_swap_sticks ? "Pan Camera (Cursor in Menus)  /  Move (Possession)" : "Move Keeper Hand Cursor  /  Move (Possession)");
                            pad_row("Right Stick",       g_recomp_cfg.controller_swap_sticks ? "Move Keeper Hand Cursor  /  Look (Possession)" : "Pan Camera  /  Look (Possession)");
                            pad_row("LT + Right Stick",  "Orbit Camera (Yaw + Pitch) & Precision Cursor");
                            pad_row("A / RT",            "Left Click (Dig / Pick Up / Select)  /  Primary Attack");
                            pad_row("B",                 "Right Click (Slap / Drop / Cancel)  /  Secondary Attack");
                            pad_row("LT (Possession)",   "Secondary Attack / Special");
                            pad_row("LB / RB",           "Zoom Out / Zoom In  /  Jump & Rally (Possession)");
                            pad_row("X / Y",             "Pause (P) / Latest Event (Space)");
                            pad_row("D-Pad Up / Down",   "Jump to Dungeon Heart (H) / Jump to Fight (F)");
                            pad_row("D-Pad Left / Right","Cycle HUD Panels (Rooms/Spells/Traps/Creatures/Info)");
                            pad_row("L3 / R3",           "Center Cursor  /  Hold + Stick to Orbit Camera");
                            pad_row("Back / Start",      "Full-Screen Map (M)  /  Menu & Esc");
                            pad_row("Back+Start / Guide","Toggle DK2 Recomp Menu (F10)");
                            ImGui::EndTable();
                        }
                        ImGui::TreePop();
                    }
                }

                if (ImGui::CollapsingHeader("Audio & Overlay", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::Checkbox("Mute Audio", &g_recomp_cfg.mute_audio);
                    ImGui::BeginDisabled(g_recomp_cfg.mute_audio);
                    ImGui::SetNextItemWidth(200.0f);
                    float vol_pct = g_recomp_cfg.master_volume * 100.0f;
                    if (ImGui::SliderFloat("Master Volume", &vol_pct, 0.0f, 100.0f, "%.0f%%")) {
                        g_recomp_cfg.master_volume = vol_pct / 100.0f;
                    }
                    ImGui::EndDisabled();

                    ImGui::Checkbox("Show Compact FPS HUD (when menu closed)", &g_recomp_cfg.show_fps_hud);
                }

                if (ImGui::CollapsingHeader("Texture Replacements")) {
                    TexReplaceStats tstats;
                    tex_replace_get_stats(&tstats);
                    ImGui::BeginDisabled(!g_recomp_cfg.enhancements_enabled);
                    ImGui::Checkbox("Enable Texture Replacements", &g_recomp_cfg.replace_textures);
                    ImGui::EndDisabled();
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Loads <16-hex-hash>*.png from %s/replace/ (supports HD resolutions).",
                                          tex_replace_get_dir());
                    }
                    ImGui::Checkbox("Dump Textures to PNG", &g_recomp_cfg.dump_textures);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Saves each unique 3D texture to %s/dump/<hash>_WxH.png.",
                                          tex_replace_get_dir());
                    }
                    if (ImGui::Button("Rescan Replacement Folder")) {
                        tex_replace_reload();
                    }
                    ImGui::TextDisabled("Folder: %s  |  Indexed: %u (Nrm: %u)  Cached: %u  Replaced: %u  Dumped: %u",
                                        tex_replace_get_dir(),
                                        tstats.indexed_files, tstats.indexed_normals,
                                        tstats.loaded_cache,
                                        tstats.replaced_uploads, tstats.dumped_textures);
                }

                if (ImGui::CollapsingHeader("Vulkan Post-Processing & PBR", ImGuiTreeNodeFlags_DefaultOpen)) {
                    ImGui::Checkbox("Enable All Graphical Enhancements (F9)", &g_recomp_cfg.enhancements_enabled);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Master switch to instantly toggle all graphical enhancements\n(PBR, Water, SSAO, Bloom, Ray/Path Tracing, HD textures) for A/B comparison.\nYour individual settings below are preserved.");
                    }
                    ImGui::Separator();
                    if (!vk_renderer_is_enabled()) {
                        ImGui::TextDisabled("Running on OpenGL. Use default Vulkan backend for SSAO, Bloom, PBR & Ray Tracing.");
                    } else {
                        ImGui::BeginDisabled(!g_recomp_cfg.enhancements_enabled);
                        ImGui::Checkbox("Normal & Roughness Mapping (PBR)", &g_recomp_cfg.vk_pbr_enabled);
                        if (g_recomp_cfg.vk_pbr_enabled) {
                            ImGui::Indent(16.0f);
                            ImGui::SetNextItemWidth(200.0f);
                            ImGui::SliderFloat("Bump Depth", &g_recomp_cfg.vk_pbr_bump, 0.0f, 2.5f, "%.2f");
                            ImGui::SetNextItemWidth(200.0f);
                            ImGui::SliderFloat("Specular Strength", &g_recomp_cfg.vk_pbr_spec, 0.0f, 2.0f, "%.2f");
                            ImGui::Unindent(16.0f);
                        }
                        ImGui::Checkbox("Enhanced Animated Water", &g_recomp_cfg.vk_water_enabled);
                        if (g_recomp_cfg.vk_water_enabled) {
                            ImGui::Indent(16.0f);
                            ImGui::SetNextItemWidth(200.0f);
                            ImGui::SliderFloat("Water Shimmer", &g_recomp_cfg.vk_water_strength, 0.0f, 2.0f, "%.2f");
                            ImGui::Unindent(16.0f);
                        }
                        ImGui::Checkbox("Ambient Occlusion (SSAO)", &g_recomp_cfg.vk_ssao_enabled);
                        if (g_recomp_cfg.vk_ssao_enabled) {
                            ImGui::Indent(16.0f);
                            ImGui::SetNextItemWidth(200.0f);
                            ImGui::SliderFloat("AO Strength", &g_recomp_cfg.vk_ssao_strength, 0.0f, 1.0f, "%.2f");
                            ImGui::SetNextItemWidth(200.0f);
                            ImGui::SliderFloat("AO Radius (px)", &g_recomp_cfg.vk_ssao_radius, 8.0f, 64.0f, "%.0f");
                            ImGui::Unindent(16.0f);
                        }
                        ImGui::Checkbox("HDR Bloom (Torches / Lava / Spells)", &g_recomp_cfg.vk_bloom_enabled);
                        if (g_recomp_cfg.vk_bloom_enabled) {
                            ImGui::Indent(16.0f);
                            ImGui::SetNextItemWidth(200.0f);
                            ImGui::SliderFloat("Bloom Strength", &g_recomp_cfg.vk_bloom_strength, 0.0f, 2.0f, "%.2f");
                            ImGui::SetNextItemWidth(200.0f);
                            ImGui::SliderFloat("Bloom Threshold", &g_recomp_cfg.vk_bloom_threshold, 0.15f, 0.95f, "%.2f");
                            ImGui::Unindent(16.0f);
                        }
                        ImGui::Separator();
                        if (vk_renderer_rt_is_supported()) {
                            ImGui::Checkbox("Hardware Ray Tracing (BVH + Ray Query)", &g_recomp_cfg.vk_rt_enabled);
                            if (ImGui::IsItemHovered()) {
                                ImGui::SetTooltip("Builds a per-frame Vulkan BLAS/TLAS from DK2's 3D geometry\nand traces RTAO, 1-bounce colored GI, and glossy/water reflections.");
                            }
                            if (g_recomp_cfg.vk_rt_enabled) {
                                ImGui::Indent(16.0f);
                                ImGui::Checkbox("Full Path Tracing Mode", &g_recomp_cfg.vk_rt_full_pt);
                                if (ImGui::IsItemHovered()) {
                                    ImGui::SetTooltip("Replaces DK2's baked vertex lighting with multi-bounce\npath-traced direct lights, soft shadows, GI, and reflections.");
                                }
                                ImGui::Checkbox("Temporal SVGF Denoiser", &g_recomp_cfg.vk_rt_temporal);
                                ImGui::SetNextItemWidth(200.0f);
                                ImGui::SliderFloat("RT AO Strength", &g_recomp_cfg.vk_rt_ao_strength, 0.0f, 1.0f, "%.2f");
                                ImGui::SetNextItemWidth(200.0f);
                                ImGui::SliderFloat("RT Direct Lights", &g_recomp_cfg.vk_rt_direct_strength, 0.0f, 2.0f, "%.2f");
                                ImGui::SetNextItemWidth(200.0f);
                                ImGui::SliderFloat("RT GI Bounce", &g_recomp_cfg.vk_rt_gi_strength, 0.0f, 2.0f, "%.2f");
                                ImGui::SetNextItemWidth(200.0f);
                                ImGui::SliderFloat("RT Reflections", &g_recomp_cfg.vk_rt_refl_strength, 0.0f, 1.5f, "%.2f");
                                ImGui::SetNextItemWidth(200.0f);
                                ImGui::SliderInt("RT Rays / Pixel", &g_recomp_cfg.vk_rt_spp, 1, 8);
                                ImGui::SetNextItemWidth(200.0f);
                                ImGui::SliderInt("PT Max Bounces", &g_recomp_cfg.vk_rt_bounces, 1, 4);
                                ImGui::TextDisabled("BVH Triangles: %u  |  Dynamic Lights: %u",
                                                    vk_renderer_rt_get_tri_count(),
                                                    vk_renderer_rt_get_light_count());
                                ImGui::Unindent(16.0f);
                            }
                        } else {
                            ImGui::TextDisabled("Hardware Ray Tracing: unavailable on this GPU/driver.");
                        }
                        ImGui::EndDisabled();
                    }
                }

                ImGui::Spacing();
                ImGui::Separator();
                if (ImGui::Button("Reset Defaults")) {
                    reset_defaults();
                }
                ImGui::SameLine();
                if (ImGui::Button("Close (F10)")) {
                    open = false;
                }

                ImGui::EndTabItem();
            }

            /* ===================== TAB 2: PERFORMANCE ===================== */
            if (ImGui::BeginTabItem("Performance & Stats")) {
                /* Build ordered plot arrays (oldest -> newest) */
                float ordered_frame[kHistoryLen];
                float ordered_work[kHistoryLen];
                int n = g_hist_count;
                int start = (g_hist_count == kHistoryLen) ? g_hist_pos : 0;
                for (int i = 0; i < n; ++i) {
                    int idx = (start + i) % kHistoryLen;
                    ordered_frame[i] = g_frame_ms_hist[idx];
                    ordered_work[i]  = g_work_ms_hist[idx];
                }

                ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.25f, 1.0f), "Frame Timing (last %d frames)", n);
                if (ImGui::BeginTable("##perf_timing", 4, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame)) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn(); ImGui::Text("FPS (avg)\n%.1f", p.avg_fps);
                    ImGui::TableNextColumn(); ImGui::Text("FPS (instant)\n%.1f", p.cur_fps);
                    ImGui::TableNextColumn(); ImGui::Text("1%% Low FPS\n%.1f", p.p99_fps);
                    ImGui::TableNextColumn(); ImGui::Text("Frame #\n%u", stats->frame_num);

                    ImGui::TableNextRow();
                    ImGui::TableNextColumn(); ImGui::Text("Avg Frame\n%.2f ms", p.avg_ms);
                    ImGui::TableNextColumn(); ImGui::Text("Min / Max\n%.2f / %.2f ms", p.min_ms, p.max_ms);
                    ImGui::TableNextColumn(); ImGui::Text("1%% High Time\n%.2f ms", p.p99_ms);
                    ImGui::TableNextColumn(); ImGui::Text("CPU Work\n%.2f ms", p.avg_work_ms);
                    ImGui::EndTable();
                }

                ImGui::Spacing();
                char overlay_txt[64];
                std::snprintf(overlay_txt, sizeof(overlay_txt), "Frame time: %.2f ms (%.1f FPS)", p.avg_ms, p.avg_fps);
                float plot_max = std::max(33.4f, p.max_ms * 1.1f);
                ImGui::PlotLines("##frametime_plot", ordered_frame, n, 0, overlay_txt, 0.0f, plot_max, ImVec2(-1.0f, 80.0f));

                std::snprintf(overlay_txt, sizeof(overlay_txt), "CPU work time: %.2f ms", p.avg_work_ms);
                ImGui::PlotLines("##worktime_plot", ordered_work, n, 0, overlay_txt, 0.0f, plot_max, ImVec2(-1.0f, 56.0f));

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.25f, 1.0f), "Frame Breakdown (ms)");
                if (ImGui::BeginTable("##perf_breakdown", 3, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchSame)) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn(); ImGui::Text("Game CPU\n%.2f ms", stats->game_cpu_ms);
                    ImGui::TableNextColumn(); ImGui::Text("D3D Draw\n%.2f ms", stats->d3d_draw_ms);
                    ImGui::TableNextColumn(); ImGui::Text("2D FB Convert\n%.2f ms", stats->fb_convert_ms);
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn(); ImGui::Text("2D FB Upload\n%.2f ms", stats->fb_upload_ms);
                    ImGui::TableNextColumn(); ImGui::Text("2D FB Clear\n%.2f ms", stats->fb_clear_ms);
                    ImGui::TableNextColumn(); ImGui::Text("GL Swap\n%.2f ms", stats->swap_ms);
                    ImGui::EndTable();
                }

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::TextColored(ImVec4(0.95f, 0.72f, 0.25f, 1.0f), "Renderer & Scene Counters");

                if (ImGui::BeginTable("##perf_render", 2, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg)) {
                    ImGui::TableSetupColumn("Metric", ImGuiTableColumnFlags_WidthFixed, 180.0f);
                    ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);

                    auto row_str = [](const char *k, const char *v) {
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn(); ImGui::TextUnformatted(k);
                        ImGui::TableNextColumn(); ImGui::TextUnformatted(v);
                    };
                    char buf[128];

                    if (g_imgui_is_vulkan) {
                        std::snprintf(buf, sizeof(buf), "%s", stats->d3d_active ? "D3D -> Vulkan (3D Active)" : "Vulkan 2D Framebuffer");
                    } else {
                        std::snprintf(buf, sizeof(buf), "%s", stats->d3d_active ? "D3D -> OpenGL 2.x (3D Active)" : "2D Framebuffer Blit");
                    }
                    row_str("Render Mode", buf);

                    std::snprintf(buf, sizeof(buf), "%ux%u (%u bpp)", stats->fb_w, stats->fb_h, stats->fb_bpp);
                    row_str("Framebuffer", buf);

                    std::snprintf(buf, sizeof(buf), "%dx%d", stats->win_w, stats->win_h);
                    row_str("Window Size", buf);

                    std::snprintf(buf, sizeof(buf), "%u", stats->draw_calls);
                    row_str("Draw Calls / frame", buf);

                    std::snprintf(buf, sizeof(buf), "%u", stats->triangles);
                    row_str("Triangles / frame", buf);

                    std::snprintf(buf, sizeof(buf), "%u", stats->vertices);
                    row_str("Vertices / frame", buf);

                    std::snprintf(buf, sizeof(buf), "%u uploads / %u binds", stats->tex_uploads, stats->tex_binds);
                    row_str("Textures / frame", buf);

                    row_str(g_imgui_is_vulkan ? "GPU Renderer" : "OpenGL Renderer", g_gl_renderer);
                    row_str(g_imgui_is_vulkan ? "Graphics API" : "OpenGL Version", g_gl_version);

                    ImGui::EndTable();
                }

                ImGui::EndTabItem();
            }

            ImGui::EndTabBar();
        }
    }
    ImGui::End();

    if (!open && g_overlay_open) {
        recomp_overlay_set_open(false);
    }
}

extern "C" void recomp_overlay_render(const RecompFrameStats *stats) {
    if (!stats) return;

    /* Always record frame telemetry so history is populated when F10 is pressed */
    float fm = (float)stats->frame_ms;
    float wm = (float)stats->work_ms;
    if (fm < 0.0f || fm > 1000.0f) fm = 0.0f;
    if (wm < 0.0f || wm > 1000.0f) wm = 0.0f;
    g_frame_ms_hist[g_hist_pos] = fm;
    g_work_ms_hist[g_hist_pos]  = wm;
    g_hist_pos = (g_hist_pos + 1) % kHistoryLen;
    if (g_hist_count < kHistoryLen) g_hist_count++;

    if (!g_imgui_ready) return;
    if (!g_overlay_open && !g_recomp_cfg.show_fps_hud) return;

    if (!g_gl_info_queried) {
        g_gl_info_queried = true;
        const char *ren = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
        const char *ver = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        if (ren) std::snprintf(g_gl_renderer, sizeof(g_gl_renderer), "%s", ren);
        if (ver) std::snprintf(g_gl_version, sizeof(g_gl_version), "%s", ver);
    }

    int win_w = stats->win_w;
    int win_h = stats->win_h;
    if (g_overlay_window && (win_w <= 0 || win_h <= 0)) {
        SDL_GetWindowSize(g_overlay_window, &win_w, &win_h);
    }

    /* Scale UI gently for high-res displays (e.g., 1440p / 4K) */
    ImGuiIO &io = ImGui::GetIO();
    if (win_h >= 1800)      io.FontGlobalScale = 1.5f;
    else if (win_h >= 1300) io.FontGlobalScale = 1.25f;
    else                    io.FontGlobalScale = 1.0f;

    /* Save fixed-function GL 2.x state completely so DK2's renderer is untouched */
    glPushAttrib(GL_ALL_ATTRIB_BITS);
    glPushClientAttrib(GL_CLIENT_ALL_ATTRIB_BITS);
    glMatrixMode(GL_TEXTURE);
    glPushMatrix();
    glLoadIdentity();
    glMatrixMode(GL_PROJECTION);
    glPushMatrix();
    glMatrixMode(GL_MODELVIEW);
    glPushMatrix();

    glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, win_w, win_h);

    ImGui_ImplOpenGL2_NewFrame();
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();

    PerfSummary perf = compute_perf_summary();
    if (g_overlay_open) {
        draw_main_menu(stats, perf, win_w, win_h);
    } else if (g_recomp_cfg.show_fps_hud) {
        draw_compact_fps_hud(stats, perf);
    }

    ImGui::Render();
    ImGui_ImplOpenGL2_RenderDrawData(ImGui::GetDrawData());

    /* Restore GL state */
    glMatrixMode(GL_MODELVIEW);
    glPopMatrix();
    glMatrixMode(GL_PROJECTION);
    glPopMatrix();
    glMatrixMode(GL_TEXTURE);
    glPopMatrix();
    glPopClientAttrib();
    glPopAttrib();
}

extern "C" void recomp_overlay_render_vulkan(void *vk_cmd_buffer, const RecompFrameStats *stats) {
    if (!stats) return;

    float fm = (float)stats->frame_ms;
    float wm = (float)stats->work_ms;
    if (fm < 0.0f || fm > 1000.0f) fm = 0.0f;
    if (wm < 0.0f || wm > 1000.0f) wm = 0.0f;
    g_frame_ms_hist[g_hist_pos] = fm;
    g_work_ms_hist[g_hist_pos]  = wm;
    g_hist_pos = (g_hist_pos + 1) % kHistoryLen;
    if (g_hist_count < kHistoryLen) g_hist_count++;

    if (!g_imgui_ready || !g_imgui_is_vulkan || !vk_cmd_buffer) return;
    if (!g_overlay_open && !g_recomp_cfg.show_fps_hud) return;

    int win_w = stats->win_w;
    int win_h = stats->win_h;
    if (g_overlay_window && (win_w <= 0 || win_h <= 0)) {
        SDL_GetWindowSize(g_overlay_window, &win_w, &win_h);
    }

    ImGuiIO &io = ImGui::GetIO();
    if (win_h >= 1800)      io.FontGlobalScale = 1.5f;
    else if (win_h >= 1300) io.FontGlobalScale = 1.25f;
    else                    io.FontGlobalScale = 1.0f;

    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplSDL2_NewFrame();
    ImGui::NewFrame();

    PerfSummary perf = compute_perf_summary();
    if (g_overlay_open) {
        draw_main_menu(stats, perf, win_w, win_h);
    } else if (g_recomp_cfg.show_fps_hud) {
        draw_compact_fps_hud(stats, perf);
    }

    ImGui::Render();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), static_cast<VkCommandBuffer>(vk_cmd_buffer));
}

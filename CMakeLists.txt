cmake_minimum_required(VERSION 3.20)
project(dk2_recomp C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

option(DK2_DISABLE_BORDER_SCROLL "Disable mouse scrolling at screen borders" ON)

find_package(PkgConfig REQUIRED)
find_package(OpenGL REQUIRED)
find_package(Vulkan REQUIRED)
pkg_check_modules(SDL2 REQUIRED sdl2)
pkg_check_modules(FFMPEG REQUIRED libavformat libavcodec libavutil libswscale libswresample)
pkg_check_modules(PNG REQUIRED libpng)
find_program(GLSLC_EXECUTABLE glslc REQUIRED)

file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated_shaders")
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/generated_shaders/dk2_vert_spv.inc"
    COMMAND ${GLSLC_EXECUTABLE} -mfmt=c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/dk2.vert" -o "${CMAKE_BINARY_DIR}/generated_shaders/dk2_vert_spv.inc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/dk2.vert"
    COMMENT "Compiling Vulkan vertex shader dk2.vert"
)
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/generated_shaders/dk2_frag_spv.inc"
    COMMAND ${GLSLC_EXECUTABLE} -mfmt=c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/dk2.frag" -o "${CMAKE_BINARY_DIR}/generated_shaders/dk2_frag_spv.inc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/dk2.frag"
    COMMENT "Compiling Vulkan fragment shader dk2.frag"
)
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/generated_shaders/post_fullscreen_vert_spv.inc"
    COMMAND ${GLSLC_EXECUTABLE} -mfmt=c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_fullscreen.vert" -o "${CMAKE_BINARY_DIR}/generated_shaders/post_fullscreen_vert_spv.inc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_fullscreen.vert"
    COMMENT "Compiling Vulkan post vertex shader"
)
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/generated_shaders/post_depth_down_frag_spv.inc"
    COMMAND ${GLSLC_EXECUTABLE} -mfmt=c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_depth_down.frag" -o "${CMAKE_BINARY_DIR}/generated_shaders/post_depth_down_frag_spv.inc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_depth_down.frag"
    COMMENT "Compiling Vulkan depth downsample shader (1x depth)"
)
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/generated_shaders/post_depth_down_ms_frag_spv.inc"
    COMMAND ${GLSLC_EXECUTABLE} -mfmt=c -DUSE_MSAA_DEPTH=1 "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_depth_down.frag" -o "${CMAKE_BINARY_DIR}/generated_shaders/post_depth_down_ms_frag_spv.inc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_depth_down.frag"
    COMMENT "Compiling Vulkan depth downsample shader (MSAA depth)"
)
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/generated_shaders/post_ssao_frag_spv.inc"
    COMMAND ${GLSLC_EXECUTABLE} -mfmt=c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_ssao.frag" -o "${CMAKE_BINARY_DIR}/generated_shaders/post_ssao_frag_spv.inc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_ssao.frag"
    COMMENT "Compiling Vulkan SSAO shader"
)
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/generated_shaders/post_ssao_blur_frag_spv.inc"
    COMMAND ${GLSLC_EXECUTABLE} -mfmt=c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_ssao_blur.frag" -o "${CMAKE_BINARY_DIR}/generated_shaders/post_ssao_blur_frag_spv.inc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_ssao_blur.frag"
    COMMENT "Compiling Vulkan SSAO blur shader"
)
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/generated_shaders/post_bloom_frag_spv.inc"
    COMMAND ${GLSLC_EXECUTABLE} -mfmt=c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_bloom.frag" -o "${CMAKE_BINARY_DIR}/generated_shaders/post_bloom_frag_spv.inc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_bloom.frag"
    COMMENT "Compiling Vulkan Bloom shader"
)
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/generated_shaders/post_composite_frag_spv.inc"
    COMMAND ${GLSLC_EXECUTABLE} -mfmt=c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_composite.frag" -o "${CMAKE_BINARY_DIR}/generated_shaders/post_composite_frag_spv.inc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/post_composite.frag"
    COMMENT "Compiling Vulkan Composite shader"
)
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/generated_shaders/rt_trace_comp_spv.inc"
    COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.2 -mfmt=c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/rt_trace.comp" -o "${CMAKE_BINARY_DIR}/generated_shaders/rt_trace_comp_spv.inc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/rt_trace.comp"
    COMMENT "Compiling Vulkan Ray-Query compute shader rt_trace.comp"
)
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/generated_shaders/rt_temporal_comp_spv.inc"
    COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.2 -mfmt=c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/rt_temporal.comp" -o "${CMAKE_BINARY_DIR}/generated_shaders/rt_temporal_comp_spv.inc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/rt_temporal.comp"
    COMMENT "Compiling Vulkan RT Temporal SVGF compute shader rt_temporal.comp"
)
add_custom_command(
    OUTPUT "${CMAKE_BINARY_DIR}/generated_shaders/rt_denoise_comp_spv.inc"
    COMMAND ${GLSLC_EXECUTABLE} --target-env=vulkan1.2 -mfmt=c "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/rt_denoise.comp" -o "${CMAKE_BINARY_DIR}/generated_shaders/rt_denoise_comp_spv.inc"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders/rt_denoise.comp"
    COMMENT "Compiling Vulkan RT Denoise compute shader rt_denoise.comp"
)

add_library(imgui STATIC
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_sdl2.cpp
    third_party/imgui/backends/imgui_impl_opengl2.cpp
    third_party/imgui/backends/imgui_impl_vulkan.cpp
)
target_include_directories(imgui PUBLIC
    third_party/imgui
    third_party/imgui/backends
    ${SDL2_INCLUDE_DIRS}
    ${OPENGL_INCLUDE_DIR}
    ${Vulkan_INCLUDE_DIRS}
)

set(DK2_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated" CACHE PATH "Directory containing lifted C sources")
file(GLOB GENERATED_SOURCES CONFIGURE_DEPENDS "${DK2_GENERATED_DIR}/*.c")
if(NOT GENERATED_SOURCES)
    message(FATAL_ERROR "No lifted C sources found in ${DK2_GENERATED_DIR}. Run tools/dk2-lifter first.")
endif()

add_executable(dk2_recomp
    runtime/src/main.c
    runtime/src/recomp_log.c
    runtime/src/recomp_cpu.c
    runtime/src/win32_kernel32.c
    runtime/src/win32_user32_gdi.c
    runtime/src/win32_directx.c
    runtime/src/win32_audio.c
    runtime/src/win32_net.c
    runtime/src/win32_movie.c
    runtime/src/tex_replace.c
    runtime/src/vk_renderer.c
    runtime/src/vk_raytrace.c
    runtime/src/recomp_controller.c
    runtime/src/recomp_overlay.cpp
    "${CMAKE_BINARY_DIR}/generated_shaders/dk2_vert_spv.inc"
    "${CMAKE_BINARY_DIR}/generated_shaders/dk2_frag_spv.inc"
    "${CMAKE_BINARY_DIR}/generated_shaders/post_fullscreen_vert_spv.inc"
    "${CMAKE_BINARY_DIR}/generated_shaders/post_depth_down_frag_spv.inc"
    "${CMAKE_BINARY_DIR}/generated_shaders/post_depth_down_ms_frag_spv.inc"
    "${CMAKE_BINARY_DIR}/generated_shaders/post_ssao_frag_spv.inc"
    "${CMAKE_BINARY_DIR}/generated_shaders/post_ssao_blur_frag_spv.inc"
    "${CMAKE_BINARY_DIR}/generated_shaders/post_bloom_frag_spv.inc"
    "${CMAKE_BINARY_DIR}/generated_shaders/post_composite_frag_spv.inc"
    "${CMAKE_BINARY_DIR}/generated_shaders/rt_trace_comp_spv.inc"
    "${CMAKE_BINARY_DIR}/generated_shaders/rt_temporal_comp_spv.inc"
    "${CMAKE_BINARY_DIR}/generated_shaders/rt_denoise_comp_spv.inc"
    ${GENERATED_SOURCES}
)

target_include_directories(dk2_recomp PRIVATE
    runtime/include
    "${DK2_GENERATED_DIR}"
    "${CMAKE_BINARY_DIR}/generated_shaders"
    ${SDL2_INCLUDE_DIRS}
    ${OPENGL_INCLUDE_DIR}
    ${Vulkan_INCLUDE_DIRS}
    ${FFMPEG_INCLUDE_DIRS}
    ${PNG_INCLUDE_DIRS}
)

target_link_libraries(dk2_recomp PRIVATE
    imgui
    ${SDL2_LIBRARIES}
    OpenGL::GL
    Vulkan::Vulkan
    ${FFMPEG_LIBRARIES}
    ${PNG_LIBRARIES}
    m
    pthread
)
if(UNIX AND NOT APPLE)
    target_link_libraries(dk2_recomp PRIVATE dl)
endif()
if(WIN32)
    target_compile_definitions(dk2_recomp PRIVATE SDL_MAIN_HANDLED)
    target_link_libraries(dk2_recomp PRIVATE ws2_32)
endif()

# Lifted code intentionally has unused labels / local temps / sign conversions.
target_compile_options(dk2_recomp PRIVATE
    -O3
    -march=native
    -Wall
    -Wextra
    -Wno-unused-label
    -Wno-unused-variable
    -Wno-unused-parameter
    -Wno-unused-but-set-variable
    -Wno-sign-compare
    -Wno-missing-field-initializers
    $<$<COMPILE_LANGUAGE:C>:-Wno-parentheses-equality>
)
if(CMAKE_C_COMPILER_ID STREQUAL CMAKE_CXX_COMPILER_ID)
    if(CMAKE_C_COMPILER_ID MATCHES "Clang")
        target_compile_options(dk2_recomp PRIVATE -flto=thin)
        if(APPLE)
            target_link_options(dk2_recomp PRIVATE -flto=thin)
        else()
            target_link_options(dk2_recomp PRIVATE -flto=thin -fuse-ld=lld)
        endif()
    else()
        target_compile_options(dk2_recomp PRIVATE -flto=auto)
        target_link_options(dk2_recomp PRIVATE -flto=auto)
    endif()
endif()

if(DK2_DISABLE_BORDER_SCROLL)
    target_compile_definitions(dk2_recomp PRIVATE DK2_DISABLE_BORDER_SCROLL=1)
endif()

# Standalone 3D model exporter CLI (KMF -> glTF 2.0 .glb)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tools/model-dumper/src/main.c")
    add_executable(model-dumper
        tools/model-dumper/src/main.c
        tools/model-dumper/src/bf_tex.c
    )
    target_include_directories(model-dumper PRIVATE
        tools/model-dumper/src
        ${PNG_INCLUDE_DIRS}
    )
    target_link_libraries(model-dumper PRIVATE
        ${PNG_LIBRARIES}
        m
    )
    target_compile_options(model-dumper PRIVATE -O2 -Wall -Wextra)
endif()

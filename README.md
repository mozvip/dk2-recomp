# dk2-recomp

Static x86-32-to-C11 recompiler and native Linux / Windows SDL2 + OpenGL / Vulkan runtime for **Dungeon Keeper 2** (`DKII.EXE`).

> **Note:** No copyrighted game assets or lifted game code are included in this repository. You must provide your own copy of Dungeon Keeper 2 (`DKII.EXE` and `Data/`).

---

## Visual Comparison (`F9` Live Toggle)

| Classic (`F9` Off) | Enhanced (PBR + Water + SSAO + Bloom + Path Tracing) |
|---|---|
| ![Classic Dungeon Keeper 2](docs/images/comparison_classic.jpg) | ![Enhanced Dungeon Keeper 2](docs/images/comparison_enhanced.jpg) |

---

## Features & Modern Enhancements

### Vulkan & OpenGL Backends
- **Native Vulkan Renderer** (default, or `--vulkan` / `DK2_RENDERER=vulkan`, with automatic OpenGL fallback if Vulkan is unavailable):
  - Full Vulkan 1.2 graphics & compute pipeline with GLSL 450/460 shaders compiled to SPIR-V via `glslc`.
  - **Two-pass + Post-Processing architecture**: Pass 1 renders the 3D dungeon to an offscreen `R16G16B16A16_SFLOAT` HDR target with hardware **4× MSAA** (`g_rp_3d`), companion **PBR Normal & Roughness Mapping**, **Procedural Animated Water**, **half-res SSAO**, and **quarter-res HDR Bloom**. Pass 2 composites the 3D scene, untouched 2D HUD/minimap/tooltips, movies, and Dear ImGui overlay at native 1× resolution (`g_rp_hud`).
  - **Hardware Ray Tracing & Multi-Bounce Path Tracing** (`VK_KHR_acceleration_structure` + `VK_KHR_ray_query`): Builds a per-frame world-space BLAS/TLAS from DK2's 3D geometry, extracts dynamic area lights from torches, fireballs, spells, and lava, and traces **RTAO**, **multi-bounce colored GI**, **soft shadows (NEE)**, and **glossy/water reflections** with **Temporal SVGF** + edge-aware À-Trous denoising (supports both Hybrid RT and **Full Path Tracing** mode via `DK2_PT=1` or `F10`, with automatic fallback on non-RT GPUs).
  - **Instant A/B Comparison (`F9`)**: Press `F9` at any time (or set `DK2_ENHANCEMENTS=0`) to toggle all graphical enhancements ON/OFF while preserving your individual settings.
  - **16× Anisotropic Filtering** on all texture samplers (automatically capped to GPU limits) + hardware GPU mipmap generation (`vkCmdBlitImage`).
  - Persistently mapped per-frame vertex buffers and cached graphics pipelines keyed by D3D blend/depth/topology state.
- **OpenGL Backend** (`--opengl` or `DK2_RENDERER=opengl`):
  - SDL2/OpenGL renderer with **4× MSAA** (with automatic 1× fallback), **16× Anisotropic Filtering** (`GL_TEXTURE_MAX_ANISOTROPY_EXT`), and full box-filtered mipmap pyramids.
- Both backends support `DK2_MSAA=1|2|4|8` and `DK2_ANISO=1..16`.

### Widescreen & Ultrawide Support
- **True Hor+ 3D FOV**: Expands horizontal field of view on 16:9 / 21:9 displays instead of original 4:3 Vert- cropping (live-toggleable in the `F10` menu).
- **Centered 4:3 HUD**: Keeps menus, panels, tooltips, and save/load overlays properly proportioned without stretching, with aspect-correct mouse & pickaxe tile picking.
- **Auto-scaled Cursor**: Scales the Keeper hand cursor cleanly on high-DPI / high-resolution displays (capped at 1.5× by default, or custom `0.5×–4.0×`).
- **Fullscreen Toggle**: Press `F11` at any time (or launch with `DK2_FULLSCREEN=1`).
- **3D Animated Main Menu** (`-FE3D`) enabled by default (`DK2_FE2D=1` to force the 2D static fallback).

### Modern Camera & Controls
- **MMB Drag Rotation**: Middle-mouse-button drag for smooth yaw + pitch camera rotation.
- **RMB Drag Panning**: Right-mouse-button drag panning.
- **Mouse Wheel Zoom**: Smooth camera zoom in/out.
- **Frame-Rate-Independent Keyboard Panning**: WASD / Arrow keys (and Q/E rotation) normalized across arbitrary frame rates while still respecting the in-game *Options → Scroll Speed* slider.
- **Border Scroll Toggle**: Screen-edge mouse scrolling disabled by default so windowed/multi-monitor play feels natural (re-enableable in `F10`).
- **Full Controller / Gamepad Support**: Plug-and-play SDL2 `SDL_GameController` support (Xbox, DualShock/DualSense, Switch Pro, Steam Deck) with hot-plugging, dual-stick RTS controls (virtual Keeper Hand cursor, 360° yaw-aligned analog camera pan, `LT`/R3 orbit rotation, smooth `LB`/`RB` zoom, `D-Pad` HUD panel cycling & Heart/Fight jumps), automatic First-Person **Possession Mode** FPS controls (Left Stick WASD movement, Right Stick 360° look, `RT`/`LT` attacks), subtle haptic rumble, cinematic skipping, and full `F10` ImGui gamepad navigation (`Guide` or `Back+Start`).

### In-Game Overlay & Telemetry (`F10`)
- Dear ImGui menu rendered natively in both OpenGL and Vulkan:
  - Live toggles for Hor+ FOV, FPS limiter (30–240 FPS), cursor scale, fullscreen, camera sensitivities, master volume/mute, and texture replacement/dumping.
  - Optional compact FPS / frame-time HUD when closed (`DK2_FPS_HUD=1`).
  - Performance & Stats tab with frame-time graphs and per-stage breakdown (game CPU, D3D draw, framebuffer upload, swap).

### HD Texture Replacement & ComfyUI Upscaler
- **Hash-Based Dump & Replace** (`runtime/src/tex_replace.c`):
  - Computes a fast 64-bit FNV-1a hash of each decoded RGBA8888 3D texture before GPU upload (works identically in both OpenGL and Vulkan).
  - **Dump**: Enable `DK2_DUMP_TEXTURES=1` or toggle *Dump Textures to PNG* in `F10` to save unique textures to `textures/dump/<16-hex-hash>_<W>x<H>.png`.
  - **Replace**: Drop edited or HD-upscaled PNGs (up to 4096×4096, arbitrary resolution with automatic mipmaps) into `textures/replace/` (subfolders supported; filenames must start with the 16-hex-digit hash followed by `.`, `_`, or `-`).
  - **Companion PBR Normal + Roughness Maps**: Drop optional `<16-hex-hash>_nrm.png` files (tangent-space normal in RGB, roughness in A) alongside replacement textures in `textures/replace/` to enable Vulkan PBR relief and specular lighting.
  - Live **Rescan Replacement Folder** button and counters in `F10`.
- **Reusable ComfyUI Batch Upscaler** (`tools/upscale_textures.py` + `tools/comfy_upscale_workflow.json`):
  - Connects to a local ComfyUI instance (`http://127.0.0.1:8188`) using `4x_NMKD-Superscale-SP_178000_G.pth` (or `RealESRGAN_x4plus.safetensors` / any installed upscale model).
  - Automatically skips blank textures, partially filled atlas pages, and dynamically packed/animated atlas pages (sharing identical 64×64 quadrants).
  - Preserves alpha channels cleanly via edge-RGB bleeding before neural upscaling + Lanczos alpha upscaling, and automatically generates companion `<hash>_nrm.png` Normal+Roughness maps (toggle with `--no-pbr`, `--pbr-only`, and `--normal-strength`).

### Native Audio & Cinematics
- **Native SDL2 Audio Mixer** (`runtime/src/win32_audio.c`): HLE for `QMIXER.dll` with seamless mid-chunk buffer refills, continuous-phase linear-interpolated resampling, and soft-clipping to prevent crackles and distortion.
- **Native Movie Playback** (`runtime/src/win32_movie.c`): Decodes and plays original EA TGQ/TQI cinematics (`BullfrogIntro.tgq`, `INTRO.TGQ`, campaign briefings) directly via FFmpeg + SDL2 (pass `-nomovies` or `DK2_NOMOVIES=1` to skip).

---

## Architecture

- **`tools/dk2-lifter/`** (Rust + `iced-x86`):
  - Parses `DKII.EXE` (PE32 sections `.text`, `cseg`, `.rdata`, `.data`, imports/IAT).
  - Discovers reachable functions from the entry point (`0x00638440`), recursive direct `call` targets, `.rdata` vtable/function pointers, and MSVC prologue patterns.
  - Lifts x86-32 instructions into chunked portable C11 files in `generated/`, with a binary-searched guest-VA → host-function dispatch table for indirect `call`/`jmp` and Win32 IAT trampolines.
- **`runtime/`** (C11 / C++17 + SDL2 + OpenGL + Vulkan + FFmpeg + libpng):
  - Flat 1 GB demand-paged 32-bit guest address space matching `0x00400000` PE image layout.
  - Win32 HLE layer covering `KERNEL32`, `USER32`, `GDI32`, `ADVAPI32`, `ole32`, `DDRAW`, `DINPUT`, `DSOUND`, `WINMM`, `QMIXER`, `IMM32`, `WSOCK32`, and `weanetr`.

---

## Building & Running

### Easy Setup via Releases / RecompLauncher (Recommended)

Pre-built self-contained release archives for **Linux (`x64`)**, **Windows (`x64`)**, and **macOS (`arm64`)** are published on the [GitHub Releases](https://github.com/mozvip/dk2-recomp/releases) page (bundling `dk2-launcher`, `dk2-lifter`, `runtime/`, `third_party/`, `CMakeLists.txt`, and `recomplauncher.json`):

- **RecompLauncher / Quiver**: Install directly using `recomplauncher.json` — it invokes `dk2-launcher --prepare=<game_dir>` and `--play=<game_dir>` automatically.
- **Standalone GUI Launcher**: Extract the release archive and run `dk2-launcher` (or `dk2-launcher.exe` on Windows) to auto-detect Steam/GOG installations, verify build tools, lift `DKII.EXE`, compile `dk2_recomp`, configure Vulkan / Path Tracing options, and play in one click.

### Dependencies

- **Linux**:
  - Rust toolchain (`cargo`) *(only needed when building `dk2-lifter` / `dk2-launcher` from source)*
  - `cmake` (≥ 3.20), `ninja`, `clang` (or `gcc`)
  - Development packages: `sdl2`, `opengl`, `vulkan` + `glslc`, `ffmpeg` (`libavformat`, `libavcodec`, `libavutil`, `libswscale`, `libswresample`), `libpng`
- **Windows (MSYS2 CLANG64)**:
  - Install [MSYS2](https://www.msys2.org/) (`dk2-launcher` auto-detects `C:\msys64\clang64\bin`) and install the CLANG64 packages:
    ```bash
    pacman -S mingw-w64-clang-x86_64-clang mingw-w64-clang-x86_64-lld \
      mingw-w64-clang-x86_64-cmake mingw-w64-clang-x86_64-ninja \
      mingw-w64-clang-x86_64-pkgconf mingw-w64-clang-x86_64-SDL2 \
      mingw-w64-clang-x86_64-vulkan-devel mingw-w64-clang-x86_64-shaderc \
      mingw-w64-clang-x86_64-ffmpeg mingw-w64-clang-x86_64-libpng
    ```

### Quick Start (GUI Launcher from Source)

```bash
cd tools/dk2-launcher
cargo run --release
```

### Quick Start (Command Line)

```bash
# 1. Lift DKII.EXE into generated/ C sources
cd tools/dk2-lifter
cargo run --release -- \
  --input "/path/to/Dungeon Keeper 2/DKII.EXE" \
  --out ../../generated

# 2. Configure & build the native binary (Linux or MSYS2 CLANG64)
cd ../..
cmake -B build -G Ninja -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build -j$(nproc)

# 3. Run (uses Vulkan by default; pass --opengl for OpenGL)
./build/dk2_recomp --game-dir "/path/to/Dungeon Keeper 2"
```

---

## Command-Line Options & Environment Variables

| Option / Env Var | Default | Description |
|---|---|---|
| `--game-dir <path>` | — | Path to your Dungeon Keeper 2 installation directory |
| `--log-level <level>` / `DK2_LOG_LEVEL=<level>` | `info` | Minimum log level (`trace`, `debug`, `info`, `warn`, `error`, `off`) |
| `--vulkan` / `DK2_RENDERER=vulkan` | Vulkan | Use the native Vulkan renderer (default, falls back to OpenGL if unavailable) |
| `--opengl` / `DK2_RENDERER=opengl` | — | Force the OpenGL renderer |
| `-nomovies` / `DK2_NOMOVIES=1` | Movies on | Skip intro / briefing cinematics |
| `DK2_FE2D=1` | 3D menu | Force the 2D static main menu instead of `-FE3D` |
| `DK2_RES=<W>x<H>` | `1024x768` | Initial render resolution (`640x480`–`3840x2160`) |
| `DK2_FULLSCREEN=1` | Windowed | Start in borderless fullscreen (`F11` toggles live) |
| `DK2_CURSOR_SCALE=<f>` | Auto | Custom Keeper hand cursor scale (`0.5`–`4.0`) |
| `DK2_MSAA=1\|2\|4\|8` | `4` | MSAA sample count for 3D rendering |
| `DK2_ANISO=1..16` | `16` | Maximum anisotropic filtering level |
| `DK2_ENHANCEMENTS=0\|1` | `1` | Master toggle for all graphical enhancements (`F9` toggles live) |
| `DK2_RT=0\|1` | `1` | Enable/disable Vulkan hardware ray tracing (BVH + Ray Query) |
| `DK2_PT=0\|1` | `0` | Enable Full Path Tracing mode (multi-bounce + soft shadows + SVGF) |
| `DK2_SSAO=0\|1` | `1` | Enable/disable Vulkan SSAO (live-tunable in `F10`) |
| `DK2_BLOOM=0\|1` | `1` | Enable/disable Vulkan HDR Bloom (live-tunable in `F10`) |
| `DK2_PBR=0\|1` | `1` | Enable/disable Vulkan PBR normal & specular lighting |
| `DK2_WATER=0\|1` | `1` | Enable/disable procedural animated Vulkan water |
| `DK2_FPS_LIMIT=<n>` | `60` | Target FPS cap (`0` to disable) |
| `DK2_FPS_HUD=1` | `0` | Show compact FPS HUD when `F10` menu is closed |
| `DK2_OPEN_OVERLAY=1` | `0` | Start with the `F10` Dear ImGui overlay open |
| `DK2_NO_AUDIO=1` | Audio on | Mute / disable audio output |
| `DK2_ROT_SENS=<f>` | `1.5` | MMB camera rotation sensitivity (`0.1`–`10.0`) |
| `DK2_PAN_SENS=<f>` | `1.0` | RMB camera panning sensitivity (`0.1`–`10.0`) |
| `DK2_KEY_PAN_SPEED=<f>` | `0.45` | Keyboard WASD / Arrow pan speed (`0.05`–`3.0`) |
| `DK2_TEX_DIR=<path>` | `./textures` | Base directory for `dump/` and `replace/` texture folders |
| `DK2_DUMP_TEXTURES=1` | `0` | Dump unique 3D textures to `<tex_dir>/dump/` |
| `DK2_REPLACE_TEXTURES=0` | `1` | Disable texture replacement loading |
| `DK2_CONTROLLER=0\|1` | `1` | Enable/disable SDL2 gamepad/controller support |
| `DK2_CONTROLLER_SWAP_STICKS=1` | `0` | Swap Left/Right sticks in RTS mode (LS=Pan / RS=Cursor) |
| `DK2_CONTROLLER_INVERT_Y=1` | `0` | Invert Y-axis for camera pitch & Possession look |
| `DK2_CONTROLLER_RUMBLE=0\|1` | `1` | Enable/disable haptic rumble feedback |
| `DK2_CONTROLLER_DEADZONE=<f>` | `0.15` | Analog stick radial deadzone (`0.05`–`0.40`) |
| `DK2_CONTROLLER_CURSOR_SPEED=<f>` | `1.0` | Virtual Keeper hand cursor speed (`0.25`–`3.0`) |
| `DK2_CONTROLLER_PAN_SPEED=<f>` | `1.0` | Analog camera pan speed (`0.25`–`3.0`) |
| `DK2_CONTROLLER_ROT_SPEED=<f>` | `1.0` | Camera orbit & Possession look speed (`0.25`–`3.0`) |
| `DK2_CONTROLLER_ZOOM_SPEED=<f>` | `1.0` | Camera zoom speed (`0.25`–`3.0`) |

### Upscaling Dumped Textures with ComfyUI

```bash
# 1. Play with texture dumping enabled (or toggle in F10)
DK2_DUMP_TEXTURES=1 ./build/dk2_recomp --game-dir "/path/to/Dungeon Keeper 2"

# 2. Upscale all static textures via local ComfyUI (http://127.0.0.1:8188)
python3 tools/upscale_textures.py

# Optional flags:
python3 tools/upscale_textures.py --dry-run
python3 tools/upscale_textures.py --pbr-only
python3 tools/upscale_textures.py --model RealESRGAN_x4plus.safetensors --target-scale 2 --normal-strength 2.6
```

### Exporting 3D Models (`model-dumper`)

`model-dumper` is a standalone CLI tool (built alongside `dk2_recomp` in `build/model-dumper`, or independently via `tools/model-dumper/CMakeLists.txt`) that extracts clean KMF 3D assets from `Data/Meshes.WAD` directly into **glTF 2.0 Binary (`.glb`)** files with embedded PNG textures from `DK2TextureCache/EngineTextures.{dir,dat}` and `Data/EngineTextures/`.

By default, `model-dumper` reads `Data/editor/{Creatures,Doors,Traps,Objects}.kwd` and bakes **all animations for each creature, door, trap, or animated object into a single multi-animation `.glb` file** (e.g. `Stone Knight.glb`, `Imp.glb`, `Horny.glb`, `Wooden Door.glb`, `Chicken.glb`) with deduplicated textures and materials.

```bash
# Export all bundled creatures/doors/traps/objects + remaining models into models/dump/
./build/model-dumper --game-dir "/path/to/Dungeon Keeper 2" --out models/dump

# Organize output into creatures/, doors/, traps/, objects/, static/, animated/, groups/
./build/model-dumper --game-dir "/path/to/Dungeon Keeper 2" --out models/dump --split-dirs

# Export only bundled creatures, or specific creatures by name
./build/model-dumper --game-dir "/path/to/Dungeon Keeper 2" --only-creatures --out models/creatures
./build/model-dumper --game-dir "/path/to/Dungeon Keeper 2" "Stone Knight" "Imp" "Horny"

# List all bundled entities and animation counts
./build/model-dumper --game-dir "/path/to/Dungeon Keeper 2" --list --only-grouped

# Animation & grouping modes:
#   --anim frames  (default) Per-frame nodes with STEP visibility — plays in all glTF viewers
#   --anim morph   Single mesh per clip with morph targets & LINEAR interpolation (Shape Keys in Blender)
#   --anim none    Static frame-0 pose only
#   --no-group     Export one .glb per raw .kmf clip instead of bundling by entity
./build/model-dumper --game-dir "/path/to/Dungeon Keeper 2" --anim morph "Stone Knight"
```

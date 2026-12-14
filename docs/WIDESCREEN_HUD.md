# Widescreen & Ultrawide HUD Layout — Continuation Notes

Last updated: 2026-12-14  
Target display tested: `3440x1440` (21:9 ultrawide), also `1920x1080` (16:9).

---

## 1. Current State (Working)

- **Arbitrary Resolutions & Fullscreen**:
  - `DK2_RES=WxH` (`640x480`..`3840x2160`) in [win32_user32_gdi.c](file:///mnt/Apps/github.com/dk2-recomp/runtime/src/win32_user32_gdi.c) and [win32_directx.c](file:///mnt/Apps/github.com/dk2-recomp/runtime/src/win32_directx.c).
  - `DK2_FULLSCREEN=1` and `F11` / `Alt+Enter` toggle with aspect-preserving viewport (`win32_compute_aspect_viewport`).
  - `g_fb_va` allocated for up to `3840x2160x4` bytes.
- **Full Hor+ 3D World**:
  - 3D dungeon renders unstretched edge-to-edge across the entire widescreen/ultrawide framebuffer (`[0 .. screen_w)`).
  - True **Hor+ FOV** (`sub_0044d8f0` at `0x0044da16`, `sub_00598880` at `0x00598cdd` and `0x00598ffe`): perspective focal length `width / (2 * tan(fov/2))` uses the 4:3 reference width (`sh * 4 / 3`) instead of raw `screen_w`, preserving the exact 4:3 vertical FOV while expanding horizontal FOV across widescreen/ultrawide displays (and keeping 3D mouse picking aligned).
  - `-level <map>` works cleanly again ([main.c](file:///mnt/Apps/github.com/dk2-recomp/runtime/src/main.c) skips auto-`-FE3D` when `-level` is passed).
- **4:3 Unstretched HUD Foundation** in [lifter.rs](file:///mnt/Apps/github.com/dk2-recomp/tools/dk2-lifter/src/lifter.rs):
  - Virtual UI space is `2560 x 1920` (4:3).
  - `hud_w = (sw * 3 > sh * 4) ? (sh * 4 / 3) : sw;`
  - `hud_x0 = (sw - hud_w) / 2;`
  - Overridden `CWindowManager` methods & widescreen cursor/tooltip patches:
    - `sub_0052c630` (`virtualToScreenRect`): maps rects into `[hud_x0 .. hud_x0 + hud_w)`, except 3D world viewport callers (`0x00405e49`, `0x00405ea1`, `0x004171fb`) which keep full `[0 .. sw)` (and full height `sh` in widescreen so the 3D dungeon renders cleanly in the bottom-left and bottom-right wings), and tooltip local measurement rect (`0x0042e6f8`) which scales by `hud_w / 2560` without adding `hud_x0` so tooltip backgrounds align behind tooltip text.
    - `sub_0052c5a0` (`virtualToScreenPointOrSize`): scales X by `hud_w / 2560` (preserving linearity for sizes/offscreen surfaces like `sub_00419180`), and adds `+ hud_x0` for known screen-position callers:
      - `0x004190c0` (bottom-right dark metal bar start above Horny/Advisor box)
      - `0x0041a085`, `0x0041a0cf` (in-game Options & overlay surface blit origins)
      - `0x0041b180..0x0041c000` (minimap camera trapezoid & compass `N`)
      - `0x0041c780` (D3D octagonal minimap terrain origin)
      - `0x0041edc0..0x0041ef50` (minimap overlays)
      - `0x0041f480..0x0041f650` (HUD anchors)
      - `0x00422598` (bottom stone panel start)
      - `0x00420dfc`, `0x00420e2d`, `0x00420e67`, `0x00420e9d`, `0x00420ece`, `0x00420eff` (`sub_00420d10`)
      - `0x0041431c`, `0x004168be` (tooltips / cursor)
    - `sub_0052c560`, `sub_0052c5f0`, `sub_0052bfc0` (`isMouseOverWindow`), and `sub_0052c0a0` (`onMouseEvent`): inverse-map `(sx - hud_x0) * 2560 / hud_w` for pixel-accurate HUD/minimap hit-testing and cursor switching across ultrawide wings.
    - Unstretched & configurable cursors (`sub_0040c710`, `sub_0040cae0`, `sub_0040cfe0`, `sub_0040d310`, `sub_0040d450`, `sub_0040d670`, `sub_0042e590`): scale cursor dimensions, hotspots, cursor-attached overlays/held-creature icons, and tooltip cursor X offset via `win32_cursor_ref_dim` (`DK2_CURSOR_SCALE`, default auto capped at `1.5×` instead of `3×` at 1440p; range `0.5`..`4.0`).
    - **Floating Centered 4:3 Bottom HUD Chrome** (`sub_00418ee0`, `sub_004224b0`):
      - Bottom wooden divider (`sub_00418ee0`): tiles span `[hud_x0 .. hud_x0 + hud_w)` instead of `[0 .. sw)`.
      - Dark metal bar (`sub_00418ee0`): starts at `hud_x0 + 0x820 * hud_w / 2560` and uses fixed `0x1e0` total virtual width (`0xf0` per half, spanning `[0x820 .. 0xa00)` above the Horny/Advisor box) instead of `screen_w * 4 - 0x820`, uncovering the flashing info icons.
      - Grey stone panel (`sub_004224b0`): stops at `hud_x0 + hud_w` with the final tile clamped pixel-exact to `hud_x0 + hud_w`.
    - **High-Res / Ultrawide Tiled 2D Text Overlays (Options Menu, Objectives, Controls, Save/Load)** (`sub_0042c7d0`, `sub_0042cdf0`, `sub_0042cee0`, `sub_0042cb60`):
      - Replaced the fixed 146-tile inline array (`struct + 0x004..0x24b`, which overflowed above `1024x768`, e.g. 450 tiles at `3440x1440`) with a dynamic tile array allocated at the tail of the pixel buffer (`pixel_ptr + pixel_bytes`, pointer stored at `struct + 0x004`).
      - Added `0x0041a085` / `0x0041a0cf` to `sub_0052c5a0` (`+ hud_x0`) and subtracted `hud_x0` in `sub_0042cb60` when drawing onto `this + 0x2737` so Options text aligns cleanly beside its icon buttons inside the centered translucent dark panel.

---

## 2. Remaining Wide / Ultrawide Layout Work

1. **Top Bar Consistency**:
   - Heart + Mana (`sub_0042d1f0` / `sub_0042d820`) is currently hardcoded at `x = 0` (far top-left), `$` Gold + Tooltip is centered at `hud_x0 + ...`, and the top-right button (`sub_0042e140` line ~25200) is anchored at `screen_w - 80_scaled`.
   - Align top bar elements consistently with the chosen HUD layout (either all centered in `[hud_x0 .. hud_x0 + hud_w)`, or intentionally edge-anchored).
2. **Audit Other Game Modes & Dialogs**:
   - **Possession / First-Person HUD** (`sub_00420d10` and related callers).
   - **In-game Menus & Popups**: Options, Pause, Save/Load, Objectives, Creature/Room/Spell info panels, Victory/Defeat screens.
   - **Cutscene Letterbox & Movie Camera Icon** (top-right icon during Level 1 intro cutscene).
   - **3D Hand Cursor / Edge Hovering** near HUD boundaries (`x < hud_x0` and `x >= hud_x0 + hud_w`).
   - **Tooltips & Floating Subtitles** (check remaining callers of `sub_0052c5a0` in `generated/recomp_chunk_000.c` and `generated/recomp_chunk_001.c`).

---

## 3. Useful Test & Build Commands

```bash
# Re-lift after editing tools/dk2-lifter/src/lifter.rs
cargo run --release --manifest-path tools/dk2-lifter/Cargo.toml -- -o generated

# Build
cmake --build build

# Quick ultrawide HUD screenshot (Bottleneck skips intro cutscene; timeout exits after capture)
timeout 15 env DK2_RES=3440x1440 DK2_SCREENSHOT_FRAME=120 \
  DK2_SCREENSHOT=/tmp/dk2_hud.ppm \
  ./build/dk2_recomp -level Bottleneck || true
```

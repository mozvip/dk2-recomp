#!/usr/bin/env python3
"""
Batch-upscale dumped DK2 textures via a local ComfyUI server (http://127.0.0.1:8188)
and save them into textures/replace/ ready for dk2_recomp.

Automatically filters out:
  - Blank / fully transparent / all-black textures
  - Dynamically packed / animated atlas pages (pages sharing identical 64x64 quadrants
    with other dumped pages, e.g. animated flame/sprite slots)
  - Partially populated atlas pages (1..3 completely empty 64x64 quadrants)

Preserves alpha channels cleanly (bleeds edge RGB into transparent pixels before
neural upscaling to avoid dark fringes, then recombines with Lanczos-upscaled alpha).
"""

import argparse
import glob
import io
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import uuid
from typing import Dict, List, Optional, Tuple

import numpy as np
from PIL import Image

HASH_RE = re.compile(r"^([0-9a-fA-F]{16})(?:[._-].*)?\.png$", re.IGNORECASE)


def build_workflow(
    uploaded_name: str,
    model_name: str,
    filename_prefix: str = "dk2_upscale",
) -> dict:
    """Build a ComfyUI API prompt graph for neural 4x texture upscaling."""
    return {
        "1": {
            "class_type": "UpscaleModelLoader",
            "inputs": {
                "model_name": model_name,
            },
        },
        "2": {
            "class_type": "LoadImage",
            "inputs": {
                "image": uploaded_name,
            },
        },
        "3": {
            "class_type": "ImageUpscaleWithModel",
            "inputs": {
                "upscale_model": ["1", 0],
                "image": ["2", 0],
            },
        },
        "4": {
            "class_type": "SaveImage",
            "inputs": {
                "images": ["3", 0],
                "filename_prefix": filename_prefix,
            },
        },
    }


def bleed_alpha_rgb(arr: np.ndarray, passes: int = 4) -> np.ndarray:
    """Dilate opaque RGB into transparent pixels so ESRGAN/NMKD doesn't create dark halos."""
    rgb = arr[:, :, :3].copy()
    mask = arr[:, :, 3] > 0
    if np.all(mask) or not np.any(mask):
        return rgb
    h, w = mask.shape
    for _ in range(passes):
        if np.all(mask):
            break
        acc = np.zeros((h, w, 3), dtype=np.int32)
        cnt = np.zeros((h, w), dtype=np.int32)
        for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1)):
            sy0 = max(0, -dy)
            sy1 = min(h, h - dy)
            sx0 = max(0, -dx)
            sx1 = min(w, w - dx)
            dy0 = max(0, dy)
            dy1 = min(h, h + dy)
            dx0 = max(0, dx)
            dx1 = min(w, w + dx)
            src_m = mask[sy0:sy1, sx0:sx1]
            acc[dy0:dy1, dx0:dx1] += rgb[sy0:sy1, sx0:sx1] * src_m[:, :, None]
            cnt[dy0:dy1, dx0:dx1] += src_m.astype(np.int32)
        fill = (~mask) & (cnt > 0)
        if not np.any(fill):
            break
        rgb[fill] = (acc[fill] // cnt[fill, None]).astype(np.uint8)
        mask[fill] = True
    return rgb


def classify_textures(
    paths: List[str],
    skip_partial: bool = True,
) -> Tuple[List[str], Dict[str, int]]:
    """
    Separate genuine static textures from blank/dynamic/partial atlas pages.
    Returns (kept_paths, skip_stats).
    """
    entries = []
    quad_counts: Dict[Tuple[int, bytes], int] = {}

    for p in paths:
        try:
            with Image.open(p) as im:
                arr = np.array(im.convert("RGBA"))
        except Exception:
            continue
        h, w, _ = arr.shape
        if w >= 128 and h >= 128:
            mh, mw = h // 2, w // 2
            quads = (
                arr[0:mh, 0:mw],
                arr[0:mh, mw:w],
                arr[mh:h, 0:mw],
                arr[mh:h, mw:w],
            )
            q_empty = []
            q_keys: List[Optional[Tuple[int, bytes]]] = []
            for qi, q in enumerate(quads):
                is_empty = bool(np.all(q[:, :, 3] == 0) or np.all(q[:, :, :3] == 0))
                q_empty.append(is_empty)
                if not is_empty:
                    key = (qi, q.tobytes())
                    quad_counts[key] = quad_counts.get(key, 0) + 1
                    q_keys.append(key)
                else:
                    q_keys.append(None)
            entries.append((p, q_empty, q_keys))
        else:
            is_blank = bool(np.all(arr[:, :, 3] == 0) or np.all(arr[:, :, :3] == 0))
            entries.append((p, [is_blank] * 4, [None] * 4))

    stats = {
        "blank": 0,
        "dynamic_atlas": 0,
        "partial_atlas": 0,
    }
    kept: List[str] = []

    for p, q_empty, q_keys in entries:
        n_empty = sum(q_empty)
        if n_empty == 4:
            stats["blank"] += 1
            continue
        if any(k is not None and quad_counts.get(k, 0) > 1 for k in q_keys):
            stats["dynamic_atlas"] += 1
            continue
        if skip_partial and n_empty >= 1:
            stats["partial_atlas"] += 1
            continue
        kept.append(p)

    return kept, stats


def http_json(url: str, data: Optional[bytes] = None, headers: Optional[dict] = None) -> dict:
    req = urllib.request.Request(url, data=data, headers=headers or {})
    with urllib.request.urlopen(req, timeout=120) as resp:
        return json.loads(resp.read().decode("utf-8"))


def upload_image(server: str, filename: str, png_bytes: bytes) -> str:
    boundary = f"----DK2Boundary{uuid.uuid4().hex}"
    body = bytearray()
    body += f"--{boundary}\r\n".encode()
    body += (
        f'Content-Disposition: form-data; name="image"; filename="{filename}"\r\n'
        f"Content-Type: image/png\r\n\r\n"
    ).encode()
    body += png_bytes
    body += f"\r\n--{boundary}\r\n".encode()
    body += b'Content-Disposition: form-data; name="overwrite"\r\n\r\ntrue\r\n'
    body += f"--{boundary}--\r\n".encode()

    resp = http_json(
        f"{server}/upload/image",
        data=bytes(body),
        headers={"Content-Type": f"multipart/form-data; boundary={boundary}"},
    )
    sub = resp.get("subfolder", "")
    name = resp["name"]
    return f"{sub}/{name}" if sub else name


def queue_and_fetch(server: str, workflow: dict, client_id: str, timeout_s: float = 120.0) -> bytes:
    payload = json.dumps({"prompt": workflow, "client_id": client_id}).encode("utf-8")
    resp = http_json(
        f"{server}/prompt",
        data=payload,
        headers={"Content-Type": "application/json"},
    )
    prompt_id = resp["prompt_id"]

    deadline = time.time() + timeout_s
    while time.time() < deadline:
        hist = http_json(f"{server}/history/{prompt_id}")
        if prompt_id in hist:
            item = hist[prompt_id]
            status = item.get("status", {})
            if status.get("status_str") == "error":
                raise RuntimeError(f"ComfyUI execution error: {status}")
            outputs = item.get("outputs", {})
            for node_out in outputs.values():
                imgs = node_out.get("images")
                if imgs:
                    img_info = imgs[0]
                    qs = urllib.parse.urlencode({
                        "filename": img_info["filename"],
                        "subfolder": img_info.get("subfolder", ""),
                        "type": img_info.get("type", "output"),
                    })
                    with urllib.request.urlopen(f"{server}/view?{qs}", timeout=60) as r:
                        return r.read()
        time.sleep(0.15)
    raise TimeoutError(f"Timed out waiting for ComfyUI prompt {prompt_id}")


def existing_hashes(output_dir: str) -> set:
    found = set()
    if not os.path.isdir(output_dir):
        return found
    for root, _, files in os.walk(output_dir):
        for fn in files:
            m = HASH_RE.match(fn)
            if m:
                found.add(m.group(1).lower())
    return found


def upscale_one(
    server: str,
    model_name: str,
    client_id: str,
    src_path: str,
    dst_dir: str,
    tex_hash: str,
    target_scale: Optional[int],
) -> Tuple[str, Tuple[int, int], Tuple[int, int]]:
    with Image.open(src_path) as im:
        rgba = np.array(im.convert("RGBA"))
    orig_h, orig_w = rgba.shape[:2]
    has_alpha = bool(np.any(rgba[:, :, 3] < 255))

    # Prepare clean RGB input (edge-bled if alpha is present)
    rgb = bleed_alpha_rgb(rgba) if has_alpha else rgba[:, :, :3]
    buf = io.BytesIO()
    Image.fromarray(rgb, mode="RGB").save(buf, format="PNG")

    uploaded = upload_image(server, f"dk2_{tex_hash}.png", buf.getvalue())
    wf = build_workflow(uploaded, model_name, filename_prefix=f"dk2_{tex_hash}")
    out_bytes = queue_and_fetch(server, wf, client_id)

    with Image.open(io.BytesIO(out_bytes)) as up_im:
        up_rgb = up_im.convert("RGB")
        if target_scale and target_scale > 0:
            tw, th = orig_w * target_scale, orig_h * target_scale
            if up_rgb.size != (tw, th):
                up_rgb = up_rgb.resize((tw, th), Image.Resampling.LANCZOS)
        new_w, new_h = up_rgb.size

        if has_alpha:
            alpha_im = Image.fromarray(rgba[:, :, 3], mode="L").resize(
                (new_w, new_h), Image.Resampling.LANCZOS
            )
            final_im = up_rgb.convert("RGBA")
            final_im.putalpha(alpha_im)
        else:
            final_im = up_rgb.convert("RGBA")

        out_path = os.path.join(dst_dir, f"{tex_hash}_{new_w}x{new_h}.png")
        final_im.save(out_path, format="PNG")
    return out_path, (orig_w, orig_h), (new_w, new_h)


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Upscale static DK2 dumped textures using local ComfyUI."
    )
    parser.add_argument(
        "--input",
        default="/mnt/Apps/github.com/dk2-recomp/textures/dump",
        help="Directory containing dumped <hash>_WxH.png textures",
    )
    parser.add_argument(
        "--output",
        default="/mnt/Apps/github.com/dk2-recomp/textures/replace",
        help="Destination directory for upscaled replacement PNGs",
    )
    parser.add_argument(
        "--server",
        default="http://127.0.0.1:8188",
        help="ComfyUI server base URL",
    )
    parser.add_argument(
        "--model",
        default="4x_NMKD-Superscale-SP_178000_G.pth",
        help="Upscale model filename in ComfyUI's upscale_models folder",
    )
    parser.add_argument(
        "--target-scale",
        type=int,
        default=None,
        help="Optional final scale multiplier (e.g. 2 or 4); default uses model's native output size",
    )
    parser.add_argument(
        "--include-partial",
        action="store_true",
        help="Also upscale textures with 1-3 completely empty 64x64 quadrants",
    )
    parser.add_argument(
        "--overwrite",
        action="store_true",
        help="Re-upscale textures even if their hash already exists in --output",
    )
    parser.add_argument(
        "--limit",
        type=int,
        default=0,
        help="Optional max number of textures to upscale in this run (0 = all)",
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        help="Print classification summary without calling ComfyUI",
    )
    parser.add_argument(
        "--save-workflow",
        default=None,
        help="Optional path to export the ComfyUI API workflow JSON",
    )
    args = parser.parse_args()

    if args.save_workflow:
        wf = build_workflow("example.png", args.model)
        with open(args.save_workflow, "w", encoding="utf-8") as f:
            json.dump(wf, f, indent=2)
        print(f"Saved workflow JSON to {args.save_workflow}")

    all_pngs = sorted(glob.glob(os.path.join(args.input, "*.png")))
    if not all_pngs:
        print(f"No PNG files found in {args.input}", file=sys.stderr)
        return 1

    kept, stats = classify_textures(all_pngs, skip_partial=not args.include_partial)
    print(
        f"Scanned {len(all_pngs)} textures in {args.input}:\n"
        f"  Skipped blank:          {stats['blank']}\n"
        f"  Skipped dynamic atlas:  {stats['dynamic_atlas']}\n"
        f"  Skipped partial atlas:  {stats['partial_atlas']}\n"
        f"  Static textures kept:   {len(kept)}"
    )

    done_hashes = set() if args.overwrite else existing_hashes(args.output)
    todo: List[Tuple[str, str]] = []
    skipped_existing = 0
    for p in kept:
        m = HASH_RE.match(os.path.basename(p))
        if not m:
            continue
        h = m.group(1).lower()
        if h in done_hashes:
            skipped_existing += 1
            continue
        todo.append((p, h))

    if skipped_existing:
        print(f"  Already in output:      {skipped_existing}")
    if args.limit > 0:
        todo = todo[: args.limit]
    print(f"  To upscale now:         {len(todo)}")

    if args.dry_run or not todo:
        return 0

    # Verify ComfyUI server is reachable
    try:
        info = http_json(f"{args.server}/object_info/UpscaleModelLoader")
        models = info["UpscaleModelLoader"]["input"]["required"]["model_name"][1]["options"]
        if args.model not in models:
            print(
                f"Warning: model '{args.model}' not in ComfyUI list: {models}",
                file=sys.stderr,
            )
    except Exception as exc:
        print(f"Failed to connect to ComfyUI at {args.server}: {exc}", file=sys.stderr)
        return 1

    os.makedirs(args.output, exist_ok=True)
    client_id = f"dk2-recomp-{uuid.uuid4().hex[:8]}"
    t0 = time.time()

    for idx, (src_path, tex_hash) in enumerate(todo, start=1):
        try:
            out_path, (ow, oh), (nw, nh) = upscale_one(
                args.server,
                args.model,
                client_id,
                src_path,
                args.output,
                tex_hash,
                args.target_scale,
            )
            print(
                f"[{idx}/{len(todo)}] {tex_hash} ({ow}x{oh} -> {nw}x{nh}) -> {os.path.basename(out_path)}",
                flush=True,
            )
        except Exception as exc:
            print(f"[{idx}/{len(todo)}] FAILED {os.path.basename(src_path)}: {exc}", file=sys.stderr)

    print(f"Done in {time.time() - t0:.1f}s -> {args.output}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

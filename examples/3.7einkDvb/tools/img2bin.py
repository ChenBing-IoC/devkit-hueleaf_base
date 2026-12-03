#!/usr/bin/env python3
"""Convert JPG/PNG/BMP/WebP images into 172,800-byte HueLeaf 6-color .bin frames.

Reuses the exact OKLab perceptual dithering and gate-packing pipeline from
main/web_server/www/eink_pipeline.js via Node.js, so output matches the Web UI.

Usage:
    python img2bin.py photo.jpg
    python img2bin.py ./photos -o ./sdcard_eink --rotate 0 --style photo
"""

import argparse
import re
import subprocess
import sys
from pathlib import Path

from PIL import Image, ImageOps

PANEL_W = 480
PANEL_H = 720
FRAME_BYTES = PANEL_W * PANEL_H // 2
IMAGE_EXTS = {".jpg", ".jpeg", ".png", ".bmp", ".webp"}


def safe_bin_name(stem: str) -> str:
    """Sanitize filename to match /api/tf/export & FAT32 safe characters."""
    cleaned = re.sub(r"[^A-Za-z0-9._-]+", "_", stem).strip("._-")
    return (cleaned or "image")[:48] + ".bin"


def prepare_rgba(img_path: Path, target_w: int, target_h: int, fit: str) -> bytes:
    with Image.open(img_path) as im:
        im = ImageOps.exif_transpose(im).convert("RGBA")
        if fit == "cover":
            fitted = ImageOps.fit(
                im, (target_w, target_h), method=Image.Resampling.LANCZOS, centering=(0.5, 0.5)
            )
        else:
            contained = ImageOps.contain(
                im, (target_w, target_h), method=Image.Resampling.LANCZOS
            )
            fitted = Image.new("RGBA", (target_w, target_h), (244, 243, 232, 255))
            x = (target_w - contained.width) // 2
            y = (target_h - contained.height) // 2
            fitted.paste(contained, (x, y), contained)
        return fitted.tobytes("raw", "RGBA")


def convert_one(
    src: Path,
    dst: Path,
    worker: Path,
    rotate: int,
    fit: str,
    style: str,
    quality: str,
    denoise: str,
    gray: bool,
) -> None:
    target_w, target_h = (PANEL_H, PANEL_W) if rotate % 180 else (PANEL_W, PANEL_H)
    rgba = prepare_rgba(src, target_w, target_h, fit)
    cmd = [
        "node",
        str(worker),
        "--rotate", str(rotate),
        "--style", style,
        "--quality", quality,
        "--denoise", denoise,
        "--gray", "1" if gray else "0",
    ]
    res = subprocess.run(cmd, input=rgba, capture_output=True, check=False)
    if res.returncode != 0:
        err = res.stderr.decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"worker failed for {src}: {err}")
    if len(res.stdout) != FRAME_BYTES:
        raise RuntimeError(f"unexpected frame size {len(res.stdout)} (expected {FRAME_BYTES})")
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(res.stdout)


def collect_inputs(inputs: list[str]) -> list[Path]:
    files: list[Path] = []
    for raw in inputs:
        p = Path(raw)
        if p.is_dir():
            for child in sorted(p.iterdir()):
                if child.is_file() and child.suffix.lower() in IMAGE_EXTS:
                    files.append(child)
        elif p.is_file():
            files.append(p)
        else:
            print(f"Skip missing path: {p}", file=sys.stderr)
    return files


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Convert images to 172,800-byte HueLeaf TF-card .bin frames (/sdcard/eink/)"
    )
    parser.add_argument("inputs", nargs="+", help="Image file(s) or directory")
    parser.add_argument("-o", "--out", help="Output .bin file (single input) or directory")
    parser.add_argument("--rotate", type=int, default=0, choices=[0, 90, 180, 270],
                        help="Panel rotation matching EINK_ROTATION (default: 0)")
    parser.add_argument("--fit", default="cover", choices=["cover", "contain"],
                        help="Resize mode: cover (center crop) or contain (pad paper white)")
    parser.add_argument("--style", default="photo", choices=["photo", "illustration", "flat"],
                        help="Rendering style (default: photo)")
    parser.add_argument("--quality", default="best", choices=["fast", "standard", "best"],
                        help="Dither diffusion strength (default: best)")
    parser.add_argument("--denoise", default="balanced", choices=["off", "balanced"],
                        help="Chroma denoise (default: balanced)")
    parser.add_argument("--gray", action="store_true", help="Black/white dither mode")
    args = parser.parse_args()

    worker = Path(__file__).resolve().with_name("img2bin_worker.cjs")
    if not worker.is_file():
        print(f"Missing worker script: {worker}", file=sys.stderr)
        return 1

    sources = collect_inputs(args.inputs)
    if not sources:
        print("No input images found.", file=sys.stderr)
        return 1

    out_path = Path(args.out) if args.out else None
    single_file_out = out_path is not None and len(sources) == 1 and out_path.suffix.lower() == ".bin"

    for src in sources:
        if single_file_out:
            dst = out_path
        elif out_path is not None:
            dst = out_path / safe_bin_name(src.stem)
        else:
            dst = src.with_name(safe_bin_name(src.stem))
        convert_one(src, dst, worker, args.rotate, args.fit, args.style, args.quality, args.denoise, args.gray)
        print(f"OK: {src} -> {dst} ({FRAME_BYTES} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

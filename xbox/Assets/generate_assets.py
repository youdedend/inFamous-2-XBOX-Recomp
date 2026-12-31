#!/usr/bin/env python3
"""Generate original inFAMOUS 2 Recomp obsidian/electric-cyan UI artwork.

Requires Pillow.  The generator uses only mathematical gradients, deterministic
noise, and geometric shapes; it reads no game or third-party image assets.
The generated PNG/JPEG files are committed so CI does not need Pillow.
"""
from pathlib import Path
import math
import random

from PIL import Image, ImageDraw, ImageFilter

ROOT = Path(__file__).resolve().parent


def storm(width: int, height: int, frosted: bool = False) -> Image.Image:
    """A deterministic dark storm gradient with cyan lightning-like streaks."""
    w = max(96, min(640, width // 3))
    h = max(54, min(360, height // 3))
    rng = random.Random(0x1F2026)
    small = Image.new("RGB", (w, h))
    pixels = small.load()
    for y in range(h):
        v = y / max(1, h - 1)
        for x in range(w):
            u = x / max(1, w - 1)
            wave = (math.sin(u * 8.0 + v * 3.0) + math.sin(v * 11.0 - u * 4.0)) * 0.5
            glow = max(0.0, 1.0 - math.hypot(u - 0.72, v - 0.28) * 1.5)
            noise = rng.uniform(-2.0, 2.0)
            r = int(5 + 7 * v + 3 * glow + noise)
            g = int(9 + 15 * v + 24 * glow + 5 * wave + noise)
            b = int(17 + 24 * v + 48 * glow + 9 * wave + noise)
            pixels[x, y] = (max(0, min(255, r)), max(0, min(255, g)), max(0, min(255, b)))
    image = small.resize((width, height), Image.Resampling.BICUBIC).convert("RGBA")

    # Soft electric-cyan storm bands and obsidian shard silhouettes.
    overlay = Image.new("RGBA", (width, height), (0, 0, 0, 0))
    d = ImageDraw.Draw(overlay)
    for i in range(9):
        x = int(width * (0.08 + i * 0.105))
        y = int(height * (0.12 + (i % 3) * 0.17))
        length = int(height * (0.18 + (i % 4) * 0.06))
        d.line([(x, y), (x + int(width * 0.12), y - length)],
               fill=(20, 190, 225, 22 + (i % 3) * 8), width=max(1, width // 700))
    for i in range(7):
        x = int(width * (0.04 + i * 0.15))
        y = int(height * (0.70 + (i % 2) * 0.12))
        d.polygon([(x, y), (x + int(width * 0.09), y - int(height * 0.22)),
                   (x + int(width * 0.14), y + int(height * 0.08))],
                  fill=(2, 5, 12, 110))
    overlay = overlay.filter(ImageFilter.GaussianBlur(max(1, width // 180)))
    image = Image.alpha_composite(image, overlay)

    # A restrained vignette keeps text and tile edges readable.
    vignette = Image.new("L", (width, height), 0)
    vd = ImageDraw.Draw(vignette)
    vd.ellipse((-width * 0.25, -height * 0.35, width * 1.25, height * 1.35), fill=210)
    vignette = vignette.filter(ImageFilter.GaussianBlur(max(2, width // 12)))
    dark = Image.new("RGBA", (width, height), (1, 3, 9, 150))
    image = Image.composite(image, Image.alpha_composite(image, dark), vignette)
    if frosted:
        image = image.filter(ImageFilter.GaussianBlur(max(2, width // 90)))
        tint = Image.new("RGBA", (width, height), (12, 80, 105, 24))
        image = Image.alpha_composite(image, tint)
    return image.convert("RGB")


def emblem(width: int, height: int) -> Image.Image:
    image = storm(width, height).convert("RGBA")
    d = ImageDraw.Draw(image)
    pad = max(2, min(width, height) // 18)
    d.rounded_rectangle((pad, pad, width - pad - 1, height - pad - 1),
                        radius=max(2, min(width, height) // 10),
                        outline=(34, 211, 238, 220), width=max(1, min(width, height) // 45))
    # Original geometric mark: two offset vertical strokes and a cyan horizon.
    cx, cy = width // 2, height // 2
    unit = max(2, min(width, height) // 12)
    d.line((cx - unit, cy - unit * 2, cx - unit, cy + unit * 2),
           fill=(220, 250, 255, 245), width=max(2, unit // 2))
    d.line((cx + unit, cy - unit * 2, cx + unit, cy + unit * 2),
           fill=(34, 211, 238, 245), width=max(2, unit // 2))
    d.line((cx - unit * 2, cy + unit, cx + unit * 2, cy + unit),
           fill=(34, 211, 238, 180), width=max(1, unit // 3))
    return image.convert("RGB")


def save_png(image: Image.Image, relative: str) -> None:
    path = ROOT / relative
    path.parent.mkdir(parents=True, exist_ok=True)
    image.save(path, format="PNG", optimize=True)


def main() -> None:
    sizes = {
        "StoreLogo.png": (50, 50),
        "TileLogo.png": (150, 150),
        "SmallLogo.png": (44, 44),
        "Square71x71Logo.png": (71, 71),
        "WideLogo.png": (310, 150),
        "LargeTileLogo.png": (310, 310),
        "SplashScreen.png": (1920, 1080),
    }
    for name, (w, h) in sizes.items():
        save_png(emblem(w, h), name)
        save_png(emblem(w * 2, h * 2), name[:-4] + ".scale-200.png")
    for name, frosted in (("ui/backdrop.jpg", False), ("ui/backdrop_frosted.jpg", True)):
        path = ROOT / name
        path.parent.mkdir(parents=True, exist_ok=True)
        storm(1920, 1080, frosted=frosted).save(path, format="JPEG", quality=92, optimize=True)
    print("generated original IF2 UI assets under", ROOT)


if __name__ == "__main__":
    main()

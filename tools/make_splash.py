"""make_splash.py: turn a picture or an animation into the player's start-up splash.

    python make_splash.py INPUT [OUT] [--size WxH] [--fps N] [--seconds S]

INPUT is a PNG / JPEG (a still, shown for --seconds, default 1.5) or an animated GIF / PNG /
WebP (its own frame timing, resampled to --fps, default 30). OUT defaults to splash.bin.
The picture is fitted inside --size (default 1280x720) with black bars, never stretched.
Keep it short: the player caps a splash at 4 s, and drops the card's frames while it runs.

Output: "SPL1", then little-endian u32 width, height, frame count, fps, then the frames as
NV12, BT.601 limited range (the goggles' video plane converts that way; the player shows
splash frames as they are, without its colour correction). Size per second at 1280x720 and
30 fps is about 41 MB, so a 1.5 s splash is about 62 MB.

Install (the player plays it instead of the built-in splash when the file is there):
    adb push splash.bin /data/local/tmp/g3/hdmi/splash.bin
Remove the file to go back to the built-in one.
"""
import argparse
import struct
import sys

import numpy as np
from PIL import Image, ImageSequence

MAX_S = 4.0


def fit(im, w, h):
    im = im.convert("RGB")
    s = min(w / im.width, h / im.height)
    nw, nh = max(2, round(im.width * s)), max(2, round(im.height * s))
    canvas = Image.new("RGB", (w, h), (0, 0, 0))
    canvas.paste(im.resize((nw, nh), Image.LANCZOS), ((w - nw) // 2, (h - nh) // 2))
    return canvas


def nv12(im):
    """RGB picture to NV12 bytes, BT.601 limited range."""
    a = np.asarray(im, dtype=np.float32)
    r, g, b = a[..., 0], a[..., 1], a[..., 2]
    y = 16 + (65.481 * r + 128.553 * g + 24.966 * b) / 255
    u = 128 + (-37.797 * r - 74.203 * g + 112.0 * b) / 255
    v = 128 + (112.0 * r - 93.786 * g - 18.214 * b) / 255
    h, w = y.shape
    u = u.reshape(h // 2, 2, w // 2, 2).mean(axis=(1, 3))
    v = v.reshape(h // 2, 2, w // 2, 2).mean(axis=(1, 3))
    uv = np.stack([u, v], axis=-1).reshape(h // 2, w)
    to8 = lambda p: np.clip(np.rint(p), 0, 255).astype(np.uint8)
    return to8(y).tobytes() + to8(uv).tobytes()


def frames(path, fps, seconds):
    """Frames at fps, as PIL images: a still repeated, or an animation resampled by its timing."""
    im = Image.open(path)
    if not getattr(im, "is_animated", False):
        n = max(1, round(seconds * fps))
        return [im.copy()] * n
    src, t = [], 0.0
    for f in ImageSequence.Iterator(im):
        src.append((t, f.convert("RGBA")))
        t += (f.info.get("duration") or 100) / 1000.0
    total = min(t, MAX_S)
    out, i = [], 0
    for k in range(max(1, round(total * fps))):
        tk = k / fps
        while i + 1 < len(src) and src[i + 1][0] <= tk:
            i += 1
        out.append(src[i][1])
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("input")
    ap.add_argument("out", nargs="?", default="splash.bin")
    ap.add_argument("--size", default="1280x720")
    ap.add_argument("--fps", type=int, default=30)
    ap.add_argument("--seconds", type=float, default=1.5)
    a = ap.parse_args()
    w, h = (int(x) for x in a.size.lower().split("x"))
    if w % 2 or h % 2 or not (1 <= a.fps <= 120):
        sys.exit("size must be even, fps 1..120")
    seconds = min(a.seconds, MAX_S)
    fr = frames(a.input, a.fps, seconds)
    if len(fr) / a.fps > MAX_S:
        fr = fr[: int(MAX_S * a.fps)]
    with open(a.out, "wb") as f:
        f.write(b"SPL1" + struct.pack("<4I", w, h, len(fr), a.fps))
        last, data = None, None
        for im in fr:
            if im is not last:
                data, last = nv12(fit(im, w, h)), im
            f.write(data)
    mb = (20 + len(fr) * w * h * 3 // 2) / 1e6
    print(f"{a.out}: {w}x{h}, {len(fr)} frames at {a.fps}/s ({len(fr) / a.fps:.2f} s), {mb:.1f} MB")


if __name__ == "__main__":
    main()

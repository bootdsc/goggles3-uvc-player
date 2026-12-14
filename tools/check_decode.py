"""check_decode.py: compare hdmiin's own JPEG decode with Pillow's for one grabbed frame.

    python check_decode.py FRAME.jpg FRAME.jpg.nv12 [OUT.png]

Luma is compared directly. Chroma is compared after averaging Pillow's 4:2:2 chroma rows in
pairs, the same way the goggles-side decoder makes 4:2:0. Prints mean and max differences
and a VERDICT line; exit 0 = match. OUT.png = the goggles-side decode as a viewable picture.
"""
import sys
from pathlib import Path

import numpy as np
from PIL import Image


def main():
    jpg, nv = sys.argv[1], sys.argv[2]
    im = Image.open(jpg)
    im.draft("YCbCr", im.size)
    w, h = im.size
    ref = np.asarray(im.convert("YCbCr") if im.mode != "YCbCr" else im).astype(np.int16)
    raw = np.frombuffer(Path(nv).read_bytes(), np.uint8)
    if raw.size != w * h * 3 // 2:
        print(f"VERDICT: FAIL size {raw.size} for {w}x{h}")
        return 1
    y = raw[: w * h].reshape(h, w).astype(np.int16)
    uv = raw[w * h:].reshape(h // 2, w // 2, 2).astype(np.int16)
    dy = np.abs(y - ref[:, :, 0])
    # Pillow gives chroma upsampled to full size; bring it to 4:2:0 by 2x2 averaging
    c = ref[:, :, 1:].reshape(h // 2, 2, w // 2, 2, 2).mean(axis=(1, 3))
    dc = np.abs(uv - c)
    print(f"{w}x{h} mode {im.mode}  luma: mean {dy.mean():.3f} max {dy.max()}  chroma: mean {dc.mean():.3f} max {dc.max():.1f}")
    print(f"luma range {y.min()}..{y.max()}, mean {y.mean():.1f}; U mean {uv[:, :, 0].mean():.1f}, V mean {uv[:, :, 1].mean():.1f}")
    if len(sys.argv) > 3:
        up = np.repeat(np.repeat(uv, 2, axis=0), 2, axis=1)
        ycc = np.dstack([y, up[:, :, 0], up[:, :, 1]]).astype(np.uint8)
        Image.fromarray(ycc, "YCbCr").convert("RGB").save(sys.argv[3])
    ok = dy.mean() < 1.0 and dy.max() <= 6 and dc.mean() < 1.5
    print("VERDICT:", "PASS decode matches Pillow" if ok else "FAIL decode differs")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())

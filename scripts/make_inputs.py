#!/usr/bin/env python3
"""Make the size-sweep inputs from the 4K Earth photo (Apollo, raw 8-bit grayscale, 3840 x 2160).

    python3 scripts/make_inputs.py            (needs numpy and Pillow; writes inputs/*.raw)

Smaller sizes: the whole photo scaled down (Lanczos), so every size shows the same scene.
8K (7680 x 4320): the 4K photo mirrored 2 x 2, so edge density stays that of a real photo
(scaling up would blur the edges away).
"""
import pathlib
import numpy as np
from PIL import Image

root = pathlib.Path(__file__).resolve().parent.parent / "inputs"
photo = np.fromfile(str(root / "earth-3840x2160.raw"), dtype=np.uint8).reshape(2160, 3840)

for w, h in [(640, 360), (1280, 720), (1920, 1080), (2560, 1440)]:
    out = root / f"earth-{w}x{h}.raw"
    if not out.exists():
        np.asarray(Image.fromarray(photo).resize((w, h), Image.LANCZOS), dtype=np.uint8).tofile(str(out))

out = root / "earth-7680x4320.raw"
if not out.exists():
    top = np.hstack([photo, photo[:, ::-1]])
    np.vstack([top, top[::-1, :]]).tofile(str(out))
print("inputs:", sorted(p.name for p in root.glob("*.raw")))
